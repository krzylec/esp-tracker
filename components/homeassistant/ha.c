// Home Assistant client over plain HTTP on the LAN. One worker task does all network work (it never writes flash, so its stack
// lives in PSRAM); the UI and the web panel only queue commands or wait on a result with a timeout.
#include "ha.h"
#include <ctype.h>
#include <string.h>
#include <stdio.h>
#include "cJSON.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "i18n.h"

static const char *TAG = "ha";
#define NS "tracker"
#define KEY "ha"
#define BLOB_VER 2  // v2: ha_fav_t.id grew to 64 bytes (generic entities); an older blob is ignored
#define DEFAULT_URL "http://homeassistant.local:8123"  // Home Assistant's default mDNS name; the panel overrides it
#define BUF_CAP (32 * 1024)  // discovery of up to 100 entities
#define POLL_MS 5000
#define STATE_CACHE 12
#define DISC_MAX 100

typedef struct {
    uint8_t ver;
    uint8_t nfav;
    char url[64];
    char token[257];
    ha_fav_t fav[HA_MAX_LIGHTS];
} blob_t;

typedef enum { C_TOGGLE, C_BRIGHT, C_REFRESH, C_TEST, C_DISCOVER } cmd_type_t;
typedef struct {
    cmd_type_t type;
    char id[64];
    int pct;
    uint32_t seq;  // for C_TEST / C_DISCOVER
} cmd_t;

typedef enum { S_NOT_SET, S_CONNECTING, S_OK, S_UNREACHABLE, S_BAD_TOKEN, S_HTTP, S_REDIRECT } status_t;

typedef struct {
    char id[64];
    bool known, on, unavailable;
    int brightness;
    char state[16];  // raw HA state ("on", "docked", ...), the vacuum toggle needs it
    int64_t ts_ms;
} st_t;

static blob_t s_cfg;
static uint32_t s_cfg_gen;        // bumped whenever url/token change: the worker rebuilds its HTTP client
static SemaphoreHandle_t s_mx;    // config + state cache + status + job result
static SemaphoreHandle_t s_jmx;   // serializes blocking jobs (test / discovery)
static SemaphoreHandle_t s_jdone; // signalled by the worker when a job finished
static QueueHandle_t s_q;
static st_t s_st[STATE_CACHE];
static status_t s_status = S_NOT_SET;
static int s_http_code;
static volatile bool s_poll;
static uint32_t s_jseq;

// Job result: written by the worker, copied by the caller under s_mx (the caller may have timed out meanwhile, hence the sequence number).
static struct {
    uint32_t seq;
    bool ok;
    char msg[96];
    int n;
    ha_fav_t *lights;  // PSRAM, DISC_MAX entries
} s_jres;

static int64_t now_ms(void) { return esp_timer_get_time() / 1000; }

// domain = the part of the entity id before the dot
static void domain_of(const char *id, char *dom, size_t n)
{
    size_t k = 0;
    while (id[k] && id[k] != '.' && k + 1 < n) { dom[k] = id[k]; k++; }
    dom[k] = 0;
}

// ---------- config ----------
static bool url_valid(const char *u)
{
    size_t n = strlen(u);
    if (n < 8 || n > 63 || strncmp(u, "http://", 7)) return false;
    for (size_t i = 0; i < n; i++)
        if ((unsigned char)u[i] < 33 || (unsigned char)u[i] > 126) return false;
    return u[7] != '/' && u[7] != ':';
}

static bool id_valid(const char *s)
{
    size_t n = strlen(s);
    if (n < 3 || n >= sizeof(((ha_fav_t *)0)->id)) return false;
    for (size_t i = 0; i < n; i++)
        if (!(islower((unsigned char)s[i]) || isdigit((unsigned char)s[i]) || s[i] == '_' || s[i] == '.')) return false;
    return true;
}

static void defaults(void)
{
    memset(&s_cfg, 0, sizeof(s_cfg));
    s_cfg.ver = BLOB_VER;
    strlcpy(s_cfg.url, DEFAULT_URL, sizeof(s_cfg.url));
}

static void load(void)
{
    defaults();
    nvs_handle_t h;
    if (nvs_open(NS, NVS_READONLY, &h) != ESP_OK) return;
    blob_t b;
    size_t len = sizeof(b);
    if (nvs_get_blob(h, KEY, &b, &len) == ESP_OK && len == sizeof(b) && b.ver == BLOB_VER) {
        b.url[sizeof(b.url) - 1] = 0;
        b.token[sizeof(b.token) - 1] = 0;
        if (!url_valid(b.url)) strlcpy(b.url, DEFAULT_URL, sizeof(b.url));
        if (b.nfav > HA_MAX_LIGHTS) b.nfav = HA_MAX_LIGHTS;
        for (int i = 0; i < b.nfav; i++) {
            b.fav[i].id[sizeof(b.fav[i].id) - 1] = 0;
            b.fav[i].name[sizeof(b.fav[i].name) - 1] = 0;
        }
        s_cfg = b;
    }
    nvs_close(h);
}

bool ha_configured(void)
{
    bool r;
    xSemaphoreTake(s_mx, portMAX_DELAY);
    r = s_cfg.token[0] && s_cfg.url[0];
    xSemaphoreGive(s_mx);
    return r;
}

void ha_cfg_get(ha_cfg_view_t *out)
{
    memset(out, 0, sizeof(*out));
    xSemaphoreTake(s_mx, portMAX_DELAY);
    strlcpy(out->url, s_cfg.url, sizeof(out->url));
    out->token_set = s_cfg.token[0] != 0;
    out->nfav = s_cfg.nfav;
    memcpy(out->fav, s_cfg.fav, sizeof(out->fav));
    xSemaphoreGive(s_mx);
}

// Display names: printable ASCII only (the UI fonts have no other glyphs)
static void sanitize_name(char *dst, size_t n, const char *src)
{
    size_t k = 0;
    for (; *src && k + 1 < n; src++) {
        unsigned char c = (unsigned char)*src;
        if (c >= 32 && c < 127) {
            dst[k++] = (char)c;
        } else if (c >= 0x80) {
            dst[k++] = '?';
            while (((unsigned char)src[1] & 0xC0) == 0x80) src++;
        }
    }
    dst[k] = 0;
}

esp_err_t ha_cfg_set(const char *url, const char *token, const ha_fav_t *fav, int nfav)
{
    char u[64] = "";
    if (url && url[0]) {
        strlcpy(u, url, sizeof(u));
        size_t n = strlen(u);
        while (n > 8 && u[n - 1] == '/') u[--n] = 0;  // strip trailing '/'
        if (!url_valid(u)) return ESP_ERR_INVALID_ARG;
    }
    if (token && strlen(token) > 256) return ESP_ERR_INVALID_ARG;
    if (nfav > HA_MAX_LIGHTS) nfav = HA_MAX_LIGHTS;
    if (nfav < 0) nfav = 0;

    xSemaphoreTake(s_mx, portMAX_DELAY);
    // The stored token belongs to the stored address: a new address without a new token must never get it (a request could point
    // the board at another host and have it send the Bearer token there), so the token is cleared and has to be entered again.
    const bool url_changed = u[0] && strcmp(s_cfg.url, u);
    if (url_changed) { strlcpy(s_cfg.url, u, sizeof(s_cfg.url)); s_cfg_gen++; }
    if (url_changed && !(token && token[0]) && s_cfg.token[0]) {
        s_cfg.token[0] = 0;
        ESP_LOGW(TAG, "address changed without a token: the stored token was cleared");
    }
    if (token && strcmp(s_cfg.token, token)) { strlcpy(s_cfg.token, token, sizeof(s_cfg.token)); s_cfg_gen++; }
    if (fav) {
        int k = 0;
        for (int i = 0; i < nfav; i++) {
            if (!id_valid(fav[i].id)) continue;
            strlcpy(s_cfg.fav[k].id, fav[i].id, sizeof(s_cfg.fav[k].id));
            sanitize_name(s_cfg.fav[k].name, sizeof(s_cfg.fav[k].name), fav[i].name);
            if (!s_cfg.fav[k].name[0]) strlcpy(s_cfg.fav[k].name, s_cfg.fav[k].id, sizeof(s_cfg.fav[k].name));
            k++;
        }
        s_cfg.nfav = (uint8_t)k;
    }
    s_status = (s_cfg.token[0] && s_cfg.url[0]) ? S_CONNECTING : S_NOT_SET;
    const blob_t snap = s_cfg;
    xSemaphoreGive(s_mx);
    // The flash write runs outside the mutex (readers on the LVGL thread must not wait for it), in the caller's thread:
    // the panel (httpd) thread, never the LVGL thread.
    esp_err_t err = ESP_FAIL;
    nvs_handle_t h;
    if (nvs_open(NS, NVS_READWRITE, &h) == ESP_OK) {
        err = nvs_set_blob(h, KEY, &snap, sizeof(snap));
        if (err == ESP_OK) err = nvs_commit(h);
        nvs_close(h);
    }
    if (err != ESP_OK) ESP_LOGE(TAG, "saving the config failed: %s", esp_err_to_name(err));
    cmd_t c = {.type = C_REFRESH};
    if (s_q) xQueueSend(s_q, &c, 0);
    return err;
}

// ---------- state cache ----------
static st_t *cache_slot(const char *id)  // caller holds s_mx
{
    st_t *oldest = &s_st[0];
    for (int i = 0; i < STATE_CACHE; i++) {
        if (!strcmp(s_st[i].id, id)) return &s_st[i];
        if (s_st[i].ts_ms < oldest->ts_ms) oldest = &s_st[i];
    }
    memset(oldest, 0, sizeof(*oldest));
    strlcpy(oldest->id, id, sizeof(oldest->id));
    oldest->brightness = -1;
    return oldest;
}

bool ha_get_state(const char *entity_id, ha_state_t *out)
{
    memset(out, 0, sizeof(*out));
    out->brightness = -1;
    bool found = false;
    xSemaphoreTake(s_mx, portMAX_DELAY);
    for (int i = 0; i < STATE_CACHE; i++) {
        if (s_st[i].known && !strcmp(s_st[i].id, entity_id)) {
            out->known = true;
            out->on = s_st[i].on;
            out->unavailable = s_st[i].unavailable;
            out->brightness = s_st[i].brightness;
            out->age_ms = (uint32_t)(now_ms() - s_st[i].ts_ms);
            found = true;
            break;
        }
    }
    xSemaphoreGive(s_mx);
    return found;
}

const char *ha_status(void)
{
    static char msg[24];
    status_t st;
    int code;
    xSemaphoreTake(s_mx, portMAX_DELAY);
    st = s_status;
    code = s_http_code;
    xSemaphoreGive(s_mx);
    switch (st) {
    case S_NOT_SET: return "Not set up";
    case S_CONNECTING: return "Connecting...";
    case S_OK: return "Connected";
    case S_UNREACHABLE: return "Unreachable";
    case S_BAD_TOKEN: return "Bad token";
    case S_REDIRECT: return "Redirect not followed";
    default: snprintf(msg, sizeof(msg), "HTTP %d", code); return msg;
    }
}

static void set_status(status_t st, int code)
{
    xSemaphoreTake(s_mx, portMAX_DELAY);
    s_status = st;
    s_http_code = code;
    xSemaphoreGive(s_mx);
}

// ---------- HTTP (worker task only) ----------
typedef struct { char *buf; size_t len, cap; bool overflow; } body_t;
static body_t s_body;
static char *s_buf;
static esp_http_client_handle_t s_cl;
static uint32_t s_cl_gen = UINT32_MAX;

static esp_err_t http_event(esp_http_client_event_t *e)
{
    if (e->event_id == HTTP_EVENT_ON_DATA) {
        if (s_body.len + e->data_len >= s_body.cap) { s_body.overflow = true; return ESP_OK; }
        memcpy(s_body.buf + s_body.len, e->data, e->data_len);
        s_body.len += e->data_len;
    }
    return ESP_OK;
}

// Returns the HTTP status code, or -1 on a transport error / missing config. The body is in s_buf (NUL terminated).
static int http_do(esp_http_client_method_t method, const char *path, const char *body)
{
    char url[160], auth[280], base[64];
    uint32_t gen;
    xSemaphoreTake(s_mx, portMAX_DELAY);
    strlcpy(base, s_cfg.url, sizeof(base));
    snprintf(auth, sizeof(auth), "Bearer %s", s_cfg.token);
    gen = s_cfg_gen;
    bool set = s_cfg.token[0] && s_cfg.url[0];
    xSemaphoreGive(s_mx);
    if (!set) { set_status(S_NOT_SET, 0); return -1; }
    snprintf(url, sizeof(url), "%s%s", base, path);

    if (s_cl && s_cl_gen != gen) { esp_http_client_cleanup(s_cl); s_cl = NULL; }
    s_body = (body_t){s_buf, 0, BUF_CAP, false};
    s_buf[0] = 0;
    if (!s_cl) {
        esp_http_client_config_t cfg = {.url = url, .timeout_ms = 4000, .event_handler = http_event, .keep_alive_enable = true,
                                        .transport_type = HTTP_TRANSPORT_OVER_TCP,
                                        .disable_auto_redirect = true};  // the Bearer token must never follow a redirect to another host
        s_cl = esp_http_client_init(&cfg);
        if (!s_cl) { set_status(S_UNREACHABLE, 0); return -1; }
        s_cl_gen = gen;
    } else {
        esp_http_client_set_url(s_cl, url);
    }
    esp_http_client_set_method(s_cl, method);
    esp_http_client_set_header(s_cl, "Authorization", auth);
    if (body) {
        esp_http_client_set_header(s_cl, "Content-Type", "application/json");
        esp_http_client_set_post_field(s_cl, body, (int)strlen(body));
    } else {
        esp_http_client_set_post_field(s_cl, NULL, 0);
    }
    esp_err_t err = esp_http_client_perform(s_cl);
    int code = esp_http_client_get_status_code(s_cl);
    s_buf[s_body.len < BUF_CAP ? s_body.len : BUF_CAP - 1] = 0;
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "request failed: %s", esp_err_to_name(err));  // the token is never logged
        esp_http_client_cleanup(s_cl);
        s_cl = NULL;
        set_status(S_UNREACHABLE, 0);
        return -1;
    }
    if (code >= 300 && code < 400) {
        ESP_LOGW(TAG, "request answered with a redirect (HTTP %d): not followed", code);
        set_status(S_REDIRECT, code);
    } else if (code == 401) set_status(S_BAD_TOKEN, code);
    else if (code == 200 || code == 201 || code == 404) set_status(S_OK, code);
    else set_status(S_HTTP, code);
    return code;
}

static bool refresh_state(const char *id)
{
    char path[112];
    snprintf(path, sizeof(path), "/api/states/%s", id);
    int code = http_do(HTTP_METHOD_GET, path, NULL);
    if (code != 200) {
        xSemaphoreTake(s_mx, portMAX_DELAY);
        if (code == 404 || code < 0) cache_slot(id)->known = false;
        xSemaphoreGive(s_mx);
        return false;
    }
    cJSON *j = cJSON_Parse(s_buf);
    cJSON *state = j ? cJSON_GetObjectItem(j, "state") : NULL;
    if (!cJSON_IsString(state)) { cJSON_Delete(j); return false; }
    char dom[16];
    domain_of(id, dom, sizeof(dom));
    const char *sv = state->valuestring;
    bool on = !strcmp(sv, "on") || !strcmp(sv, "cleaning") || !strcmp(sv, "returning") || !strcmp(sv, "playing");
    // scene/script/button states are timestamps or "unknown": only "unavailable" means offline for them
    bool momentary = !strcmp(dom, "button") || !strcmp(dom, "scene") || !strcmp(dom, "script");
    bool unavail = !strcmp(sv, "unavailable") || (!momentary && !strcmp(sv, "unknown"));
    int lvl = -1;  // percent; -1 when the entity has no level (or it is off and reports none)
    cJSON *attr = cJSON_GetObjectItem(j, "attributes");
    const char *key = !strcmp(dom, "light") ? "brightness" : !strcmp(dom, "fan") ? "percentage" : !strcmp(dom, "humidifier") ? "humidity" : NULL;
    cJSON *b = (attr && key) ? cJSON_GetObjectItem(attr, key) : NULL;
    if (cJSON_IsNumber(b)) {
        lvl = !strcmp(dom, "light") ? (int)(b->valuedouble * 100.0 / 255.0 + 0.5) : (int)(b->valuedouble + 0.5);
        if (lvl < 0) lvl = 0;
        if (lvl > 100) lvl = 100;
    }
    char raw[16];
    strlcpy(raw, sv, sizeof(raw));
    cJSON_Delete(j);
    xSemaphoreTake(s_mx, portMAX_DELAY);
    st_t *st = cache_slot(id);
    st->known = true;
    st->on = on;
    st->unavailable = unavail;
    st->brightness = unavail ? -1 : lvl;
    strlcpy(st->state, raw, sizeof(st->state));
    st->ts_ms = now_ms();
    xSemaphoreGive(s_mx);
    return true;
}

static void refresh_favorites(void)
{
    ha_fav_t fav[HA_MAX_LIGHTS];
    int n;
    xSemaphoreTake(s_mx, portMAX_DELAY);
    n = s_cfg.nfav;
    memcpy(fav, s_cfg.fav, sizeof(fav));
    xSemaphoreGive(s_mx);
    for (int i = 0; i < n; i++) {
        refresh_state(fav[i].id);
        if (!ha_configured()) break;
        xSemaphoreTake(s_mx, portMAX_DELAY);
        bool dead = s_status == S_UNREACHABLE || s_status == S_BAD_TOKEN;
        xSemaphoreGive(s_mx);
        if (dead) break;  // do not hammer an unreachable server with every entity
    }
}

// POST /api/services/<domain>/<service> with {"entity_id": id} plus an optional numeric field, then read the state back
static void call_service(const char *domain, const char *service, const char *id, const char *key, int val)
{
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "entity_id", id);
    if (key) cJSON_AddNumberToObject(o, key, val);
    char *body = cJSON_PrintUnformatted(o);
    cJSON_Delete(o);
    if (!body) return;
    char path[96];
    snprintf(path, sizeof(path), "/api/services/%s/%s", domain, service);
    http_do(HTTP_METHOD_POST, path, body);
    cJSON_free(body);
    vTaskDelay(pdMS_TO_TICKS(250));  // let HA apply the change before reading it back
    refresh_state(id);
}

static void do_toggle(const char *id)
{
    char dom[16];
    domain_of(id, dom, sizeof(dom));
    if (!strcmp(dom, "light") || !strcmp(dom, "fan") || !strcmp(dom, "switch") || !strcmp(dom, "humidifier")) {
        call_service(dom, "toggle", id, NULL, 0);
    } else if (!strcmp(dom, "vacuum")) {
        char sv[16] = "";
        bool known;
        xSemaphoreTake(s_mx, portMAX_DELAY);
        st_t *st = cache_slot(id);
        known = st->known;
        strlcpy(sv, st->state, sizeof(sv));
        xSemaphoreGive(s_mx);
        if (!known) {  // no state yet: read it before deciding
            refresh_state(id);
            xSemaphoreTake(s_mx, portMAX_DELAY);
            strlcpy(sv, cache_slot(id)->state, sizeof(sv));
            xSemaphoreGive(s_mx);
        }
        bool idle = !strcmp(sv, "docked") || !strcmp(sv, "idle") || !strcmp(sv, "paused") || !strcmp(sv, "error");
        call_service("vacuum", idle ? "start" : "return_to_base", id, NULL, 0);
    } else if (!strcmp(dom, "scene") || !strcmp(dom, "script")) {
        call_service(dom, "turn_on", id, NULL, 0);
    } else if (!strcmp(dom, "button")) {
        call_service("button", "press", id, NULL, 0);
    }
}

static void do_level(const char *id, int pct)
{
    char dom[16];
    domain_of(id, dom, sizeof(dom));
    if (!strcmp(dom, "light")) {
        if (pct > 0) call_service("light", "turn_on", id, "brightness_pct", pct);
        else call_service("light", "turn_off", id, NULL, 0);
    } else if (!strcmp(dom, "fan")) {
        if (pct > 0) call_service("fan", "set_percentage", id, "percentage", pct);
        else call_service("fan", "turn_off", id, NULL, 0);
    } else if (!strcmp(dom, "humidifier")) {
        call_service("humidifier", "set_humidity", id, "humidity", pct);
    }  // other domains have no level
}

// ---------- blocking jobs for the panel ----------
// Keeps the letters the UI fonts draw (i18n_font_has: Polish), folds a few others to ASCII; any other non-ASCII character
// becomes '?'.
static void font_fold(char *dst, size_t n, const char *src)
{
    static const struct { uint16_t cp; char c; } MAP[] = {
        {0xE4, 'a'}, {0xF6, 'o'}, {0xFC, 'u'}, {0xC4, 'A'}, {0xD6, 'O'}, {0xDC, 'U'}, {0xDF, 's'},
        {0xFF08, '('}, {0xFF09, ')'}};
    size_t k = 0;
    const unsigned char *s = (const unsigned char *)src;
    while (*s && k + 1 < n) {
        if (*s < 0x80) {
            dst[k++] = (*s >= 32) ? (char)*s : ' ';
            s++;
            continue;
        }
        int extra = (*s & 0xE0) == 0xC0 ? 1 : (*s & 0xF0) == 0xE0 ? 2 : (*s & 0xF8) == 0xF0 ? 3 : 0;
        uint32_t cp = extra == 1 ? (*s & 0x1F) : extra == 2 ? (*s & 0x0F) : extra == 3 ? (*s & 0x07) : 0;
        s++;
        for (int i = 0; i < extra && (*s & 0xC0) == 0x80; i++, s++) cp = (cp << 6) | (*s & 0x3F);
        if (i18n_font_has(cp)) {  // all of them are below U+0800: two UTF-8 bytes
            if (k + 2 >= n) break;
            dst[k++] = (char)(0xC0 | (cp >> 6));
            dst[k++] = (char)(0x80 | (cp & 0x3F));
            continue;
        }
        char c = '?';
        for (size_t m = 0; m < sizeof(MAP) / sizeof(MAP[0]); m++)
            if (MAP[m].cp == cp) { c = MAP[m].c; break; }
        dst[k++] = c;
    }
    dst[k] = 0;
    // collapse runs of spaces (Xiaomi names have double spaces) and drop a trailing question mark or space
    size_t w = 0;
    for (size_t r = 0; dst[r]; r++) {
        if (dst[r] == ' ' && (w == 0 || dst[w - 1] == ' ')) continue;
        dst[w++] = dst[r];
    }
    while (w > 0 && (dst[w - 1] == '?' || dst[w - 1] == ' ')) w--;
    dst[w] = 0;
}

static void job_finish(uint32_t seq, bool ok, const char *msg, int n)
{
    xSemaphoreTake(s_mx, portMAX_DELAY);
    s_jres.seq = seq;
    s_jres.ok = ok;
    strlcpy(s_jres.msg, msg, sizeof(s_jres.msg));
    s_jres.n = n;
    xSemaphoreGive(s_mx);
    xSemaphoreGive(s_jdone);
}

static void do_test(uint32_t seq)
{
    if (!ha_configured()) {  // e.g. the address was just changed and cleared the token
        job_finish(seq, false, "Enter the access token for this address", 0);
        return;
    }
    int code = http_do(HTTP_METHOD_GET, "/api/", NULL);
    if (code == 200 && strstr(s_buf, "API running")) {
        job_finish(seq, true, "Connected to Home Assistant", 0);
    } else if (code == 401) {
        job_finish(seq, false, "Bad token (401): create a long-lived access token in your HA profile", 0);
    } else if (code < 0) {
        job_finish(seq, false, "Cannot reach Home Assistant at that address", 0);
    } else {
        char m[48];
        snprintf(m, sizeof(m), "Unexpected answer (HTTP %d)", code);
        job_finish(seq, false, m, 0);
    }
}

static void do_discover(uint32_t seq)
{
    // renders a compact JSON array of the controllable entities with their friendly names (the full /api/states list would be huge)
    static const char TPL[] =
        "[{% for s in states if s.domain in ['light','fan','humidifier','vacuum','switch','scene','script'] %}"
        "{\"id\":\"{{ s.entity_id }}\",\"name\":{{ s.name | tojson }}}{% if not loop.last %},{% endif %}{% endfor %}]";
    static const char *const ORDER[] = {"light", "fan", "humidifier", "vacuum", "switch", "scene", "script"};
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "template", TPL);
    char *body = cJSON_PrintUnformatted(o);
    cJSON_Delete(o);
    if (!body) { job_finish(seq, false, "Out of memory", -1); return; }
    int code = http_do(HTTP_METHOD_POST, "/api/template", body);
    cJSON_free(body);
    if (code != 200) {
        job_finish(seq, false, code == 401 ? "Bad token (401)" : code < 0 ? "Cannot reach Home Assistant" : "Template request failed", -1);
        return;
    }
    cJSON *arr = cJSON_Parse(s_buf);
    if (!cJSON_IsArray(arr)) {
        cJSON_Delete(arr);
        job_finish(seq, false, "Unexpected answer from Home Assistant", -1);
        return;
    }
    int n = 0;
    for (size_t d = 0; d < sizeof(ORDER) / sizeof(ORDER[0]); d++) {  // stable order: lights first, then fan, humidifier, vacuum, ...
        cJSON *it;
        cJSON_ArrayForEach(it, arr)
        {
            cJSON *id = cJSON_GetObjectItem(it, "id"), *nm = cJSON_GetObjectItem(it, "name");
            if (!cJSON_IsString(id) || !id_valid(id->valuestring) || n >= DISC_MAX) continue;
            char dom[16];
            domain_of(id->valuestring, dom, sizeof(dom));
            if (strcmp(dom, ORDER[d])) continue;
            xSemaphoreTake(s_mx, portMAX_DELAY);
            strlcpy(s_jres.lights[n].id, id->valuestring, sizeof(s_jres.lights[n].id));
            font_fold(s_jres.lights[n].name, sizeof(s_jres.lights[n].name), cJSON_IsString(nm) ? nm->valuestring : id->valuestring);
            if (!s_jres.lights[n].name[0]) strlcpy(s_jres.lights[n].name, id->valuestring, sizeof(s_jres.lights[n].name));
            xSemaphoreGive(s_mx);
            n++;
        }
    }
    cJSON_Delete(arr);
    job_finish(seq, true, "ok", n);
}

// Posts a job to the worker (the only user of the HTTP client) and waits for it, at most ~7 s.
static bool run_job(cmd_type_t type, char *msg, size_t msg_len, ha_fav_t *out, int max, int *n_out)
{
    if (!s_q) {
        if (msg) strlcpy(msg, "Home Assistant client not started", msg_len);
        return false;
    }
    xSemaphoreTake(s_jmx, portMAX_DELAY);
    while (xSemaphoreTake(s_jdone, 0) == pdTRUE) {}  // drop stale completions of jobs that timed out
    cmd_t c = {.type = type, .seq = ++s_jseq};
    bool ok = false;
    if (xQueueSend(s_q, &c, pdMS_TO_TICKS(200)) == pdTRUE) {
        const int64_t end = now_ms() + 7000;
        for (;;) {
            int64_t left = end - now_ms();
            if (left <= 0 || xSemaphoreTake(s_jdone, pdMS_TO_TICKS(left)) != pdTRUE) {
                if (msg) strlcpy(msg, "Timed out waiting for Home Assistant", msg_len);
                break;
            }
            xSemaphoreTake(s_mx, portMAX_DELAY);
            if (s_jres.seq == c.seq) {
                ok = s_jres.ok;
                if (msg) strlcpy(msg, s_jres.msg, msg_len);
                int n = s_jres.n;
                if (n > max) n = max;
                if (out && n > 0) memcpy(out, s_jres.lights, sizeof(ha_fav_t) * n);
                if (n_out) *n_out = n < 0 ? 0 : n;
                xSemaphoreGive(s_mx);
                break;
            }
            xSemaphoreGive(s_mx);  // a stale job finished: keep waiting for ours
        }
    } else if (msg) {
        strlcpy(msg, "Busy", msg_len);
    }
    xSemaphoreGive(s_jmx);
    return ok;
}

esp_err_t ha_test(char *msg, size_t msg_len)
{
    char m[96] = "";
    bool ok = run_job(C_TEST, m, sizeof(m), NULL, 0, NULL);
    if (msg && msg_len) strlcpy(msg, m, msg_len);
    return ok ? ESP_OK : ESP_FAIL;
}

int ha_discover(ha_fav_t *out, int max, char *err, size_t err_len)
{
    char m[96] = "";
    int n = 0;
    bool ok = run_job(C_DISCOVER, m, sizeof(m), out, max, &n);
    if (!ok) {
        if (err && err_len) strlcpy(err, m, err_len);
        return -1;
    }
    if (err && err_len) err[0] = 0;
    return n;
}

// ---------- public commands ----------
static void post(cmd_type_t type, const char *id, int pct)
{
    if (!s_q || !id || !id_valid(id)) return;
    cmd_t c = {.type = type, .pct = pct};
    strlcpy(c.id, id, sizeof(c.id));
    xQueueSend(s_q, &c, 0);  // never block the caller (often the LVGL thread): a full queue drops the command
}

void ha_toggle(const char *entity_id) { post(C_TOGGLE, entity_id, 0); }

void ha_set_brightness(const char *entity_id, int percent)
{
    if (percent < 0) percent = 0;
    if (percent > 100) percent = 100;
    post(C_BRIGHT, entity_id, percent);
}

void ha_poll(bool enable)
{
    s_poll = enable;
    if (enable && s_q) {
        cmd_t c = {.type = C_REFRESH};
        xQueueSend(s_q, &c, 0);
    }
}

// ---------- worker ----------
static void worker(void *arg)
{
    int64_t next_poll = 0;
    for (;;) {
        cmd_t c;
        if (xQueueReceive(s_q, &c, pdMS_TO_TICKS(500)) == pdTRUE) {
            switch (c.type) {
            case C_TOGGLE: do_toggle(c.id); break;
            case C_BRIGHT: do_level(c.id, c.pct); break;
            case C_REFRESH: next_poll = 0; break;
            case C_TEST: do_test(c.seq); break;
            case C_DISCOVER: do_discover(c.seq); break;
            }
        }
        if (s_poll && ha_configured() && now_ms() >= next_poll) {
            refresh_favorites();
            next_poll = now_ms() + POLL_MS;
        }
        if (!s_poll && s_cl) {  // idle: do not keep the connection open
            esp_http_client_cleanup(s_cl);
            s_cl = NULL;
        }
    }
}

esp_err_t ha_start(void)
{
    if (s_mx) return ESP_OK;
    s_mx = xSemaphoreCreateMutex();
    s_jmx = xSemaphoreCreateMutex();
    s_jdone = xSemaphoreCreateBinary();
    s_buf = heap_caps_malloc(BUF_CAP, MALLOC_CAP_SPIRAM);
    s_jres.lights = heap_caps_calloc(DISC_MAX, sizeof(ha_fav_t), MALLOC_CAP_SPIRAM);
    QueueHandle_t q = xQueueCreate(12, sizeof(cmd_t));
    if (!s_mx || !s_jmx || !s_jdone || !q || !s_buf || !s_jres.lights) {
        ESP_LOGE(TAG, "no memory for the Home Assistant client");
        return ESP_ERR_NO_MEM;
    }
    load();
    s_status = (s_cfg.token[0] && s_cfg.url[0]) ? S_CONNECTING : S_NOT_SET;
    s_q = q;
    // The worker never writes flash, so its stack can live in PSRAM (internal RAM is scarce).
    if (xTaskCreatePinnedToCoreWithCaps(worker, "ha", 10240, NULL, 2, NULL, 0, MALLOC_CAP_SPIRAM) != pdPASS) {
        ESP_LOGE(TAG, "task creation failed");
        s_q = NULL;
        return ESP_ERR_NO_MEM;
    }
    ESP_LOGI(TAG, "Home Assistant client ready (%s)", s_status == S_NOT_SET ? "not configured" : "configured");
    return ESP_OK;
}
