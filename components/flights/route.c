// Flight routes (origin -> destination) for the radar's detail card. The ADS-B feeds carry none, so the route comes from the
// adsbdb callsign API, keyed by callsign. A small ring cache keeps answers for the session and failures for a few minutes.
// flights_route_get() only reads the cache (any thread, never blocks on the network); the request itself runs in the flights task
// (flights_route_service), which has the PSRAM stack and the TLS setup of the aircraft feed, one request at a time.
// Requests wait in a small queue: the aircraft the user selected always goes first, the aircraft near the center are looked up in the
// background (flights_route_prefetch) so their card is ready when touched. One keep-alive connection serves the lookups: a TLS
// handshake costs seconds on this link, a request on an open connection a fraction of that.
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
#include "freertos/task.h"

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
#define ROUTE_QN 4                       // lookups waiting for the task
#define ROUTE_PREFETCH_N FLIGHTS_ROUTE_PREFETCH_N
#define ROUTE_PREFETCH_GAP_US (3 * 1000000LL)  // at most one background lookup per this long: polite to a free API
#define ROUTE_IDLE_US (60 * 1000000LL)   // an unused connection is closed after this (the server drops it about then anyway)
#define ROUTE_TLS_MIN_BLOCK 9000         // a TLS handshake needs this largest internal block (same rule as the map tiles)
#define ROUTE_TLS_WAIT_STEPS 10          // x 100 ms
#define ROUTE_DRAIN_MAX 512              // an HTTP 404 body is read to keep the connection reusable; more than this is not worth it
#define ROUTE_WHY_MAX 64

typedef struct {
    char cs[ROUTE_CALLSIGN_MAX + 1];  // "" = free slot
    flight_route_t r;
    int64_t retry_us;                  // FAILED: when a new lookup may start
    bool prefetched;                   // the answer came from a background lookup nobody has used yet (counted as a hit on first use)
} entry_t;

typedef struct {
    int8_t idx;   // ring slot
    bool user;    // asked for by the card (priority); false = background prefetch
} qitem_t;

typedef enum { LOOKUP_OK, LOOKUP_UNKNOWN, LOOKUP_ERROR, LOOKUP_SKIPPED } lookup_t;

// what one lookup did, for the log line and the counters
typedef struct {
    int status;                 // HTTP status, 0 = no reply
    bool reused;                // the request went over an already open connection
    uint32_t open_ms, hdr_ms, body_ms;
    char why[ROUTE_WHY_MAX];    // failure reason ("" when none)
} lookup_info_t;

static SemaphoreHandle_t s_mx;
static entry_t *s_ring;       // PSRAM, ROUTE_N entries, kept for the session
static int s_next;            // ring position of the next free / replaced slot
static qitem_t s_q[ROUTE_QN]; // waiting lookups, the next one first; guarded by s_mx
static int s_qn;
static int s_inflight = -1;   // entry being fetched right now, -1 = none
static bool s_inflight_user;  // the lookup in flight was asked for by the card
static int s_sel = -1;        // entry the card asked for last (the selected aircraft): never evicted
static int64_t s_last_prefetch_us;
static flights_route_stats_t s_stats;  // guarded by s_mx

// flights task only
static esp_http_client_handle_t s_cl;  // keep-alive client to api.adsbdb.com, NULL = none open
static int64_t s_cl_used_us;           // end of the last request on s_cl

_Static_assert(ROUTE_N > ROUTE_QN + 2, "claim_slot needs a slot that is neither queued, in flight nor selected");

static void conn_drop(void)
{
    if (!s_cl) return;
    esp_http_client_close(s_cl);
    esp_http_client_cleanup(s_cl);
    s_cl = NULL;
}

void flights_route_deinit(void)
{
    conn_drop();
    heap_caps_free(s_ring);
    s_ring = NULL;
    if (s_mx) { vSemaphoreDelete(s_mx); s_mx = NULL; }
    s_next = 0;
    s_qn = 0;
    s_inflight = s_sel = -1;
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

static int q_find(int idx)
{
    for (int k = 0; k < s_qn; k++)
        if (s_q[k].idx == idx) return k;
    return -1;
}

static void q_remove(int k)
{
    memmove(&s_q[k], &s_q[k + 1], (size_t)(s_qn - k - 1) * sizeof(s_q[0]));
    s_qn--;
}

// the next ring slot, never one that is being fetched, queued or selected (a prefetch must not push out the card's route)
static int claim_slot(void)
{
    for (int k = 0; k < ROUTE_N; k++) {
        const int i = s_next;
        s_next = (s_next + 1) % ROUTE_N;
        if (i != s_inflight && i != s_sel && q_find(i) < 0) return i;
    }
    return -1;  // unreachable with ROUTE_N > ROUTE_QN + 2
}

// A lookup that was queued but not started is not wanted any more: a first load starts over, a retry stays FAILED and may retry again
static void unqueue(entry_t *e)
{
    if (e->r.state == FLIGHT_ROUTE_LOADING) e->r.state = FLIGHT_ROUTE_NONE;
    else e->retry_us = RETRY_NOW;
}

// The card asks for this entry: it goes first. Earlier card requests still waiting are stale (the selection moved on) and are dropped;
// prefetch items behind it stay. When the queue is full the last item gives way. s_mx held.
static void q_push_user(int idx)
{
    int k = q_find(idx);
    if (k >= 0) q_remove(k);
    for (k = s_qn - 1; k >= 0; k--) {
        if (!s_q[k].user) continue;
        unqueue(&s_ring[s_q[k].idx]);
        q_remove(k);
    }
    if (s_qn == ROUTE_QN) {
        unqueue(&s_ring[s_q[ROUTE_QN - 1].idx]);
        s_qn--;
    }
    memmove(&s_q[1], &s_q[0], (size_t)s_qn * sizeof(s_q[0]));
    s_q[0] = (qitem_t){.idx = (int8_t)idx, .user = true};
    s_qn++;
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
    s_sel = i;
    entry_t *e = &s_ring[i];
    if (e->prefetched && e->r.state != FLIGHT_ROUTE_LOADING) {  // the background lookup paid off (counted once)
        e->prefetched = false;
        if (e->r.state == FLIGHT_ROUTE_OK) s_stats.prefetch_hits++;
    }
    // The card shows "ROUTE ..." only for the first load: a retry of a failed lookup keeps the state FAILED until the answer is in
    const bool first = e->r.state == FLIGHT_ROUTE_NONE;
    const bool retry = e->r.state == FLIGHT_ROUTE_FAILED && now >= e->retry_us;
    const int qk = q_find(i);
    const bool promote = qk >= 0 && !s_q[qk].user;  // a prefetch is waiting for this very aircraft: it moves to the front
    if (first || retry || promote) {
        e->prefetched = false;
        if (first) e->r.state = FLIGHT_ROUTE_LOADING;
        else if (retry) e->retry_us = RETRY_QUEUED;
        q_push_user(i);
        kick = true;
    }
    *out = e->r;
    xSemaphoreGive(s_mx);
    if (kick) flights_wake_task();
    return out->state == FLIGHT_ROUTE_OK;
}

// ---------- reply ----------
// Reads the body (headers are in) into a PSRAM buffer (the caller frees it); NULL on any problem, *why says which.
static char *read_body(esp_http_client_handle_t cl, int clen, char *why)
{
    if (clen > ROUTE_BODY_MAX) { snprintf(why, ROUTE_WHY_MAX, "reply too big (%d bytes)", clen); return NULL; }
    char *buf = heap_caps_malloc(ROUTE_BODY_MAX + 1, MALLOC_CAP_SPIRAM);
    if (!buf) { strlcpy(why, "no memory for the reply", ROUTE_WHY_MAX); return NULL; }
    int total = 0;
    for (;;) {
        const int r = esp_http_client_read(cl, buf + total, ROUTE_BODY_MAX - total);
        if (r < 0) { strlcpy(why, "body read failed (timeout or closed)", ROUTE_WHY_MAX); break; }
        if (r == 0) { buf[total] = 0; return buf; }
        total += r;
        if (total >= ROUTE_BODY_MAX) { strlcpy(why, "reply too big", ROUTE_WHY_MAX); break; }  // not a route reply
    }
    heap_caps_free(buf);
    return NULL;
}

// Reads an unwanted (small) body to the end so the connection can serve the next request; false = give the connection up
static bool drain_body(esp_http_client_handle_t cl)
{
    char tmp[128];
    for (int total = 0; total <= ROUTE_DRAIN_MAX;) {
        const int r = esp_http_client_read(cl, tmp, sizeof(tmp));
        if (r < 0) return false;
        if (r == 0) return true;
        total += r;
    }
    return false;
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
// Lookups need Wi-Fi and a feed that is not custom (it may be a local one, or artificial traffic): no callsign lookups then.
static bool lookup_allowed(void)
{
    wifi_status_t w;
    wifi_mgr_get_status(&w);
    if (!w.sta_connected) return false;
    flight_cfg_t c;
    flights_cfg_get(&c);
    return c.source != SRC_CUSTOM;
}

static uint32_t ms_since(int64_t t0_us) { return (uint32_t)((esp_timer_get_time() - t0_us) / 1000); }

// The open keep-alive client pointed at url (*reused = true), or a new one. NULL when there is no memory.
static esp_http_client_handle_t conn_acquire(const char *url, bool *reused)
{
    if (s_cl && esp_http_client_set_url(s_cl, url) == ESP_OK) {
        *reused = true;
        return s_cl;
    }
    conn_drop();
    *reused = false;
    // a TLS handshake briefly needs internal RAM: do not start one while the heap is fragmented (give Wi-Fi/httpd a moment)
    for (int i = 0; i < ROUTE_TLS_WAIT_STEPS && heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT) < ROUTE_TLS_MIN_BLOCK; i++)
        vTaskDelay(pdMS_TO_TICKS(100));
    esp_http_client_config_t cfg = {.url = url, .timeout_ms = ROUTE_TIMEOUT_MS, .crt_bundle_attach = esp_crt_bundle_attach,
                                    .buffer_size = 1024, .user_agent = "esp-tracker/1.0", .keep_alive_enable = true};
    s_cl = esp_http_client_init(&cfg);
    return s_cl;
}

// Sends the request and reads the headers (*clen = content length). A connection the server closed meanwhile fails on its first use:
// that is repeated once on a fresh one. False: info->why says what failed and the connection is dropped.
static bool send_request(const char *url, lookup_info_t *in, int *clen)
{
    for (int attempt = 0; attempt < 2; attempt++) {
        bool reused;
        esp_http_client_handle_t cl = conn_acquire(url, &reused);
        if (!cl) { strlcpy(in->why, "HTTP client init failed (no memory)", sizeof(in->why)); return false; }
        in->reused = reused;
        int64_t t = esp_timer_get_time();
        const esp_err_t err = esp_http_client_open(cl, 0);
        in->open_ms += ms_since(t);
        if (err == ESP_OK) {
            t = esp_timer_get_time();
            *clen = esp_http_client_fetch_headers(cl);
            in->hdr_ms += ms_since(t);
            if (*clen >= 0) return true;
            strlcpy(in->why, "no reply headers (timeout or closed)", sizeof(in->why));
        } else {
            snprintf(in->why, sizeof(in->why), "open failed: %s", esp_err_to_name(err));
        }
        conn_drop();
        if (!reused) return false;  // a fresh connection failed: a real error
    }
    return false;  // not reached: the second attempt always runs on a fresh connection
}

// ---------- lookup (flights task) ----------
static lookup_t request_route(const char *cs, flight_route_t *r, lookup_info_t *in)
{
    if (!lookup_allowed()) return LOOKUP_SKIPPED;
    char url[ROUTE_URL_MAX];
    snprintf(url, sizeof(url), ROUTE_URL_FMT, cs);
    int clen = 0;
    if (!send_request(url, in, &clen)) return LOOKUP_ERROR;
    lookup_t res = LOOKUP_ERROR;
    in->status = esp_http_client_get_status_code(s_cl);
    if (in->status == 200) {
        const int64_t t = esp_timer_get_time();
        char *js = read_body(s_cl, clen, in->why);
        in->body_ms = ms_since(t);
        if (js) {
            res = parse_route(js, r) ? LOOKUP_OK : LOOKUP_UNKNOWN;
            heap_caps_free(js);
        }
    } else if (in->status == 404) {
        res = LOOKUP_UNKNOWN;
        if (!drain_body(s_cl)) conn_drop();
    } else {
        snprintf(in->why, sizeof(in->why), "HTTP %d", in->status);
    }
    if (res == LOOKUP_ERROR) conn_drop();  // state unknown: start clean next time
    else s_cl_used_us = esp_timer_get_time();
    return res;
}

void flights_route_idle_check(bool wifi_up)
{
    if (!s_cl) return;
    if (!wifi_up) conn_drop();
    else if (esp_timer_get_time() - s_cl_used_us > ROUTE_IDLE_US) conn_drop();
    if (!s_cl) ESP_LOGD(TAG, "connection closed (%s)", wifi_up ? "idle" : "Wi-Fi down");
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
static void record_lookup(const char *cs, lookup_t res, const lookup_info_t *in, bool user, uint32_t ms)
{
    static const char *const NAMES[] = {[LOOKUP_OK] = "OK", [LOOKUP_UNKNOWN] = "UNKNOWN", [LOOKUP_ERROR] = "ERROR"};
    xSemaphoreTake(s_mx, portMAX_DELAY);
    s_stats.lookups++;
    if (res == LOOKUP_OK) s_stats.ok++;
    else if (res == LOOKUP_UNKNOWN) s_stats.unknown++;
    else s_stats.error++;
    if (in->reused) s_stats.reused++;
    else s_stats.new_conn++;
    s_stats.last_status = in->status;
    s_stats.last_ms = ms;
    xSemaphoreGive(s_mx);
    ESP_LOGI(TAG, "lookup %s: %s, HTTP %d, conn=%s, %s, open %u + headers %u + body %u = %u ms%s%s", cs, NAMES[res], in->status,
             in->reused ? "reused" : "new", user ? "user" : "prefetch", (unsigned)in->open_ms, (unsigned)in->hdr_ms, (unsigned)in->body_ms,
             (unsigned)ms, in->why[0] ? ", " : "", in->why);
}

// Whatever happens, the entry leaves LOADING / the queue here: a failed or timed-out request ends as FAILED with a retry time.
// One lookup per call; when more wait, the task is woken again so the feed cycle and a refresh are not held up by a whole queue.
void flights_route_service(void)
{
    if (!s_ring) return;
    char cs[ROUTE_CALLSIGN_MAX + 1];
    int idx = -1;
    xSemaphoreTake(s_mx, portMAX_DELAY);
    if (s_qn > 0) {
        idx = s_q[0].idx;
        s_inflight_user = s_q[0].user;
        q_remove(0);
        s_inflight = idx;
        strlcpy(cs, s_ring[idx].cs, sizeof(cs));
    }
    const bool user = s_inflight_user;
    xSemaphoreGive(s_mx);
    if (idx < 0) return;

    flight_route_t r;
    memset(&r, 0, sizeof(r));
    lookup_info_t in = {0};
    const int64_t t0 = esp_timer_get_time();
    const lookup_t res = request_route(cs, &r, &in);
    if (res != LOOKUP_SKIPPED) record_lookup(cs, res, &in, user, ms_since(t0));
    int ttl_s = ROUTE_RETRY_SOON_S;
    r.state = FLIGHT_ROUTE_FAILED;
    if (res == LOOKUP_OK) r.state = FLIGHT_ROUTE_OK;
    else if (res == LOOKUP_UNKNOWN) ttl_s = ROUTE_UNKNOWN_TTL_S;
    else if (res == LOOKUP_ERROR) ttl_s = ROUTE_ERROR_TTL_S;

    xSemaphoreTake(s_mx, portMAX_DELAY);
    s_ring[idx].r = r;
    s_ring[idx].retry_us = esp_timer_get_time() + ttl_s * 1000000LL;
    s_ring[idx].prefetched = !user;
    s_inflight = -1;
    const bool more = s_qn > 0;
    xSemaphoreGive(s_mx);
    if (more) flights_wake_task();
}

// Background lookups for the aircraft the radar shows nearest to the center (callsigns in that order): the first of the nearest
// ROUTE_PREFETCH_N that has no cache entry yet is queued, at most one per ROUTE_PREFETCH_GAP_US and only when nothing else is waiting
// or in flight. Existing entries (even failed ones) are left to their own retry rules. Flights task, after a real snapshot.
void flights_route_prefetch(const char *const *callsigns, int n)
{
    if (!s_ring || n <= 0 || !lookup_allowed()) return;
    bool kick = false;
    xSemaphoreTake(s_mx, portMAX_DELAY);
    const int64_t now = esp_timer_get_time();
    if (s_qn == 0 && s_inflight < 0 && now - s_last_prefetch_us >= ROUTE_PREFETCH_GAP_US) {
        int considered = 0;
        for (int k = 0; k < n && considered < ROUTE_PREFETCH_N; k++) {
            char cs[ROUTE_CALLSIGN_MAX + 1];
            if (!sanitize_callsign(callsigns[k], cs)) continue;
            considered++;
            if (find_entry(cs) >= 0) continue;
            const int i = claim_slot();
            if (i < 0) break;
            memset(&s_ring[i], 0, sizeof(entry_t));
            strlcpy(s_ring[i].cs, cs, sizeof(s_ring[i].cs));
            s_ring[i].r.state = FLIGHT_ROUTE_LOADING;
            s_q[s_qn++] = (qitem_t){.idx = (int8_t)i, .user = false};
            s_stats.prefetch_requests++;
            s_last_prefetch_us = now;
            kick = true;
            break;
        }
    }
    xSemaphoreGive(s_mx);
    if (kick) flights_wake_task();
}
