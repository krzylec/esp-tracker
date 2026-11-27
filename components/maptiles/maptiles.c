// Satellite photo tiles for the radar background: public API, RAM tile cache and the prefetch ("load the map once").
//
// Files of the component: maptiles_store.c (flash cache of JPEGs), maptiles_fetch.c (download, JPEG decode, tile task),
// maptiles_render.c (projections, painters), this file. The map of the user's place is downloaded once: maptiles_follow_location()
// (run by the tile task every minute) starts a prefetch of all radar zoom levels when the place or the zoom presets changed.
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
#define STATS_LOCK_MS 200             // how long the status handler waits for the RAM cache (a painter holds it while it draws)
#define DECODE_LOG_EVERY 25          // one I line per this many decoded tiles (count, average and last decode time)

typedef struct { int z, x, y; uint8_t *g; uint32_t used; } ent_t;

SemaphoreHandle_t g_mt_mx;
QueueHandle_t g_mt_q;
volatile uint32_t g_mt_gen;
volatile int g_mt_bright = 150;       // map background brightness in percent (applied when painting: no re-download needed)
volatile bool g_mt_offline;
volatile int64_t g_mt_fail_until_us;
bool g_mt_ready;

static ent_t s_ent[MT_RAM_TILES];
static mt_req_t s_pending[MT_MAX_PENDING];
static int s_npending;
static mt_req_t s_absent[MAX_ABSENT];     // tiles known to be neither in RAM nor in flash (offline mode: they are not requested again)
static int s_nabsent, s_absent_next;
static uint32_t s_clock;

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
static volatile int s_dec_last_ms, s_dec_max_ms, s_dec_last_err;
static volatile uint32_t s_dec_ok, s_dec_fail;
static uint32_t s_dec_total_ms;           // written by the tile task only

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

static volatile uint32_t s_queue_drops;  // tile requests the queue had no room for (diagnostics)

const uint8_t *mt_tile_get(int z, int x, int y, bool *wait)
{
    *wait = false;
    const uint8_t *p = cache_find(z, x, y);
    if (p || !g_mt_ready || absent_has(z, x, y)) return p;
    *wait = true;
    if (!is_pending(z, x, y) && s_npending < MT_MAX_PENDING) {
        mt_req_t r = {z, x, y};
        s_pending[s_npending++] = r;
        if (xQueueSend(g_mt_q, &r, 0) != pdTRUE) {  // never queued: left in the pending list the tile would be lost until reboot
            s_npending--;
            s_queue_drops++;
        }
    }
    return NULL;
}

uint32_t maptiles_diag_queue_drops(void) { return s_queue_drops; }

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

// Called by the tile task after each decode attempt (jpeg_err 0 = ok). The decode time is the cost the radar waits for when a zoom
// level is shown for the first time after the tile left the RAM cache.
void mt_stats_note_decode(int ms, int jpeg_err)
{
    s_dec_last_err = jpeg_err;
    if (jpeg_err) {
        s_dec_fail++;
        return;
    }
    s_dec_last_ms = ms;
    if (ms > s_dec_max_ms) s_dec_max_ms = ms;
    s_dec_total_ms += (uint32_t)ms;
    if (++s_dec_ok % DECODE_LOG_EVERY == 0)
        ESP_LOGI(TAG, "%u tiles decoded: average %u ms, last %d ms, max %d ms, %u failed, internal free %u largest %u", (unsigned)s_dec_ok,
                 (unsigned)(s_dec_total_ms / s_dec_ok), ms, s_dec_max_ms, (unsigned)s_dec_fail,
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
}

void maptiles_set_brightness(int pct) { g_mt_bright = pct < 40 ? 40 : pct > 250 ? 250 : pct; }
uint32_t maptiles_generation(void) { return g_mt_gen; }

// ---------- start ----------
esp_err_t maptiles_start(void)
{
    esp_err_t err = mt_store_mount();
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "tile cache not mounted (%s): tiles will be fetched every time", esp_err_to_name(err));
    } else {
        mt_store_open();
    }
    g_mt_mx = xSemaphoreCreateMutex();
    g_mt_q = xQueueCreate(MT_MAX_PENDING + 1, sizeof(mt_req_t));  // + 1: the wake-up message must fit next to a full pending list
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

// What the downloaded map depends on: the zoom presets (the place is compared separately).
static uint32_t cfg_hash(const flight_cfg_t *c)
{
    uint32_t h = 2166136261u;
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
        mt_store_format();
        absent_clear();
        g_mt_gen++;
    }
    if (moved || !have || a.hash != s_pre_hash || s_pre_forced) s_retries = 0;
    const mt_anchor_t running = {.lat = s_pre_lat, .lon = s_pre_lon, .hash = s_pre_hash, .complete = 0};
    mt_store_anchor_save(&running);
    s_pre_t0_us = esp_timer_get_time();
    s_pre_started = true;
    ESP_LOGI(TAG, "prefetch start: %d tiles around %.4f,%.4f%s", (int)s_pre_n, s_pre_lat, s_pre_lon,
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
    bool failed = false, downloaded = false, unstored = false;
    if (!mt_store_has(&p)) {
        mt_fetch_res_t res;
        mt_fetch_tile(&p, netbuf, true, false, &res);  // stores the JPEG; decoding waits until the radar needs the tile
        if (res.st == MT_FETCH_RETRY) {  // back-off after a failure: try this tile again
            vTaskDelay(pdMS_TO_TICKS(200));
            return;
        }
        if (res.st == MT_FETCH_ABSENT) mt_stats_note_failure(0, ESP_ERR_NO_MEM);  // no download buffer
        failed = res.st == MT_FETCH_FAILED || res.st == MT_FETCH_ABSENT;
        downloaded = res.st == MT_FETCH_NET;
        unstored = downloaded && !res.stored;
        if (failed) vTaskDelay(pdMS_TO_TICKS(1500));  // network trouble: slow down
    }
    vTaskDelay(pdMS_TO_TICKS(30));
    if (run != s_pre_run) return;  // cancelled meanwhile (a new run replaced it)
    if (failed) { s_pre_failed++; s_pre_consec++; }
    else s_pre_consec = 0;
    if (unstored) {  // the JPEG did not reach the flash: no room left: stop instead of downloading tiles that cannot be stored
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
    if (a->hash != hash) return "zoom presets changed";
    if (dist_km(lat, lon, a->lat, a->lon) > MT_ANCHOR_KM) return "moved more than 20 km";
    if (!a->complete) return "previous prefetch incomplete";
    return NULL;
}

esp_err_t maptiles_follow_location(void)
{
    if (!g_mt_ready) return ESP_ERR_INVALID_STATE;
    flight_cfg_t c;
    flights_cfg_get(&c);
    // the photo is needed by TILES and BOTH, in either look (the saver only shows it with MAP_ALWAYS, but the cache serves both)
    if ((c.map_kind == MAPK_VECTOR && c.saver_map_kind == MAPK_VECTOR) || c.map_mode == MAP_OFF) return ESP_OK;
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
    out->tiles_ram = -1;  // unknown when the painter holds the cache for a long time
    if (g_mt_mx && xSemaphoreTake(g_mt_mx, pdMS_TO_TICKS(STATS_LOCK_MS)) == pdTRUE) {
        out->tiles_ram = 0;
        for (int i = 0; i < MT_RAM_TILES; i++)
            if (s_ent[i].g) out->tiles_ram++;
        xSemaphoreGive(g_mt_mx);
    }
    out->decode_ok = s_dec_ok;
    out->decode_failures = s_dec_fail;
    out->decode_last_ms = s_dec_last_ms;
    out->decode_max_ms = s_dec_max_ms;
    out->decode_avg_ms = s_dec_ok ? (int)(s_dec_total_ms / s_dec_ok) : 0;
    out->decode_last_err = s_dec_last_err;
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
