// Map tiles for the radar background: public API, tile source state, RAM tile cache and the prefetch ("load the map once").
//
// Files of the component: maptiles_store.c (flash cache), maptiles_fetch.c (download, decode, tile task), maptiles_render.c
// (projections, painters), this file. The map of the user's place is downloaded once: maptiles_follow_location() (run by the
// tile task every minute) starts a prefetch of all radar zoom levels when the place, the tile source or the zoom presets changed.
// After a prefetch completed, tiles are only read from flash and never requested from the network (offline mode); a user "Download
// the map" always starts a fresh run. Until the first completed prefetch, tiles are also fetched on demand for the visible area.
#include <math.h>
#include <stdio.h>
#include <string.h>
#include "maptiles.h"
#include "maptiles_internal.h"
#include "gps.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/task.h"
#include "flights.h"

static const char *TAG = "maptiles";

#define SCREEN_PX 466                 // radar canvas size the prefetch area is computed for
#define MAX_ABSENT 32
#define MAX_CONSEC_FAIL 5             // a prefetch gives up after this many failed tiles in a row (network down)
#define MAX_RETRIES 3                 // runs that ended with failed tiles before the missing tiles are given up
#define OSM_URL "https://tile.openstreetmap.org/{z}/{x}/{y}.png"
#define ESRI_URL "https://server.arcgisonline.com/ArcGIS/rest/services/"
// Tile sources (map_style in the flights config). Esri tiles carry no labels (the radar draws city names itself), need no key and
// are JPEG; zoom 16 is the deepest level they have. A non-empty custom URL (map_url) overrides the style.
static const char *const STYLE_URL[MAPSTYLE_COUNT] = {
    [MAPSTYLE_ESRI_DARK] = ESRI_URL "Canvas/World_Dark_Gray_Base/MapServer/tile/{z}/{y}/{x}",
    [MAPSTYLE_ESRI_LIGHT] = ESRI_URL "Canvas/World_Light_Gray_Base/MapServer/tile/{z}/{y}/{x}",
    [MAPSTYLE_OSM] = OSM_URL,
    [MAPSTYLE_ESRI_IMAGERY] = ESRI_URL "World_Imagery/MapServer/tile/{z}/{y}/{x}",
    [MAPSTYLE_PHOTO_GRAY] = ESRI_URL "World_Imagery/MapServer/tile/{z}/{y}/{x}",  // same tiles, stored as gray (maptiles_fetch.c)
};

typedef struct { int z, x, y; uint8_t *g; uint32_t used; } ent_t;

SemaphoreHandle_t g_mt_mx;
QueueHandle_t g_mt_q;
volatile uint32_t g_mt_gen;
volatile int g_mt_bright = 150;       // map background brightness in percent (applied when painting: no re-download needed)
volatile bool g_mt_offline;
volatile bool g_mt_sig_wipe;
volatile int64_t g_mt_fail_until_us;
bool g_mt_ready;

static ent_t s_ent[MT_RAM_TILES];
static mt_req_t s_pending[MT_MAX_PENDING];
static int s_npending;
static mt_req_t s_absent[MAX_ABSENT];     // tiles known to be neither in RAM nor in flash (offline mode: they are not requested again)
static int s_nabsent, s_absent_next;
static uint32_t s_clock;
static char s_tmpl[128] = "";             // custom URL template (empty = use the style's)
static int s_style;                       // MAPSTYLE_*

// prefetch state: the list is written by a caller while idle, then worked off by the tile task
static mt_req_t s_pre[MT_PREFETCH_MAX];
static volatile int s_pre_n, s_pre_done;
static volatile uint32_t s_pre_run;       // changes when a run starts or is cancelled
static double s_pre_lat, s_pre_lon;
static uint32_t s_pre_hash;
static bool s_pre_started, s_pre_forced;
static int s_pre_failed, s_pre_consec, s_retries;
static int64_t s_pre_t0_us;
// last follow decision "no tiles at this place" (polar latitudes): do not retry every minute
static bool s_empty_valid;
static double s_empty_lat, s_empty_lon;
static uint32_t s_empty_hash;
// diagnostics
static volatile int s_last_http, s_last_err;
static volatile uint32_t s_last_run_s;

// ---------- tile source ----------
static bool style_ok(int s) { return s >= MAPSTYLE_ESRI_DARK && s < MAPSTYLE_COUNT; }
char mt_cur_sig(void) { return s_tmpl[0] ? 'c' : (char)('0' + s_style); }
bool mt_cur_color(void) { return !s_tmpl[0] && s_style == MAPSTYLE_ESRI_IMAGERY; }
bool mt_cur_photo_gray(void) { return !s_tmpl[0] && s_style == MAPSTYLE_PHOTO_GRAY; }
// light sources (and unknown custom ones) are inverted into the night look; the dark gray source already is dark
bool mt_cur_invert(void) { return s_tmpl[0] || s_style == MAPSTYLE_ESRI_LIGHT || s_style == MAPSTYLE_OSM; }
int mt_zmax(void) { return (s_tmpl[0] || s_style == MAPSTYLE_OSM) ? 17 : 16; }  // Esri tiles stop at zoom 16 (imagery has 17, kept equal)

void mt_build_url(char *out, size_t n, const mt_req_t *r)
{
    const char *t = s_tmpl[0] ? s_tmpl : STYLE_URL[style_ok(s_style) ? s_style : MAPSTYLE_ESRI_DARK];
    size_t o = 0;
    while (*t && o + 12 < n) {
        if (!strncmp(t, "{z}", 3)) { o += snprintf(out + o, n - o, "%d", r->z); t += 3; }
        else if (!strncmp(t, "{x}", 3)) { o += snprintf(out + o, n - o, "%d", r->x); t += 3; }
        else if (!strncmp(t, "{y}", 3)) { o += snprintf(out + o, n - o, "%d", r->y); t += 3; }
        else out[o++] = *t++;
    }
    out[o] = 0;
}

// ---------- RAM cache (call with g_mt_mx held, except the mt_* functions that take it themselves) ----------
static const uint8_t *cache_find(int z, int x, int y)
{
    for (int i = 0; i < MT_RAM_TILES; i++)
        if (s_ent[i].g && s_ent[i].z == z && s_ent[i].x == x && s_ent[i].y == y) {
            s_ent[i].used = ++s_clock;
            return s_ent[i].g;
        }
    return NULL;
}

static bool is_pending(int z, int x, int y)
{
    for (int i = 0; i < s_npending; i++)
        if (s_pending[i].z == z && s_pending[i].x == x && s_pending[i].y == y) return true;
    return false;
}

static bool absent_has(int z, int x, int y)
{
    for (int i = 0; i < s_nabsent; i++)
        if (s_absent[i].z == z && s_absent[i].x == x && s_absent[i].y == y) return true;
    return false;
}

static void absent_clear_locked(void) { s_nabsent = s_absent_next = 0; }

void mt_absent_add(const mt_req_t *r)
{
    xSemaphoreTake(g_mt_mx, portMAX_DELAY);
    s_absent[s_absent_next] = *r;
    s_absent_next = (s_absent_next + 1) % MAX_ABSENT;
    if (s_nabsent < MAX_ABSENT) s_nabsent++;
    xSemaphoreGive(g_mt_mx);
}

static void absent_clear(void)
{
    xSemaphoreTake(g_mt_mx, portMAX_DELAY);
    absent_clear_locked();
    xSemaphoreGive(g_mt_mx);
}

const uint8_t *mt_tile_get(int z, int x, int y, bool *wait)
{
    *wait = false;
    const uint8_t *p = cache_find(z, x, y);
    if (p || !g_mt_ready || absent_has(z, x, y)) return p;
    *wait = true;
    if (!is_pending(z, x, y) && s_npending < MT_MAX_PENDING) {
        mt_req_t r = {z, x, y};
        s_pending[s_npending++] = r;
        xQueueSend(g_mt_q, &r, 0);
    }
    return NULL;
}

void mt_pending_remove(const mt_req_t *r)
{
    xSemaphoreTake(g_mt_mx, portMAX_DELAY);
    for (int i = 0; i < s_npending; i++)
        if (s_pending[i].z == r->z && s_pending[i].x == r->x && s_pending[i].y == r->y) {
            s_pending[i] = s_pending[--s_npending];
            break;
        }
    xSemaphoreGive(g_mt_mx);
}

void mt_cache_insert(const mt_req_t *r, uint8_t *g)
{
    xSemaphoreTake(g_mt_mx, portMAX_DELAY);
    int slot = -1;
    uint32_t oldest = UINT32_MAX;
    for (int i = 0; i < MT_RAM_TILES; i++) {
        if (!s_ent[i].g) { slot = i; break; }
        if (s_ent[i].used < oldest) { oldest = s_ent[i].used; slot = i; }
    }
    heap_caps_free(s_ent[slot].g);  // evicts the least recently used tile when the cache is full
    s_ent[slot] = (ent_t){r->z, r->x, r->y, g, ++s_clock};
    xSemaphoreGive(g_mt_mx);
    g_mt_gen++;
}

void mt_stats_note_failure(int http, esp_err_t err)
{
    s_last_http = http;
    s_last_err = (int)err;
}

// ---------- tile source changes ----------
// Another tile source makes the cached tiles (different look, different server) useless: drop the RAM tiles at once and let the
// tile task wipe the flash cache. Called by the setters below, from any thread.
static void source_changed_check(void)
{
    if (!g_mt_ready || mt_cur_sig() == mt_store_sig() || g_mt_sig_wipe) return;
    xSemaphoreTake(g_mt_mx, portMAX_DELAY);
    for (int i = 0; i < MT_RAM_TILES; i++) {
        heap_caps_free(s_ent[i].g);
        s_ent[i] = (ent_t){0};
    }
    absent_clear_locked();
    xSemaphoreGive(g_mt_mx);
    s_pre_run++;                 // a running prefetch would fetch the old source's tiles
    s_pre_done = s_pre_n;
    g_mt_offline = false;
    g_mt_sig_wipe = true;
    mt_req_t wake = {-1, 0, 0};
    xQueueSend(g_mt_q, &wake, 0);
    g_mt_gen++;
}

void mt_handle_wipe(void)
{
    if (!g_mt_sig_wipe) return;
    ESP_LOGI(TAG, "tile source changed: clearing the tile cache (the follow check downloads the map again)");
    mt_store_format(mt_cur_sig());
    absent_clear();
    g_mt_sig_wipe = false;
    g_mt_gen++;
}

void maptiles_set_url(const char *tmpl)
{
    char t[sizeof(s_tmpl)];
    strlcpy(t, tmpl ? tmpl : "", sizeof(t));  // empty: the style's own server
    if (strcmp(t, s_tmpl)) {
        strlcpy(s_tmpl, t, sizeof(s_tmpl));
        g_mt_fail_until_us = 0;
        source_changed_check();
    }
}

void maptiles_set_style(int style)
{
    if (!style_ok(style)) style = MAPSTYLE_ESRI_DARK;
    if (style != s_style) {
        s_style = style;
        g_mt_fail_until_us = 0;
        source_changed_check();
    }
}

void maptiles_set_brightness(int pct) { g_mt_bright = pct < 40 ? 40 : pct > 250 ? 250 : pct; }
uint32_t maptiles_generation(void) { return g_mt_gen; }

// ---------- start ----------
static void apply_cfg(void)
{
    flight_cfg_t c;
    flights_cfg_get(&c);
    s_style = style_ok(c.map_style) ? c.map_style : MAPSTYLE_ESRI_DARK;
    strlcpy(s_tmpl, c.map_url, sizeof(s_tmpl));
}

esp_err_t maptiles_start(void)
{
    esp_err_t err = mt_store_mount();
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "tile cache not mounted (%s): tiles will be fetched every time", esp_err_to_name(err));
    } else {
        apply_cfg();  // the tile source (style / custom URL) comes from the flights config, which is loaded before this runs
        mt_store_open(mt_cur_sig());
    }
    g_mt_mx = xSemaphoreCreateMutex();
    g_mt_q = xQueueCreate(MT_MAX_PENDING, sizeof(mt_req_t));
    if (!g_mt_mx || !g_mt_q) {
        ESP_LOGE(TAG, "no memory for the tile queue");
        return ESP_ERR_NO_MEM;
    }
    err = mt_fetch_start();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "tile task not started (%s)", esp_err_to_name(err));
        return err;
    }
    g_mt_ready = true;
    return ESP_OK;
}

// ---------- prefetch ----------
static double dist_km(double lat1, double lon1, double lat2, double lon2)
{
    double dlon = lon1 - lon2;
    if (dlon > 180.0) dlon -= 360.0;
    if (dlon < -180.0) dlon += 360.0;
    const double dy = (lat1 - lat2) * 111.0, dx = dlon * 111.0 * cos(lat1 * M_PI / 180.0);
    return sqrt(dx * dx + dy * dy);
}

static uint32_t fnv(uint32_t h, const void *p, size_t n)
{
    const uint8_t *b = p;
    while (n--) {
        h ^= *b++;
        h *= 16777619u;
    }
    return h;
}

static int zoom_count(const flight_cfg_t *c)
{
    return c->zoom_n < 1 ? 1 : c->zoom_n > FLIGHT_ZOOM_MAX_N ? FLIGHT_ZOOM_MAX_N : c->zoom_n;
}

// What the downloaded map depends on: the tile source and the zoom presets (the place is compared separately).
static uint32_t cfg_hash(const flight_cfg_t *c)
{
    uint32_t h = 2166136261u;
    const uint8_t style = c->map_url[0] ? 0xFF : (uint8_t)(style_ok(c->map_style) ? c->map_style : MAPSTYLE_ESRI_DARK);
    h = fnv(h, &style, 1);
    h = fnv(h, c->map_url, strnlen(c->map_url, sizeof(c->map_url)));
    const int n = zoom_count(c);
    for (int i = 0; i < n; i++) h = fnv(h, &c->zoom_nm[i], sizeof(c->zoom_nm[i]));
    return h;
}

// The user's zoom presets as prefetch radii, most useful first: the middle preset, then alternating just above and below it. The
// tile cap (MT_PREFETCH_MAX) cuts the last, least used ones. Returns the count.
static int radii_from_cfg(const flight_cfg_t *c, int out[FLIGHT_ZOOM_MAX_N])
{
    const int n = zoom_count(c), mid = n / 2;
    int cnt = 0;
    for (int k = 0; k < 2 * n && cnt < n; k++) {
        const int i = mid + ((k & 1) ? (k + 1) / 2 : -(k / 2));
        if (i < 0 || i >= n || c->zoom_nm[i] < 1 || c->zoom_nm[i] > FLIGHT_ZOOM_NM_MAX) continue;
        out[cnt++] = c->zoom_nm[i];
    }
    return cnt;
}

bool mt_prefetch_active(void) { return s_pre_done < s_pre_n; }

// Queues a prefetch for the given radii. *n_out gets the tile count. Tiles already stored are skipped when it runs.
static esp_err_t prefetch_start(double lat, double lon, const int *radii_nm, int n_radii, int radius_px, int screen_px, bool forced, int *n_out)
{
    if (!g_mt_ready) return ESP_ERR_INVALID_STATE;
    if (!radii_nm || n_radii <= 0 || radius_px <= 0 || screen_px <= 0 || fabs(lat) > 90.0 || fabs(lon) > 180.0) return ESP_ERR_INVALID_ARG;
    mt_req_t list[MT_PREFETCH_MAX];
    int n = 0;
    for (int i = 0; i < n_radii; i++) n = mt_collect_tiles(lat, lon, radius_px, screen_px, radii_nm[i], list, n, MT_PREFETCH_MAX);
    flight_cfg_t c;
    flights_cfg_get(&c);
    const uint32_t hash = cfg_hash(&c);
    xSemaphoreTake(g_mt_mx, portMAX_DELAY);
    if (mt_prefetch_active()) {  // still busy with the previous one
        xSemaphoreGive(g_mt_mx);
        return ESP_ERR_INVALID_STATE;
    }
    s_pre_n = 0;  // idle while the list is replaced
    s_pre_done = 0;
    memcpy(s_pre, list, (size_t)n * sizeof(list[0]));
    s_pre_lat = lat;
    s_pre_lon = lon;
    s_pre_hash = hash;
    s_pre_forced = forced;
    s_pre_started = false;
    s_pre_failed = s_pre_consec = 0;
    s_pre_run++;
    if (n) {
        absent_clear_locked();
        g_mt_offline = false;  // tiles may be requested from the network again until this run completes
    }
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    s_pre_n = n;
    xSemaphoreGive(g_mt_mx);
    if (n_out) *n_out = n;
    if (n) {
        mt_req_t wake = {-1, 0, 0};
        xQueueSend(g_mt_q, &wake, 0);  // wakes the task (ignored by it)
    }
    return ESP_OK;
}

esp_err_t maptiles_prefetch(double lat, double lon, int radius_px, int screen_px, const int *radii_nm, int n_radii)
{
    return prefetch_start(lat, lon, radii_nm, n_radii, radius_px, screen_px, true, NULL);
}

esp_err_t maptiles_prefetch_here(int *total)
{
    flight_cfg_t c;
    flights_cfg_get(&c);
    maptiles_set_url(c.map_url);  // make sure the tile source follows the saved config even when the radar was never opened
    maptiles_set_style(c.map_style);
    double lat, lon;
    const char *src;
    location_get(&lat, &lon, &src);
    int radii[FLIGHT_ZOOM_MAX_N];
    const int nr = radii_from_cfg(&c, radii);
    esp_err_t r = prefetch_start(lat, lon, radii, nr, MAPTILES_RADAR_RADIUS_PX, SCREEN_PX, true, NULL);
    int done = 0, t = 0;
    maptiles_prefetch_status(&done, &t);
    if (total) *total = t;
    return r;
}

void maptiles_prefetch_status(int *done, int *total)
{
    if (done) *done = s_pre_done;
    if (total) *total = s_pre_n;
}

// Tile task, first step of a run: a new place starts with a clean cache; the anchor is stored as "running" so that an interrupted
// run (reboot) is picked up again by the follow check.
static void prefetch_begin_run(void)
{
    mt_anchor_t a;
    const bool have = mt_store_anchor_get(&a);
    const bool moved = have && dist_km(s_pre_lat, s_pre_lon, a.lat, a.lon) > MT_ANCHOR_KM;
    if (moved || (!have && mt_store_tile_count() > 0)) {  // tiles of another place (or of an unknown one) would only fill the flash
        ESP_LOGI(TAG, "%s: clearing the tile cache", moved ? "new location" : "no anchor for the stored tiles");
        mt_store_format(mt_cur_sig());
        absent_clear();
        g_mt_gen++;
    }
    if (moved || !have || a.hash != s_pre_hash || s_pre_forced) s_retries = 0;
    const mt_anchor_t running = {.lat = s_pre_lat, .lon = s_pre_lon, .hash = s_pre_hash, .complete = 0};
    mt_store_anchor_save(&running);
    s_pre_t0_us = esp_timer_get_time();
    s_pre_started = true;
    ESP_LOGI(TAG, "prefetch start: %d tiles around %.4f,%.4f, source %c%s", (int)s_pre_n, s_pre_lat, s_pre_lon, mt_cur_sig(),
             s_pre_forced ? " (user request)" : "");
}

static void prefetch_end(bool complete, const char *why, int processed)
{
    const int total = s_pre_n, failed = s_pre_failed;
    const int64_t ms = (esp_timer_get_time() - s_pre_t0_us) / 1000;
    const mt_anchor_t a = {.lat = s_pre_lat, .lon = s_pre_lon, .hash = s_pre_hash, .complete = complete ? 1 : 0};
    mt_store_anchor_save(&a);
    s_last_run_s = (uint32_t)(esp_timer_get_time() / 1000000);
    ESP_LOGI(TAG, "prefetch end: %d of %d tiles ok, %d failed, %lld ms, %s, %s", processed - failed, total, failed, (long long)ms, why,
             complete ? "map complete" : "incomplete");
    if (complete && failed) ESP_LOGW(TAG, "prefetch gave up on %d tile(s) after %d runs", failed, s_retries);
    mt_client_close("prefetch end");
    if (complete) g_mt_offline = true;  // from now on tiles are read from flash only
    s_pre_done = total;                 // last: the run is idle from here on
}

// Tile task: one tile of the prefetch list. Prefetched tiles only go to flash; the radar loads them when it needs them.
void mt_prefetch_step(uint8_t *netbuf)
{
    const uint32_t run = s_pre_run;
    if (!s_pre_started) prefetch_begin_run();
    const int idx = s_pre_done;
    if (idx >= s_pre_n) return;
    const mt_req_t p = s_pre[idx];
    bool failed = false, downloaded = false;
    if (!mt_store_has(&p)) {
        mt_fetch_res_t res;
        heap_caps_free(mt_fetch_tile(&p, netbuf, true, &res));
        if (res.st == MT_FETCH_RETRY) {  // back-off after a failure, or a wipe is pending: try this tile again
            vTaskDelay(pdMS_TO_TICKS(200));
            return;
        }
        if (res.st == MT_FETCH_ABSENT) mt_stats_note_failure(0, ESP_ERR_NO_MEM);  // no download buffer
        failed = res.st == MT_FETCH_FAILED || res.st == MT_FETCH_ABSENT;
        downloaded = res.st == MT_FETCH_NET;
        if (failed) vTaskDelay(pdMS_TO_TICKS(1500));  // network trouble: slow down
    }
    vTaskDelay(pdMS_TO_TICKS(30));
    if (run != s_pre_run) return;  // cancelled meanwhile (tile source changed)
    if (failed) { s_pre_failed++; s_pre_consec++; }
    else s_pre_consec = 0;
    if (downloaded && mt_store_full()) {  // no room left: stop instead of downloading tiles that cannot be stored
        ESP_LOGW(TAG, "prefetch stopped: flash cache full after %d of %d tiles", idx + 1, (int)s_pre_n);
        s_retries++;  // like a network failure: a later run tries again (the flash may only be fragmented), a few times, then the map counts as done
        prefetch_end(s_retries >= MAX_RETRIES, "flash cache full", idx + 1);
    } else if (s_pre_consec >= MAX_CONSEC_FAIL) {
        prefetch_end(false, "network or server unavailable", idx + 1);
    } else if (idx + 1 >= s_pre_n) {
        bool complete = true;
        if (s_pre_failed) {  // retry the missing tiles in a later run, a few times
            s_retries++;
            complete = s_retries >= MAX_RETRIES;
        }
        prefetch_end(complete, "all tiles processed", idx + 1);
    } else {
        s_pre_done = idx + 1;
    }
}

// ---------- follow the location ----------
static const char *follow_reason(const mt_anchor_t *a, uint32_t hash, double lat, double lon)
{
    if (!a) return "no anchor (cache empty or from an older version)";
    if (a->hash != hash) return "tile source or zoom presets changed";
    if (dist_km(lat, lon, a->lat, a->lon) > MT_ANCHOR_KM) return "moved more than 20 km";
    if (!a->complete) return "previous prefetch incomplete";
    return NULL;
}

esp_err_t maptiles_follow_location(void)
{
    if (!g_mt_ready) return ESP_ERR_INVALID_STATE;
    flight_cfg_t c;
    flights_cfg_get(&c);
    if (c.map_kind == MAPK_VECTOR || c.map_mode == MAP_OFF) return ESP_OK;
    maptiles_set_url(c.map_url);
    maptiles_set_style(c.map_style);
    if (mt_prefetch_active()) return ESP_OK;
    double lat, lon;
    const char *src;
    location_get(&lat, &lon, &src);
    if (lat == 0.0 && lon == 0.0) return ESP_OK;  // no location yet
    const uint32_t hash = cfg_hash(&c);
    if (s_empty_valid && s_empty_hash == hash && dist_km(lat, lon, s_empty_lat, s_empty_lon) <= MT_ANCHOR_KM) return ESP_OK;
    mt_anchor_t a;
    const bool have = mt_store_anchor_get(&a);
    const char *why = follow_reason(have ? &a : NULL, hash, lat, lon);
    if (!why) {
        if (!g_mt_offline) {
            g_mt_offline = true;
            ESP_LOGI(TAG, "map is complete for %.4f,%.4f: tiles are read from flash only", lat, lon);
        }
        return ESP_OK;
    }
    g_mt_offline = false;
    ESP_LOGI(TAG, "follow: starting a prefetch at %.4f,%.4f (%s)", lat, lon, why);
    int radii[FLIGHT_ZOOM_MAX_N];
    const int nr = radii_from_cfg(&c, radii);
    int n = 0;
    const esp_err_t err = prefetch_start(lat, lon, radii, nr, MAPTILES_RADAR_RADIUS_PX, SCREEN_PX, false, &n);
    if (err == ESP_OK && n == 0) {
        s_empty_valid = true;
        s_empty_lat = lat;
        s_empty_lon = lon;
        s_empty_hash = hash;
        ESP_LOGW(TAG, "follow: no tiles for %.4f,%.4f (outside the map), not retrying here", lat, lon);
    } else if (err != ESP_OK) {
        ESP_LOGW(TAG, "follow: prefetch not started (%s)", esp_err_to_name(err));
    }
    return err;
}

// ---------- diagnostics ----------
void maptiles_get_stats(maptiles_stats_t *out)
{
    if (!out) return;
    memset(out, 0, sizeof(*out));
    out->style = s_tmpl[0] ? -1 : s_style;
    mt_anchor_t a;
    if (mt_store_anchor_get(&a)) {
        out->anchor_lat = a.lat;
        out->anchor_lon = a.lon;
        out->complete = a.complete != 0;
    }
    const int failed = s_pre_failed, n = s_pre_n, done = s_pre_done;
    out->tiles_total = n;
    out->tiles_done = done - failed > 0 ? done - failed : 0;
    out->tiles_failed = failed;
    out->last_http = s_last_http;
    out->last_err = s_last_err;
    out->last_run_s = s_last_run_s;
    out->flash_free_bytes = mt_store_free_bytes();
    mt_store_diag(&out->write_failures, &out->gc_err, &out->gc_wipe_ms);
    out->flash_tiles = mt_store_tile_count();
    out->offline_only = g_mt_offline;
}
