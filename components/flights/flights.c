#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include <math.h>
#include <stdarg.h>
#include <ctype.h>
#include <stddef.h>
#include "flights.h"
#include "flights_internal.h"
#include "flights_map_cfg.h"
#include "settings.h"
#include "vectormap.h"
#include "gps.h"
#include "wifi_mgr.h"
#include "timesync.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"
#include "cJSON.h"
#include "nvs.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"

static const char *TAG = "flights";

#define CFG_VERSION 1
#define TRAIL_SPARES 20  // trails kept beyond the shown aircraft, so one that drops out of the list and returns keeps its track
#define MAX_TRAILS (FLIGHTS_MAX + TRAIL_SPARES)

static SemaphoreHandle_t s_mx;
static flights_snapshot_t *s_snap;  // PSRAM: 100 aircraft are ~17 KB and internal RAM is scarce
static flight_cfg_t s_cfg;
static int64_t s_last_ok_us;
static TaskHandle_t s_task;
static volatile int s_view_nm;  // radius the radar shows (0 = radar closed): above FLIGHTS_FETCH_MAX_NM the view is sampled (wide.c)
static volatile bool s_paused;  // flights_set_paused: no fetches
static volatile bool s_refresh_req;  // flights_refresh_now was called (told apart from a route lookup request, see wait_next_cycle)
#define PAUSE_CHECK_MS 1000

// cJSON allocates many small nodes: keep them out of scarce internal RAM
static void *psram_malloc(size_t n)
{
    void *p = heap_caps_malloc(n, MALLOC_CAP_SPIRAM);
    return p;  // no internal RAM fallback: a failed parse of a big reply must not drain the scarce heap
}

// Failure history: the snapshot status is overwritten by the next good fetch, so "No data" episodes would leave no trace.
static flights_fail_stats_t s_fail;

static uint32_t uptime_s(void) { return (uint32_t)(esp_timer_get_time() / 1000000); }

void flights_set_status(bool ok, const char *fmt, ...)
{
    if (!s_mx || !s_snap) return;
    va_list ap;
    va_start(ap, fmt);
    xSemaphoreTake(s_mx, portMAX_DELAY);
    s_snap->ok = ok;
    vsnprintf(s_snap->status, sizeof(s_snap->status), fmt, ap);
    if (ok) {
        s_fail.last_ok_s = uptime_s();
    } else {
        s_fail.fails++;
        s_fail.last_fail_s = uptime_s();
        strlcpy(s_fail.last_reason, s_snap->status, sizeof(s_fail.last_reason));
        strlcpy(s_fail.last_source, flights_source_name(flights_source_in_use()), sizeof(s_fail.last_source));
    }
    xSemaphoreGive(s_mx);
    va_end(ap);
}

void flights_fail_stats(flights_fail_stats_t *out)
{
    if (!s_mx) { memset(out, 0, sizeof(*out)); return; }
    xSemaphoreTake(s_mx, portMAX_DELAY);
    *out = s_fail;
    xSemaphoreGive(s_mx);
}

// ---------- configuration ----------
// The saver_* look values start as a copy of the awake ones: that is what the screensaver used before it had its own.
static void cfg_copy_look_to_saver(flight_cfg_t *c)
{
    c->saver_rings = c->rings;
    c->saver_labels = c->labels;
    c->saver_icon_size = c->icon_size;
    c->saver_trails = c->trails;
    c->saver_sweep_style = c->sweep_style;
    c->saver_sweep_s = c->sweep_s;
    c->saver_theme = c->theme;
    c->saver_line_bright = c->line_bright;
    c->saver_line_width = c->line_width;
}

static void cfg_zoom_defaults(flight_cfg_t *c);

// A calm, uncluttered first look (few labels and rings, short trails, simple map, cyan rain tint), taken from the owner's reference
// board. Applied last so it wins over the generic defaults above; only look values, never location, feed or hardware settings.
#define REF_MAP_LAYERS (VM_L_COAST | VM_L_BORDER | VM_L_ADMIN | VM_L_RIVER | VM_L_LAKE)
#define REF_SAVER_MAP_LAYERS (VM_L_COAST | VM_L_BORDER | VM_L_RIVER)
#define REF_THEME 0  // Classic, the default theme (index into the theme table)
#define REF_WX_RGB {0x30, 0xC0, 0xFF}

static void cfg_reference_look(flight_cfg_t *c)
{
    c->hide_ground = 1;
    c->max_aircraft = 100;
    c->rings = 1;
    c->labels = LABEL_NONE;
    c->label_count = 0;
    c->trails = 3;
    c->sweep_s = 35;
    c->radar_items = RADAR_I_AIRCRAFT | RADAR_I_LABELS | RADAR_I_TRAILS | RADAR_I_SWEEP;
    c->theme = REF_THEME;
    c->map_layers = REF_MAP_LAYERS;
    c->map_saver = 1;
    c->saver_airports = 0;
    c->wx_mode = WX_AWAKE_SAVER;
    c->wx_color_mode = WX_COLOR_CUSTOM;
    memcpy(c->wx_color_rgb, (const uint8_t[3])REF_WX_RGB, sizeof(c->wx_color_rgb));
    c->saver_wx_opacity = 50;
    c->auto_zoom_count = 30;
    cfg_copy_look_to_saver(c);  // the saver follows the awake look, then gets its own dimmer map below
    c->saver_map_layers = REF_SAVER_MAP_LAYERS;
    c->saver_trails = 3;
    c->map_preset = MAP_PRESET_CUSTOM;  // the reference brightness values sit between the fixed presets
    c->saver_map_preset = MAP_PRESET_CUSTOM;
    c->map_bright = 150;
    c->line_bright = 80;
    c->saver_map_bright = 150;
    c->saver_line_bright = 60;
    c->saver_line_width = 1;
}

void flights_cfg_defaults(flight_cfg_t *c)
{
    memset(c, 0, sizeof(*c));
    c->version = CFG_VERSION;
    c->unit_alt = UNIT_ALT_FL;
    c->unit_spd = UNIT_SPD_KT;
    c->unit_dist = UNIT_DIST_NM;
    c->hide_ground = 0;
    c->hide_vehicles = 1;
    c->only_moving = 0;
    c->max_aircraft = 60;
    c->alt_min_ft = 0;
    c->alt_max_ft = 0;
    c->rings = 3;
    c->labels = LABEL_CALLSIGN;
    c->label_count = 6;
    c->icon_size = 2;
    c->color_mode = COLOR_ALT;
    c->trails = FLIGHT_TRAIL_DEF;
    c->smooth = FLIGHT_SMOOTH_NORMAL;
    c->sweep = 1;
    c->sweep_s = 30;
    c->alert_nm = 0;
    c->source = SRC_ADSBLOL;
    flights_cfg_map_defaults(c);
    c->sweep_style = SWEEP_SMOOTH;
    c->radar_items = RADAR_I_ALL & ~RADAR_I_TRAILS;  // trails are off until switched on
    c->demo_count = FLIGHT_DEMO_DEF;
    cfg_zoom_defaults(c);
    c->radar_detail = SAVER_DETAIL_DEF;
    c->detail_open = DETAIL_OPEN_LONG;
    cfg_copy_look_to_saver(c);
    flights_cfg_saver_map_defaults(c);
    memset(c->layer_bright, FLIGHT_LAYER_BRIGHT_DEFAULT, sizeof(c->layer_bright));
    memset(c->saver_layer_bright, FLIGHT_LAYER_BRIGHT_DEFAULT, sizeof(c->saver_layer_bright));
    cfg_reference_look(c);
}

static const uint16_t ZOOM_DEFAULT_NM[FLIGHT_ZOOM_MAX_N] = {50, 70, 100, 250, 400};  // calm default: a close view first, the wide ones one swipe away

static void cfg_zoom_defaults(flight_cfg_t *c)
{
    c->zoom_n = FLIGHT_ZOOM_MAX_N;
    c->auto_zoom = 0;
    c->auto_zoom_count = FLIGHT_AUTO_COUNT_DEF;
    c->zoom_rsv = 0;
    memcpy(c->zoom_nm, ZOOM_DEFAULT_NM, sizeof(c->zoom_nm));
}

// the presets must be usable by the slider: 2..5 of them, strictly ascending, in range; anything else (also the zeros of an older blob) means the defaults
static void cfg_sanitize_zoom(flight_cfg_t *c)
{
    bool ok = c->zoom_n >= FLIGHT_ZOOM_MIN_N && c->zoom_n <= FLIGHT_ZOOM_MAX_N;
    for (int i = 0; ok && i < c->zoom_n; i++)
        ok = c->zoom_nm[i] >= 1 && c->zoom_nm[i] <= FLIGHT_ZOOM_NM_MAX && (i == 0 || c->zoom_nm[i] > c->zoom_nm[i - 1]);
    if (!ok) { const uint8_t keep = c->auto_zoom; cfg_zoom_defaults(c); c->auto_zoom = !!keep; }
    for (int i = c->zoom_n; i < FLIGHT_ZOOM_MAX_N; i++) c->zoom_nm[i] = 0;  // unused slots stay empty so the blob is stable
    c->auto_zoom = !!c->auto_zoom;
    if (c->auto_zoom_count < FLIGHT_AUTO_COUNT_MIN || c->auto_zoom_count > FLIGHT_AUTO_COUNT_MAX) c->auto_zoom_count = FLIGHT_AUTO_COUNT_DEF;
    c->zoom_rsv = 0;
}

static void cfg_sanitize(flight_cfg_t *c)
{
    c->version = CFG_VERSION;
    if (c->alt_min_ft && c->alt_max_ft && c->alt_min_ft > c->alt_max_ft) {  // 0 = no limit: only a real window can be inverted
        const uint16_t t = c->alt_min_ft;
        c->alt_min_ft = c->alt_max_ft;
        c->alt_max_ft = t;
    }
    if (c->unit_alt > UNIT_ALT_M) c->unit_alt = UNIT_ALT_FL;
    if (c->unit_spd > UNIT_SPD_MPH) c->unit_spd = UNIT_SPD_KT;
    if (c->unit_dist > UNIT_DIST_MI) c->unit_dist = UNIT_DIST_NM;
    c->hide_ground = !!c->hide_ground;
    c->hide_vehicles = !!c->hide_vehicles;
    c->only_moving = !!c->only_moving;
    c->callsign_only = !!c->callsign_only;
    if (c->max_aircraft < 5) c->max_aircraft = 5;
    if (c->max_aircraft > FLIGHTS_MAX) c->max_aircraft = FLIGHTS_MAX;
    c->callsigns[sizeof(c->callsigns) - 1] = 0;
    for (char *p = c->callsigns; *p; p++) *p = (char)toupper((unsigned char)*p);
    if (c->rings < 1) c->rings = 1;
    if (c->rings > 4) c->rings = 4;
    if (c->labels > LABEL_CALLSIGN_ALT) c->labels = LABEL_CALLSIGN;
    if (c->label_count > 20) c->label_count = 20;
    if (c->icon_size < 1 || c->icon_size > 3) c->icon_size = 2;
    if (c->color_mode > COLOR_SINGLE) c->color_mode = COLOR_ALT;
    if (c->trails == 0) {  // older configs: 0 meant "no trails"; now the length is separate from the on/off switch
        c->trails = FLIGHT_TRAIL_DEF;
        c->radar_items &= ~RADAR_I_TRAILS;
    }
    if (c->trails > FLIGHT_TRAIL_MAX) c->trails = FLIGHT_TRAIL_MAX;
    if (c->smooth > FLIGHT_SMOOTH_MAX) c->smooth = FLIGHT_SMOOTH_MAX;  // stored 0 / 1 keep their meaning (off / normal)
    if (c->sweep_s < 25) c->sweep_s = 25;  // a calm sweep: 25 s per turn at the fastest, up to a minute
    if (c->sweep_s > 60) c->sweep_s = 60;
    if (c->alert_nm > 50) c->alert_nm = 50;
    if (c->source >= SRC_COUNT) c->source = SRC_ADSBLOL;
    c->source_strict = !!c->source_strict;
    c->custom_url[sizeof(c->custom_url) - 1] = 0;
    if (c->sweep_style > SWEEP_LONG) c->sweep_style = SWEEP_SMOOTH;
    if (c->theme >= vm_theme_count()) c->theme = 0;  // e.g. a backup from a build with more themes
    if (c->line_bright < 20 || c->line_bright > 200) c->line_bright = 100;
    if (c->line_width < 1 || c->line_width > 3) c->line_width = 2;
    c->radar_items &=RADAR_I_ALL;
    c->sweep = (c->radar_items & RADAR_I_SWEEP) != 0;  // legacy mirror
    if (c->label_rank > LABELRANK_HIGHEST) c->label_rank = LABELRANK_NEAREST;
    // also catches the 0 of an older blob (the byte was padding, or lies beyond its end)
    if (c->demo_count < FLIGHT_DEMO_MIN || c->demo_count > FLIGHT_DEMO_MAX) c->demo_count = FLIGHT_DEMO_DEF;
    // screensaver look values; an out-of-range one (also the 0 of an older blob) falls back to the awake radar's value
    if (c->radar_detail < SAVER_DETAIL_MIN || c->radar_detail > SAVER_DETAIL_MAX) c->radar_detail = SAVER_DETAIL_DEF;
    if (c->saver_rings < 1 || c->saver_rings > 4) c->saver_rings = c->rings;
    if (c->saver_labels > LABEL_CALLSIGN_ALT) c->saver_labels = c->labels;
    if (c->saver_icon_size < 1 || c->saver_icon_size > 3) c->saver_icon_size = c->icon_size;
    if (c->saver_trails < 1 || c->saver_trails > FLIGHT_TRAIL_MAX) c->saver_trails = c->trails;
    if (c->saver_sweep_style > SWEEP_LONG) c->saver_sweep_style = c->sweep_style;
    if (c->saver_sweep_s < 25 || c->saver_sweep_s > 60) c->saver_sweep_s = c->sweep_s;
    if (c->saver_theme >= vm_theme_count()) c->saver_theme = c->theme;
    if (c->saver_line_bright < 20 || c->saver_line_bright > 200) c->saver_line_bright = c->line_bright;
    if (c->saver_line_width < 1 || c->saver_line_width > 3) c->saver_line_width = c->line_width;
    flights_cfg_sanitize_map(c);
    cfg_sanitize_zoom(c);
    if (c->detail_open > DETAIL_OPEN_TAP) c->detail_open = DETAIL_OPEN_LONG;  // also the pre-filled 0 of an older blob
    c->detail_rsv = 0;
}

static bool s_cfg_migrated;  // cfg_load changed the stored layout: flights_start saves it once so the migration does not repeat on every boot

static void cfg_load(void)
{
    flights_cfg_defaults(&s_cfg);
    nvs_handle_t h;
    if (nvs_open("tracker", NVS_READONLY, &h) != ESP_OK) return;
    flight_cfg_t tmp;
    flights_cfg_defaults(&tmp);
    size_t len = 0;
    // blob layout history: v1 ended before map_mode, then map_mode+map_url were appended, then sweep_style, then map_kind+map_saver, then wx_mode+wx_opacity+wx_anim, then saver_airports + saver_cities (blobs of 264 bytes or less keep the pre-filled defaults airports on / cities off), then map_style (blobs shorter than offsetof(map_style)+1 keep the default Esri dark gray: tmp is pre-filled), then theme + line_bright + line_width + map_layers (shorter blobs keep the pre-filled defaults: nvs_get_blob writes only len bytes), then label_rank (stored in the former padding byte: defaults memset to 0, so older blobs read 0 = nearest) (a shorter blob keeps the defaults for them: tmp is pre-filled)
    // then demo_count (in the former tail padding: older blobs read 0, which cfg_sanitize turns into the default) + source_strict
    // (276-byte blobs keep the pre-filled 0 = feed fallback on), then saver_map_layers (blobs of 278 bytes or less keep the pre-filled all layers)
    // then radar_detail + the saver_* look values (blobs of 280 bytes or less: radar_detail 100, the saver_* copied from the awake values)
    // then zoom_n + auto_zoom + auto_zoom_count + zoom_nm[] (blobs of 290 bytes or less keep the pre-filled default presets, auto zoom off)
    // then wx_color_mode + wx_color_rgb[3] (blobs of 304 bytes or less keep the pre-filled RainViewer palette and default tint)
    // then cfg_rev + saver_map_bright + saver_wx_opacity + cfg_rsv (blobs of 308 bytes or less: saver map look migrated once by flights_cfg_saver_map_defaults)
    // then layer_bright[9] + saver_layer_bright[9] (blobs of 312 bytes or less keep the pre-filled 100 % for every layer)
    // then label_max_nm + names_max_nm (blobs of 330 bytes or less keep the pre-filled 0 = no limit)
    // then detail_open + detail_rsv (blobs of 334 bytes or less keep the pre-filled DETAIL_OPEN_LONG)
    // then map_preset + saver_map_kind + saver_map_preset + map_rsv (blobs of 336 bytes or less: both presets CUSTOM, saver kind derived, see flights_cfg_map_presets_migrate)
    _Static_assert(sizeof(flight_cfg_t) == 340, "flight_cfg_t size changed: append fields only and extend the migration below");
    _Static_assert(FLIGHT_LAYER_N == VM_L_COUNT, "FLIGHT_LAYER_N (flights.h) must match VM_L_COUNT (vectormap.h)");
    // an older (shorter) blob lacks the map fields: load what it has and keep the defaults for the rest
    if (nvs_get_blob(h, "fcfg", NULL, &len) == ESP_OK && len >= offsetof(flight_cfg_t, map_mode)) {
        // blobs written before the map options end before sweep_style (right after map_url); the oldest end before map_mode
        bool has_map = len >= offsetof(flight_cfg_t, sweep_style);
        esp_err_t rerr;
        if (len <= sizeof(tmp)) {
            rerr = nvs_get_blob(h, "fcfg", &tmp, &len);
        } else {  // written by a newer build (after an OTA rollback): the fields known here are a prefix, the rest is ignored
            ESP_LOGW(TAG, "flight config blob is %u bytes, this build knows %u: loading the known prefix", (unsigned)len, (unsigned)sizeof(tmp));
            uint8_t *big = heap_caps_malloc(len, MALLOC_CAP_SPIRAM);
            rerr = big ? nvs_get_blob(h, "fcfg", big, &len) : ESP_ERR_NO_MEM;
            if (rerr == ESP_OK) { memcpy(&tmp, big, sizeof(tmp)); len = sizeof(tmp); }
            heap_caps_free(big);
        }
        if (rerr != ESP_OK) ESP_LOGW(TAG, "reading the flight config failed: %s (defaults used)", esp_err_to_name(rerr));
        if (rerr == ESP_OK && tmp.version == CFG_VERSION) {
            if (!has_map) {
                tmp.map_mode = MAP_ON_WAKE;
                tmp.map_url[0] = 0;
            }
            if (len < offsetof(flight_cfg_t, map_saver) + 1) { tmp.map_kind = MAPK_VECTOR; tmp.map_saver = 0; }  // older blob: bytes there are padding
            if (len < offsetof(flight_cfg_t, saver_airports) + 1) { tmp.saver_airports = 1; tmp.saver_cities = 0; }  // older blob: new defaults
            if (len < offsetof(flight_cfg_t, map_bright) + 1) tmp.map_bright = 150;  // older blob: the default look is brighter now
            if (len < offsetof(flight_cfg_t, radar_items) + 1)  // older blob: every radar part on, the sweep as its old switch said
                tmp.radar_items = tmp.sweep ? RADAR_I_ALL : (RADAR_I_ALL & ~RADAR_I_SWEEP);
            if (len < offsetof(flight_cfg_t, map_rsv) + 1) {  // before sanitize: it derives the brightness from every preset except CUSTOM
                flights_cfg_map_presets_migrate(&tmp);
                s_cfg_migrated = true;
            }
            cfg_sanitize(&tmp);
            if (len < offsetof(flight_cfg_t, radar_detail) + 1) cfg_copy_look_to_saver(&tmp);  // older blob: the saver keeps the look it had
            if (len < offsetof(flight_cfg_t, cfg_rev) + 1 || tmp.cfg_rev == 0) {  // the tail is the prefilled default for a short blob
                flights_cfg_saver_map_defaults(&tmp);
                s_cfg_migrated = true;
                ESP_LOGI(TAG, "flight config migrated: saver map lines %u%% (1 px), layers 0x%x, map %u%%, weather %u%%", (unsigned)tmp.saver_line_bright,
                         (unsigned)tmp.saver_map_layers, (unsigned)tmp.saver_map_bright, (unsigned)tmp.saver_wx_opacity);
            }
            s_cfg = tmp;
        }
    }
    nvs_close(h);
}

static volatile uint32_t s_wake_touches_dropped;  // written by the LVGL thread, read by the HTTP handler: one aligned word

void flights_note_wake_touch_dropped(void) { s_wake_touches_dropped++; }
uint32_t flights_wake_touches_dropped(void) { return s_wake_touches_dropped; }

void flights_cfg_get(flight_cfg_t *out)
{
    if (!s_mx) { flights_cfg_defaults(out); return; }
    xSemaphoreTake(s_mx, portMAX_DELAY);
    *out = s_cfg;
    xSemaphoreGive(s_mx);
}

// Saving to NVS erases flash sectors (20-100 ms with the cache disabled), which must never happen on the LVGL thread. The RAM copy is
// updated at once; one small worker task (internal-RAM stack, because it writes flash) saves the latest state ~500 ms after the
// last change, so a slider drag or several quick changes cost a single write.
static TaskHandle_t s_cfg_task;

#define CFG_SAVE_RETRIES 5
#define CFG_SAVE_RETRY_MS 5000

static void cfg_save_task(void *arg)
{
    int failed = 0;  // consecutive failed writes of the same state
    for (;;) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        while (ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(500)) > 0) {}  // coalesce: wait until no change arrived for 500 ms
        flight_cfg_t c;
        flights_cfg_get(&c);
        nvs_handle_t h;
        esp_err_t err = nvs_open("tracker", NVS_READWRITE, &h);
        if (err == ESP_OK) {
            err = nvs_set_blob(h, "fcfg", &c, sizeof(c));
            if (err == ESP_OK) err = nvs_commit(h);
            nvs_close(h);
        }
        if (err == ESP_OK) { failed = 0; continue; }
        ESP_LOGW(TAG, "saving the flight config failed: %s (attempt %d of %d)", esp_err_to_name(err), failed + 1, CFG_SAVE_RETRIES);
        if (++failed < CFG_SAVE_RETRIES) {  // the next change would save it anyway; without one, try again shortly
            vTaskDelay(pdMS_TO_TICKS(CFG_SAVE_RETRY_MS));
            xTaskNotifyGive(xTaskGetCurrentTaskHandle());
        } else {
            failed = 0;
        }
    }
}

esp_err_t flights_cfg_set(const flight_cfg_t *in)
{
    if (!s_mx) return ESP_ERR_INVALID_STATE;
    flight_cfg_t c = *in;
    cfg_sanitize(&c);
    xSemaphoreTake(s_mx, portMAX_DELAY);
    s_cfg = c;
    TaskHandle_t t = s_cfg_task;  // created in flights_start, never here (this runs in HTTP / LVGL threads)
    xSemaphoreGive(s_mx);
    if (!t) return ESP_ERR_NO_MEM;
    xTaskNotifyGive(t);
    flights_refresh_now();
    return ESP_OK;
}

// ---------- geometry ----------
#define NM_PER_RAD 3440.065
#define DEG_RAD (M_PI / 180.0)

void flights_rel_pos(double clat, double clon, double lat, double lon, float *dist_nm, float *brg)
{
    const double p1 = clat * DEG_RAD, p2 = lat * DEG_RAD, dl = (lon - clon) * DEG_RAD;
    const double sp = sin((p2 - p1) / 2), sl = sin(dl / 2);
    double h = sp * sp + cos(p1) * cos(p2) * sl * sl;  // haversine
    if (h > 1) h = 1;
    *dist_nm = (float)(2 * asin(sqrt(h)) * NM_PER_RAD);
    const double b = atan2(sin(dl) * cos(p2), cos(p1) * sin(p2) - sin(p1) * cos(p2) * cos(dl)) / DEG_RAD;
    *brg = (float)(b < 0 ? b + 360 : b);
}

void flights_dest_point(double lat, double lon, double brg_deg, double dist_nm, double *out_lat, double *out_lon)
{
    const double p1 = lat * DEG_RAD, b = brg_deg * DEG_RAD, d = dist_nm / NM_PER_RAD;
    const double p2 = asin(sin(p1) * cos(d) + cos(p1) * sin(d) * cos(b));
    double l2 = lon + atan2(sin(b) * sin(d) * cos(p1), cos(d) - sin(p1) * sin(p2)) / DEG_RAD;
    if (l2 > 180) l2 -= 360;
    if (l2 < -180) l2 += 360;
    *out_lat = p2 / DEG_RAD;
    *out_lon = l2;
}

// One row per smoothing level (flight_cfg_t.smooth). Normal is the behaviour of firmware 0.31.x; Off only differs by the radar not
// asking for dead reckoning at all.
static const flight_smooth_t SMOOTH_LEVELS[FLIGHT_SMOOTH_COUNT] = {
    [FLIGHT_SMOOTH_OFF] = {.blend_s = FLIGHT_BLEND_LIVE_S},
    [FLIGHT_SMOOTH_NORMAL] = {.blend_s = FLIGHT_BLEND_LIVE_S},
    [FLIGHT_SMOOTH_HIGH] = {.blend_s = 2.5f, .ease_blend = true, .heading_tau_s = 0.35f, .fine_heading = true, .subpixel = true,
                            .fade_s = 0.5f, .frame_ms = 45},
    [FLIGHT_SMOOTH_MAX] = {.blend_s = 3.5f, .ease_blend = true, .heading_tau_s = 0.25f, .fine_heading = true, .subpixel = true,
                           .fade_s = 0.5f, .frame_ms = 33},
};

const flight_smooth_t *flights_smooth_params(uint8_t level)
{
    return &SMOOTH_LEVELS[level < FLIGHT_SMOOTH_COUNT ? level : FLIGHT_SMOOTH_MAX];
}

bool flights_aircraft_moves(const aircraft_t *a)
{
    return !a->on_ground && a->gs_kn > FLIGHTS_MOVE_MIN_KN;
}

static void extrapolate(const aircraft_t *a, float age_s, bool ease, float *east_nm, float *north_nm)
{
    float b = a->brg * (float)M_PI / 180.0f;
    float e = a->dist_nm * sinf(b), n = a->dist_nm * cosf(b);
    const float bs = a->blend_s > 0 ? a->blend_s : FLIGHT_BLEND_S;
    if (age_s > 0 && age_s < bs) {  // a new list: settle from where the aircraft was drawn instead of snapping to the fresh fix
        float w = 1.0f - age_s / bs;
        if (ease) w *= w;  // ease-out: most of the correction happens at once, the last bit settles slowly
        e += a->blend_e * w;
        n += a->blend_n * w;
    }
    if (age_s > 0 && !a->on_ground && a->gs_kn > FLIGHTS_MOVE_MIN_KN) {
        if (age_s > 30) age_s = 30;  // stale data: do not wander off
        float v = a->gs_kn / 3600.0f * age_s;
        float t = a->track * (float)M_PI / 180.0f;
        e += v * sinf(t);
        n += v * cosf(t);
    }
    *east_nm = e;
    *north_nm = n;
}

void flights_extrapolate(const aircraft_t *a, float age_s, float *east_nm, float *north_nm)
{
    extrapolate(a, age_s, false, east_nm, north_nm);
}

void flights_extrapolate_lvl(const aircraft_t *a, float age_s, uint8_t level, float *east_nm, float *north_nm)
{
    extrapolate(a, age_s, flights_smooth_params(level)->ease_blend, east_nm, north_nm);
}

// ---------- unit formatting ----------
void flights_fmt_alt(const flight_cfg_t *c, const aircraft_t *a, char *out, size_t n)
{
    if (a->on_ground) snprintf(out, n, "GND");
    else if (a->alt_ft < 0) snprintf(out, n, "--");
    else if (c->unit_alt == UNIT_ALT_M) snprintf(out, n, "%d m", (int)(a->alt_ft * 0.3048f + 0.5f));
    else if (c->unit_alt == UNIT_ALT_FL && a->alt_ft >= 18000) snprintf(out, n, "FL%03d", a->alt_ft / 100);
    else snprintf(out, n, "%d ft", a->alt_ft);
}

void flights_fmt_speed(const flight_cfg_t *c, float kn, char *out, size_t n)
{
    if (c->unit_spd == UNIT_SPD_KMH) snprintf(out, n, "%.0f km/h", kn * 1.852f);
    else if (c->unit_spd == UNIT_SPD_MPH) snprintf(out, n, "%.0f mph", kn * 1.15078f);
    else snprintf(out, n, "%.0f kt", kn);
}

void flights_fmt_dist(const flight_cfg_t *c, float nm, char *out, size_t n)
{
    if (c->unit_dist == UNIT_DIST_KM) snprintf(out, n, "%.1f km", nm * 1.852f);
    else if (c->unit_dist == UNIT_DIST_MI) snprintf(out, n, "%.1f mi", nm * 1.15078f);
    else snprintf(out, n, "%.1f nm", nm);
}

const char *flights_unit_dist(const flight_cfg_t *c)
{
    return c->unit_dist == UNIT_DIST_KM ? "km" : c->unit_dist == UNIT_DIST_MI ? "mi" : "nm";
}

// ---------- trails ----------
typedef struct {
    char hex[8];
    uint8_t n;
    uint8_t miss;  // consecutive updates in which the aircraft was missing
    flight_pos_t pts[FLIGHT_TRAIL_MAX];
} trail_t;
static trail_t *s_trails;  // PSRAM array of MAX_TRAILS

static trail_t *trail_find(const char *hex, bool create)
{
    trail_t *free_slot = NULL;
    for (int i = 0; i < MAX_TRAILS; i++) {
        if (s_trails[i].hex[0] && !strcmp(s_trails[i].hex, hex)) return &s_trails[i];
        if (!s_trails[i].hex[0] && !free_slot) free_slot = &s_trails[i];
    }
    if (!create || !free_slot) return NULL;
    memset(free_slot, 0, sizeof(*free_slot));
    strlcpy(free_slot->hex, hex, sizeof(free_slot->hex));
    return free_slot;
}

#define TRAIL_MIN_NM 0.1f      // a smaller change of position is the same report again (floor of the spacing)
#define TRAIL_SPACING_DIV 40   // trail points are radius / this apart
#define TRAIL_MAX_SPACING_NM 20.0f  // stays below TRAIL_JUMP_NM, or the wide views would cut every trail as a "jump"
#define NM_PER_DEG 60.0f       // one degree of latitude
static volatile uint32_t s_trail_points;  // trail points recorded since boot (diagnostics)

// Spacing by distance, not by time: with one point per feed refresh the 8-point trail shrank to a few pixels at large radii
// (an aircraft covers ~5 nm per minute whatever the zoom). Radius / 40 keeps the trail length in pixels similar at every zoom.
static float trail_spacing_nm(int radius_nm)
{
    const float s = (float)radius_nm / TRAIL_SPACING_DIV;
    if (s > TRAIL_MAX_SPACING_NM) return TRAIL_MAX_SPACING_NM;
    return s > TRAIL_MIN_NM ? s : TRAIL_MIN_NM;
}

uint32_t flights_trail_points(void) { return s_trail_points; }

// `min_nm`: an aircraft gets a new trail point only when it moved at least this far from its last point.
// Only the aircraft in `idx` (sorted, nearest first) get trails: slots are not spent on the far end of a large feed.
static void trails_update(const aircraft_t *all, const uint16_t *idx, int n, int keep, float min_nm)
{
    for (int i = 0; i < MAX_TRAILS; i++)
        if (s_trails[i].hex[0]) s_trails[i].miss++;
    if (keep <= 0) {
        memset(s_trails, 0, sizeof(trail_t) * MAX_TRAILS);
        return;
    }
    for (int i = 0; i < n; i++) {
        const aircraft_t *a = &all[idx[i]];
        trail_t *t = trail_find(a->hex, true);
        if (!t) continue;
        t->miss = 0;
        if (t->n) {
            const float dn = ((float)a->lat - t->pts[t->n - 1].lat) * NM_PER_DEG;
            const float de = ((float)a->lon - t->pts[t->n - 1].lon) * NM_PER_DEG * cosf((float)a->lat * (float)M_PI / 180.0f);
            if (hypotf(dn, de) < min_nm) continue;  // not moved far enough
        }
        if (t->n >= FLIGHT_TRAIL_MAX) {
            memmove(&t->pts[0], &t->pts[1], (FLIGHT_TRAIL_MAX - 1) * sizeof(flight_pos_t));
            t->n = FLIGHT_TRAIL_MAX - 1;
        }
        t->pts[t->n].lat = (float)a->lat;
        t->pts[t->n].lon = (float)a->lon;
        t->n++;
        s_trail_points++;
    }
    for (int i = 0; i < MAX_TRAILS; i++)
        if (s_trails[i].hex[0] && s_trails[i].miss >= 3) s_trails[i].hex[0] = 0;
}

#define TRAIL_JUMP_NM 30.0f  // farther than any aircraft flies between two updates (500 kt x 120 s ~ 17 nm): a gap, not a track

static flight_off_t off_of(float dist_nm, float brg_deg)
{
    const float r = brg_deg * (float)M_PI / 180.0f;
    return (flight_off_t){.east = dist_nm * sinf(r), .north = dist_nm * cosf(r)};
}

static bool jumped(flight_off_t p, flight_off_t q) { return hypotf(p.east - q.east, p.north - q.north) > TRAIL_JUMP_NM; }

// The last `len` stored points of the aircraft's trail as offsets from the center (the geometry of its dist_nm / brg). A jump
// (lost contact, a reused ICAO code, the demo route wrapping round) would draw a line across the screen: the trail restarts after it.
static void trail_fill(aircraft_t *a, int len, double clat, double clon)
{
    a->trail_n = 0;
    const trail_t *t = len > 0 ? trail_find(a->hex, false) : NULL;
    if (!t) return;
    for (int k = t->n > len ? t->n - len : 0; k < t->n; k++) {
        float d, b;
        flights_rel_pos(clat, clon, t->pts[k].lat, t->pts[k].lon, &d, &b);
        const flight_off_t p = off_of(d, b);
        if (a->trail_n && jumped(a->trail[a->trail_n - 1], p)) a->trail_n = 0;
        a->trail[a->trail_n++] = p;
    }
    if (a->trail_n && jumped(a->trail[a->trail_n - 1], off_of(a->dist_nm, a->brg))) a->trail_n = 0;
}

// ---------- filtering + publishing ----------
static bool callsign_matches(const flight_cfg_t *c, const char *cs)
{
    if (!c->callsigns[0]) return false;
    const char *p = c->callsigns;
    while (*p) {
        while (*p == ',' || *p == ' ') p++;
        const char *e = p;
        while (*e && *e != ',') e++;
        size_t len = e - p;
        while (len && p[len - 1] == ' ') len--;
        if (len && !strncasecmp(cs, p, len)) return true;
        p = e;
    }
    return false;
}

// sorting moves 2-byte indices instead of 168-byte structs (publish() runs only in the flights task, so one static base is fine)
static const aircraft_t *s_sort_base;
static int cmp_dist(const void *a, const void *b)
{
    float d = s_sort_base[*(const uint16_t *)a].dist_nm - s_sort_base[*(const uint16_t *)b].dist_nm;
    return d < 0 ? -1 : d > 0;
}

// ---------- wide views: spread the kept aircraft over the whole disk ----------
// Keeping the N nearest of a 250 nm reply crowds the middle and leaves the edge empty. From SPREAD_MIN_NM on, the disk is cut into
// equal-area cells (rings x sectors) and the cells take turns: every cell gives its first aircraft, then its second, ... Inside a cell
// the order is a hash of the ICAO hex code: looks random, but the same aircraft stay on screen from one refresh to the next.
#define SPREAD_MIN_NM 100
#define SPREAD_RINGS 4
#define SPREAD_SECTORS 8

typedef struct {
    uint32_t hash;  // stable pseudo-random order inside a cell
    uint16_t i;     // index into the parsed list
    uint16_t rank;  // position inside its cell
    uint8_t cell;
    uint8_t must;   // 1 = always kept: emergency, highlighted, inside the alert distance
} spread_t;

static uint32_t hex_hash(const char *s)
{
    uint32_t h = 2166136261u;  // FNV-1a
    for (; *s; s++) h = (h ^ (uint8_t)*s) * 16777619u;
    return h;
}

static int spread_cell(const aircraft_t *a, int radius)
{
    const float f = a->dist_nm / (float)radius;
    int ring = (int)(f * f * SPREAD_RINGS);  // equal-area rings: the area grows with the square of the distance
    if (ring >= SPREAD_RINGS) ring = SPREAD_RINGS - 1;
    int sec = (int)(a->brg * (SPREAD_SECTORS / 360.0f));
    if (sec < 0 || sec >= SPREAD_SECTORS) sec = 0;
    return ring * SPREAD_SECTORS + sec;
}

static int cmp_cell(const void *a, const void *b)
{
    const spread_t *x = a, *y = b;
    if (x->cell != y->cell) return x->cell < y->cell ? -1 : 1;
    return x->hash < y->hash ? -1 : x->hash > y->hash;
}

static int cmp_turn(const void *a, const void *b)  // must-keep first, then round-robin over the cells
{
    const spread_t *x = a, *y = b;
    if (x->must != y->must) return x->must ? -1 : 1;
    if (x->rank != y->rank) return x->rank < y->rank ? -1 : 1;
    return x->hash < y->hash ? -1 : x->hash > y->hash;
}

// Reorders idx (n entries) so that its first `keep` entries are the spread selection, sorted by distance again. Returns false when
// there is no memory for the work list (idx then stays the nearest-first order).
static bool select_spread(uint16_t *idx, int n, int keep, int radius, const flight_cfg_t *c)
{
    spread_t *sp = heap_caps_malloc((size_t)n * sizeof(*sp), MALLOC_CAP_SPIRAM);
    if (!sp) return false;
    for (int k = 0; k < n; k++) {
        const aircraft_t *a = &s_sort_base[idx[k]];
        sp[k] = (spread_t){.hash = hex_hash(a->hex), .i = idx[k], .cell = (uint8_t)spread_cell(a, radius),
                           .must = (a->flags & (FLIGHT_F_EMERGENCY | FLIGHT_F_HIGHLIGHT)) ||
                                   (c->alert_nm && !a->on_ground && a->dist_nm <= c->alert_nm)};
    }
    qsort(sp, n, sizeof(*sp), cmp_cell);
    for (int k = 0; k < n; k++) sp[k].rank = (k > 0 && sp[k].cell == sp[k - 1].cell) ? sp[k - 1].rank + 1 : 0;
    qsort(sp, n, sizeof(*sp), cmp_turn);
    for (int k = 0; k < keep; k++) idx[k] = sp[k].i;
    heap_caps_free(sp);
    qsort(idx, keep, sizeof(idx[0]), cmp_dist);  // the radar and the list expect nearest first
    return true;
}

// Each new list starts every aircraft where the previous one had it drawn (plus the time since) and lets the offset die out in
// flights_extrapolate, so the picture does not jump (slowly after a night simulation, quickly between live lists). Runs before the
// new list is stored, without the lock: only this task replaces the list, so reading the old one here is safe and the search
// stays out of the readers' way.
#define BLEND_MAX_NM 10.0f  // farther apart, the old and the new aircraft are not one picture: no slide across the radar

static void blend_from_previous(aircraft_t *all, const uint16_t *idx, int shown, bool demo, uint8_t smooth)
{
    if (demo || s_snap->demo) return;  // the demo flies exactly where its next list puts it
    const float blend_s = s_snap->sim ? FLIGHT_BLEND_S : flights_smooth_params(smooth)->blend_s;
    const float age = (float)((esp_timer_get_time() - s_last_ok_us) / 1000000.0);
    for (int i = 0; i < shown; i++) {
        aircraft_t *a = &all[idx[i]];
        for (int j = 0; j < s_snap->count; j++) {
            const aircraft_t *old = &s_snap->list[j];
            if (strcmp(old->hex, a->hex)) continue;
            float pe, pn;
            flights_extrapolate_lvl(old, age, smooth, &pe, &pn);  // where the radar drew it: the same easing as the radar uses
            const float b = a->brg * (float)M_PI / 180.0f;
            const float de = pe - a->dist_nm * sinf(b), dn = pn - a->dist_nm * cosf(b);
            if (hypotf(de, dn) <= BLEND_MAX_NM) { a->blend_e = de; a->blend_n = dn; a->blend_s = blend_s; }
            break;
        }
    }
}

// Drops what the user filtered out and marks the highlighted callsigns. Compacts `all`, returns the number kept.
static int apply_filters(aircraft_t *all, int n, const flight_cfg_t *c)
{
    int m = 0;
    for (int i = 0; i < n; i++) {
        aircraft_t *a = &all[i];
        a->blend_e = a->blend_n = a->blend_s = 0;
        if (c->hide_ground && a->on_ground) continue;
        if (c->hide_vehicles && a->cat[0] == 'C') continue;
        if (c->only_moving && a->gs_kn < 30) continue;
        if (c->alt_min_ft && !a->on_ground && a->alt_ft >= 0 && a->alt_ft < c->alt_min_ft) continue;
        if (c->alt_max_ft && !a->on_ground && a->alt_ft > c->alt_max_ft) continue;
        bool match = callsign_matches(c, a->callsign);
        if (c->callsign_only && c->callsigns[0] && !match) continue;
        a->flags = (a->flags & ~FLIGHT_F_HIGHLIGHT) | (match ? FLIGHT_F_HIGHLIGHT : 0);
        if (m != i) all[m] = *a;
        m++;
    }
    return m;
}

// Hands the callsigns of the nearest published aircraft (idx is in distance order) to the route prefetch, so their card is ready when touched
static void prefetch_routes(const aircraft_t *all, const uint16_t *idx, int shown)
{
    const char *cs[FLIGHTS_ROUTE_PREFETCH_SCAN];
    int m = 0;
    for (int i = 0; i < shown && m < FLIGHTS_ROUTE_PREFETCH_SCAN; i++)
        if (all[idx[i]].callsign[0]) cs[m++] = all[idx[i]].callsign;
    flights_route_prefetch(cs, m);
}

static bool publish_impl(aircraft_t *all, int n, double clat, double clon, int radius, uint8_t demo_reason, int sim_age_s)
{
    flight_cfg_t c;
    flights_cfg_get(&c);
    ui_cfg_t u;
    uicfg_get(&u);
    const bool sim = sim_age_s >= 0, demo = demo_reason != FLIGHT_DEMO_OFF;
    // the proximity alert is for real positions; the demo the user switched on shows it off too
    const bool alerts = !sim && demo_reason <= FLIGHT_DEMO_SETTING;
    if (!sim && !demo && u.night_sim) flights_sim_save(all, n, clat, clon, radius);  // before the filters: the base is the full reply
    const int total = n;
    n = apply_filters(all, n, &c);
    // trail points are collected when the awake radar or the screensaver shows them
    // (the longer of the two lengths when both looks show them; each look draws only its own number of points)
    int trail_len = 0;
    if (c.radar_items & RADAR_I_TRAILS) trail_len = c.trails;
    if ((u.saver_items & RADAR_I_TRAILS) && c.saver_trails > trail_len) trail_len = c.saver_trails;
    if (n > UINT16_MAX) n = UINT16_MAX;
    uint16_t *idx = heap_caps_malloc((size_t)(n > 0 ? n : 1) * sizeof(*idx), MALLOC_CAP_SPIRAM);  // up to the wide-view pool size
    if (!idx) {
        ESP_LOGW(TAG, "publish: no PSRAM for the index of %d aircraft", n);
        flights_set_status(false, "Out of memory");
        return false;
    }
    for (int i = 0; i < n; i++) idx[i] = (uint16_t)i;
    s_sort_base = all;
    qsort(idx, n, sizeof(idx[0]), cmp_dist);
    int keep = n < c.max_aircraft ? n : c.max_aircraft;
    if (radius >= SPREAD_MIN_NM && n > keep && !select_spread(idx, n, keep, radius, &c))
        ESP_LOGW(TAG, "no memory to spread the aircraft: keeping the nearest");
    bool alert = false;
    char alert_hex[8] = "";
    const int shown = keep < FLIGHTS_MAX ? keep : FLIGHTS_MAX;
    trails_update(all, idx, shown + TRAIL_SPARES < n ? shown + TRAIL_SPARES : n, trail_len, trail_spacing_nm(radius));
    for (int i = 0; i < shown; i++) trail_fill(&all[idx[i]], trail_len, clat, clon);  // the trigonometry stays outside the lock

    if (!sim) blend_from_previous(all, idx, shown, demo, c.smooth);

    xSemaphoreTake(s_mx, portMAX_DELAY);
    s_snap->count = shown;
    for (int i = 0; i < s_snap->count; i++) {
        s_snap->list[i] = all[idx[i]];
        aircraft_t *a = &s_snap->list[i];
        if (alerts && c.alert_nm && !a->on_ground && a->dist_nm <= c.alert_nm && !alert) {
            alert = true;
            strlcpy(alert_hex, a->hex, sizeof(alert_hex));
        }
    }
    s_snap->total = total;
    s_snap->center_lat = clat;
    s_snap->center_lon = clon;
    s_snap->radius_nm = radius;
    s_snap->demo = demo;
    s_snap->demo_reason = demo_reason;
    s_snap->alert = alert;
    s_snap->sim = sim;
    s_snap->sim_age_s = sim ? (uint16_t)sim_age_s : 0;
    strlcpy(s_snap->alert_hex, alert_hex, sizeof(s_snap->alert_hex));
    s_last_ok_us = esp_timer_get_time();  // for a simulated list too: the radar only dead-reckons the few seconds since this step
    xSemaphoreGive(s_mx);
    if (!sim && !demo) prefetch_routes(all, idx, shown);  // cheap and non-blocking: only queues one lookup for the task
    heap_caps_free(idx);
    return true;
}

bool flights_publish(aircraft_t *all, int n, double clat, double clon, int radius, uint8_t demo_reason)
{
    return publish_impl(all, n, clat, clon, radius, demo_reason, -1);
}

void flights_publish_sim(aircraft_t *all, int n, double clat, double clon, int radius, int sim_age_s)
{
    (void)publish_impl(all, n, clat, clon, radius, FLIGHT_DEMO_OFF, sim_age_s);
}

// True while the snapshot is still the night picture (simulated, or the artificial traffic after it): no real data since.
// Only this task writes those fields, so it reads them without the lock.
static bool night_picture_shown(void) { return s_snap->sim || s_snap->demo_reason == FLIGHT_DEMO_NIGHT; }

// ---------- live API (request + parsing: fetch.c) ----------
static bool live_update(double lat, double lon, int radius, const flight_cfg_t *c)
{
    aircraft_t *all = heap_caps_calloc(FLIGHTS_MAX_PARSED, sizeof(aircraft_t), MALLOC_CAP_SPIRAM);
    if (!all) { flights_set_status(false, "Out of memory"); return false; }
    int n = flights_fetch(lat, lon, radius, lat, lon, radius, c, all, FLIGHTS_MAX_PARSED);
    if (n >= 0) {
        if (flights_publish(all, n, lat, lon, radius, FLIGHT_DEMO_OFF))
            flights_set_status(true, "Live: %d aircraft (%s)", n, flights_source_name(flights_source_in_use()));
    }
    heap_caps_free(all);
    return n >= 0;
}

// Night mode with "no requests": the radar flies the last real data forward instead (sim.c). Needs a base; without one (booted
// at night, nothing received yet) the normal fetch runs, but only once a minute so a failing feed is not hammered all night.
#define NIGHT_RETRY_S 60
#define DEMO_STEP_S 1           // artificial traffic is moved on this often
#define OFFLINE_DEMO_AFTER_S 20 // without Wi-Fi this long the radar shows artificial traffic (a reconnect is usually quicker)

typedef struct {  // what one round of the task works with
    settings_t s;
    flight_cfg_t c;
    double lat, lon;
    int view;        // radius the radar shows, 0 when it is closed
    bool night_sim;  // night mode with "no requests" is in force now
} cycle_t;

static int demo_step(const cycle_t *k, uint8_t reason)
{
    flights_demo_step(k->lat, k->lon, k->s.radius_nm, k->c.demo_count, reason);
    return DEMO_STEP_S;
}

// A night without requests: the last real data flown forward, then artificial traffic until the morning. Needs no network.
static int night_step(const cycle_t *k)
{
    return flights_sim_over() ? demo_step(k, FLIGHT_DEMO_NIGHT) : flights_sim_step(k->s.refresh_s);
}

// No network: the status says so at first, then the radar gets artificial traffic until Wi-Fi is back.
static int offline_step(const cycle_t *k, int64_t offline_us)
{
    if (offline_us >= OFFLINE_DEMO_AFTER_S * 1000000LL) return demo_step(k, FLIGHT_DEMO_NO_WIFI);
    flights_set_status(false, "No Wi-Fi");
    return 2;
}

// The network is up: the live feed, or the sampling of a view wider than the feeds reach.
static int online_step(const cycle_t *k)
{
    int wait_s = k->s.refresh_s;
    const bool was_night = night_picture_shown();
    bool ok;
    if (k->view > FLIGHTS_FETCH_MAX_NM) {
        wait_s = flights_wide_cycle(k->lat, k->lon, k->view, &k->c, k->s.refresh_s);
        ok = !night_picture_shown();  // a wide cycle that published has replaced the night picture
    } else {
        ok = live_update(k->lat, k->lon, k->s.radius_nm, &k->c);
    }
    // morning: until the first real reply arrives (a failing feed, 429) the night picture keeps the radar moving
    if (!ok && was_night && flights_sim_has_base()) night_step(k);
    if (k->night_sim && wait_s < NIGHT_RETRY_S) wait_s = NIGHT_RETRY_S;  // night without a base yet
    return wait_s;
}

// Sleeps until the next cycle. A notification means either a refresh request (ends the sleep) or a route lookup the radar asked
// for: that one is served here, in the one task that has the stack for TLS, and the sleep goes on.
static void wait_next_cycle(int wait_s)
{
    const int64_t end_us = esp_timer_get_time() + wait_s * 1000000LL;
    for (;;) {
        if (s_refresh_req) { s_refresh_req = false; return; }  // also covers a request made while the cycle was running
        const int64_t left_us = end_us - esp_timer_get_time();
        if (left_us <= 0 || !ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(left_us / 1000 + 1))) return;
        if (!s_refresh_req && !s_paused) flights_route_service();  // a refresh ends the sleep at the top; no TLS during an upload
    }
}

static void flights_task(void *arg)
{
    cJSON_Hooks hooks = {.malloc_fn = psram_malloc, .free_fn = free};
    cJSON_InitHooks(&hooks);
    int64_t offline_since_us = 0;  // 0 = Wi-Fi was up at the last look
    for (;;) {
        if (s_paused) {  // a firmware update is uploading: no TLS handshakes next to it (they starved core 0's idle task)
            ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(PAUSE_CHECK_MS));
            continue;
        }
        s_refresh_req = false;  // a request made while paused (or just before this cycle) is served by this cycle: no second fetch after it
        cycle_t k;
        settings_get(&k.s);
        flights_cfg_get(&k.c);
        const char *src;
        location_get(&k.lat, &k.lon, &src);
        ui_cfg_t u;
        uicfg_get(&u);
        if (!u.night_sim) flights_sim_release();
        k.night_sim = u.night_sim && timesync_is_night_cfg(&u);
        k.view = s_view_nm;
        if (k.s.flights_demo || k.view <= FLIGHTS_FETCH_MAX_NM) flights_wide_reset();
        wifi_status_t w;
        wifi_mgr_get_status(&w);
        const int64_t now_us = esp_timer_get_time();
        flights_route_idle_check(w.sta_connected);
        if (w.sta_connected) offline_since_us = 0;
        else if (!offline_since_us) offline_since_us = now_us;
        int wait_s;
        if (k.s.flights_demo) wait_s = demo_step(&k, FLIGHT_DEMO_SETTING);
        else if (k.night_sim && flights_sim_has_base()) wait_s = night_step(&k);  // no request tonight, with or without Wi-Fi
        else if (!w.sta_connected) wait_s = offline_step(&k, now_us - offline_since_us);
        else wait_s = online_step(&k);
        wait_next_cycle(wait_s);
    }
}

int flights_aircraft_count(void)
{
    if (!s_mx || !s_snap) return 0;
    xSemaphoreTake(s_mx, portMAX_DELAY);
    int n = s_snap->count;
    xSemaphoreGive(s_mx);
    return n;
}

void flights_get(flights_snapshot_t *out)
{
    if (!s_mx || !s_snap) {  // flights_start failed
        memset(out, 0, sizeof(*out));
        strlcpy(out->status, "No memory", sizeof(out->status));
        out->age_ms = UINT32_MAX;
        return;
    }
    xSemaphoreTake(s_mx, portMAX_DELAY);
    *out = *s_snap;
    out->age_ms = s_last_ok_us ? (uint32_t)((esp_timer_get_time() - s_last_ok_us) / 1000) : UINT32_MAX;
    xSemaphoreGive(s_mx);
}

void flights_set_paused(bool paused)
{
    s_paused = paused;
    if (!paused) flights_refresh_now();
}

static volatile flights_zoom_diag_t s_zoom_diag;  // plain ints written by one task and read by another: a torn read only shows a stale diagnostic

void flights_zoom_diag_set(const flights_zoom_diag_t *d) { s_zoom_diag.view_nm = d->view_nm; s_zoom_diag.auto_active = d->auto_active; s_zoom_diag.auto_steps = d->auto_steps; }

void flights_zoom_diag_get(flights_zoom_diag_t *out)
{
    out->view_nm = s_zoom_diag.view_nm;
    out->auto_active = s_zoom_diag.auto_active;
    out->auto_steps = s_zoom_diag.auto_steps;
}

void flights_set_view_nm(int nm)
{
    const int old = s_view_nm;
    s_view_nm = nm < 0 ? 0 : nm;
    // entering or leaving the wide mode changes what is fetched: do it now rather than after a full refresh period
    if ((old > FLIGHTS_FETCH_MAX_NM) != (s_view_nm > FLIGHTS_FETCH_MAX_NM) || (old != s_view_nm && s_view_nm > FLIGHTS_FETCH_MAX_NM))
        flights_refresh_now();
}

void flights_refresh_now(void)
{
    s_refresh_req = true;
    if (s_task) xTaskNotifyGive(s_task);
}

void flights_wake_task(void)
{
    if (s_task) xTaskNotifyGive(s_task);
}

esp_err_t flights_start(void)
{
    if (s_task) return ESP_OK;  // already running
    const char *what = NULL;
    s_mx = xSemaphoreCreateMutex();
    if (!s_mx) what = "mutex";
    if (!what && !(s_snap = heap_caps_calloc(1, sizeof(*s_snap), MALLOC_CAP_SPIRAM))) what = "snapshot";
    if (!what && !(s_trails = heap_caps_calloc(MAX_TRAILS, sizeof(trail_t), MALLOC_CAP_SPIRAM))) what = "trails";
    if (!what) {
        strcpy(s_snap->status, "Starting");
        cfg_load();
        // the NVS writer is created here, not on the first change: that would happen in an HTTP or LVGL thread under the mutex
        if (xTaskCreate(cfg_save_task, "cfg_save", 4096, NULL, 2, &s_cfg_task) != pdPASS) { s_cfg_task = NULL; what = "config writer task"; }
        else if (s_cfg_migrated) xTaskNotifyGive(s_cfg_task);
    }
    if (!what) {
        flights_route_init();  // optional: without it the card simply shows no route
        // stack in PSRAM: TLS + JSON parsing need a lot of stack and internal RAM is scarce
        if (xTaskCreatePinnedToCoreWithCaps(flights_task, "flights", 16384, NULL, 4, &s_task, 0, MALLOC_CAP_SPIRAM) != pdPASS) {  // core 0: keeps TLS/JSON work off the LVGL core
            s_task = NULL;
            what = "flights task";
        }
    }
    if (what) {
        ESP_LOGE(TAG, "start failed: no memory for the %s", what);
        if (s_cfg_task) { vTaskDelete(s_cfg_task); s_cfg_task = NULL; }
        flights_route_deinit();
        heap_caps_free(s_trails);
        s_trails = NULL;
        heap_caps_free(s_snap);
        s_snap = NULL;
        if (s_mx) { vSemaphoreDelete(s_mx); s_mx = NULL; }
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}
