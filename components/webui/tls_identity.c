#include "tls_identity.h"

#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs.h"
#include "mbedtls/entropy.h"
#include "mbedtls/ctr_drbg.h"
#include "mbedtls/pk.h"
#include "mbedtls/ecp.h"
#include "mbedtls/x509_crt.h"
#include "mbedtls/sha256.h"
#include "mbedtls/error.h"

static const char *TAG = "tls_id";

#define NVS_NS         "tlsid"
#define NVS_KEY_CERT   "cert"
#define NVS_KEY_KEY    "key"
#define PEM_MAX        2048   // a P-256 certificate is about 0.8 KB, its key about 0.25 KB; anything bigger in NVS is corrupt
#define WORKER_STACK   10240  // internal RAM: the task writes NVS (flash), and ECP math needs several KB
#define WORKER_PRIO    5
#define SERIAL_LEN     16
#define SUBJECT        "CN=tracker.local,O=ESP Tracker"
// Fixed validity so the certificate does not depend on the clock (the board may boot without time sync).
#define VALID_FROM     "20260101000000"
#define VALID_TO       "20460101000000"
static const uint8_t SOFTAP_IP[4] = {192, 168, 4, 1};

typedef enum { SRC_NONE, SRC_NVS, SRC_GENERATED } source_t;

static uint8_t *s_cert, *s_key;
static size_t s_cert_len, s_key_len;
static source_t s_source = SRC_NONE;
static uint32_t s_gen_ms;
static char s_err[96];
static char s_fp[9];

typedef struct {
    mbedtls_entropy_context ent;
    mbedtls_ctr_drbg_context drbg;
    mbedtls_pk_context pk;
    mbedtls_x509_crt crt;
    mbedtls_x509write_cert wcrt;
} tls_ctx_t;  // allocated in PSRAM: too big for the stack

static void set_err(const char *what, int code)
{
    char m[48] = "";
    if (code < 0) mbedtls_strerror(code, m, sizeof(m));
    snprintf(s_err, sizeof(s_err), "%s: -0x%04x %s", what, (unsigned)(-code) & 0xffffu, m);
}

static void ctx_init(tls_ctx_t *c)
{
    mbedtls_entropy_init(&c->ent);
    mbedtls_ctr_drbg_init(&c->drbg);
    mbedtls_pk_init(&c->pk);
    mbedtls_x509_crt_init(&c->crt);
    mbedtls_x509write_crt_init(&c->wcrt);
}

static void ctx_free(tls_ctx_t *c)
{
    mbedtls_x509write_crt_free(&c->wcrt);
    mbedtls_x509_crt_free(&c->crt);
    mbedtls_pk_free(&c->pk);
    mbedtls_ctr_drbg_free(&c->drbg);
    mbedtls_entropy_free(&c->ent);
}

static void drop_buffers(void)
{
    if (s_key) memset(s_key, 0, s_key_len);
    heap_caps_free(s_cert);
    heap_caps_free(s_key);
    s_cert = s_key = NULL;
    s_cert_len = s_key_len = 0;
}

static void compute_fingerprint(const mbedtls_x509_crt *crt)
{
    uint8_t h[32];
    if (mbedtls_sha256(crt->raw.p, crt->raw.len, h, 0) != 0) return;
    snprintf(s_fp, sizeof(s_fp), "%02x%02x%02x%02x", h[0], h[1], h[2], h[3]);
}

// Parses s_cert/s_key and checks that the key belongs to the certificate.
static int validate_pair(tls_ctx_t *c)
{
    int r = mbedtls_x509_crt_parse(&c->crt, s_cert, s_cert_len);
    if (r != 0) { set_err("cert parse", r); return r; }
    r = mbedtls_pk_parse_key(&c->pk, s_key, s_key_len, NULL, 0, mbedtls_ctr_drbg_random, &c->drbg);
    if (r != 0) { set_err("key parse", r); return r; }
    r = mbedtls_pk_check_pair(&c->crt.pk, &c->pk, mbedtls_ctr_drbg_random, &c->drbg);
    if (r != 0) { set_err("key/cert mismatch", r); return r; }
    return 0;
}

// Reads one NUL-terminated PEM blob from NVS into a new PSRAM buffer.
static esp_err_t read_blob(nvs_handle_t h, const char *key, uint8_t **out, size_t *len)
{
    size_t n = 0;
    esp_err_t e = nvs_get_blob(h, key, NULL, &n);
    if (e != ESP_OK) return e;
    if (n < 2 || n > PEM_MAX) return ESP_ERR_INVALID_SIZE;
    uint8_t *b = heap_caps_malloc(n, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!b) return ESP_ERR_NO_MEM;
    e = nvs_get_blob(h, key, b, &n);
    if (e == ESP_OK && b[n - 1] != 0) e = ESP_ERR_INVALID_STATE;  // mbedTLS needs the NUL inside the length
    if (e != ESP_OK) { heap_caps_free(b); return e; }
    *out = b;
    *len = n;
    return ESP_OK;
}

static esp_err_t load_from_nvs(tls_ctx_t *c)
{
    nvs_handle_t h;
    esp_err_t e = nvs_open(NVS_NS, NVS_READONLY, &h);
    if (e != ESP_OK) {
        if (e != ESP_ERR_NVS_NOT_FOUND) snprintf(s_err, sizeof(s_err), "nvs_open: %s", esp_err_to_name(e));
        return e;
    }
    e = read_blob(h, NVS_KEY_CERT, &s_cert, &s_cert_len);
    if (e == ESP_OK) e = read_blob(h, NVS_KEY_KEY, &s_key, &s_key_len);
    nvs_close(h);
    if (e != ESP_OK) {
        if (e != ESP_ERR_NVS_NOT_FOUND) snprintf(s_err, sizeof(s_err), "nvs read: %s", esp_err_to_name(e));
        drop_buffers();
        return e;
    }
    if (validate_pair(c) != 0) {
        ESP_LOGW(TAG, "stored identity invalid (%s), regenerating", s_err);
        drop_buffers();
        return ESP_ERR_INVALID_STATE;
    }
    return ESP_OK;
}

static int build_cert(tls_ctx_t *c, uint8_t *pem, size_t pem_size)
{
    mbedtls_x509write_cert *w = &c->wcrt;
    uint8_t serial[SERIAL_LEN];
    int r = mbedtls_ctr_drbg_random(&c->drbg, serial, sizeof(serial));
    if (r != 0) return r;
    serial[0] = (serial[0] & 0x7f) | 0x40;  // positive and without a leading zero byte

    static const char dns_name[] = "tracker.local", dns_short[] = "tracker";
    mbedtls_x509_san_list ip = {.node = {.type = MBEDTLS_X509_SAN_IP_ADDRESS}, .next = NULL};
    ip.node.san.unstructured_name.p = (unsigned char *)SOFTAP_IP;
    ip.node.san.unstructured_name.len = sizeof(SOFTAP_IP);
    mbedtls_x509_san_list sn = {.node = {.type = MBEDTLS_X509_SAN_DNS_NAME}, .next = &ip};
    sn.node.san.unstructured_name.p = (unsigned char *)dns_short;
    sn.node.san.unstructured_name.len = sizeof(dns_short) - 1;
    mbedtls_x509_san_list sl = {.node = {.type = MBEDTLS_X509_SAN_DNS_NAME}, .next = &sn};
    sl.node.san.unstructured_name.p = (unsigned char *)dns_name;
    sl.node.san.unstructured_name.len = sizeof(dns_name) - 1;

    mbedtls_x509write_crt_set_md_alg(w, MBEDTLS_MD_SHA256);
    mbedtls_x509write_crt_set_subject_key(w, &c->pk);
    mbedtls_x509write_crt_set_issuer_key(w, &c->pk);
    if ((r = mbedtls_x509write_crt_set_subject_name(w, SUBJECT)) != 0) return r;
    if ((r = mbedtls_x509write_crt_set_issuer_name(w, SUBJECT)) != 0) return r;
    if ((r = mbedtls_x509write_crt_set_serial_raw(w, serial, sizeof(serial))) != 0) return r;
    if ((r = mbedtls_x509write_crt_set_validity(w, VALID_FROM, VALID_TO)) != 0) return r;
    if ((r = mbedtls_x509write_crt_set_basic_constraints(w, 0, -1)) != 0) return r;
    if ((r = mbedtls_x509write_crt_set_subject_alternative_name(w, &sl)) != 0) return r;
    return mbedtls_x509write_crt_pem(w, pem, pem_size, mbedtls_ctr_drbg_random, &c->drbg);
}

static void store_in_nvs(void)
{
    nvs_handle_t h;
    esp_err_t e = nvs_open(NVS_NS, NVS_READWRITE, &h);
    if (e == ESP_OK) {
        e = nvs_set_blob(h, NVS_KEY_CERT, s_cert, s_cert_len);
        if (e == ESP_OK) e = nvs_set_blob(h, NVS_KEY_KEY, s_key, s_key_len);
        if (e == ESP_OK) e = nvs_commit(h);
        nvs_close(h);
    }
    if (e != ESP_OK) {  // HTTPS still works for this boot; the next boot generates again
        snprintf(s_err, sizeof(s_err), "nvs store: %s", esp_err_to_name(e));
        ESP_LOGW(TAG, "identity not saved (%s)", esp_err_to_name(e));
    }
}

static esp_err_t generate(tls_ctx_t *c)
{
    int r = mbedtls_ctr_drbg_seed(&c->drbg, mbedtls_entropy_func, &c->ent, (const unsigned char *)"tracker-tls", 11);
    if (r != 0) { set_err("drbg seed", r); return ESP_FAIL; }
    r = mbedtls_pk_setup(&c->pk, mbedtls_pk_info_from_type(MBEDTLS_PK_ECKEY));
    if (r != 0) { set_err("pk setup", r); return ESP_FAIL; }
    r = mbedtls_ecp_gen_key(MBEDTLS_ECP_DP_SECP256R1, mbedtls_pk_ec(c->pk), mbedtls_ctr_drbg_random, &c->drbg);
    if (r != 0) { set_err("key gen", r); return ESP_FAIL; }

    s_cert = heap_caps_calloc(1, PEM_MAX, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    s_key = heap_caps_calloc(1, PEM_MAX, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!s_cert || !s_key) { drop_buffers(); snprintf(s_err, sizeof(s_err), "no memory for PEM buffers"); return ESP_ERR_NO_MEM; }
    vTaskDelay(1);  // let the idle task run between the heavy steps

    if ((r = build_cert(c, s_cert, PEM_MAX)) != 0) { drop_buffers(); set_err("cert build", r); return ESP_FAIL; }
    if ((r = mbedtls_pk_write_key_pem(&c->pk, s_key, PEM_MAX)) != 0) { drop_buffers(); set_err("key write", r); return ESP_FAIL; }
    s_cert_len = strlen((const char *)s_cert) + 1;  // length includes the NUL
    s_key_len = strlen((const char *)s_key) + 1;

    // The fingerprint comes from the parsed copy, which also proves the PEM round-trips.
    mbedtls_x509_crt_free(&c->crt);
    mbedtls_x509_crt_init(&c->crt);
    mbedtls_pk_free(&c->pk);
    mbedtls_pk_init(&c->pk);
    if (validate_pair(c) != 0) { drop_buffers(); return ESP_FAIL; }
    store_in_nvs();
    return ESP_OK;
}

static esp_err_t load_or_create_impl(void)
{
    tls_ctx_t *c = heap_caps_calloc(1, sizeof(*c), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!c) { snprintf(s_err, sizeof(s_err), "no memory for context"); return ESP_ERR_NO_MEM; }
    ctx_init(c);
    esp_err_t e = ESP_FAIL;
    if (mbedtls_ctr_drbg_seed(&c->drbg, mbedtls_entropy_func, &c->ent, (const unsigned char *)"tracker-tls", 11) != 0) {
        snprintf(s_err, sizeof(s_err), "drbg seed failed");
    } else if (load_from_nvs(c) == ESP_OK) {
        s_source = SRC_NVS;
        e = ESP_OK;
    } else {
        // generate() reseeds a fresh drbg and key context
        ctx_free(c);
        ctx_init(c);
        s_err[0] = '\0';
        int64_t t0 = esp_timer_get_time();
        e = generate(c);
        s_gen_ms = (uint32_t)((esp_timer_get_time() - t0) / 1000);
        if (e == ESP_OK) s_source = SRC_GENERATED;
    }
    if (e == ESP_OK) compute_fingerprint(&c->crt);
    ctx_free(c);
    heap_caps_free(c);
    return e;
}

typedef struct {
    TaskHandle_t caller;
    esp_err_t result;
} job_t;

static void worker(void *arg)
{
    job_t *j = arg;
    j->result = load_or_create_impl();
    xTaskNotifyGive(j->caller);
    vTaskDelete(NULL);
}

esp_err_t tls_identity_load_or_create(const uint8_t **cert_pem, size_t *cert_len, const uint8_t **key_pem, size_t *key_len)
{
    if (!cert_pem || !cert_len || !key_pem || !key_len) return ESP_ERR_INVALID_ARG;
    job_t job = {.caller = xTaskGetCurrentTaskHandle(), .result = ESP_FAIL};
    // The caller's stack size is unknown and a PSRAM stack must not write flash, hence a short-lived internal-stack task.
    if (xTaskCreate(worker, "tls_id", WORKER_STACK, &job, WORKER_PRIO, NULL) != pdPASS) {
        snprintf(s_err, sizeof(s_err), "cannot start worker task");
        ESP_LOGW(TAG, "https identity unavailable: %s", s_err);
        return ESP_ERR_NO_MEM;
    }
    ulTaskNotifyTake(pdTRUE, portMAX_DELAY);  // the worker always finishes and notifies

    if (job.result != ESP_OK) {
        ESP_LOGW(TAG, "https identity unavailable: %s (esp_err %s)", s_err, esp_err_to_name(job.result));
        return job.result;
    }
    if (s_source == SRC_NVS) ESP_LOGI(TAG, "tls identity: loaded from NVS");
    else ESP_LOGI(TAG, "tls identity: generated (took %u ms)", (unsigned)s_gen_ms);
    *cert_pem = s_cert;
    *cert_len = s_cert_len;
    *key_pem = s_key;
    *key_len = s_key_len;
    return ESP_OK;
}

void tls_identity_diag(cJSON *o)
{
    static const char *const names[] = {"none", "nvs", "generated"};
    cJSON *t = cJSON_AddObjectToObject(o, "tls");
    if (!t) return;
    cJSON_AddStringToObject(t, "source", names[s_source]);
    cJSON_AddNumberToObject(t, "gen_ms", s_gen_ms);
    cJSON_AddNumberToObject(t, "cert_len", (double)s_cert_len);
    cJSON_AddStringToObject(t, "error", s_err);
    cJSON_AddStringToObject(t, "fingerprint_sha256_prefix", s_fp);
}
