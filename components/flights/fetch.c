// Live aircraft feeds: one HTTP request to a point endpoint (the public readsb-style feeds in FEEDS, or a custom tar1090-style
// URL) and the JSON reply parsed into aircraft_t. While the configured feed keeps failing, the next public one takes over.
// Runs in the flights task only (TLS + JSON need its large PSRAM stack).
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include <math.h>
#include "flights_internal.h"
#include "esp_http_client.h"
#include "esp_crt_bundle.h"
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "cJSON.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "flights";

#define MAX_BODY (768 * 1024)
#define SEEN_POS_MAX_S 30.0  // an older fix is stale, not worth carrying forward
#define BODY_CHUNK (64 * 1024)  // first buffer when the server sends no length (chunked)
#define OOM_SUSPECT_BODY (256 * 1024)       // a parse failure of a body this big is most likely a lack of memory
#define OOM_SUSPECT_PSRAM (512 * 1024)      // ... or PSRAM this low

// Printable ASCII only (the built-in fonts have no accents), trimmed (callsigns are space padded), cut at the buffer size.
// '#' becomes '?': the text may end up in an LVGL label with recolor markup.
static void copy_ascii(char *dst, size_t n, const cJSON *item)
{
    size_t k = 0;
    if (cJSON_IsString(item) && item->valuestring)
        for (const char *s = item->valuestring; *s && k + 1 < n; s++)
            if ((unsigned char)*s >= 0x20 && (unsigned char)*s < 0x7f) dst[k++] = *s == '#' ? '?' : *s;
    while (k > 0 && dst[k - 1] == ' ') k--;
    dst[k] = 0;
}

// a transponder code: exactly 4 octal digits, anything else is dropped
static void copy_squawk(char *dst, size_t n, const cJSON *item)
{
    copy_ascii(dst, n, item);
    bool ok = strlen(dst) == 4;
    for (int i = 0; ok && i < 4; i++) ok = dst[i] >= '0' && dst[i] <= '7';
    if (!ok) dst[0] = 0;
}

static uint32_t s_rejected_no_hex;  // aircraft without an address (flights task writes, others read a word)
static uint32_t s_rejected_cycle;   // same, since the last log line

uint32_t flights_feed_rejected(void) { return s_rejected_no_hex; }

// JSON numbers come from the network: bound them before any cast to int (a cast of an out-of-range double is undefined)
static int clamp_int(double v, int lo, int hi)
{
    if (!(v > lo)) return lo;  // also NaN
    return v > hi ? hi : (int)v;
}

static float norm_track(double v)
{
    if (!(v > -1e6 && v < 1e6)) return 0;  // NaN / absurd
    float t = (float)fmod(v, 360.0);
    return t < 0 ? t + 360.0f : t;
}

static bool is_emergency_squawk(const char *sq)
{
    return !strcmp(sq, "7500") || !strcmp(sq, "7600") || !strcmp(sq, "7700");
}

// one entry of the "ac" array; false when it has no position
static bool parse_aircraft(const cJSON *it, aircraft_t *p)
{
    const cJSON *la = cJSON_GetObjectItem(it, "lat"), *lo = cJSON_GetObjectItem(it, "lon");
    if (!cJSON_IsNumber(la) || !cJSON_IsNumber(lo)) return false;
    if (!(la->valuedouble >= -90.0 && la->valuedouble <= 90.0 && lo->valuedouble >= -180.0 && lo->valuedouble <= 180.0)) return false;
    memset(p, 0, sizeof(*p));
    copy_ascii(p->hex, sizeof(p->hex), cJSON_GetObjectItem(it, "hex"));
    if (!p->hex[0]) { s_rejected_no_hex++; s_rejected_cycle++; return false; }  // "" would collide with a free slot in the trail / pool tables
    copy_ascii(p->callsign, sizeof(p->callsign), cJSON_GetObjectItem(it, "flight"));
    copy_ascii(p->type, sizeof(p->type), cJSON_GetObjectItem(it, "t"));
    copy_ascii(p->reg, sizeof(p->reg), cJSON_GetObjectItem(it, "r"));
    copy_ascii(p->cat, sizeof(p->cat), cJSON_GetObjectItem(it, "category"));
    copy_squawk(p->squawk, sizeof(p->squawk), cJSON_GetObjectItem(it, "squawk"));
    p->lat = la->valuedouble;
    p->lon = lo->valuedouble;
    const cJSON *alt = cJSON_GetObjectItem(it, "alt_baro");
    p->alt_ft = -1;
    if (cJSON_IsNumber(alt)) p->alt_ft = clamp_int(alt->valuedouble, -2000, 100000);
    else if (cJSON_IsString(alt) && !strcmp(alt->valuestring, "ground")) { p->alt_ft = 0; p->on_ground = true; }
    const cJSON *gs = cJSON_GetObjectItem(it, "gs"), *tr = cJSON_GetObjectItem(it, "track");
    p->gs_kn = cJSON_IsNumber(gs) ? (float)clamp_int(gs->valuedouble, 0, 5000) : 0;
    p->track = cJSON_IsNumber(tr) ? norm_track(tr->valuedouble) : 0;
    const cJSON *vs = cJSON_GetObjectItem(it, "baro_rate");
    if (!cJSON_IsNumber(vs)) vs = cJSON_GetObjectItem(it, "geom_rate");
    p->vs_fpm = cJSON_IsNumber(vs) ? clamp_int(vs->valuedouble, -30000, 30000) : 0;
    const cJSON *db = cJSON_GetObjectItem(it, "dbFlags");
    if (cJSON_IsNumber(db) && (clamp_int(db->valuedouble, 0, 0xFFFF) & 1)) p->flags |= FLIGHT_F_MILITARY;
    if (is_emergency_squawk(p->squawk)) p->flags |= FLIGHT_F_EMERGENCY;
    if (!p->callsign[0]) strlcpy(p->callsign, p->hex, sizeof(p->callsign));
    p->category = flights_classify(p->cat, p->type, p->flags);
    // the fix is seen_pos seconds old when the feed answers: bring it to now, so the radar extrapolates from the true fix time
    const cJSON *seen = cJSON_GetObjectItem(it, "seen_pos");
    if (cJSON_IsNumber(seen) && seen->valuedouble > 0 && seen->valuedouble <= SEEN_POS_MAX_S && !p->on_ground && p->gs_kn > FLIGHTS_MOVE_MIN_KN)
        flights_dest_point(p->lat, p->lon, p->track, p->gs_kn * seen->valuedouble / 3600.0, &p->lat, &p->lon);
    return true;
}

// ---------- details of the selected aircraft ----------
// The long strings (full type name, operator) are kept for ONE aircraft only: a field in aircraft_t would cost ~60 bytes x
// FLIGHTS_MAX = 6 KB of PSRAM for data the card shows for a single plane. Filled from the feed reply while the hex matches the
// selection (set by the card); read by the LVGL thread. A spinlock guards the ~100 byte copies (no blocking, no allocation).
static portMUX_TYPE s_detail_mux = portMUX_INITIALIZER_UNLOCKED;
static char s_sel_hex[8];
static flight_detail_t s_detail;
static bool s_detail_logged;  // one log line per selection
static uint32_t s_detail_hits, s_detail_misses;

void flights_set_selected_hex(const char *hex)
{
    char h[sizeof(s_sel_hex)] = "";
    if (hex) strlcpy(h, hex, sizeof(h));
    portENTER_CRITICAL(&s_detail_mux);
    if (strcmp(h, s_sel_hex)) {
        memcpy(s_sel_hex, h, sizeof(s_sel_hex));
        memset(&s_detail, 0, sizeof(s_detail));
        s_detail_logged = false;
    }
    portEXIT_CRITICAL(&s_detail_mux);
}

bool flights_get_selected_detail(const char *hex, flight_detail_t *out)
{
    bool ok;
    portENTER_CRITICAL(&s_detail_mux);
    ok = hex && s_detail.hex[0] && !strcmp(s_detail.hex, hex);
    if (ok) *out = s_detail;
    portEXIT_CRITICAL(&s_detail_mux);
    return ok;
}

void flights_detail_stats(uint32_t *hits, uint32_t *misses)
{
    portENTER_CRITICAL(&s_detail_mux);
    *hits = s_detail_hits;
    *misses = s_detail_misses;
    portEXIT_CRITICAL(&s_detail_mux);
}

static int opt_int(const cJSON *it, const char *key, int lo, int hi)  // 0 when absent / not a number
{
    const cJSON *v = cJSON_GetObjectItem(it, key);
    return cJSON_IsNumber(v) ? clamp_int(v->valuedouble, lo, hi) : 0;
}

static void store_detail(const cJSON *it, const char *hex)
{
    flight_detail_t d;
    memset(&d, 0, sizeof(d));
    strlcpy(d.hex, hex, sizeof(d.hex));
    copy_ascii(d.desc, sizeof(d.desc), cJSON_GetObjectItem(it, "desc"));
    copy_ascii(d.operator_name, sizeof(d.operator_name), cJSON_GetObjectItem(it, "ownOp"));
    d.year = opt_int(it, "year", 0, 2100);
    portENTER_CRITICAL(&s_detail_mux);
    const bool still = !strcmp(s_sel_hex, hex);  // the selection may have moved on while parsing
    if (still) {
        s_detail = d;
        s_detail_hits++;
    }
    const bool log = still && !s_detail_logged && !d.desc[0] && !d.operator_name[0];
    if (log) s_detail_logged = true;
    portEXIT_CRITICAL(&s_detail_mux);
    if (log) ESP_LOGI(TAG, "detail %s: the feed reply has neither desc nor ownOp (feed without the aircraft database fields)", hex);
}

static void note_detail_miss(const char *hex)
{
    portENTER_CRITICAL(&s_detail_mux);
    s_detail_misses++;
    const bool log = !s_detail_logged && !strcmp(s_sel_hex, hex) && !s_detail.hex[0];
    if (log) s_detail_logged = true;
    portEXIT_CRITICAL(&s_detail_mux);
    if (log) ESP_LOGW(TAG, "detail %s: selected aircraft not in the feed reply (out of range, filtered or demo traffic)", hex);
}

static void selected_hex_copy(char out[8])
{
    portENTER_CRITICAL(&s_detail_mux);
    memcpy(out, s_sel_hex, 8);
    portEXIT_CRITICAL(&s_detail_mux);
}

static int parse_body(const char *body, double clat, double clon, int view_nm, aircraft_t *out, int max)
{
    cJSON *root = cJSON_Parse(body);
    if (!root) {
        // cJSON gives no reason: a large body or a low PSRAM points at the allocator (psram_malloc has no internal RAM fallback)
        const size_t blen = strlen(body), psram = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
        const bool oom = blen > OOM_SUSPECT_BODY || psram < OOM_SUSPECT_PSRAM;
        ESP_LOGW(TAG, "JSON parse failed: body %u B, PSRAM free %u B (%s)", (unsigned)blen, (unsigned)psram, oom ? "out of memory suspected" : "malformed");
        flights_set_status(false, oom ? "Out of memory" : "Parse error");
        return -1;
    }
    const cJSON *ac = cJSON_GetObjectItem(root, "ac");
    if (!cJSON_IsArray(ac)) ac = cJSON_GetObjectItem(root, "aircraft");  // tar1090 / dump1090 style
    if (!cJSON_IsArray(ac)) { cJSON_Delete(root); flights_set_status(false, "Unexpected reply"); return -1; }
    int n = 0, dropped = 0;
    const cJSON *it;
    aircraft_t cand;
    char sel[8];
    bool sel_found = false;
    selected_hex_copy(sel);
    cJSON_ArrayForEach(it, ac) {
        if (!parse_aircraft(it, &cand)) continue;
        if (sel[0] && !strcmp(cand.hex, sel)) { store_detail(it, cand.hex); sel_found = true; }
        flights_rel_pos(clat, clon, cand.lat, cand.lon, &cand.dist_nm, &cand.brg);
        if (cand.dist_nm > view_nm * 1.5f + 5) continue;  // custom feeds may return everything they know
        if (n < max) { out[n++] = cand; continue; }
        int far = 0;  // full: the farthest aircraft makes room for a nearer one
        for (int i = 1; i < n; i++)
            if (out[i].dist_nm > out[far].dist_nm) far = i;
        if (cand.dist_nm < out[far].dist_nm) out[far] = cand;
        dropped++;
    }
    if (s_rejected_cycle) {
        ESP_LOGW(TAG, "feed: %u aircraft without a hex address ignored (total %u)", (unsigned)s_rejected_cycle, (unsigned)s_rejected_no_hex);
        s_rejected_cycle = 0;
    }
    if (sel[0] && !sel_found) note_detail_miss(sel);
    if (dropped) {
        static bool warned;  // once: the cap is a configuration matter, not a per-cycle event
        if (!warned) { warned = true; ESP_LOGW(TAG, "feed holds more aircraft than the %d slots: keeping the nearest", max); }
    }
    cJSON_Delete(root);
    return n;
}

// ---------- feeds ----------
typedef struct {
    const char *name;
    const char *url_fmt;  // printf format taking lat, lon, radius (nm); NULL = the user's URL
} feed_t;

static const feed_t FEEDS[SRC_COUNT] = {
    [SRC_ADSBLOL] = {"adsb.lol", "https://api.adsb.lol/v2/point/%.4f/%.4f/%d"},
    [SRC_AIRPLANES_LIVE] = {"airplanes.live", "https://api.airplanes.live/v2/point/%.4f/%.4f/%d"},
    [SRC_CUSTOM] = {"custom", NULL},
    [SRC_ADSBFI] = {"adsb.fi", "https://opendata.adsb.fi/api/v2/lat/%.4f/lon/%.4f/dist/%d"},
};
// the public feeds, in the order they take over from a failing one
static const uint8_t PUBLIC_FEEDS[] = {SRC_ADSBLOL, SRC_ADSBFI, SRC_AIRPLANES_LIVE};
#define PUBLIC_N ((int)(sizeof(PUBLIC_FEEDS) / sizeof(PUBLIC_FEEDS[0])))

#define FALLBACK_AFTER_FAILS 2                  // failed requests in a row before another feed is tried
#define FALLBACK_RETURN_US (10 * 60 * 1000000LL)  // the configured feed is tried again this long after it was left
#define FALLBACK_RETURN_LIMIT_US (30 * 60 * 1000000LL)  // a feed that rate-limited us (429) is left alone longer: it answers 429 again
#define SRC_NONE 0xFF

// Fallback state; flights task only (the in-use value is also read by the web panel: one byte).
static uint8_t s_wanted = SRC_NONE;  // configured feed the state below belongs to
static uint8_t s_alt = SRC_NONE;     // feed that took over, SRC_NONE = the configured one is in use
static uint8_t s_fails;              // failed requests in a row to the feed in use
static int64_t s_alt_since_us;
static bool s_left_for_limit;        // the configured feed was left because of HTTP 429
static volatile uint8_t s_in_use = SRC_ADSBLOL;
static int s_last_code;              // HTTP status of the last reply, 0 = none (flights task only)
#define HTTP_TOO_MANY 429

const char *flights_source_name(int src) { return src >= 0 && src < SRC_COUNT ? FEEDS[src].name : "?"; }

int flights_source_in_use(void) { return s_in_use; }

// the configured feed; "custom" without a URL means the default feed
static uint8_t wanted_source(const flight_cfg_t *c)
{
    if (c->source >= SRC_COUNT || (c->source == SRC_CUSTOM && !c->custom_url[0])) return SRC_ADSBLOL;
    return c->source;
}

static uint8_t next_public(uint8_t src)
{
    for (int i = 0; i < PUBLIC_N; i++)
        if (PUBLIC_FEEDS[i] == src) return PUBLIC_FEEDS[(i + 1) % PUBLIC_N];
    return PUBLIC_FEEDS[0];
}

// The feed for the next request: the configured one, or the one that took over while it fails.
static uint8_t pick_source(const flight_cfg_t *c)
{
    const uint8_t wanted = wanted_source(c);
    if (wanted != s_wanted || c->source_strict) {  // another feed was chosen, or switching is off: start over
        s_wanted = wanted;
        s_alt = SRC_NONE;
        s_fails = 0;
    }
    if (s_alt != SRC_NONE && esp_timer_get_time() - s_alt_since_us >= (s_left_for_limit ? FALLBACK_RETURN_LIMIT_US : FALLBACK_RETURN_US)) {
        s_alt = SRC_NONE;                      // give the configured feed another chance;
        s_fails = FALLBACK_AFTER_FAILS - 1;    // one more failure and the next feed takes over again
    }
    return s_alt != SRC_NONE ? s_alt : wanted;
}

static void note_result(const flight_cfg_t *c, uint8_t src, bool ok)
{
    if (ok) { s_fails = 0; return; }
    if (c->source_strict) return;
    // a rate limit (429) will not clear by retrying the same feed: the next one takes over at once
    s_fails = s_last_code == HTTP_TOO_MANY ? FALLBACK_AFTER_FAILS : (uint8_t)(s_fails + 1);
    if (s_fails < FALLBACK_AFTER_FAILS) return;
    s_fails = 0;
    const uint8_t next = next_public(src);
    if (s_alt == SRC_NONE) {
        s_alt_since_us = esp_timer_get_time();
        s_left_for_limit = s_last_code == HTTP_TOO_MANY;
    }
    s_alt = next == s_wanted ? SRC_NONE : next;  // went round: back on the configured feed
    ESP_LOGW(TAG, "feed %s keeps failing: trying %s", FEEDS[src].name, FEEDS[next].name);
}

static void build_url(char *url, size_t n, const flight_cfg_t *c, uint8_t src, double lat, double lon, int radius)
{
    if (src == SRC_CUSTOM) {
        char tmp[96 + 40];
        strlcpy(tmp, c->custom_url, sizeof(tmp));
        // replace {lat} {lon} {r}
        char out[200] = "";
        const char *p = tmp;
        while (*p && strlen(out) < sizeof(out) - 24) {
            if (!strncmp(p, "{lat}", 5)) { snprintf(out + strlen(out), sizeof(out) - strlen(out), "%.4f", lat); p += 5; }
            else if (!strncmp(p, "{lon}", 5)) { snprintf(out + strlen(out), sizeof(out) - strlen(out), "%.4f", lon); p += 5; }
            else if (!strncmp(p, "{r}", 3)) { snprintf(out + strlen(out), sizeof(out) - strlen(out), "%d", radius); p += 3; }
            else { size_t l = strlen(out); out[l] = *p++; out[l + 1] = 0; }
        }
        strlcpy(url, out, n);
        return;
    }
    snprintf(url, n, FEEDS[src].url_fmt, lat, lon, radius);
}

// reads the whole reply into a PSRAM buffer (the caller frees it); NULL after setting an error status
static char *read_body(esp_http_client_handle_t cl)
{
    int clen = esp_http_client_fetch_headers(cl);
    int code = esp_http_client_get_status_code(cl);
    s_last_code = code;
    if (code != 200) {
        flights_set_status(false, code == 429 ? "Rate limited (HTTP 429)" : "HTTP error %d", code);
        return NULL;
    }
    const bool known = clen > 0;
    int cap = known ? clen + 1 : BODY_CHUNK;
    const char *too_big = s_in_use == SRC_CUSTOM ? "Reply too big" : "Too much data: lower radius";  // the radius does nothing for a custom URL
    if (cap > MAX_BODY) { flights_set_status(false, "%s", too_big); return NULL; }
    char *buf = heap_caps_malloc(cap, MALLOC_CAP_SPIRAM);
    if (!buf) { flights_set_status(false, "Out of memory"); return NULL; }
    int total = 0;
    for (;;) {
        if (known && total >= clen) {  // everything announced has arrived
            buf[total] = 0;
            return buf;
        }
        if (!known && total + 1 >= cap) {  // unknown length (chunked): grow
            int ncap = cap * 2;
            if (ncap > MAX_BODY) { flights_set_status(false, "%s", too_big); break; }
            char *nb = heap_caps_realloc(buf, ncap, MALLOC_CAP_SPIRAM);
            if (!nb) { flights_set_status(false, "Out of memory"); break; }
            buf = nb;
            cap = ncap;
        }
        int r = esp_http_client_read(cl, buf + total, cap - 1 - total);
        if (r < 0) { flights_set_status(false, "Network error"); break; }
        if (r == 0) {
            buf[total] = 0;
            return buf;
        }
        total += r;
    }
    heap_caps_free(buf);
    return NULL;
}

// ---------- connection reuse ----------
// One TLS handshake costs seconds and several KB of internal RAM on a weak Wi-Fi link and was repeated for every refresh. The client
// stays open between requests to the same server (HTTP keep-alive); when the server has closed it meanwhile, the first request on it
// fails fast and is repeated once on a fresh connection.
#define ORIGIN_MAX 64
static esp_http_client_handle_t s_cl;
static char s_origin[ORIGIN_MAX];
static uint32_t s_conn_new, s_conn_reused;

static void conn_drop(void)
{
    if (!s_cl) return;
    esp_http_client_close(s_cl);
    esp_http_client_cleanup(s_cl);
    s_cl = NULL;
    s_origin[0] = 0;
}

// "https://host" of a URL (up to the first '/' after the scheme); false when it does not fit
static bool url_origin(const char *url, char out[ORIGIN_MAX])
{
    const char *p = strstr(url, "://");
    p = p ? p + 3 : url;
    const char *end = strchr(p, '/');
    const size_t n = end ? (size_t)(end - url) : strlen(url);
    if (n >= ORIGIN_MAX) return false;
    memcpy(out, url, n);
    out[n] = 0;
    return true;
}

static esp_http_client_handle_t conn_new(const char *url, const char *origin)
{
    esp_http_client_config_t cfg = {.url = url, .timeout_ms = 12000, .crt_bundle_attach = esp_crt_bundle_attach,
                                    .buffer_size = 2048, .user_agent = "esp-tracker/1.0", .keep_alive_enable = true};
    s_cl = esp_http_client_init(&cfg);
    if (!s_cl) { flights_set_status(false, "HTTP init failed"); return NULL; }
    strlcpy(s_origin, origin, sizeof(s_origin));
    s_conn_new++;
    return s_cl;
}

// The opened client for url (request sent, headers not read yet), or NULL after setting an error status.
static esp_http_client_handle_t conn_open(const char *url)
{
    char origin[ORIGIN_MAX];
    const bool known = url_origin(url, origin);
    bool reused = false;
    if (s_cl && known && !strcmp(origin, s_origin) && esp_http_client_set_url(s_cl, url) == ESP_OK) reused = true;
    else conn_drop();
    if (!s_cl && !conn_new(url, known ? origin : "")) return NULL;
    esp_err_t err = esp_http_client_open(s_cl, 0);
    if (err != ESP_OK && reused) {  // stale keep-alive connection: once more on a fresh one
        conn_drop();
        if (!conn_new(url, origin)) return NULL;
        reused = false;
        err = esp_http_client_open(s_cl, 0);
    }
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "open failed: %s (%u new / %u reused connections)", esp_err_to_name(err), (unsigned)s_conn_new, (unsigned)s_conn_reused);
        flights_set_status(false, "Network error");
        conn_drop();
        return NULL;
    }
    if (reused) s_conn_reused++;
    return s_cl;
}

static volatile uint32_t s_requests;

uint32_t flights_request_count(void) { return s_requests; }

// One W line per new failure reason and one I line when the feed recovers (not one per request: a dead feed retries every cycle).
static void log_outcome(uint8_t src, int n, uint32_t ms)
{
    static char logged[48];
    static uint32_t streak;
    if (n >= 0) {
        if (streak) ESP_LOGI(TAG, "feed %s recovered after %u failed requests", FEEDS[src].name, (unsigned)streak);
        streak = 0;
        logged[0] = 0;
        return;
    }
    streak++;
    flights_fail_stats_t fs;
    flights_fail_stats(&fs);
    if (!strcmp(logged, fs.last_reason)) return;
    strlcpy(logged, fs.last_reason, sizeof(logged));
    ESP_LOGW(TAG, "feed %s failed: %s (after %u ms, %u in a row)", FEEDS[src].name, fs.last_reason, (unsigned)ms, (unsigned)streak);
}

static int fetch_once(double plat, double plon, int fetch_nm, double clat, double clon, int view_nm, const flight_cfg_t *c,
                      aircraft_t *out, int max)
{
    const int64_t t0_us = esp_timer_get_time();
    s_requests++;
    const uint8_t src = pick_source(c);
    s_in_use = src;
    char url[200];
    build_url(url, sizeof(url), c, src, plat, plon, fetch_nm);
    s_last_code = 0;
    int n = -1;
    esp_http_client_handle_t cl = conn_open(url);
    if (cl) {
        char *body = read_body(cl);
        if (body) {
            n = parse_body(body, clat, clon, view_nm, out, max);
            heap_caps_free(body);
        }
        if (n < 0) conn_drop();  // a failed exchange leaves the connection in an unknown state
    }
    log_outcome(src, n, (uint32_t)((esp_timer_get_time() - t0_us) / 1000));
    note_result(c, src, n >= 0);
    return n;
}

// A rate-limited feed is replaced at once (note_result), so the request is repeated right away on the feed that took over instead of
// leaving the radar without data for a whole refresh period.
int flights_fetch(double plat, double plon, int fetch_nm, double clat, double clon, int view_nm, const flight_cfg_t *c,
                  aircraft_t *out, int max)
{
    int n = fetch_once(plat, plon, fetch_nm, clat, clon, view_nm, c, out, max);
    if (n < 0 && s_last_code == HTTP_TOO_MANY && !c->source_strict) n = fetch_once(plat, plon, fetch_nm, clat, clon, view_nm, c, out, max);
    return n;
}
