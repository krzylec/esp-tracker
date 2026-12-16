// Online firmware update from GitHub Releases. Two worker tasks: a check (HTTPS GET of the latest release, cached) and an install
// (download -> checked write into the next slot -> signature verified BEFORE the boot partition is switched).
// The client never supplies a URL: only what the board itself cached from a successful check can be installed.
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include "radio.h"
#include "ota_online.h"
#include "ota_core.h"
#include "ota_pubkey.h"
#include "webui_priv.h"
#include "flights.h"
#include "meteo.h"
#include "timesync.h"
#include "cJSON.h"
#include "esp_app_desc.h"
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "mbedtls/asn1.h"
#include "mbedtls/bignum.h"
#include "mbedtls/ecdsa.h"
#include "mbedtls/ecp.h"
#include "mbedtls/sha256.h"

static const char *TAG = "ota_online";

#define RELEASE_API_URL "https://api.github.com/repos/krzylec/esp-tracker/releases/latest"
#define ASSET_BIN "esp-tracker.bin"
#define ASSET_SIG "esp-tracker.bin.sig"

#define API_TIMEOUT_MS 10000
#define API_RESPONSE_MAX (16 * 1024)
#define NOTES_MAX 600
#define URL_MAX 256
#define REDIRECT_URL_MAX 1024  // CDN redirect targets carry long signed query strings
#define MAX_REDIRECTS 3
#define CHECK_MIN_INTERVAL_US (30 * 1000000LL)
#define CHUNK_TIMEOUT_MS 15000
#define DOWNLOAD_TOTAL_US (10 * 60 * 1000000LL)
#define SIG_MAX 80  // DER ECDSA P-256 signature is 70-72 bytes
#define SIG_MIN 8
#define MIN_INT_LARGEST (20 * 1024)  // free internal block needed for the TLS session
#define CHECK_STACK 10240            // PSRAM: the check writes no flash
#define INSTALL_STACK 12288          // internal: the task that calls esp_ota_write must not run on a PSRAM stack
#define INSTALL_PRIO 3
#define CHUNK_BYTES 4096
#define WHY_LEN 96

static struct {
    ota_online_state_t state;
    int progress;
    char latest[24];
    char notes[NOTES_MAX + 1];
    char bin_url[URL_MAX];
    char sig_url[URL_MAX];
    uint32_t size;
    bool available;
    int64_t checked_us;      // end of the last successful check, 0 = never
    int64_t check_start_us;  // for the rate limit
    char error[WHY_LEN];
    ota_online_diag_t diag;
} s;
static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;  // guards s: only short copies run inside

typedef struct {
    char tag[24];  // without a leading 'v'
    char notes[NOTES_MAX + 1];
    char bin_url[URL_MAX];
    char sig_url[URL_MAX];
    uint32_t size;
    bool have_bin, have_sig;
} release_t;

// ---------- versions and URLs ----------
static bool parse_ver(const char *str, uint32_t v[3])
{
    if (*str == 'v' || *str == 'V') str++;
    unsigned a, b, c;
    int used = 0;
    if (!isdigit((unsigned char)*str) || sscanf(str, "%u.%u.%u%n", &a, &b, &c, &used) != 3 || str[used] != 0) return false;
    v[0] = a, v[1] = b, v[2] = c;
    return true;
}

static int ver_cmp(const uint32_t a[3], const uint32_t b[3])
{
    for (int i = 0; i < 3; i++)
        if (a[i] != b[i]) return a[i] > b[i] ? 1 : -1;
    return 0;
}

// Only https on github.com or *.githubusercontent.com, no userinfo or port (blocks "github.com@evil.example" tricks).
static bool url_host_allowed(const char *url)
{
    static const char SUFFIX[] = ".githubusercontent.com";
    if (strncasecmp(url, "https://", 8) != 0) return false;
    const char *a = url + 8;
    size_t n = strcspn(a, "/?#");
    char host[64];
    if (n == 0 || n >= sizeof(host)) return false;
    memcpy(host, a, n);
    host[n] = 0;
    if (strpbrk(host, "@:\\ ")) return false;
    const size_t hl = n, sl = sizeof(SUFFIX) - 1;
    return !strcasecmp(host, "github.com") || (hl > sl && !strcasecmp(host + hl - sl, SUFFIX));
}

// ---------- state ----------
static void set_state(ota_online_state_t st, int progress)
{
    portENTER_CRITICAL(&s_mux);
    s.state = st;
    s.progress = progress;
    portEXIT_CRITICAL(&s_mux);
}

static void note_http(int status)
{
    portENTER_CRITICAL(&s_mux);
    s.diag.last_http_status = status;
    portEXIT_CRITICAL(&s_mux);
}

// Records the outcome of a check or install (why is only read when e != ESP_OK). Failures are logged with their reason.
static void finish_op(bool install, esp_err_t e, const char *why, uint32_t bytes, uint32_t ms)
{
    if (e != ESP_OK) ESP_LOGW(TAG, "%s failed: %s (%s)", install ? "install" : "check", why, esp_err_to_name(e));
    portENTER_CRITICAL(&s_mux);
    if (install) {
        s.diag.last_install = e;
        s.diag.bytes = bytes;
        s.diag.ms = ms;
    } else {
        s.diag.last_check = e;
    }
    if (e != ESP_OK) {
        s.state = OTA_ONLINE_ERROR;
        strlcpy(s.error, why, sizeof(s.error));
        strlcpy(s.diag.reason, why, sizeof(s.diag.reason));
    } else if (!install) {
        s.state = OTA_ONLINE_IDLE;
        s.error[0] = 0;
        s.diag.reason[0] = 0;
    } else {
        s.progress = 100;  // stays INSTALLING until the restart
        s.diag.reason[0] = 0;
    }
    portEXIT_CRITICAL(&s_mux);
}

void ota_online_get(ota_online_info_t *out)
{
    strlcpy(out->current, esp_app_get_description()->version, sizeof(out->current));
    const int64_t now = esp_timer_get_time();
    portENTER_CRITICAL(&s_mux);
    strlcpy(out->latest, s.latest, sizeof(out->latest));
    out->available = s.available;
    strlcpy(out->notes, s.notes, sizeof(out->notes));
    out->size = s.size;
    out->checked_ago_s = s.checked_us ? (int)((now - s.checked_us) / 1000000) : -1;
    out->state = s.state;
    out->progress = s.progress;
    strlcpy(out->error, s.error, sizeof(out->error));
    portEXIT_CRITICAL(&s_mux);
}

void ota_online_diag(ota_online_diag_t *out)
{
    portENTER_CRITICAL(&s_mux);
    *out = s.diag;
    portEXIT_CRITICAL(&s_mux);
}

// ---------- HTTPS ----------
typedef struct {
    const char *url;
    int timeout_ms;
    int max_redirects;
    const char *accept;  // may be NULL
} http_req_t;

static bool is_redirect(int status) { return status == 301 || status == 302 || status == 303 || status == 307 || status == 308; }

// esp_http_client_get_header() only reads REQUEST headers, so the redirect target of a response has to be caught in the event handler.
typedef struct {
    char *buf;  // REDIRECT_URL_MAX bytes
    size_t len;  // length of the header value as sent (may exceed the buffer)
} loc_cap_t;

static esp_err_t http_event_cb(esp_http_client_event_t *ev)
{
    if (ev->event_id == HTTP_EVENT_ON_HEADER && ev->user_data && ev->header_key && ev->header_value && !strcasecmp(ev->header_key, "Location")) {
        loc_cap_t *lc = ev->user_data;
        lc->len = strlcpy(lc->buf, ev->header_value, REDIRECT_URL_MAX);
    }
    return ESP_OK;
}

// Follows redirects by hand so that every target host is checked before a connection to it is made.
static esp_err_t open_follow(esp_http_client_handle_t c, loc_cap_t *lc, int max_redirects, int *status, int64_t *clen, char *why)
{
    esp_err_t e = ESP_OK;
    for (int hop = 0;; hop++) {
        lc->buf[0] = 0;
        lc->len = 0;
        e = esp_http_client_open(c, 0);
        if (e != ESP_OK) {
            snprintf(why, WHY_LEN, "Cannot connect to GitHub (%s)", esp_err_to_name(e));
            break;
        }
        *clen = esp_http_client_fetch_headers(c);
        if (*clen < 0) {
            e = *clen == -ESP_ERR_HTTP_EAGAIN ? ESP_ERR_TIMEOUT : ESP_FAIL;
            snprintf(why, WHY_LEN, "No answer from GitHub (%s)", esp_err_to_name(e));
            esp_http_client_close(c);
            break;
        }
        *status = esp_http_client_get_status_code(c);
        note_http(*status);
        if (!is_redirect(*status)) break;
        if (hop >= max_redirects || !lc->buf[0] || lc->len >= REDIRECT_URL_MAX || !url_host_allowed(lc->buf)) {
            e = ESP_ERR_NOT_ALLOWED;
            snprintf(why, WHY_LEN, "Redirect refused (HTTP %d, %s)", *status,
                     hop >= max_redirects ? "too many hops" : !lc->buf[0] ? "no Location header" : lc->len >= REDIRECT_URL_MAX ? "target too long" : "host not allowed");
            ESP_LOGW(TAG, "%s", why);
            esp_http_client_close(c);
            break;
        }
        esp_http_client_close(c);
        e = esp_http_client_set_url(c, lc->buf);  // copies the URL, so the buffer can be reused by the next hop
        if (e != ESP_OK) {
            snprintf(why, WHY_LEN, "Bad redirect URL (%s)", esp_err_to_name(e));
            break;
        }
    }
    return e;
}

// Opens the response body of a GET that answered 200. On failure nothing stays open and why says what happened.
static esp_err_t http_get_open(const http_req_t *rq, esp_http_client_handle_t *out, int64_t *clen, char *why)
{
    esp_http_client_config_t cfg = {
        .url = rq->url,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .timeout_ms = rq->timeout_ms,
        .user_agent = "esp-tracker",
        .disable_auto_redirect = true,
        .buffer_size = 2048,
        .buffer_size_tx = 1024,
        .event_handler = http_event_cb,
    };
    loc_cap_t lc = {.buf = heap_caps_malloc(REDIRECT_URL_MAX, MALLOC_CAP_SPIRAM)};  // only used while the headers are read, freed below
    if (!lc.buf) {
        snprintf(why, WHY_LEN, "Out of memory");
        return ESP_ERR_NO_MEM;
    }
    cfg.user_data = &lc;
    esp_http_client_handle_t c = esp_http_client_init(&cfg);
    if (!c) {
        free(lc.buf);
        snprintf(why, WHY_LEN, "Out of memory");
        return ESP_ERR_NO_MEM;
    }
    if (rq->accept) esp_http_client_set_header(c, "Accept", rq->accept);
    int status = 0;
    esp_err_t e = open_follow(c, &lc, rq->max_redirects, &status, clen, why);
    esp_http_client_set_user_data(c, NULL);  // later reads of the body must not touch the freed buffer
    free(lc.buf);
    if (e == ESP_OK && status != 200) {
        e = ESP_ERR_INVALID_RESPONSE;
        if (status == 404) snprintf(why, WHY_LEN, "No release published yet, or file missing (HTTP 404)");
        else if (status == 403 || status == 429) snprintf(why, WHY_LEN, "GitHub refused the request (HTTP %d), try later", status);
        else snprintf(why, WHY_LEN, "GitHub answered HTTP %d", status);
        esp_http_client_close(c);
    }
    if (e != ESP_OK) {
        esp_http_client_cleanup(c);
        return e;
    }
    *out = c;
    return ESP_OK;
}

static void http_done(esp_http_client_handle_t c)
{
    esp_http_client_close(c);
    esp_http_client_cleanup(c);
}

// Reads a whole body of at most cap bytes. ESP_ERR_INVALID_SIZE when the server sends more.
static esp_err_t read_all(esp_http_client_handle_t c, uint8_t *buf, size_t cap, size_t *len, char *why)
{
    size_t got = 0;
    while (got < cap) {
        int n = esp_http_client_read(c, (char *)buf + got, cap - got);
        if (n < 0) {
            snprintf(why, WHY_LEN, "Read from GitHub failed (%s)", n == -ESP_ERR_HTTP_EAGAIN ? "timeout" : "connection error");
            return n == -ESP_ERR_HTTP_EAGAIN ? ESP_ERR_TIMEOUT : ESP_FAIL;
        }
        if (n == 0) break;
        got += n;
    }
    char extra;
    if (got == cap && esp_http_client_read(c, &extra, 1) > 0) {
        snprintf(why, WHY_LEN, "GitHub answer is larger than %u bytes", (unsigned)cap);
        return ESP_ERR_INVALID_SIZE;
    }
    if (!esp_http_client_is_complete_data_received(c)) {
        snprintf(why, WHY_LEN, "GitHub answer was cut short");
        return ESP_ERR_INVALID_RESPONSE;
    }
    *len = got;
    return ESP_OK;
}

// ---------- check ----------
static const char *json_str(const cJSON *o, const char *key)
{
    const cJSON *it = cJSON_GetObjectItemCaseSensitive(o, key);
    return cJSON_IsString(it) && it->valuestring ? it->valuestring : NULL;
}

static void copy_notes(char *dst, const char *body)
{
    size_t n = strlen(body);
    if (n > NOTES_MAX) {
        n = NOTES_MAX;
        while (n > 0 && ((unsigned char)body[n] & 0xC0) == 0x80) n--;  // do not cut a UTF-8 sequence in half
    }
    memcpy(dst, body, n);
    dst[n] = 0;
}

static void read_asset(const cJSON *a, release_t *r)
{
    const char *name = json_str(a, "name"), *url = json_str(a, "browser_download_url");
    if (!name || !url || strlen(url) >= URL_MAX || !url_host_allowed(url)) return;
    if (!strcmp(name, ASSET_BIN)) {
        const cJSON *sz = cJSON_GetObjectItemCaseSensitive(a, "size");
        if (!cJSON_IsNumber(sz) || sz->valuedouble < 0 || sz->valuedouble > (double)INT32_MAX) return;
        r->size = (uint32_t)sz->valuedouble;
        strlcpy(r->bin_url, url, sizeof(r->bin_url));
        r->have_bin = true;
    } else if (!strcmp(name, ASSET_SIG)) {
        strlcpy(r->sig_url, url, sizeof(r->sig_url));
        r->have_sig = true;
    }
}

static esp_err_t parse_release(const char *json, size_t len, release_t *r, char *why)
{
    cJSON *root = cJSON_ParseWithLength(json, len);
    if (!root || !cJSON_IsObject(root)) {
        cJSON_Delete(root);
        snprintf(why, WHY_LEN, "GitHub answer is not valid JSON");
        return ESP_ERR_INVALID_RESPONSE;
    }
    esp_err_t e = ESP_OK;
    const char *tag = json_str(root, "tag_name");
    const cJSON *draft = cJSON_GetObjectItemCaseSensitive(root, "draft");
    const cJSON *pre = cJSON_GetObjectItemCaseSensitive(root, "prerelease");
    if (cJSON_IsTrue(draft) || cJSON_IsTrue(pre)) {
        e = ESP_ERR_NOT_FOUND;
        snprintf(why, WHY_LEN, "Latest release is a draft or pre-release");
    } else if (!tag || strlen(tag) >= sizeof(r->tag) + 1) {
        e = ESP_ERR_INVALID_RESPONSE;
        snprintf(why, WHY_LEN, "Release has no usable tag");
    } else {
        strlcpy(r->tag, tag + (tag[0] == 'v' || tag[0] == 'V'), sizeof(r->tag));
        const char *body = json_str(root, "body");
        if (body) copy_notes(r->notes, body);
        const cJSON *assets = cJSON_GetObjectItemCaseSensitive(root, "assets");
        const cJSON *a;
        cJSON_ArrayForEach(a, assets) read_asset(a, r);
    }
    cJSON_Delete(root);
    return e;
}

// A release can be offered only when it is newer, has both assets and an image size that fits the slot.
static esp_err_t judge_release(const release_t *r, bool *available, char *why)
{
    uint32_t cur[3], lat[3];
    if (!parse_ver(esp_app_get_description()->version, cur) || !parse_ver(r->tag, lat)) {
        snprintf(why, WHY_LEN, "Version is not in x.y.z form");
        return ESP_ERR_INVALID_VERSION;
    }
    *available = false;
    if (ver_cmp(lat, cur) <= 0) return ESP_OK;
    const esp_partition_t *part = esp_ota_get_next_update_partition(NULL);
    if (!r->have_bin) snprintf(why, WHY_LEN, "Release has no " ASSET_BIN);
    else if (!r->have_sig) snprintf(why, WHY_LEN, "Release has no signature file");
    else if (!part || r->size < OTA_IMAGE_MIN_BYTES || r->size > part->size) snprintf(why, WHY_LEN, "Release image size is not acceptable");
    else {
        *available = true;
        return ESP_OK;
    }
    return ESP_ERR_NOT_FOUND;
}

static esp_err_t fetch_release(release_t *r, char *why)
{
    struct tm tm;
    if (!timesync_get(&tm)) {  // an unsynced clock breaks certificate validation
        snprintf(why, WHY_LEN, "Clock not synced yet, try again in a minute");
        return ESP_ERR_INVALID_STATE;
    }
    if (heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT) < MIN_INT_LARGEST) {
        snprintf(why, WHY_LEN, "Not enough free memory for a secure connection");
        return ESP_ERR_NO_MEM;
    }
    uint8_t *buf = heap_caps_malloc(API_RESPONSE_MAX + 1, MALLOC_CAP_SPIRAM);
    if (!buf) {
        snprintf(why, WHY_LEN, "Out of memory");
        return ESP_ERR_NO_MEM;
    }
    const http_req_t rq = {.url = RELEASE_API_URL, .timeout_ms = API_TIMEOUT_MS, .max_redirects = 0, .accept = "application/vnd.github+json"};
    esp_http_client_handle_t c;
    int64_t clen = 0;
    size_t len = 0;
    esp_err_t e = http_get_open(&rq, &c, &clen, why);
    if (e == ESP_OK) {
        if (clen > API_RESPONSE_MAX) {
            e = ESP_ERR_INVALID_SIZE;
            snprintf(why, WHY_LEN, "GitHub answer is larger than %d bytes", API_RESPONSE_MAX);
        } else {
            e = read_all(c, buf, API_RESPONSE_MAX, &len, why);
        }
        http_done(c);
    }
    if (e == ESP_OK) e = parse_release((const char *)buf, len, r, why);
    free(buf);
    return e;
}

static void check_run(void)
{
    char why[WHY_LEN] = "";
    release_t *r = heap_caps_calloc(1, sizeof(*r), MALLOC_CAP_SPIRAM);
    bool available = false;
    esp_err_t e = r ? fetch_release(r, why) : ESP_ERR_NO_MEM;
    if (!r) snprintf(why, WHY_LEN, "Out of memory");
    if (e == ESP_OK) e = judge_release(r, &available, why);
    if (r && (e == ESP_OK || e == ESP_ERR_NOT_FOUND) && r->tag[0]) {  // a newer but unusable release is still worth showing
        portENTER_CRITICAL(&s_mux);
        strlcpy(s.latest, r->tag, sizeof(s.latest));
        strlcpy(s.notes, r->notes, sizeof(s.notes));
        strlcpy(s.bin_url, r->bin_url, sizeof(s.bin_url));
        strlcpy(s.sig_url, r->sig_url, sizeof(s.sig_url));
        s.size = r->size;
        s.available = available;
        s.checked_us = esp_timer_get_time();
        portEXIT_CRITICAL(&s_mux);
        if (e == ESP_OK) ESP_LOGI(TAG, "latest release %s, %s", r->tag, available ? "newer than the running one" : "not newer");
    } else if (e != ESP_OK) {
        portENTER_CRITICAL(&s_mux);
        s.available = false;
        portEXIT_CRITICAL(&s_mux);
    }
    finish_op(false, e, why, 0, 0);
    free(r);
}

static void check_task(void *arg)
{
    flights_set_paused(true);  // no second TLS session next to ours
    meteo_set_paused(true);
    check_run();
    meteo_set_paused(false);
    flights_set_paused(false);
    ota_busy_release();
    vTaskDeleteWithCaps(NULL);
}

esp_err_t ota_online_check(void)
{
    if (!ota_busy_acquire()) return ESP_ERR_INVALID_STATE;
    const int64_t now = esp_timer_get_time();
    portENTER_CRITICAL(&s_mux);
    const bool too_soon = s.check_start_us && now - s.check_start_us < CHECK_MIN_INTERVAL_US;
    if (!too_soon) {
        s.check_start_us = now;
        s.state = OTA_ONLINE_CHECKING;
        s.progress = 0;
        s.error[0] = 0;
    }
    portEXIT_CRITICAL(&s_mux);
    if (too_soon) {
        ota_busy_release();
        return ESP_ERR_NOT_FINISHED;
    }
    if (xTaskCreatePinnedToCoreWithCaps(check_task, "ota_check", CHECK_STACK, NULL, 2, NULL, 0, MALLOC_CAP_SPIRAM) != pdPASS) {
        finish_op(false, ESP_ERR_NO_MEM, "Cannot start the check task", 0, 0);
        ota_busy_release();
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

// ---------- signature ----------
// DER SEQUENCE { INTEGER r, INTEGER s } over the SHA-256 of the whole image, checked against the compiled-in public key.
static esp_err_t verify_signature(const uint8_t hash[32], const uint8_t *sig, size_t sig_len)
{
    mbedtls_ecp_group grp;
    mbedtls_ecp_point q;
    mbedtls_mpi r, sv;
    mbedtls_ecp_group_init(&grp);
    mbedtls_ecp_point_init(&q);
    mbedtls_mpi_init(&r);
    mbedtls_mpi_init(&sv);
    esp_err_t e = ESP_ERR_INVALID_ARG;
    unsigned char *p = (unsigned char *)sig;  // the mbedTLS ASN.1 parser only reads through it
    const unsigned char *end = sig + sig_len;
    size_t seq_len;
    if (mbedtls_ecp_group_load(&grp, MBEDTLS_ECP_DP_SECP256R1) == 0 &&
        mbedtls_ecp_point_read_binary(&grp, &q, OTA_PUBKEY, sizeof(OTA_PUBKEY)) == 0 && mbedtls_ecp_check_pubkey(&grp, &q) == 0 &&
        mbedtls_asn1_get_tag(&p, end, &seq_len, MBEDTLS_ASN1_CONSTRUCTED | MBEDTLS_ASN1_SEQUENCE) == 0 && p + seq_len == end &&
        mbedtls_asn1_get_mpi(&p, end, &r) == 0 && mbedtls_asn1_get_mpi(&p, end, &sv) == 0 && p == end)
        e = mbedtls_ecdsa_verify(&grp, hash, 32, &q, &r, &sv) == 0 ? ESP_OK : ESP_ERR_INVALID_CRC;
    mbedtls_mpi_free(&r);
    mbedtls_mpi_free(&sv);
    mbedtls_ecp_point_free(&q);
    mbedtls_ecp_group_free(&grp);
    return e;
}

// ---------- install ----------
static esp_err_t fetch_signature(const char *url, uint8_t *sig, size_t *sig_len, char *why)
{
    const http_req_t rq = {.url = url, .timeout_ms = CHUNK_TIMEOUT_MS, .max_redirects = MAX_REDIRECTS};
    esp_http_client_handle_t c;
    int64_t clen = 0;
    esp_err_t e = http_get_open(&rq, &c, &clen, why);
    if (e != ESP_OK) return e;
    e = read_all(c, sig, SIG_MAX, sig_len, why);
    http_done(c);
    if (e == ESP_OK && *sig_len < SIG_MIN) {
        snprintf(why, WHY_LEN, "Signature file is too short");
        e = ESP_ERR_INVALID_SIZE;
    }
    return e;
}

// Streams the image into the slot and hashes it on the way. The slot stays open (not ended) for the caller to verify and finish.
static esp_err_t stream_image(const char *url, uint32_t size, ota_ctx_t *ctx, uint8_t hash[32], char *why)
{
    const http_req_t rq = {.url = url, .timeout_ms = CHUNK_TIMEOUT_MS, .max_redirects = MAX_REDIRECTS};
    esp_http_client_handle_t c;
    int64_t clen = 0;
    esp_err_t e = http_get_open(&rq, &c, &clen, why);
    if (e != ESP_OK) return e;
    uint8_t *buf = malloc(CHUNK_BYTES);
    mbedtls_sha256_context sha;
    mbedtls_sha256_init(&sha);
    bool slot_open = false;
    if (!buf) {
        e = ESP_ERR_NO_MEM;
        snprintf(why, WHY_LEN, "Out of memory");
    } else if (clen > 0 && (uint64_t)clen != size) {
        e = ESP_ERR_INVALID_SIZE;
        snprintf(why, WHY_LEN, "Download size differs from the release size");
    } else if ((e = ota_core_begin(ctx, size)) != ESP_OK) {
        snprintf(why, WHY_LEN, "Cannot open the update slot (%s)", esp_err_to_name(e));
    } else {
        slot_open = true;
        e = mbedtls_sha256_starts(&sha, 0) == 0 ? ESP_OK : ESP_FAIL;
    }
    const int64_t t0 = esp_timer_get_time();
    while (e == ESP_OK && ctx->got < size) {
        size_t want = size - ctx->got < CHUNK_BYTES ? size - ctx->got : CHUNK_BYTES;
        int n = esp_http_client_read(c, (char *)buf, want);
        if (n < 0) {
            e = n == -ESP_ERR_HTTP_EAGAIN ? ESP_ERR_TIMEOUT : ESP_FAIL;
            snprintf(why, WHY_LEN, "Download interrupted (%s)", esp_err_to_name(e));
        } else if (n == 0) {
            e = ESP_ERR_INVALID_RESPONSE;
            snprintf(why, WHY_LEN, "Download ended early at %u of %u bytes", (unsigned)ctx->got, (unsigned)size);
        } else if (esp_timer_get_time() - t0 > DOWNLOAD_TOTAL_US) {
            e = ESP_ERR_TIMEOUT;
            snprintf(why, WHY_LEN, "Download took too long");
        } else if ((e = ota_core_feed(ctx, buf, n)) != ESP_OK) {
            if (e == ESP_ERR_INVALID_ARG) snprintf(why, WHY_LEN, "Not an ESP Tracker firmware image");
            else snprintf(why, WHY_LEN, "Flash write failed (%s)", esp_err_to_name(e));
        } else if (mbedtls_sha256_update(&sha, buf, n) != 0) {
            e = ESP_FAIL;
            snprintf(why, WHY_LEN, "Hashing failed");
        } else {
            __atomic_store_n(&s.progress, (int)((uint64_t)ctx->got * 100 / size), __ATOMIC_RELAXED);
        }
    }
    if (e == ESP_OK && mbedtls_sha256_finish(&sha, hash) != 0) {
        e = ESP_FAIL;
        snprintf(why, WHY_LEN, "Hashing failed");
    }
    if (e != ESP_OK && slot_open) ota_core_abort(ctx);
    mbedtls_sha256_free(&sha);
    free(buf);
    http_done(c);
    return e;
}

// The image must be signed, carry the version of the release and be strictly newer than the running firmware.
static esp_err_t verify_image(const ota_ctx_t *ctx, const char *tag, const uint8_t hash[32], const uint8_t *sig, size_t sig_len, char *why)
{
    uint32_t img[3], rel[3], cur[3];
    if (!parse_ver(ctx->version, img) || !parse_ver(tag, rel) || !parse_ver(esp_app_get_description()->version, cur) || ver_cmp(img, rel) != 0) {
        snprintf(why, WHY_LEN, "Image version does not match the release");
        return ESP_ERR_INVALID_VERSION;
    }
    if (ver_cmp(img, cur) <= 0) {
        snprintf(why, WHY_LEN, "Image is not newer than the running firmware");
        return ESP_ERR_INVALID_VERSION;
    }
    esp_err_t e = verify_signature(hash, sig, sig_len);
    if (e != ESP_OK) snprintf(why, WHY_LEN, "Signature check failed, firmware rejected");
    return e;
}

static esp_err_t install_run(const char *tag, const char *bin_url, const char *sig_url, uint32_t size, uint32_t *bytes, char *why)
{
    struct tm tm;
    if (!timesync_get(&tm)) {
        snprintf(why, WHY_LEN, "Clock not synced yet, try again in a minute");
        return ESP_ERR_INVALID_STATE;
    }
    if (heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT) < MIN_INT_LARGEST) {
        snprintf(why, WHY_LEN, "Not enough free memory for a secure connection");
        return ESP_ERR_NO_MEM;
    }
    uint8_t sig[SIG_MAX], hash[32];
    size_t sig_len = 0;
    esp_err_t e = fetch_signature(sig_url, sig, &sig_len, why);  // first: do not touch flash for an unsigned release
    if (e != ESP_OK) return e;
    ota_ctx_t ctx;
    e = stream_image(bin_url, size, &ctx, hash, why);
    if (e != ESP_OK) return e;
    *bytes = (uint32_t)ctx.got;
    e = verify_image(&ctx, tag, hash, sig, sig_len, why);
    if (e != ESP_OK) {
        ota_core_abort(&ctx);
        return e;
    }
    set_state(OTA_ONLINE_INSTALLING, 100);
    e = ota_core_finish(&ctx, false);
    if (e != ESP_OK) {
        snprintf(why, WHY_LEN, "Image verification failed (%s)", esp_err_to_name(e));
        return e;
    }
    e = ota_core_set_boot(&ctx);
    if (e != ESP_OK) snprintf(why, WHY_LEN, "Cannot switch the boot slot (%s)", esp_err_to_name(e));
    return e;
}

typedef struct {
    char tag[sizeof(s.latest)];
    char bin_url[URL_MAX];
    char sig_url[URL_MAX];
    uint32_t size;
} install_job_t;

static void install_task(void *arg)
{
    install_job_t *job = arg;
    char why[WHY_LEN] = "";
    uint32_t bytes = 0;
    const int64_t t0 = esp_timer_get_time();
    flights_set_paused(true);
    meteo_set_paused(true);
    const esp_err_t e = install_run(job->tag, job->bin_url, job->sig_url, job->size, &bytes, why);
    const uint32_t ms = (uint32_t)((esp_timer_get_time() - t0) / 1000);
    ota_note(e);
    finish_op(true, e, why, bytes, ms);
    if (e == ESP_OK) {
        ESP_LOGI(TAG, "install ok: %s, %u bytes in %u ms, restarting", job->tag, (unsigned)bytes, (unsigned)ms);
        ota_schedule_restart();
    }
    meteo_set_paused(false);
    flights_set_paused(false);
    free(job);
    ota_busy_release();
    vTaskDelete(NULL);
}

esp_err_t ota_online_install(void)
{
    install_job_t *job = heap_caps_malloc(sizeof(*job), MALLOC_CAP_SPIRAM);
    if (!job) return ESP_ERR_NO_MEM;
    bool ok;
    portENTER_CRITICAL(&s_mux);
    ok = s.available && s.size >= OTA_IMAGE_MIN_BYTES && s.bin_url[0] && s.sig_url[0];
    if (ok) {
        strlcpy(job->tag, s.latest, sizeof(job->tag));
        strlcpy(job->bin_url, s.bin_url, sizeof(job->bin_url));
        strlcpy(job->sig_url, s.sig_url, sizeof(job->sig_url));
        job->size = s.size;
    }
    portEXIT_CRITICAL(&s_mux);
    if (!ok) {
        free(job);
        return ESP_ERR_NOT_FOUND;
    }
    if (!ota_busy_acquire()) {
        free(job);
        return ESP_ERR_INVALID_STATE;
    }
    radio_stop();  // no stream during the download: CPU, bandwidth and internal RAM go to the update
    set_state(OTA_ONLINE_DOWNLOADING, 0);
    if (xTaskCreate(install_task, "ota_install", INSTALL_STACK, job, INSTALL_PRIO, NULL) != pdPASS) {
        free(job);
        finish_op(true, ESP_ERR_NO_MEM, "Cannot start the install task", 0, 0);
        ota_busy_release();
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}
