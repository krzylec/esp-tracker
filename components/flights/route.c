// Flight routes (origin -> destination) for the radar's detail card. The ADS-B feeds carry none, so the route comes from the
// adsbdb callsign API, keyed by callsign. A small ring cache keeps answers for the session and failures for a few minutes.
// flights_route_get() only reads the cache (any thread, never blocks on the network); the request itself runs in the flights task
// (flights_route_service), which has the PSRAM stack and the TLS setup of the aircraft feed, one request at a time.
#include <string.h>
#include <stdio.h>
#include <ctype.h>
#include "flights_internal.h"
#include "wifi_mgr.h"
#include "esp_http_client.h"
#include "esp_crt_bundle.h"
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "cJSON.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

static const char *TAG = "route";

#define ROUTE_URL_FMT "https://api.adsbdb.com/v0/callsign/%s"
#define ROUTE_URL_MAX 64
#define ROUTE_N 16                       // cached callsigns (a ring: the oldest entry is replaced)
#define ROUTE_TIMEOUT_MS 12000           // TLS handshake + connect to this host took longer than 5 s
#define ROUTE_BODY_MAX 8192              // a reply is about 1 KB; anything bigger is not a route
#define ROUTE_CALLSIGN_MAX 8
#define ROUTE_UNKNOWN_TTL_S (5 * 60)     // the API has no route for this callsign (HTTP 404)
#define ROUTE_ERROR_TTL_S 60             // network / server problem
#define ROUTE_RETRY_SOON_S 15            // nothing was requested (no Wi-Fi, lookup not allowed)
#define RETRY_NOW 0                      // entry_t.retry_us: a retry may start
#define RETRY_QUEUED INT64_MAX           // entry_t.retry_us: a retry is already waiting for the task

typedef struct {
    char cs[ROUTE_CALLSIGN_MAX + 1];  // "" = free slot
    flight_route_t r;
    int64_t retry_us;                  // FAILED: when a new lookup may start
} entry_t;

typedef enum { LOOKUP_OK, LOOKUP_UNKNOWN, LOOKUP_ERROR, LOOKUP_SKIPPED } lookup_t;

static SemaphoreHandle_t s_mx;
static entry_t *s_ring;       // PSRAM, ROUTE_N entries, kept for the session
static int s_next;            // ring position of the next free / replaced slot
static int s_want = -1;       // entry whose lookup is waiting for the task (the latest one asked for), -1 = none
static int s_inflight = -1;   // entry being fetched right now, -1 = none
static flights_route_stats_t s_stats;  // guarded by s_mx

_Static_assert(ROUTE_N > 2, "claim_slot needs a slot that is neither in flight nor wanted");

void flights_route_deinit(void)
{
    heap_caps_free(s_ring);
    s_ring = NULL;
    if (s_mx) { vSemaphoreDelete(s_mx); s_mx = NULL; }
    s_next = 0;
    s_want = s_inflight = -1;
}

void flights_route_init(void)
{
    s_mx = xSemaphoreCreateMutex();
    if (s_mx) s_ring = heap_caps_calloc(ROUTE_N, sizeof(entry_t), MALLOC_CAP_SPIRAM);
    if (!s_mx || !s_ring) {
        ESP_LOGE(TAG, "no memory for the route cache (%s)", s_mx ? "ring" : "mutex");
        flights_route_deinit();  // lookups then report FLIGHT_ROUTE_FAILED
    }
}

// the feed's callsign is untrusted and goes into a URL: only [A-Z0-9], 1..8 characters
static bool sanitize_callsign(const char *in, char *out)
{
    if (!in) return false;
    size_t n = 0;
    for (; in[n]; n++) {
        if (n >= ROUTE_CALLSIGN_MAX || !isalnum((unsigned char)in[n])) return false;
        out[n] = (char)toupper((unsigned char)in[n]);
    }
    out[n] = 0;
    return n > 0;
}

static int find_entry(const char *cs)
{
    for (int i = 0; i < ROUTE_N; i++)
        if (!strcmp(s_ring[i].cs, cs)) return i;
    return -1;
}

// the next ring slot, never the one that is being fetched or waits for it
static int claim_slot(void)
{
    for (int k = 0; k < ROUTE_N; k++) {
        const int i = s_next;
        s_next = (s_next + 1) % ROUTE_N;
        if (i != s_inflight && i != s_want) return i;
    }
    return -1;  // unreachable with ROUTE_N > 2
}

// A lookup that was queued but not started is not wanted any more: a first load starts over, a retry stays FAILED and may retry again
static void unqueue(entry_t *e)
{
    if (e->r.state == FLIGHT_ROUTE_LOADING) e->r.state = FLIGHT_ROUTE_NONE;
    else e->retry_us = RETRY_NOW;
}

bool flights_route_get(const char *callsign, flight_route_t *out)
{
    memset(out, 0, sizeof(*out));
    char cs[ROUTE_CALLSIGN_MAX + 1];
    if (!s_ring || !sanitize_callsign(callsign, cs)) { out->state = FLIGHT_ROUTE_FAILED; return false; }
    bool kick = false;
    xSemaphoreTake(s_mx, portMAX_DELAY);
    const int64_t now = esp_timer_get_time();
    int i = find_entry(cs);
    if (i < 0) {
        i = claim_slot();
        if (i < 0) { xSemaphoreGive(s_mx); out->state = FLIGHT_ROUTE_FAILED; return false; }
        memset(&s_ring[i], 0, sizeof(entry_t));
        strlcpy(s_ring[i].cs, cs, sizeof(s_ring[i].cs));
    }
    entry_t *e = &s_ring[i];
    // The card shows "ROUTE ..." only for the first load: a retry of a failed lookup keeps the state FAILED until the answer is in
    const bool first = e->r.state == FLIGHT_ROUTE_NONE;
    const bool retry = e->r.state == FLIGHT_ROUTE_FAILED && now >= e->retry_us;
    if (first || retry) {
        if (s_want >= 0 && s_want != i) unqueue(&s_ring[s_want]);  // the selection moved on
        if (first) e->r.state = FLIGHT_ROUTE_LOADING;
        else e->retry_us = RETRY_QUEUED;
        s_want = i;
        kick = true;
    }
    *out = e->r;
    xSemaphoreGive(s_mx);
    if (kick) flights_wake_task();
    return out->state == FLIGHT_ROUTE_OK;
}

// ---------- reply ----------
// Reads the reply into a PSRAM buffer (the caller frees it); NULL on any problem. *code: HTTP status.
static char *read_reply(esp_http_client_handle_t cl, int *code)
{
    const int clen = esp_http_client_fetch_headers(cl);
    *code = esp_http_client_get_status_code(cl);
    if (*code != 200 || clen > ROUTE_BODY_MAX) return NULL;
    char *buf = heap_caps_malloc(ROUTE_BODY_MAX + 1, MALLOC_CAP_SPIRAM);
    if (!buf) return NULL;
    int total = 0;
    for (;;) {
        const int r = esp_http_client_read(cl, buf + total, ROUTE_BODY_MAX - total);
        if (r < 0) break;
        if (r == 0) { buf[total] = 0; return buf; }
        total += r;
        if (total >= ROUTE_BODY_MAX) break;  // does not fit: not a route reply
    }
    heap_caps_free(buf);
    return NULL;
}

// letters / digits only (an airport code), upper case, 2..4 characters
static bool copy_code(char *dst, size_t n, const char *s)
{
    size_t k = 0;
    if (!s) return false;
    for (; s[k]; k++) {
        if (k + 1 >= n || !isalnum((unsigned char)s[k])) return false;
        dst[k] = (char)toupper((unsigned char)s[k]);
    }
    dst[k] = 0;
    return k >= 2;
}

// printable ASCII only: the built-in fonts have no accented letters; cut at the buffer size
static void copy_name(char *dst, size_t n, const char *s)
{
    size_t k = 0;
    for (; s && *s && k + 1 < n; s++)
        if ((unsigned char)*s >= 0x20 && (unsigned char)*s < 0x7f) dst[k++] = *s;
    while (k > 0 && dst[k - 1] == ' ') k--;
    dst[k] = 0;
}

static const char *json_str(const cJSON *o, const char *key)
{
    const cJSON *v = cJSON_GetObjectItem(o, key);
    return cJSON_IsString(v) ? v->valuestring : NULL;
}

// origin / destination object: IATA code (ICAO when there is none), the city (else the airport name)
static bool fill_airport(const cJSON *ap, char *code, size_t cn, char *name, size_t nn)
{
    if (!cJSON_IsObject(ap)) return false;
    if (!copy_code(code, cn, json_str(ap, "iata_code")) && !copy_code(code, cn, json_str(ap, "icao_code"))) return false;
    const char *city = json_str(ap, "municipality");
    copy_name(name, nn, city && city[0] ? city : json_str(ap, "name"));
    return true;
}

// {"response":{"flightroute":{"origin":{...},"destination":{...}}}}; an unknown callsign has a string as "response"
static bool parse_route(const char *js, flight_route_t *r)
{
    cJSON *root = cJSON_Parse(js);
    if (!root) return false;
    const cJSON *fr = cJSON_GetObjectItem(cJSON_GetObjectItem(root, "response"), "flightroute");
    const bool ok = cJSON_IsObject(fr) &&
                    fill_airport(cJSON_GetObjectItem(fr, "origin"), r->from_code, sizeof(r->from_code), r->from_name, sizeof(r->from_name)) &&
                    fill_airport(cJSON_GetObjectItem(fr, "destination"), r->to_code, sizeof(r->to_code), r->to_name, sizeof(r->to_name));
    if (ok) copy_name(r->airline, sizeof(r->airline), json_str(cJSON_GetObjectItem(fr, "airline"), "name"));  // optional; "" when absent
    cJSON_Delete(root);
    return ok;
}

// ---------- lookup (flights task) ----------
static lookup_t request_route(const char *cs, flight_route_t *r, int *status)
{
    wifi_status_t w;
    wifi_mgr_get_status(&w);
    if (!w.sta_connected) return LOOKUP_SKIPPED;
    flight_cfg_t c;
    flights_cfg_get(&c);
    if (c.source == SRC_CUSTOM) return LOOKUP_SKIPPED;  // a custom feed may be a local one (or artificial traffic): no callsign lookups

    char url[ROUTE_URL_MAX];
    snprintf(url, sizeof(url), ROUTE_URL_FMT, cs);
    esp_http_client_config_t cfg = {.url = url, .timeout_ms = ROUTE_TIMEOUT_MS, .crt_bundle_attach = esp_crt_bundle_attach,
                                    .buffer_size = 1024, .user_agent = "esp-tracker/1.0"};
    esp_http_client_handle_t cl = esp_http_client_init(&cfg);
    if (!cl) {
        ESP_LOGW(TAG, "lookup %s: HTTP client init failed (no memory)", cs);
        return LOOKUP_ERROR;
    }
    lookup_t res = LOOKUP_ERROR;
    const esp_err_t err = esp_http_client_open(cl, 0);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "open failed: %s", esp_err_to_name(err));
    } else {
        int code = 0;
        char *js = read_reply(cl, &code);
        *status = code;
        if (js) {
            res = parse_route(js, r) ? LOOKUP_OK : LOOKUP_UNKNOWN;
            heap_caps_free(js);
        } else if (code == 404) {
            res = LOOKUP_UNKNOWN;
        } else {
            ESP_LOGW(TAG, "lookup failed (HTTP %d)", code);
        }
    }
    esp_http_client_close(cl);
    esp_http_client_cleanup(cl);
    return res;
}

void flights_route_stats(flights_route_stats_t *out)
{
    memset(out, 0, sizeof(*out));
    if (!s_mx) return;
    xSemaphoreTake(s_mx, portMAX_DELAY);
    *out = s_stats;
    xSemaphoreGive(s_mx);
}

// one rare log line per finished lookup (never per frame) + the counters
static void record_lookup(const char *cs, lookup_t res, int status, uint32_t ms)
{
    static const char *const NAMES[] = {[LOOKUP_OK] = "OK", [LOOKUP_UNKNOWN] = "UNKNOWN", [LOOKUP_ERROR] = "ERROR"};
    xSemaphoreTake(s_mx, portMAX_DELAY);
    s_stats.lookups++;
    if (res == LOOKUP_OK) s_stats.ok++;
    else if (res == LOOKUP_UNKNOWN) s_stats.unknown++;
    else s_stats.error++;
    s_stats.last_status = status;
    s_stats.last_ms = ms;
    xSemaphoreGive(s_mx);
    ESP_LOGI(TAG, "lookup %s: %s, HTTP %d, %u ms", cs, NAMES[res], status, (unsigned)ms);
}

// Whatever happens, the entry leaves LOADING / the queue here: a failed or timed-out request ends as FAILED with a retry time.
void flights_route_service(void)
{
    if (!s_ring) return;
    char cs[ROUTE_CALLSIGN_MAX + 1];
    xSemaphoreTake(s_mx, portMAX_DELAY);
    const int idx = s_want;
    if (idx >= 0) {
        s_want = -1;
        s_inflight = idx;
        strlcpy(cs, s_ring[idx].cs, sizeof(cs));
    }
    xSemaphoreGive(s_mx);
    if (idx < 0) return;

    flight_route_t r;
    memset(&r, 0, sizeof(r));
    int status = 0;
    const int64_t t0 = esp_timer_get_time();
    const lookup_t res = request_route(cs, &r, &status);
    const uint32_t ms = (uint32_t)((esp_timer_get_time() - t0) / 1000);
    if (res != LOOKUP_SKIPPED) record_lookup(cs, res, status, ms);
    int ttl_s = ROUTE_RETRY_SOON_S;
    r.state = FLIGHT_ROUTE_FAILED;
    if (res == LOOKUP_OK) r.state = FLIGHT_ROUTE_OK;
    else if (res == LOOKUP_UNKNOWN) ttl_s = ROUTE_UNKNOWN_TTL_S;
    else if (res == LOOKUP_ERROR) ttl_s = ROUTE_ERROR_TTL_S;

    xSemaphoreTake(s_mx, portMAX_DELAY);
    s_ring[idx].r = r;
    s_ring[idx].retry_us = esp_timer_get_time() + ttl_s * 1000000LL;
    s_inflight = -1;
    xSemaphoreGive(s_mx);
}
