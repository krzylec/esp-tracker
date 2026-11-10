#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include <math.h>
#include <stdarg.h>
#include <ctype.h>
#include <stddef.h>
#include "flights.h"
#include "flights_internal.h"
#include "settings.h"
#include "vectormap.h"
#include "gps.h"
#include "wifi_mgr.h"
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
#define MAX_TRAILS 100

static SemaphoreHandle_t s_mx;
static flights_snapshot_t *s_snap;  // PSRAM: 100 aircraft are ~17 KB and internal RAM is scarce
static flight_cfg_t s_cfg;
static int64_t s_last_ok_us;
static TaskHandle_t s_task;
static volatile int s_view_nm;  // radius the radar shows (0 = radar closed): above FLIGHTS_FETCH_MAX_NM the view is sampled (wide.c)
static volatile bool s_paused;  // flights_set_paused: no fetches
#define PAUSE_CHECK_MS 1000

// cJSON allocates many small nodes: keep them out of scarce internal RAM
static void *psram_malloc(size_t n)
{
    void *p = heap_caps_malloc(n, MALLOC_CAP_SPIRAM);
    return p ? p : malloc(n);
}

void flights_set_status(bool ok, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    xSemaphoreTake(s_mx, portMAX_DELAY);
    s_snap->ok = ok;
    vsnprintf(s_snap->status, sizeof(s_snap->status), fmt, ap);
    xSemaphoreGive(s_mx);
    va_end(ap);
}

// ---------- configuration ----------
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
    c->smooth = 1;
    c->sweep = 1;
    c->sweep_s = 30;
    c->alert_nm = 0;
    c->source = SRC_ADSBLOL;
    c->map_mode = MAP_ON_WAKE;
    c->sweep_style = SWEEP_SMOOTH;
    c->map_kind = MAPK_VECTOR;  // vector map is the default look (offline, crisp); photo tiles are an option
    c->map_saver = 0;
    c->theme = 0;
    c->line_bright = 100;
    c->line_width = 2;
    c->map_layers = VM_L_ALL;
    c->radar_items = RADAR_I_ALL & ~RADAR_I_TRAILS;  // trails are off until switched on
    c->saver_airports = 1;
    c->map_style = MAPSTYLE_ESRI_DARK;
    c->map_bright = 150;
    c->saver_cities = 0;
    c->wx_mode = 0;
    c->wx_opacity = 60;
    c->wx_anim = 0;
}

static void cfg_sanitize(flight_cfg_t *c)
{
    c->version = CFG_VERSION;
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
    c->smooth = !!c->smooth;
    if (c->sweep_s < 25) c->sweep_s = 25;  // a calm sweep: 25 s per turn at the fastest, up to a minute
    if (c->sweep_s > 60) c->sweep_s = 60;
    if (c->alert_nm > 50) c->alert_nm = 50;
    if (c->source > SRC_CUSTOM) c->source = SRC_ADSBLOL;
    c->custom_url[sizeof(c->custom_url) - 1] = 0;
    if (c->map_mode > MAP_ALWAYS) c->map_mode = MAP_ON_WAKE;
    c->map_url[sizeof(c->map_url) - 1] = 0;
    if (c->sweep_style > SWEEP_LONG) c->sweep_style = SWEEP_SMOOTH;
    if (c->theme >= vm_theme_count()) c->theme = 0;  // e.g. a backup from a build with more themes
    if (c->line_bright < 20 || c->line_bright > 200) c->line_bright = 100;
    if (c->line_width < 1 || c->line_width > 3) c->line_width = 2;
    c->map_layers &= VM_L_ALL;
    c->radar_items &= RADAR_I_ALL;
    c->sweep = (c->radar_items & RADAR_I_SWEEP) != 0;  // legacy mirror
    if (c->map_kind > MAPK_VECTOR) c->map_kind = MAPK_STREETS;
    c->map_saver = !!c->map_saver;
    c->saver_airports = !!c->saver_airports;
    if (c->map_style > MAPSTYLE_OSM) c->map_style = MAPSTYLE_ESRI_DARK;
    if (c->map_bright < 40 || c->map_bright > 250) c->map_bright = 150;  // also catches the 0 of older blobs
    c->saver_cities = !!c->saver_cities;
    c->wx_mode = !!c->wx_mode;
    if (c->wx_opacity < 20 || c->wx_opacity > 100) c->wx_opacity = 60;
    c->wx_anim = !!c->wx_anim;
    if (c->label_rank > LABELRANK_HIGHEST) c->label_rank = LABELRANK_NEAREST;
}

static void cfg_load(void)
{
    flights_cfg_defaults(&s_cfg);
    nvs_handle_t h;
    if (nvs_open("tracker", NVS_READONLY, &h) != ESP_OK) return;
    flight_cfg_t tmp;
    flights_cfg_defaults(&tmp);
    size_t len = 0;
    // blob layout history: v1 ended before map_mode, then map_mode+map_url were appended, then sweep_style, then map_kind+map_saver, then wx_mode+wx_opacity+wx_anim, then saver_airports + saver_cities (blobs of 264 bytes or less keep the pre-filled defaults airports on / cities off), then map_style (blobs shorter than offsetof(map_style)+1 keep the default Esri dark gray: tmp is pre-filled), then theme + line_bright + line_width + map_layers (shorter blobs keep the pre-filled defaults: nvs_get_blob writes only len bytes), then label_rank (stored in the former padding byte: defaults memset to 0, so older blobs read 0 = nearest) (a shorter blob keeps the defaults for them: tmp is pre-filled)
    _Static_assert(sizeof(flight_cfg_t) == 276, "flight_cfg_t size changed: append fields only and extend the migration below");
    // an older (shorter) blob lacks the map fields: load what it has and keep the defaults for the rest
    if (nvs_get_blob(h, "fcfg", NULL, &len) == ESP_OK && len >= offsetof(flight_cfg_t, map_mode) && len <= sizeof(tmp)) {
        // blobs written before the map options end before sweep_style (right after map_url); the oldest end before map_mode
        bool has_map = len >= offsetof(flight_cfg_t, sweep_style);
        if (nvs_get_blob(h, "fcfg", &tmp, &len) == ESP_OK && tmp.version == CFG_VERSION) {
            if (!has_map) {
                tmp.map_mode = MAP_ON_WAKE;
                tmp.map_url[0] = 0;
            }
            if (len < offsetof(flight_cfg_t, map_saver) + 1) { tmp.map_kind = MAPK_STREETS; tmp.map_saver = 0; }  // older blob: bytes there are padding
            if (len < offsetof(flight_cfg_t, saver_airports) + 1) { tmp.saver_airports = 1; tmp.saver_cities = 0; }  // older blob: new defaults
            if (len < offsetof(flight_cfg_t, map_bright) + 1) tmp.map_bright = 150;  // older blob: the default look is brighter now
            if (len < offsetof(flight_cfg_t, radar_items) + 1)  // older blob: every radar part on, the sweep as its old switch said
                tmp.radar_items = tmp.sweep ? RADAR_I_ALL : (RADAR_I_ALL & ~RADAR_I_SWEEP);
            cfg_sanitize(&tmp);
            s_cfg = tmp;
        }
    }
    nvs_close(h);
}

void flights_cfg_get(flight_cfg_t *out)
{
    xSemaphoreTake(s_mx, portMAX_DELAY);
    *out = s_cfg;
    xSemaphoreGive(s_mx);
}

// Saving to NVS erases flash sectors (20-100 ms with the cache disabled), which must never happen on the LVGL thread. The RAM copy is
// updated at once; one small worker task (internal-RAM stack, because it writes flash) saves the latest state ~500 ms after the
// last change, so a slider drag or several quick changes cost a single write.
static TaskHandle_t s_cfg_task;

static void cfg_save_task(void *arg)
{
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
        if (err != ESP_OK) ESP_LOGW("flights", "saving the flight config failed: %s", esp_err_to_name(err));
    }
}

esp_err_t flights_cfg_set(const flight_cfg_t *in)
{
    flight_cfg_t c = *in;
    cfg_sanitize(&c);
    xSemaphoreTake(s_mx, portMAX_DELAY);
    s_cfg = c;
    if (!s_cfg_task && xTaskCreate(cfg_save_task, "cfg_save", 4096, NULL, 2, &s_cfg_task) != pdPASS) s_cfg_task = NULL;
    TaskHandle_t t = s_cfg_task;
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

void flights_extrapolate(const aircraft_t *a, float age_s, float *east_nm, float *north_nm)
{
    float b = a->brg * (float)M_PI / 180.0f;
    float e = a->dist_nm * sinf(b), n = a->dist_nm * cosf(b);
    if (age_s > 0 && !a->on_ground && a->gs_kn > 20) {
        if (age_s > 30) age_s = 30;  // stale data: do not wander off
        float v = a->gs_kn / 3600.0f * age_s;
        float t = a->track * (float)M_PI / 180.0f;
        e += v * sinf(t);
        n += v * cosf(t);
    }
    *east_nm = e;
    *north_nm = n;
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

static void trails_update(aircraft_t *all, int n, int keep)
{
    for (int i = 0; i < MAX_TRAILS; i++)
        if (s_trails[i].hex[0]) s_trails[i].miss++;
    if (keep <= 0) {
        memset(s_trails, 0, sizeof(trail_t) * MAX_TRAILS);
        return;
    }
    for (int i = 0; i < n; i++) {
        trail_t *t = trail_find(all[i].hex, true);
        if (!t) continue;
        t->miss = 0;
        if (t->n && fabsf(t->pts[t->n - 1].lat - (float)all[i].lat) < 1e-5f &&
            fabsf(t->pts[t->n - 1].lon - (float)all[i].lon) < 1e-5f)
            continue;  // not moved
        if (t->n >= FLIGHT_TRAIL_MAX) {
            memmove(&t->pts[0], &t->pts[1], (FLIGHT_TRAIL_MAX - 1) * sizeof(flight_pos_t));
            t->n = FLIGHT_TRAIL_MAX - 1;
        }
        t->pts[t->n].lat = (float)all[i].lat;
        t->pts[t->n].lon = (float)all[i].lon;
        t->n++;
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

void flights_publish(aircraft_t *all, int n, double clat, double clon, int radius, bool demo)
{
    flight_cfg_t c;
    flights_cfg_get(&c);
    int total = n;
    int m = 0;
    for (int i = 0; i < n; i++) {  // filters
        aircraft_t *a = &all[i];
        if (c.hide_ground && a->on_ground) continue;
        if (c.hide_vehicles && a->cat[0] == 'C') continue;
        if (c.only_moving && a->gs_kn < 30) continue;
        if (c.alt_min_ft && !a->on_ground && a->alt_ft >= 0 && a->alt_ft < c.alt_min_ft) continue;
        if (c.alt_max_ft && !a->on_ground && a->alt_ft > c.alt_max_ft) continue;
        bool match = callsign_matches(&c, a->callsign);
        if (c.callsign_only && c.callsigns[0] && !match) continue;
        a->flags = (a->flags & ~FLIGHT_F_HIGHLIGHT) | (match ? FLIGHT_F_HIGHLIGHT : 0);
        if (m != i) all[m] = *a;
        m++;
    }
    n = m;
    // trail points are collected when the awake radar or the screensaver shows them
    ui_cfg_t u;
    uicfg_get(&u);
    const int trail_len = ((c.radar_items | u.saver_items) & RADAR_I_TRAILS) ? c.trails : 0;
    trails_update(all, n, trail_len);
    if (n > UINT16_MAX) n = UINT16_MAX;
    uint16_t *idx = heap_caps_malloc((size_t)(n > 0 ? n : 1) * sizeof(*idx), MALLOC_CAP_SPIRAM);  // up to the wide-view pool size
    if (!idx) { flights_set_status(false, "Out of memory"); return; }
    for (int i = 0; i < n; i++) idx[i] = (uint16_t)i;
    s_sort_base = all;
    qsort(idx, n, sizeof(idx[0]), cmp_dist);
    int keep = n < c.max_aircraft ? n : c.max_aircraft;
    if (radius >= SPREAD_MIN_NM && n > keep && !select_spread(idx, n, keep, radius, &c))
        ESP_LOGW(TAG, "no memory to spread the aircraft: keeping the nearest");
    bool alert = false;
    char alert_hex[8] = "";
    const int shown = keep < FLIGHTS_MAX ? keep : FLIGHTS_MAX;
    for (int i = 0; i < shown; i++) trail_fill(&all[idx[i]], trail_len, clat, clon);  // the trigonometry stays outside the lock

    xSemaphoreTake(s_mx, portMAX_DELAY);
    s_snap->count = shown;
    for (int i = 0; i < s_snap->count; i++) {
        s_snap->list[i] = all[idx[i]];
        aircraft_t *a = &s_snap->list[i];
        if (c.alert_nm && !a->on_ground && a->dist_nm <= c.alert_nm && !alert) {
            alert = true;
            strlcpy(alert_hex, a->hex, sizeof(alert_hex));
        }
    }
    s_snap->total = total;
    s_snap->center_lat = clat;
    s_snap->center_lon = clon;
    s_snap->radius_nm = radius;
    s_snap->demo = demo;
    s_snap->alert = alert;
    strlcpy(s_snap->alert_hex, alert_hex, sizeof(s_snap->alert_hex));
    s_last_ok_us = esp_timer_get_time();
    xSemaphoreGive(s_mx);
    heap_caps_free(idx);
}

// ---------- demo data ----------
static const struct { const char *cs, *type, *reg, *cat; int alt; int gs; } DEMO[] = {
    {"LOT3AB", "B738", "SP-LWA", "A3", 36000, 440}, {"RYR84KD", "B738", "EI-DLH", "A3", 38000, 450},
    {"DLH7XY", "A320", "D-AIZZ", "A3", 24000, 410}, {"WZZ1234", "A21N", "HA-LJA", "A3", 12000, 320},
    {"BAW88C", "B789", "G-ZBKA", "A5", 41000, 490}, {"KLM1G", "E190", "PH-EZA", "A3", 8500, 280},
    {"EZY45", "A319", "G-EZBA", "A3", 31000, 430}, {"UAE9", "B77W", "A6-ENA", "A5", 37000, 500},
    {"SAS401", "A320", "SE-ROA", "A3", 5200, 240},  {"LOT7", "DH8D", "SP-EQA", "A2", 3200, 190},
    {"AUA52", "E195", "OE-LWA", "A3", 19000, 380},  {"TVF22", "B738", "F-GZHA", "A3", 28000, 420},
    {"N123AB", "C172", "N123AB", "A1", 2500, 105},  {"FIN1R", "A333", "OH-LTO", "A5", 39000, 470},
    {"HEMS01", "EC35", "SP-HXA", "A7", 1800, 110},  {"TWR02", "", "", "C2", 0, 5},
};
#define NDEMO ((int)(sizeof(DEMO) / sizeof(DEMO[0])))

static void demo_fetch(double clat, double clon, int radius)
{
    static aircraft_t all[NDEMO];
    double t = esp_timer_get_time() / 1e6 * 20.0;  // 20x speed so motion is visible
    for (int i = 0; i < NDEMO; i++) {
        double h = fmod(i * 47.0 + 20, 360) * M_PI / 180.0;
        double v = DEMO[i].gs / 3600.0;  // nm per second
        double cross = 2.0 * radius * (0.5 + 0.04 * i);
        double T = cross / v;
        double tau = fmod(t + i * 37.0, T);
        double a = i * 0.9;
        double r0 = radius * (0.1 + 0.05 * (i % 12));
        double x = r0 * sin(a) + v * sin(h) * (tau - T / 2);
        double y = r0 * cos(a) + v * cos(h) * (tau - T / 2);
        if (DEMO[i].cat[0] == 'C') { x = r0 * sin(a); y = r0 * cos(a); }  // the vehicle stays put
        aircraft_t *p = &all[i];
        memset(p, 0, sizeof(*p));
        snprintf(p->hex, sizeof(p->hex), "%06X", 0x48A000 + i * 17);
        strlcpy(p->callsign, DEMO[i].cs, sizeof(p->callsign));
        strlcpy(p->type, DEMO[i].type, sizeof(p->type));
        strlcpy(p->reg, DEMO[i].reg, sizeof(p->reg));
        strlcpy(p->cat, DEMO[i].cat, sizeof(p->cat));
        p->lat = clat + y / 60.0;
        p->lon = clon + x / (60.0 * cos(clat * M_PI / 180.0));
        p->alt_ft = DEMO[i].alt;
        p->on_ground = DEMO[i].alt == 0;
        p->gs_kn = DEMO[i].gs;
        p->track = (float)(h * 180.0 / M_PI);
        if (i == 8) p->vs_fpm = -900;
        if (i == 3) p->vs_fpm = 1800;
        if (i == 2) { strlcpy(p->squawk, "7700", sizeof(p->squawk)); p->flags |= FLIGHT_F_EMERGENCY; }
        if (i == 11) p->flags |= FLIGHT_F_MILITARY;
        flights_rel_pos(clat, clon, p->lat, p->lon, &p->dist_nm, &p->brg);
    }
    flights_publish(all, NDEMO, clat, clon, radius, true);
    flights_set_status(true, "Demo data");
}

// ---------- live API (request + parsing: fetch.c) ----------
static void live_update(double lat, double lon, int radius, const flight_cfg_t *c)
{
    aircraft_t *all = heap_caps_calloc(FLIGHTS_MAX_PARSED, sizeof(aircraft_t), MALLOC_CAP_SPIRAM);
    if (!all) { flights_set_status(false, "Out of memory"); return; }
    int n = flights_fetch(lat, lon, radius, lat, lon, radius, c, all, FLIGHTS_MAX_PARSED);
    if (n >= 0) {
        flights_publish(all, n, lat, lon, radius, false);
        flights_set_status(true, "Live: %d aircraft", n);
    }
    heap_caps_free(all);
}

static void flights_task(void *arg)
{
    cJSON_Hooks hooks = {.malloc_fn = psram_malloc, .free_fn = free};
    cJSON_InitHooks(&hooks);
    for (;;) {
        if (s_paused) {  // a firmware update is uploading: no TLS handshakes next to it (they starved core 0's idle task)
            ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(PAUSE_CHECK_MS));
            continue;
        }
        settings_t s;
        settings_get(&s);
        flight_cfg_t c;
        flights_cfg_get(&c);
        double lat, lon;
        const char *src;
        location_get(&lat, &lon, &src);
        int wait_s = s.refresh_s;
        const int view = s_view_nm;
        if (s.flights_demo || view <= FLIGHTS_FETCH_MAX_NM) flights_wide_reset();
        if (s.flights_demo) {
            demo_fetch(lat, lon, s.radius_nm);
            wait_s = 1;
        } else {
            wifi_status_t w;
            wifi_mgr_get_status(&w);
            if (!w.sta_connected) {
                flights_set_status(false, "No Wi-Fi");
                wait_s = 2;
            } else if (view > FLIGHTS_FETCH_MAX_NM) {
                wait_s = flights_wide_cycle(lat, lon, view, &c, s.refresh_s);
            } else {
                live_update(lat, lon, s.radius_nm, &c);
            }
        }
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(wait_s * 1000));
    }
}

void flights_get(flights_snapshot_t *out)
{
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
    if (s_task) xTaskNotifyGive(s_task);
}

esp_err_t flights_start(void)
{
    s_mx = xSemaphoreCreateMutex();
    s_snap = heap_caps_calloc(1, sizeof(*s_snap), MALLOC_CAP_SPIRAM);
    s_trails = heap_caps_calloc(MAX_TRAILS, sizeof(trail_t), MALLOC_CAP_SPIRAM);
    if (!s_snap || !s_trails) return ESP_ERR_NO_MEM;
    strcpy(s_snap->status, "Starting");
    cfg_load();
    // stack in PSRAM: TLS + JSON parsing need a lot of stack and internal RAM is scarce
    xTaskCreatePinnedToCoreWithCaps(flights_task, "flights", 16384, NULL, 4, &s_task, 0, MALLOC_CAP_SPIRAM);  // core 0: keeps TLS/JSON work off the LVGL core
    return ESP_OK;
}
