// Flights: animated radar (sweep, echoes, trails, aircraft icons) + nearest-aircraft list + detail card.
// Swipe left/right switches between radar and list. Everything is configurable from the web panel.
#include <math.h>
#include <stdio.h>
#include <string.h>
#include "apps_internal.h"
#include "weather.h"
#include "timesync.h"
#include "calfeed.h"
#include <time.h>
#include "flights.h"
#include "flights_icons.h"
#include "flights_card.h"
#include "flights_analog.h"
#include "flights_meteo.h"
#include "analog_face.h"
#include "flights_view.h"
#include "flights_map.h"
#include "settings.h"
#include "maptiles.h"
#include "vectormap.h"
#include "bg_image.h"
#include "ui_geom.h"
#include "ui_bounce.h"
#include "wifi_mgr.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"

static int s_rpx = 226;  // set from the screen-fit setting when the radar opens
#define R_PX (s_rpx)          // radar radius in pixels: the outer ring IS the edge of the app (glass radius 233 px, leaves room for the 3 px burn-in drift)
static uint32_t s_base_ms = 40;  // wanted frame period for the current mode
static uint32_t s_cur_ms = 40;   // period set on the frame timer
static int s_render_ema_us;      // smoothed render time
static uint32_t s_fps_frames;    // rendered frames (the statistics overlay turns the difference into fps)
#define TRAIL_OPA_MAX 255         // at the aircraft; the trail fades to zero at its tail (trail_line)
#define TRAIL_LOD_ICONS 70        // with more aircraft than this the plain dots beyond the nearest ones get no trail
#define TRAIL_RECT_PAD 4          // dirty rectangle margin around a trail: 2 px line plus the anti-aliased edge
#define TRAIL_THICK_FROM_NM 100   // from this radius a 1 px trail vanishes next to the 5-9 px point spacing: draw 2 px
#define FRAME_MS 40       // animation frame period while the sweep runs (10 fps; the screensaver and idle views use less)
#define CANVAS_SIZE 466   // the whole screen

static flights_snapshot_t *s_fp;  // PSRAM (100 aircraft are ~17 KB, internal RAM is scarce); allocated once, kept for the session
#define s_f (*s_fp)
static flight_cfg_t s_cfg;
static uint32_t s_snap_ms;      // lv tick at which the snapshot data was fetched
static lv_timer_t *s_timer, *s_frame;
static void *s_cbuf;          // canvas pixel buffer (PSRAM): the radar is rendered once per frame
static lv_obj_t *s_radar, *s_list_box, *s_table, *s_status;
static char s_sel[8];  // hex of the selected aircraft or ""
static uint32_t s_status_col;  // text color last set on the status label (0 = not set yet)
static bool s_show_list;

// ---------- helpers ----------
static int view_nm(void) { const int z = zoom_view_nm(); return z > 0 ? z : (s_f.radius_nm > 0 ? s_f.radius_nm : 25); }

// 0 = no limit. Both limits apply to the awake and the screensaver look alike and compare against the target view radius.
static bool above_limit(int view, uint16_t max_nm) { return max_nm != 0 && view > max_nm; }
static bool label_hidden_by_radius(void) { return above_limit(view_nm(), s_cfg.label_max_nm); }
static bool names_hidden_by_radius(void) { return above_limit(view_nm(), s_cfg.names_max_nm); }

static const aircraft_t *find_sel(void)
{
    if (!s_sel[0]) return NULL;
    for (int i = 0; i < s_f.count; i++)
        if (!strcmp(s_f.list[i].hex, s_sel)) return &s_f.list[i];
    return NULL;
}

static float snap_age_s(void)
{
    uint32_t d = lv_tick_get() - s_snap_ms;
    return d / 1000.0f;
}

// pixel position of an aircraft, optionally advanced along its track
static void to_screen(const aircraft_t *a, int cx, int cy, float scale, uint8_t smooth, int *x, int *y)
{
    float e, n;
    flights_extrapolate_lvl(a, smooth ? snap_age_s() : 0, smooth, &e, &n);
    *x = cx + (int)lroundf(e * scale);  // rounding, not truncation: truncation makes the icon stick at the center and hop 2 px across it
    *y = cy - (int)lroundf(n * scale);
}

// ---------- drawing primitives ----------
static void draw_text(lv_layer_t *layer, const char *txt, int x, int y, uint32_t col, lv_opa_t opa, const lv_font_t *font)
{
    lv_draw_label_dsc_t d;
    lv_draw_label_dsc_init(&d);
    d.text = txt;
    d.text_local = 1;  // the draw task outlives this stack buffer
    d.font = font;
    d.color = lv_color_hex(col);
    d.opa = opa;
    lv_area_t a = {x, y, x + 130, y + 18};
    lv_draw_label(layer, &d, &a);
}

// ---------- radar rendering ----------
// Software rendering on PSRAM is pixel-bound, so each frame only touches what changed:
//   * a cached static layer (rings, labels, own position) is the "background"
//   * the sweep wedge is blended pixel by pixel through per-bearing pixel lists; the previous wedge is restored
//     from the background first
//   * icons, labels and trails are drawn with LVGL's draw API; their rectangles are restored from the background
//     next frame
//   * only the changed rectangles are invalidated, so the display flush stays small
#define WEDGE_N 48  // longest wedge in bearing buckets (256 buckets per turn)
#define CLOCK_SWEEP_TAIL_PCT 10  // the sweep that acts as the clock's second hand keeps only this share of its tail
#define TILE 32     // invalidation tile size
#define TILES_X ((CANVAS_SIZE + TILE - 1) / TILE)
#define TILE_BYTES ((TILES_X * TILES_X + 7) / 8)
#define MAX_DYN 256

typedef struct { int16_t x1, y1, x2, y2; } rect_t;

static uint32_t *s_pix;                // canvas pixel offsets of the radar disk, grouped by bearing bucket (kept while the radius is unchanged)
static int s_tab_r;                    // radius the geometry tables (s_pix, s_bstart, s_bbox, s_btile) were built for
static uint32_t s_bstart[257];
static rect_t s_bbox[256];             // bounding box of each bucket
static void *s_bg;                     // cached static layer
static uint8_t s_btile[256][TILE_BYTES];  // tiles touched by each bearing bucket
static uint8_t s_wtiles[TILE_BYTES];     // tiles changed by the last wedge update
static uint8_t s_walpha[WEDGE_N];        // 5-bit alpha of each wedge bucket, [0] = leading edge
static int s_wlen = WEDGE_N;             // buckets of the wedge that are visible (the faint tail has alpha 0 and is skipped)
static int s_prev_len;                   // wedge length drawn in the previous frame
static uint64_t s_static_key = ~0ULL;  // describes the static layer (without the radius and the tile generation); rebuild when it changes
static int s_static_radius = -1;       // view radius the static layer was built for (a change is debounced, see flights_render_radar)
static uint32_t s_static_gen;          // tile generation the static layer was built with
static uint32_t s_static_ms;           // when the static layer was last built
static int s_seen_radius = -1;         // radius seen by the last frame and when it changed (zoom debounce)
static uint32_t s_seen_radius_ms;
static bool s_in_saver;                // the launcher dimmed the screen (map mode "after wake" hides the map then)
static uint8_t s_sv_items = RADAR_I_ALL;  // ui_cfg_t.saver_items / saver_detail: read when the saver starts and every second in it
static int s_sv_detail = SAVER_DETAIL_DEF;

// what the radar shows right now: the parts selected for the awake look or for the screensaver
#define STATUS_COL_NOT_LIVE 0x6fa8ff  // status line: the aircraft shown are simulated or artificial
static bool s_sv_hide_text;  // night mode hides the text of the screensaver radar (ui_cfg_t.night_hide_radar_text)
static unsigned items_now(void) { return s_in_saver ? s_sv_items : s_cfg.radar_items; }
static bool shows(unsigned item) { return (items_now() & item) != 0; }
static bool sweep_on(void) { return shows(RADAR_I_SWEEP); }
static int face_pct(void) { return s_in_saver ? s_sv_detail : s_cfg.radar_detail; }  // brightness of the static radar face
// look values (rings, theme, labels, ...) of the side that is on screen: the awake radar's or the screensaver's own
static radar_look_t look(void) { return flights_look(&s_cfg, s_in_saver); }

// the radar theme colors the traffic: altitude and speed blend smoothly over the theme's palette
static uint32_t aircraft_color(const aircraft_t *a) { return flights_aircraft_color(vm_theme_get(*look().theme), s_cfg.color_mode, a); }
static bool s_map_complete = true;     // all tiles of the last map paint were available
static uint32_t s_map_try_ms;
// weather overlay (RainViewer): painted over the map, under the rings. With the loop on, the map layer (basemap + vectors) is cached in
// s_bgmap so a new radar frame only costs a memcpy + the overlay + the rings, not a full map rebuild.
static void *s_bgmap;                  // PSRAM, 434 KB, only allocated while the loop is on
static bool s_bgmap_valid;
static int s_nvl;                      // number of vector labels of the cached map layer
static vm_label_t s_vl[VM_MAX_LABELS];
static int s_wx_idx;                   // radar frame shown now
static uint32_t s_wx_step_ms;          // when the loop last advanced
static uint32_t s_static_wgen;         // weather generation the static layer was built with
static uint32_t s_wx_ckey;             // overlay colour setting of the static layer
static uint64_t s_wx_key = ~0ULL;     // overlay state of the static layer (on, opacity, frame time)
static bool s_wx_complete = true;      // all overlay tiles of the last paint were available
static uint32_t s_wx_try_ms;
static bool s_wx_started;
static rect_t *s_dyn;                  // PSRAM: [0..MAX_DYN) = rectangles of the previous frame, [MAX_DYN..) = of this frame
#define s_prev s_dyn
#define s_cur_rects (s_dyn + MAX_DYN)
static bool s_dyn_over;                // more dynamic rectangles than fit: redraw everything next frame
static int s_prev_n;
static int s_prev_head = -1;           // sweep head bucket of the previous frame (-1: no wedge drawn)
static bool s_full;                    // next frame must redraw the whole canvas

// Animation state of the higher smoothing levels (flight_smooth_t.heading_tau_s / fade_s), one entry per aircraft, matched by ICAO
// hex because the list is re-sorted at every update. PSRAM, allocated once per radar instance: NULL just means no extra smoothing.
#define FADE_MAX 8  // aircraft fading out at the same time; more simply vanish
typedef struct {
    uint32_t key;               // hash of the ICAO hex
    uint32_t t_ms, born_ms;     // last heading step; first seen
    float hdg;                  // drawn heading, degrees
    float e, n;                 // last drawn position, nm from the center
    uint16_t col;               // RGB565 of the last drawn icon
    uint8_t kind;               // fi_kind_t
    bool heavy, vis, used, seen;  // vis: drawn as an icon in the previous frame
} ac_anim_t;
typedef struct {
    float e, n, hdg;
    uint32_t start_ms;
    uint16_t col;
    uint8_t kind;
    bool heavy;
} ac_fade_t;
typedef struct {
    ac_anim_t st[FLIGHTS_MAX];
    ac_fade_t fade[FADE_MAX];
    int16_t slot[FLIGHTS_MAX];  // list index -> st index of this frame (-1: none)
    int hw, n_fade;             // st entries in use are below hw
} anim_t;
static anim_t *s_anim;

static void tables_free(void);
static void tables_free_pre(void) { tables_free(); }  // a previous instance may still be fading out

static bool tables_init(void)
{
    tables_free_pre();
    const int W = CANVAS_SIZE, c = CANVAS_SIZE / 2;
    s_bg = heap_caps_aligned_alloc(64, W * W * 2, MALLOC_CAP_SPIRAM);
    s_dyn = heap_caps_calloc(2 * MAX_DYN, sizeof(rect_t), MALLOC_CAP_SPIRAM);
    if (!s_bg || !s_dyn) { heap_caps_free(s_bg); heap_caps_free(s_dyn); s_bg = NULL; s_dyn = NULL; return false; }
    s_anim = heap_caps_calloc(1, sizeof(*s_anim), MALLOC_CAP_SPIRAM);  // optional: without it the radar only skips the extra smoothing
    if (s_pix && s_tab_r == R_PX) {  // the (expensive: atan2 over ~140k pixels) geometry tables are still valid: reuse them
        s_static_key = ~0ULL;
        s_static_radius = -1;
        s_prev_n = 0;
        s_prev_head = -1;
        s_full = true;
        return true;
    }
    if (s_pix) { heap_caps_free(s_pix); s_pix = NULL; }  // the radius changed (screen fit)
    uint8_t *tmp = heap_caps_malloc(W * W, MALLOC_CAP_SPIRAM);  // bucket per pixel, only needed while building
    if (!tmp) { heap_caps_free(s_bg); heap_caps_free(s_dyn); s_bg = NULL; s_dyn = NULL; return false; }
    uint32_t cnt[256] = {0};
    memset(s_btile, 0, sizeof(s_btile));
    for (int i = 0; i < 256; i++) { s_bbox[i].x1 = s_bbox[i].y1 = 32767; s_bbox[i].x2 = s_bbox[i].y2 = -1; }
    uint32_t total = 0;
    for (int y = 0; y < W; y++) {
        int dy = y - c;
        for (int x = 0; x < W; x++) {
            int dx = x - c;
            if (dx * dx + dy * dy > R_PX * R_PX) continue;
            float deg = atan2f((float)dx, (float)(-dy)) * (180.0f / (float)M_PI);
            if (deg < 0) deg += 360.0f;
            int bk = (int)(deg * (256.0f / 360.0f)) & 255;
            tmp[y * W + x] = (uint8_t)bk;
            cnt[bk]++;
            total++;
            rect_t *r = &s_bbox[bk];
            if (x < r->x1) r->x1 = x;
            if (x > r->x2) r->x2 = x;
            if (y < r->y1) r->y1 = y;
            if (y > r->y2) r->y2 = y;
        }
    }
    s_pix = heap_caps_malloc(total * sizeof(uint32_t), MALLOC_CAP_SPIRAM);
    s_tab_r = R_PX;
    if (!s_pix) { heap_caps_free(tmp); heap_caps_free(s_bg); heap_caps_free(s_dyn); s_bg = NULL; s_dyn = NULL; return false; }
    s_bstart[0] = 0;
    for (int i = 0; i < 256; i++) s_bstart[i + 1] = s_bstart[i] + cnt[i];
    uint32_t fill[256] = {0};
    for (int y = 0; y < W; y++) {
        for (int x = 0; x < W; x++) {
            int dx = x - c, dy = y - c;
            if (dx * dx + dy * dy > R_PX * R_PX) continue;
            int bk = tmp[y * W + x];
            s_pix[s_bstart[bk] + fill[bk]++] = (uint32_t)(y * W + x);
            int tile = (y / TILE) * TILES_X + (x / TILE);
            s_btile[bk][tile >> 3] |= (uint8_t)(1u << (tile & 7));
        }
    }
    heap_caps_free(tmp);
    s_static_key = ~0ULL;
    s_static_radius = -1;
    s_prev_n = 0;
    s_prev_head = -1;
    s_full = true;
    return true;
}

// Frees what belongs to one radar instance. The geometry tables (s_pix, ~570 KB PSRAM) and the sprite masks are deliberately kept
// for the next open: they only depend on the radius / the aircraft shapes (both are rebuilt or lazily refilled when needed).
static void tables_free(void)
{
    if (s_bg) { heap_caps_free(s_bg); s_bg = NULL; }
    if (s_dyn) { heap_caps_free(s_dyn); s_dyn = NULL; }
    if (s_anim) { heap_caps_free(s_anim); s_anim = NULL; }
    if (s_bgmap) { heap_caps_free(s_bgmap); s_bgmap = NULL; }
    s_bgmap_valid = false;
    s_wx_key = ~0ULL;
    s_static_key = ~0ULL;
    s_static_radius = -1;
}

// alpha a: 0..32. Both pixels are spread into the 0x07E0F81F layout so all three channels are blended by one multiply.
static inline uint16_t blend565(uint16_t dst, uint16_t src, uint32_t a)
{
    uint32_t d = ((uint32_t)dst | ((uint32_t)dst << 16)) & 0x07E0F81Fu;
    uint32_t sc = ((uint32_t)src | ((uint32_t)src << 16)) & 0x07E0F81Fu;
    uint32_t r = ((((sc - d) * a) >> 5) + d) & 0x07E0F81Fu;
    return (uint16_t)(r | (r >> 16));
}

// plain 3x3 dot (many aircraft far from the center, or a sprite that is not rasterized yet)
static void draw_dot(uint16_t *cbuf, int x, int y, uint32_t rgb, uint32_t opa)
{
    uint16_t col = (uint16_t)(((rgb >> 8) & 0xF800) | ((rgb >> 5) & 0x07E0) | ((rgb >> 3) & 0x001F));
    uint32_t al = (opa + 4) >> 3;  // 0..32
    for (int dy = -1; dy <= 1; dy++) {
        int py = y + dy;
        if (py < 0 || py >= CANVAS_SIZE) continue;
        for (int dx = -1; dx <= 1; dx++) {
            int px = x + dx;
            if (px < 0 || px >= CANVAS_SIZE) continue;
            cbuf[py * CANVAS_SIZE + px] = blend565(cbuf[py * CANVAS_SIZE + px], col, al);
        }
    }
}

// Sprite mask nearest to a heading: the plain look uses every second mask (10 degrees), the fine one all of them (5 degrees).
static int heading_step(float deg, bool fine)
{
    const int steps = fine ? FI_HEADINGS : FI_HEADINGS / 2;
    int hb = (int)(deg / (360.0f / steps) + 0.5f) % steps;
    if (hb < 0) hb += steps;
    return fine ? hb : hb * 2;
}

static int frac16(float v)  // fractional part in 1/16 pixel, 0..15
{
    const int f = (int)((v - floorf(v)) * 16.0f);
    return f > 15 ? 15 : f;
}

// Mask blended with its center on pixel (x, y). opa 0..255.
static void blit_mask(uint16_t *cbuf, const uint8_t *m, int x, int y, uint16_t col, uint32_t opa)
{
    const int x0 = x - FI_SPR_C, y0 = y - FI_SPR_C;
    for (int sy = 0; sy < FI_SPR; sy++) {
        const int py = y0 + sy;
        if (py < 0 || py >= CANVAS_SIZE) continue;
        uint16_t *row = cbuf + py * CANVAS_SIZE;
        const uint8_t *mr = m + sy * FI_SPR;
        for (int sx = 0; sx < FI_SPR; sx++) {
            const uint32_t mv = mr[sx];
            if (!mv) continue;
            const int px = x0 + sx;
            if (px < 0 || px >= CANVAS_SIZE) continue;
            const uint32_t al = (mv * opa + 1023) >> 11;  // 0..32
            if (al) row[px] = blend565(row[px], col, al);
        }
    }
}

// Same, with the icon moved right / down by fx / 16 and fy / 16 of a pixel (bilinear shift of the mask: the drift of a slow aircraft
// is no longer a one pixel hop every few seconds). Writes at most pixels x - FI_SPR_C .. x + FI_SPR_C - 1, inside the rectangle
// blit_mask would dirty; the outermost mask row / column is empty by construction (the rasterizer keeps a margin).
static void blit_mask_sub(uint16_t *cbuf, const uint8_t *m, int x, int y, int fx, int fy, uint16_t col, uint32_t opa)
{
    const int x0 = x - FI_SPR_C, y0 = y - FI_SPR_C;
    for (int sy = 1; sy < FI_SPR; sy++) {
        const int py = y0 + sy;
        if (py < 0 || py >= CANVAS_SIZE) continue;
        uint16_t *row = cbuf + py * CANVAS_SIZE;
        const uint8_t *ra = m + sy * FI_SPR, *rb = ra - FI_SPR;
        for (int sx = 1; sx < FI_SPR; sx++) {
            const uint32_t top = (uint32_t)(ra[sx] * (16 - fx) + ra[sx - 1] * fx);
            const uint32_t bot = (uint32_t)(rb[sx] * (16 - fx) + rb[sx - 1] * fx);
            const uint32_t cov = (top * (uint32_t)(16 - fy) + bot * (uint32_t)fy) >> 8;  // 0..255
            if (!cov) continue;
            const int px = x0 + sx;
            if (px < 0 || px >= CANVAS_SIZE) continue;
            const uint32_t al = (cov * opa + 1023) >> 11;
            if (al) row[px] = blend565(row[px], col, al);
        }
    }
}

static void mark_bucket(int bk)
{
    for (int i = 0; i < TILE_BYTES; i++) s_wtiles[i] |= s_btile[bk][i];
}

// 0xRRGGBB scaled by pct percent (saturating: above 100 it brightens)
// layer indexes (VM_L_* bit positions) of the map labels
#define VM_LI_CITY_IDX 7
#define VM_LI_AIRPORT_IDX 8
_Static_assert(VM_L_CITY == 1u << VM_LI_CITY_IDX && VM_L_AIRPORT == 1u << VM_LI_AIRPORT_IDX, "label layer indexes out of sync with VM_L_*");

// FNV-1a over the per-layer brightness values of the current mode: part of the static layer key so a slider change redraws the map
static uint32_t layer_bright_hash(const uint8_t *lb)
{
    uint32_t h = 2166136261u;
    for (int i = 0; i < VM_L_COUNT; i++) h = (h ^ lb[i]) * 16777619u;
    return h;
}

static uint32_t dim_rgb(uint32_t c, int pct)
{
    uint32_t out = 0;
    for (int sh = 0; sh <= 16; sh += 8) {
        uint32_t v = ((c >> sh) & 255) * (uint32_t)pct / 100;
        out |= (v > 255 ? 255 : v) << sh;
    }
    return out;
}

// Alpha table of a sweep style: n buckets, power-law fade; the leading edge is one thin faint line.
static int s_wstyle = -1;
static bool s_prev_dual;  // the previous frame drew two opposite wedges
static void wedge_table(int style)
{
    int n = 24, pw = 3;
    float amp = 5.0f;
    if (style == SWEEP_LONG) { n = WEDGE_N; pw = 2; amp = 4.0f; }  // long, slowly fading tail
    else if (style == SWEEP_DUAL) { n = 14; pw = 2; amp = 5.0f; }  // two short tails
    memset(s_walpha, 0, sizeof(s_walpha));
    for (int d = 0; d < n; d++) {
        float f = 1.0f - (float)d / n;
        s_walpha[d] = (uint8_t)((pw == 3 ? f * f * f : f * f) * amp + 0.5f);
    }
    s_walpha[0] = 9;
    s_walpha[1] = 5;
    s_wlen = 2;
    for (int d = 2; d < n; d++)
        if (s_walpha[d]) s_wlen = d + 1;  // everything after this bucket is invisible: never touch those pixels
    s_wstyle = style;
}

// Alpha of the wedge bucket d places behind the bucket ahead of the head, with the beam frac / 256 of a bucket past the head bucket:
// the table is shifted by the fraction, so the wedge glides between the 256 bearing buckets instead of hopping 1.4 degrees at a time.
static uint32_t wedge_alpha(int d, int frac)
{
    if (d == 0) return ((uint32_t)s_walpha[0] * (uint32_t)frac + 128) >> 8;
    const int i = d - 1;
    const uint32_t a = s_walpha[i], b = i + 1 < WEDGE_N ? s_walpha[i + 1] : 0;
    return (a * (uint32_t)(256 - frac) + b * (uint32_t)frac + 128) >> 8;
}

// Restores the buckets that left the wedge and blends the whole new wedge from the background (alpha changes along it).
// Dual style: a second wedge 180 degrees behind. Fills s_wtiles with the tiles that changed. head < 0 removes the wedge.
// frac (0..255) = how far the beam is past the head bucket, in 1/256 of a bucket.
// tail_pct < 100 shortens the visible tail to that share of the style's length and fades it out towards its end.
static void wedge_update(int head, int frac, int len, int tail_pct)
{
    uint16_t *px = (uint16_t *)s_cbuf;
    const uint16_t *bg = (const uint16_t *)s_bg;
    memset(s_wtiles, 0, sizeof(s_wtiles));
    const int style = *look().sweep_style;
    if (style != s_wstyle) wedge_table(style);
    const bool dual = style == SWEEP_DUAL && head >= 0;
    if (len > s_wlen) len = s_wlen;
    if (tail_pct < 100 && len > 3) len = len * tail_pct / 100 < 3 ? 3 : len * tail_pct / 100;
    if (head >= 0 && len < 2) len = 2;
    if (head >= 0) { head = (head + 1) & 255; len++; }  // one bucket ahead of the head carries the beam while it is between two buckets
    const int nh = dual ? 2 : (head >= 0 ? 1 : 0);
    const int heads[2] = {head, (head + 128) & 255};
    if (s_prev_head >= 0) {
        for (int k = 0; k < (s_prev_dual ? 2 : 1); k++) {
            const int ph = (s_prev_head + 128 * k) & 255;
            for (int d = 0; d < s_prev_len; d++) {  // buckets of the old wedge that the new one does not cover
                int bk = (ph - d) & 255;
                bool covered = false;
                for (int j = 0; j < nh; j++)
                    if (((heads[j] - bk) & 255) < len) covered = true;
                if (covered) continue;  // still covered: re-blended below
                for (uint32_t i = s_bstart[bk]; i < s_bstart[bk + 1]; i++) px[s_pix[i]] = bg[s_pix[i]];
                mark_bucket(bk);
            }
        }
    }
    if (head >= 0) {
        const vm_theme_t *th = vm_theme_get(*look().theme);
        const uint16_t wedge = vm_col565(th->wedge, 85), beam = vm_col565(th->beam, 100);
        for (int j = 0; j < nh; j++)
            for (int d = 0; d < len; d++) {
                uint16_t col = d < 2 ? beam : wedge;
                uint32_t al = wedge_alpha(d, frac);
                if (tail_pct < 100) al = al * (uint32_t)(len - d) / (uint32_t)len;  // taper: no hard edge where the short tail ends
                int bk = (heads[j] - d) & 255;
                for (uint32_t i = s_bstart[bk]; i < s_bstart[bk + 1]; i++) px[s_pix[i]] = blend565(bg[s_pix[i]], col, al);
                mark_bucket(bk);
            }
    }
    s_prev_head = head;
    s_prev_dual = dual;
    s_prev_len = head >= 0 ? len : 0;
}

static const char *map_kind_name(unsigned kind)
{
    static const char *const NAMES[][LANG_COUNT] = {[MAPK_STREETS] = I18N_PAIR("Vector", "Wektorowa"), [MAPK_TILES] = I18N_PAIR("Satellite", "Satelitarna"),
                                                    [MAPK_VECTOR] = I18N_PAIR("Vector", "Wektorowa"), [MAPK_BOTH] = I18N_PAIR("Satellite+lines", "Satelita+linie")};
    return i18n_pick(NAMES[kind < sizeof(NAMES) / sizeof(NAMES[0]) ? kind : MAPK_VECTOR]);
}


// The feed status is composed in components/flights in English (it also goes to the web API); the device shows it translated.
static void feed_status_text(char *out, size_t n)
{
    static const char *const FIXED[][LANG_COUNT] = {
        I18N_PAIR("Out of memory", "Brak pamięci"), I18N_PAIR("Parse error", "Błąd odczytu danych"),
        I18N_PAIR("Unexpected reply", "Nieoczekiwana odpowiedź"), I18N_PAIR("Rate limited (HTTP 429)", "Limit zapytań (HTTP 429)"),
        I18N_PAIR("Network error", "Błąd sieci"), I18N_PAIR("HTTP init failed", "Błąd startu HTTP"),
        I18N_PAIR("No Wi-Fi", "Brak Wi-Fi"), I18N_PAIR("Reply too big", "Odpowiedź za duża"),
        I18N_PAIR("Too much data: lower radius", "Za dużo danych: zmniejsz promień"), I18N_PAIR("Demo data", "Dane demo"),
        I18N_PAIR("Demo: no Wi-Fi", "Demo: brak Wi-Fi"), I18N_PAIR("Demo: night, no requests", "Demo: noc, bez zapytań")};
    const char *st = s_f.status;
    int a = 0, b = 0, c = 0;
    char src[24];
    if (i18n_is_pl()) {
        for (size_t i = 0; i < sizeof(FIXED) / sizeof(FIXED[0]); i++)
            if (!strcmp(st, FIXED[i][LANG_EN])) { st = FIXED[i][LANG_PL]; break; }
        if (st == s_f.status) {
            if (sscanf(st, "HTTP error %d", &a) == 1) { snprintf(out, n, "Błąd HTTP %d", a); return; }
            if (sscanf(st, "Night sim %d min", &a) == 1) { snprintf(out, n, "Symulacja nocna %d min", a); return; }
            if (sscanf(st, "Live: %d aircraft, area %d/%d", &a, &b, &c) == 3) { snprintf(out, n, "Samoloty: %d, obszar %d/%d", a, b, c); return; }
            if (sscanf(st, "Live: %d aircraft (%23[^)])", &a, src) == 2) { snprintf(out, n, "Samoloty: %d (%s)", a, src); return; }
        }
    }
    strlcpy(out, st, n);
}
static int map_view(void) { return flights_map_view(&s_cfg, s_in_saver); }

#define NO_DATA_AFTER_MS 45000u      // the status line says "No data" when the last good reply is older than this (3 refreshes of 15 s)
#define WX_SAVER_RETRY_MS 60000u     // missing tiles are retried this rarely in the saver (awake: 8 s)

static bool wx_wanted(void)
{
    const bool mode_ok = s_cfg.wx_mode == WX_AWAKE_SAVER || (s_cfg.wx_mode == WX_AWAKE && !s_in_saver);
    return mode_ok && (s_f.center_lat != 0 || s_f.center_lon != 0);
}

// the simplified overlay: newest frame only, no loop, dimmed
static bool wx_saver_view(void) { return s_in_saver && wx_wanted(); }

// raster basemap brightness of the current mode; maptiles caches tiles at this level, so it is applied on every mode change
static void apply_map_brightness(void)
{
    const radar_look_t lk = look();
    flights_map_apply_brightness(&lk);
}

static int wx_opacity_now(void)
{
    const radar_look_t lk = look();
    const int op = *lk.wx_opacity;
    return op < 1 ? 1 : op;
}

// the overlay colour setting as repaint key bits: mode in the top 2 bits of 26, the tint's r, g, b in the lower 24 (no collisions)
static uint32_t wx_color_key(void)
{
    const uint8_t *c = s_cfg.wx_color_rgb;
    return ((uint32_t)s_cfg.wx_color_mode << 24) | ((uint32_t)c[0] << 16) | ((uint32_t)c[1] << 8) | c[2];
}

// reuse_map: only the weather frame changed, so the cached map layer (basemap + vectors) is copied instead of rebuilt
static void draw_static_layer(bool reuse_map)
{
    lv_layer_t layer_s;
    int mv = map_view();
    const radar_look_t lk = look();
    const vm_theme_t *th = vm_theme_get(*lk.theme);
    vectormap_set_style(*lk.theme, *lk.map_layers, *lk.line_bright, *lk.line_width, s_sv_detail, lk.layer_bright);
    flights_map_log(mv, &lk, s_in_saver);
    const bool have_pos = s_f.center_lat != 0 || s_f.center_lon != 0;
    const bool wx = wx_wanted();
    const int r = view_nm();
    const float ppn = (float)R_PX / (r > 0 ? r : 25);
    int nvl;
    if (reuse_map && s_bgmap && s_bgmap_valid) {
        memcpy(s_cbuf, s_bgmap, CANVAS_SIZE * CANVAS_SIZE * 2);
        nvl = s_nvl;
    } else {
        lv_canvas_fill_bg(s_radar, lv_color_black(), LV_OPA_COVER);
        nvl = 0;
        s_map_complete = true;
        if (mv && have_pos)  // map first: weather, rings and labels are drawn on top of it
            nvl = flights_map_paint(mv, (uint16_t *)s_cbuf, CANVAS_SIZE, R_PX, s_f.center_lat, s_f.center_lon, ppn, r,
                                    names_hidden_by_radius() ? 0 : VM_MAX_LABELS, s_vl, &s_map_complete, &s_map_try_ms);  // 0: dots and markers stay, no names
        s_nvl = nvl;
        s_bgmap_valid = false;
        if (wx && s_cfg.wx_anim && !s_in_saver) {  // keep the map layer for the loop (only while it runs; allocated on demand)
            if (!s_bgmap) s_bgmap = heap_caps_aligned_alloc(64, CANVAS_SIZE * CANVAS_SIZE * 2, MALLOC_CAP_SPIRAM);
            if (s_bgmap) {
                memcpy(s_bgmap, s_cbuf, CANVAS_SIZE * CANVAS_SIZE * 2);
                s_bgmap_valid = true;
            }
        }
    }
    s_wx_complete = true;
    if (wx) {
        weather_set_color(s_cfg.wx_color_mode, s_cfg.wx_color_rgb);
        weather_render((uint16_t *)s_cbuf, CANVAS_SIZE, CANVAS_SIZE / 2, CANVAS_SIZE / 2, R_PX, s_f.center_lat, s_f.center_lon, ppn,
                       s_wx_idx, wx_opacity_now(), &s_wx_complete);
        s_wx_try_ms = lv_tick_get();
        if (s_in_saver)  // rare: once per frame arrival / retry, never per redraw of the radar
            ESP_LOGI("radar", "saver weather overlay painted: frame %u, opacity %d%%, complete %d", (unsigned)weather_frame_time(s_wx_idx),
                     wx_opacity_now(), (int)s_wx_complete);
    }
    lv_canvas_init_layer(s_radar, &layer_s);
    for (int i = 0; i < nvl; i++) {
        const bool dimmed = (mv & MV_DIM) != 0;
        uint32_t col = s_vl[i].airport ? th->label_apt : th->label;
        const int lpct = lk.layer_bright[s_vl[i].airport ? VM_LI_AIRPORT_IDX : VM_LI_CITY_IDX];  // names follow their layer's brightness
        if (dimmed) col = dim_rgb(col, 40 * s_sv_detail / 100 * lpct / 100);  // screensaver: dim text
        else if (!s_vl[i].airport && s_vl[i].rank > 1) col = dim_rgb(col, 85 * lpct / 100);  // small towns a little quieter
        else col = dim_rgb(col, lpct);
        // large cities get the big font (vectormap reserved a matching label box for rank 0-1 when awake)
        const lv_font_t *font = (!dimmed && !s_vl[i].airport && s_vl[i].rank <= 1) ? UI_FONT_M : UI_FONT_S;
        if (!dimmed)  // a dark 1 px shadow keeps the text readable over fills and lines
            draw_text(&layer_s, s_vl[i].text, s_vl[i].x + 1, s_vl[i].y + 1, 0x04070a, LV_OPA_COVER, font);
        draw_text(&layer_s, s_vl[i].text, s_vl[i].x, s_vl[i].y, col, LV_OPA_COVER, font);
    }
    lv_layer_t *layer = &layer_s;
    int cx = CANVAS_SIZE / 2, cy = CANVAS_SIZE / 2;
    int radius = view_nm();

    lv_draw_arc_dsc_t arc;
    lv_draw_arc_dsc_init(&arc);
    arc.center.x = cx; arc.center.y = cy;
    arc.start_angle = 0; arc.end_angle = 360;
    arc.width = 1;
    const int fp = face_pct();
    const uint32_t ring_text = dim_rgb(th->ring_text, fp);
    const int rings = *lk.rings;
    if (shows(RADAR_I_RINGS)) {
        arc.color = lv_color_hex(dim_rgb(th->ring, fp));
        for (int i = 1; i <= rings; i++) {
            arc.radius = R_PX * i / rings;
            lv_draw_arc(layer, &arc);
        }
        lv_draw_line_dsc_t ln;
        lv_draw_line_dsc_init(&ln);
        ln.width = 1;
        ln.color = lv_color_hex(dim_rgb(th->axis, fp));
        ln.p1.x = cx - R_PX; ln.p1.y = cy; ln.p2.x = cx + R_PX; ln.p2.y = cy;
        lv_draw_line(layer, &ln);
        ln.p1.x = cx; ln.p1.y = cy - R_PX; ln.p2.x = cx; ln.p2.y = cy + R_PX;
        lv_draw_line(layer, &ln);
    }
    if (shows(RADAR_I_COMPASS)) {  // compass marks sit just INSIDE the outer ring (the ring is the edge of the app)
        draw_text(layer, "N", cx - 5, cy - R_PX + 5, dim_rgb(th->north, fp), LV_OPA_COVER, UI_FONT_S);
        draw_text(layer, "E", cx + R_PX - 18, cy - 8, ring_text, LV_OPA_COVER, UI_FONT_S);
        draw_text(layer, "S", cx - 4, cy + R_PX - 24, ring_text, LV_OPA_COVER, UI_FONT_S);
        draw_text(layer, "W", cx - R_PX + 9, cy - 8, ring_text, LV_OPA_COVER, UI_FONT_S);
    }
    if (shows(RADAR_I_RINGS)) {  // zoomed out beyond the data feed: dashed ring where the aircraft data ends
        const int fr = s_f.radius_nm;
        if (fr > 0 && radius > fr) {
            const int rr = (int)((float)R_PX * fr / radius + 0.5f);
            if (rr >= 6) {
                arc.radius = rr; arc.width = 1; arc.color = lv_color_hex(dim_rgb(th->dash, fp));
                for (int a0 = 0; a0 < 360; a0 += 16) {
                    arc.start_angle = a0; arc.end_angle = a0 + 8;
                    lv_draw_arc(layer, &arc);
                }
                arc.start_angle = 0; arc.end_angle = 360;
            }
        }
    }
    char tmp[40];
    // distance labels along the vertical axis: they name the rings, so without rings there is nothing to label
    for (int i = 1; shows(RADAR_I_COMPASS) && shows(RADAR_I_RINGS) && i <= rings; i++) {
        float nm = (float)radius * i / rings;
        float v = s_cfg.unit_dist == UNIT_DIST_KM ? nm * 1.852f : s_cfg.unit_dist == UNIT_DIST_MI ? nm * 1.15078f : nm;
        if (i == rings) snprintf(tmp, sizeof(tmp), "%.0f %s", v, flights_unit_dist(&s_cfg));
        else snprintf(tmp, sizeof(tmp), "%.0f", v);
        int ly = (i == rings) ? cy - R_PX + 24 : cy - R_PX * i / rings + 4;  // outer label one row below the N mark
        draw_text(layer, tmp, cx + 7, ly, ring_text, LV_OPA_COVER, UI_FONT_S);
    }
    // (the weather source/time caption lives in the statistics overlay: long press on the radar)
    flights_analog_dial(layer, cx, cy, R_PX, shows(RADAR_I_COMPASS));
    flights_meteo_draw_ring(layer, cx, cy, R_PX, fp);
    if (shows(RADAR_I_OWN)) {
        arc.radius = 3; arc.width = 3; arc.color = lv_color_hex(dim_rgb(th->own, fp));  // own position
        lv_draw_arc(layer, &arc);
    }
    lv_canvas_finish_layer(s_radar, layer);
    memcpy(s_bg, s_cbuf, CANVAS_SIZE * CANVAS_SIZE * 2);
}

static void add_dyn(rect_t *list, int *n, int x1, int y1, int x2, int y2)
{
    if (*n >= MAX_DYN) { s_dyn_over = true; return; }
    if (x1 < 0) x1 = 0;
    if (y1 < 0) y1 = 0;
    if (x2 > CANVAS_SIZE - 1) x2 = CANVAS_SIZE - 1;
    if (y2 > CANVAS_SIZE - 1) y2 = CANVAS_SIZE - 1;
    if (x2 < x1 || y2 < y1) return;
    list[*n] = (rect_t){(int16_t)x1, (int16_t)y1, (int16_t)x2, (int16_t)y2};
    (*n)++;
}

static uint32_t hex_key(const char *hex)  // FNV-1a
{
    uint32_t h = 2166136261u;
    for (; *hex; hex++) h = (h ^ (uint8_t)*hex) * 16777619u;
    return h;
}

static void anim_reset(void)
{
    if (s_anim && (s_anim->hw || s_anim->n_fade)) memset(s_anim, 0, sizeof(*s_anim));
}

// Once per frame, before drawing: matches the list with the animation state. The drawn heading of every aircraft follows its track
// along the shortest arc, new ones get a birth time (fade-in), and one that left the list becomes a fade-out entry (it is drawn
// again in this very frame, so there is no gap). anim->slot[i] tells the state entry of list item i, -1 when the table is full.
static void anim_begin(uint32_t now, const flight_smooth_t *sp)
{
    anim_t *an = s_anim;
    for (int j = 0; j < an->hw; j++) an->st[j].seen = false;
    for (int i = 0; i < s_f.count; i++) {
        const aircraft_t *a = &s_f.list[i];
        const uint32_t key = hex_key(a->hex);
        int j = (i < an->hw && an->st[i].used && an->st[i].key == key) ? i : -1;  // the order rarely changes: try the same slot first
        for (int k = 0; j < 0 && k < an->hw; k++)
            if (an->st[k].used && an->st[k].key == key) j = k;
        an->slot[i] = (int16_t)j;
        if (j < 0) continue;
        ac_anim_t *st = &an->st[j];
        st->seen = true;
        float tgt = fmodf(a->track, 360.0f);
        if (tgt < 0) tgt += 360.0f;
        float dt = (float)(now - st->t_ms) / 1000.0f;
        if (dt > 1.0f) dt = 1.0f;  // after a pause the heading catches up at once
        float d = fmodf(tgt - st->hdg + 540.0f, 360.0f) - 180.0f;  // shortest arc, -180..180
        st->hdg += d * (1.0f - expf(-dt / sp->heading_tau_s));
        if (st->hdg < 0) st->hdg += 360.0f;
        if (st->hdg >= 360.0f) st->hdg -= 360.0f;
        st->t_ms = now;
    }
    for (int j = 0; j < an->hw; j++) {  // left the list
        ac_anim_t *st = &an->st[j];
        if (!st->used || st->seen) continue;
        if (st->vis && sp->fade_s > 0 && an->n_fade < FADE_MAX)
            an->fade[an->n_fade++] = (ac_fade_t){.e = st->e, .n = st->n, .hdg = st->hdg, .start_ms = now, .col = st->col, .kind = st->kind, .heavy = st->heavy};
        st->used = false;
    }
    int fj = 0;
    for (int i = 0; i < s_f.count; i++) {  // new ones take a free entry
        if (an->slot[i] >= 0) continue;
        while (fj < FLIGHTS_MAX && an->st[fj].used) fj++;
        if (fj >= FLIGHTS_MAX) break;
        float tgt = fmodf(s_f.list[i].track, 360.0f);
        if (tgt < 0) tgt += 360.0f;
        an->st[fj] = (ac_anim_t){.key = hex_key(s_f.list[i].hex), .t_ms = now, .born_ms = now, .hdg = tgt, .used = true, .seen = true};
        if (fj >= an->hw) an->hw = fj + 1;
        an->slot[i] = (int16_t)fj;
    }
}

// Aircraft that left the list: their icons fade out where they were last drawn (half a second of flight is under a pixel).
static void draw_fades(uint16_t *cbuf, uint32_t now, const flight_smooth_t *sp, int cx, int cy, float scale, int radius, rect_t *cur,
                       int *cur_n)
{
    anim_t *an = s_anim;
    const uint32_t fade_ms = (uint32_t)(sp->fade_s * 1000.0f);
    for (int k = an->n_fade - 1; k >= 0; k--) {
        const ac_fade_t *f = &an->fade[k];
        const uint32_t age = now - f->start_ms;
        if (age >= fade_ms) {
            an->fade[k] = an->fade[--an->n_fade];
            continue;
        }
        if (hypotf(f->e, f->n) > radius * 1.04f) continue;
        const uint8_t *m = fi_sprite_get((fi_kind_t)f->kind, f->heavy, heading_step(f->hdg, true));
        if (!m) continue;
        const float xf = cx + f->e * scale, yf = cy - f->n * scale;
        const int xs = (int)floorf(xf), ys = (int)floorf(yf);
        blit_mask_sub(cbuf, m, xs, ys, frac16(xf), frac16(yf), f->col, 255u * (fade_ms - age) / fade_ms);
        add_dyn(cur, cur_n, xs - FI_SPR_C, ys - FI_SPR_C, xs + FI_SPR_C, ys + FI_SPR_C);
    }
}

static void restore_rect(const rect_t *r)
{
    uint16_t *px = (uint16_t *)s_cbuf;
    const uint16_t *bg = (const uint16_t *)s_bg;
    for (int y = r->y1; y <= r->y2; y++)
        memcpy(px + y * CANVAS_SIZE + r->x1, bg + y * CANVAS_SIZE + r->x1, (r->x2 - r->x1 + 1) * 2);
}

// Bottom band of the glass (screen rows). Narrow partial flushes that reach the bottom edge glitched on the panel (picture jumping
// around the "S" mark at rotation 270), while repainting the whole object every frame never did. The area alignment is not the cause:
// the BSP rounder gives even start / odd end in LVGL coordinates and the window offsets are even, so the parity on the panel is the
// same. The cause inside the panel / QSPI path is not identified, so rectangles that reach the band are widened to full screen
// width: LVGL then flushes them as 8-row full-width strips, the very transfers of a whole-object repaint. At most 466 x 50 px
// per frame instead of 466 x 466. The start is a multiple of 8, the strip height of a full-width flush, so the strips line up.
#define BOTTOM_BAND_Y 416

static void invalidate_rect(const rect_t *r)
{
    if (r->x2 < r->x1 || r->y2 < r->y1) return;
    const lv_area_t canvas_rect = {r->x1, r->y1, r->x2, r->y2};
    bg_image_overlay_changed(&canvas_rect);  // an animated background has the radar composed into it: keep that in step
    lv_area_t ar;
    lv_obj_get_coords(s_radar, &ar);
    // the screensaver drift shifts the object with a style translation; cover both the plain and the shifted position
    int tx = lv_obj_get_style_translate_x(s_radar, 0), ty = lv_obj_get_style_translate_y(s_radar, 0);
    lv_area_t a = {ar.x1 + r->x1 + (tx < 0 ? tx : 0), ar.y1 + r->y1 + (ty < 0 ? ty : 0),
                   ar.x1 + r->x2 + (tx > 0 ? tx : 0), ar.y1 + r->y2 + (ty > 0 ? ty : 0)};
    if (a.y2 >= BOTTOM_BAND_Y) {  // screen coordinates: the glitch follows the glass, not the (shifted) canvas
        a.x1 = 0;
        a.x2 = lv_display_get_horizontal_resolution(lv_obj_get_display(s_radar)) - 1;
        if (a.y1 > BOTTOM_BAND_Y) a.y1 = BOTTOM_BAND_Y;  // identical bands are dropped by LVGL as already invalid
    }
    lv_obj_invalidate_area(s_radar, &a);
}

// Tells LVGL what changed this frame without ever overflowing its small invalid-area list (a full 466x466 flush is the worst case).
// Few rectangles: invalidated exactly. Many: they are merged through the 32 px tile bitmap into at most INV_MAX rectangles,
// and if even that is too many, one bounding box is used.
#define INV_MAX 20
#define PERF_SECTORS 8  // sweep sectors of the PERF log (45 degrees each)
static void invalidate_dirty(const rect_t *prev, int pn, const rect_t *cur, int cn)
{
    rect_t wr[64];  // runs of changed wedge tiles (horizontally merged)
    int wn = 0;
    bool wover = false;
    for (int ty_ = 0; ty_ < TILES_X; ty_++) {
        int tx_ = 0;
        while (tx_ < TILES_X) {
            int t = ty_ * TILES_X + tx_;
            if (!(s_wtiles[t >> 3] & (1u << (t & 7)))) { tx_++; continue; }
            int run = tx_;
            while (run + 1 < TILES_X) {
                int t2 = ty_ * TILES_X + run + 1;
                if (!(s_wtiles[t2 >> 3] & (1u << (t2 & 7)))) break;
                run++;
            }
            rect_t r = {(int16_t)(tx_ * TILE), (int16_t)(ty_ * TILE), (int16_t)((run + 1) * TILE - 1), (int16_t)((ty_ + 1) * TILE - 1)};
            if (r.x2 >= CANVAS_SIZE) r.x2 = CANVAS_SIZE - 1;
            if (r.y2 >= CANVAS_SIZE) r.y2 = CANVAS_SIZE - 1;
            if (wn < 64) wr[wn++] = r; else wover = true;
            tx_ = run + 1;
        }
    }
    if (!wover && wn + pn + cn <= INV_MAX) {  // the common case: exact rectangles
        for (int i = 0; i < wn; i++) invalidate_rect(&wr[i]);
        for (int i = 0; i < pn; i++) invalidate_rect(&prev[i]);
        for (int i = 0; i < cn; i++) invalidate_rect(&cur[i]);
        return;
    }
    uint8_t tb[TILE_BYTES];  // tile bitmap of everything that changed
    memcpy(tb, s_wtiles, sizeof(tb));
    for (int pass = 0; pass < 2; pass++) {
        const rect_t *l = pass ? cur : prev;
        const int n = pass ? cn : pn;
        for (int i = 0; i < n; i++)
            for (int ty_ = l[i].y1 / TILE; ty_ <= l[i].y2 / TILE; ty_++)
                for (int tx_ = l[i].x1 / TILE; tx_ <= l[i].x2 / TILE; tx_++) {
                    int t = ty_ * TILES_X + tx_;
                    tb[t >> 3] |= (uint8_t)(1u << (t & 7));
                }
    }
    rect_t mr[INV_MAX];
    int mn = 0;
    bool mover = false;
    int bx1 = CANVAS_SIZE, by1 = CANVAS_SIZE, bx2 = -1, by2 = -1;
    for (int ty_ = 0; ty_ < TILES_X; ty_++) {
        int tx_ = 0;
        while (tx_ < TILES_X) {
            int t = ty_ * TILES_X + tx_;
            if (!(tb[t >> 3] & (1u << (t & 7)))) { tx_++; continue; }
            int run = tx_;
            while (run + 1 < TILES_X) {
                int t2 = ty_ * TILES_X + run + 1;
                if (!(tb[t2 >> 3] & (1u << (t2 & 7)))) break;
                run++;
            }
            rect_t r = {(int16_t)(tx_ * TILE), (int16_t)(ty_ * TILE), (int16_t)((run + 1) * TILE - 1), (int16_t)((ty_ + 1) * TILE - 1)};
            if (r.x2 >= CANVAS_SIZE) r.x2 = CANVAS_SIZE - 1;
            if (r.y2 >= CANVAS_SIZE) r.y2 = CANVAS_SIZE - 1;
            if (r.x1 < bx1) bx1 = r.x1;
            if (r.y1 < by1) by1 = r.y1;
            if (r.x2 > bx2) bx2 = r.x2;
            if (r.y2 > by2) by2 = r.y2;
            bool merged = false;
            for (int k = 0; k < mn; k++)  // same columns as a rectangle that ends in the row above: grow it downwards
                if (mr[k].x1 == r.x1 && mr[k].x2 == r.x2 && mr[k].y2 == r.y1 - 1) { mr[k].y2 = r.y2; merged = true; break; }
            if (!merged) { if (mn < INV_MAX) mr[mn++] = r; else mover = true; }
            tx_ = run + 1;
        }
    }
    if (mover) {
        rect_t b = {(int16_t)bx1, (int16_t)by1, (int16_t)bx2, (int16_t)by2};
        invalidate_rect(&b);
    } else {
        for (int i = 0; i < mn; i++) invalidate_rect(&mr[i]);
    }
}

// Which aircraft get a label (and, in the crowded/continental views, a sprite): the label_count nearest, lowest, fastest or highest.
// The list is sorted by distance, so index order breaks ties in favor of the nearer aircraft. Recomputed only when the snapshot,
// the rank or the count changed (O(n * N) with n <= 100).
static bool s_lab[FLIGHTS_MAX];

static void update_label_set(void)
{
    static uint32_t s_key = UINT32_MAX;
    const uint32_t key = s_snap_ms * 31u + (uint32_t)s_f.count * 7u + s_cfg.label_rank * 1000003u + s_cfg.label_count * 65537u;
    if (key == s_key) return;
    s_key = key;
    const int n = s_f.count < FLIGHTS_MAX ? s_f.count : FLIGHTS_MAX;
    memset(s_lab, 0, sizeof(s_lab));
    int want = s_cfg.label_count;
    if (s_cfg.label_rank == LABELRANK_NEAREST) {
        for (int i = 0; i < n && i < want; i++) s_lab[i] = true;
        return;
    }
    for (int picked = 0; picked < want; picked++) {
        int best = -1;
        float bv = 0;
        for (int i = 0; i < n; i++) {
            const aircraft_t *a = &s_f.list[i];
            if (s_lab[i] || a->on_ground) continue;
            float v;  // larger is better
            if (s_cfg.label_rank == LABELRANK_FASTEST) {
                if (a->gs_kn <= 0) continue;
                v = a->gs_kn;
            } else {
                if (a->alt_ft < 0) continue;
                v = s_cfg.label_rank == LABELRANK_LOWEST ? -(float)a->alt_ft : (float)a->alt_ft;
            }
            if (best < 0 || v > bv) { best = i; bv = v; }  // strict '>' keeps the nearer aircraft on ties
        }
        if (best < 0) break;
        s_lab[best] = true;
    }
}

// ---- trails, drawn straight into the canvas buffer like the icons. A trail fades continuously from the aircraft to zero at its tail, so it
// does not end in a visible cut when the oldest point drops off. Doing that with one lv_draw_line per piece cost 250-400 ms per frame with 38
// aircraft (7 frames per 5 s); this rasterizer needs well under a millisecond for the same picture.
static void trail_put(uint16_t *cbuf, int x, int y, uint16_t col, uint32_t cov, uint32_t opa)
{
    if ((unsigned)x >= CANVAS_SIZE || (unsigned)y >= CANVAS_SIZE) return;
    uint32_t al = (cov * opa + 1023) >> 11;  // coverage 0..255 and opacity 0..255 -> blend weight 0..32
    if (al > 32) al = 32;
    if (al) {
        uint16_t *p = cbuf + y * CANVAS_SIZE + x;
        *p = blend565(*p, col, al);
    }
}

// Anti-aliased (Wu) line; the opacity runs linearly from o0 at the first point to o1 at the last. `thick` makes it 2 px wide.
static void trail_line(uint16_t *cbuf, int x0, int y0, int x1, int y1, uint16_t col, uint32_t o0, uint32_t o1, bool thick)
{
    const bool steep = abs(y1 - y0) > abs(x1 - x0);
    if (steep) { int t = x0; x0 = y0; y0 = t; t = x1; x1 = y1; y1 = t; }  // walk along the longer axis
    if (x0 > x1) {
        int t = x0; x0 = x1; x1 = t;
        t = y0; y0 = y1; y1 = t;
        const uint32_t o = o0; o0 = o1; o1 = o;
    }
    const int dx = x1 - x0;
    const int32_t grad = dx ? (int32_t)(((int64_t)(y1 - y0) << 16) / dx) : 0;  // 16.16 fixed point
    int32_t yy = (int32_t)y0 << 16;
    for (int x = x0; x <= x1; x++, yy += grad) {
        const uint32_t opa = dx ? (o0 * (uint32_t)(x1 - x) + o1 * (uint32_t)(x - x0)) / (uint32_t)dx : o1;
        const int y = yy >> 16;
        const uint32_t f = (uint32_t)(yy >> 8) & 0xff;  // coverage that spills onto the next row
        const uint32_t rows[3] = {255 - f, thick ? 255u : f, thick ? f : 0u};
        for (int r = 0; r < 3; r++) {
            if (!rows[r]) continue;
            if (steep) trail_put(cbuf, y + r, x, col, rows[r], opa);
            else trail_put(cbuf, x, y + r, col, rows[r], opa);
        }
    }
}

static uint32_t trail_opacity(int point, int n)  // 0 at the tail end, TRAIL_OPA_MAX at the aircraft; ease-out keeps most of the trail bright
{
    const float t = (float)point / (float)n;
    return (uint32_t)lroundf(TRAIL_OPA_MAX * t * (2.0f - t));
}

static void draw_trails(uint16_t *cbuf, const radar_look_t *lk, int cx, int cy, float scale, int radius, bool lod, rect_t *cur, int *cur_n)
{
    const bool thick = radius >= TRAIL_THICK_FROM_NM;
    for (int i = 0; i < s_f.count; i++) {
        const aircraft_t *a = &s_f.list[i];
        if (!a->trail_n) continue;
        if (lod && i >= TRAIL_LOD_ICONS && !s_lab[i]) continue;  // no trails for the plain dots (beyond the nearest ones)
        const uint32_t rgb = aircraft_color(a);
        const uint16_t col = (uint16_t)(((rgb >> 8) & 0xF800) | ((rgb >> 5) & 0x07E0) | ((rgb >> 3) & 0x001F));
        int cur_x, cur_y;
        to_screen(a, cx, cy, scale, s_cfg.smooth, &cur_x, &cur_y);
        // the feed keeps the longer of the two lengths; this look draws only its own number of the newest points
        const int tn = a->trail_n < *lk->trails ? a->trail_n : *lk->trails;
        if (tn < 1) continue;
        const int t0 = a->trail_n - tn;
        int px = 0, py = 0;
        int bx1 = 32767, by1 = 32767, bx2 = -1, by2 = -1;
        for (int k = 0; k <= tn; k++) {
            int x, y;
            if (k < tn) {
                x = cx + (int)lroundf(a->trail[t0 + k].east * scale);
                y = cy - (int)lroundf(a->trail[t0 + k].north * scale);
            } else {
                x = cur_x;
                y = cur_y;
            }
            if (x < bx1) bx1 = x;
            if (x > bx2) bx2 = x;
            if (y < by1) by1 = y;
            if (y > by2) by2 = y;
            if (k > 0) trail_line(cbuf, px, py, x, y, col, trail_opacity(k - 1, tn), trail_opacity(k, tn), thick);
            px = x;
            py = y;
        }
        const int pad = TRAIL_RECT_PAD;
        add_dyn(cur, cur_n, bx1 - pad, by1 - pad, bx2 + pad, by2 + pad);
    }
}

// Radar clock drawn into the canvas (ui_cfg_t.aircraft_over_clock): after the sweep and before the sprites, trails and labels, so
// aircraft cover the time. The saver clock tick and the bounce timer own this state; the render only draws it.
typedef struct {
    bool on;
    char txt[16];
    const lv_font_t *font;
    uint32_t rgb;
    int cx, cy, w, h;  // box center and text size in canvas pixels (the canvas is centered on the 466x466 screen)
} canvas_clock_t;
static canvas_clock_t s_clk;
#define CLOCK_BOX_PAD 3  // anti-aliased glyph edges

static void draw_canvas_clock(rect_t *cur, int *cur_n)
{
    if (!s_clk.on) return;
    lv_layer_t layer;
    lv_canvas_init_layer(s_radar, &layer);  // own pass: the sprites are blitted straight into the buffer afterwards
    lv_draw_label_dsc_t d;
    lv_draw_label_dsc_init(&d);
    d.text = s_clk.txt;
    d.text_local = 1;
    d.font = s_clk.font;
    d.color = lv_color_hex(s_clk.rgb);
    d.align = LV_TEXT_ALIGN_CENTER;
    const lv_area_t a = {s_clk.cx - s_clk.w / 2 - CLOCK_BOX_PAD, s_clk.cy - s_clk.h / 2, s_clk.cx - s_clk.w / 2 + s_clk.w + CLOCK_BOX_PAD,
                         s_clk.cy - s_clk.h / 2 + s_clk.h - 1};
    lv_draw_label(&layer, &d, &a);
    lv_canvas_finish_layer(s_radar, &layer);
    add_dyn(cur, cur_n, a.x1, a.y1, a.x2, a.y2);
}

// Analog hands: own layer pass for the same reason as the canvas clock; every drawn box goes to the dirty list so restore_rect
// repaints the cached dial under it next frame.
static void draw_analog_hands(rect_t *cur, int *cur_n)
{
    if (!flights_analog_on()) return;
    lv_layer_t layer;
    lv_canvas_init_layer(s_radar, &layer);
    lv_area_t boxes[AFACE_MAX_BOXES];
    const int n = flights_analog_hands(&layer, CANVAS_SIZE / 2, CANVAS_SIZE / 2, R_PX, boxes, AFACE_MAX_BOXES);
    lv_canvas_finish_layer(s_radar, &layer);
    for (int i = 0; i < n; i++) add_dyn(cur, cur_n, boxes[i].x1, boxes[i].y1, boxes[i].x2, boxes[i].y2);
}

void flights_render_radar(void)
{
    if (!s_cbuf || !s_radar || !s_bg || !s_pix || !s_dyn) return;
    int64_t t_start = esp_timer_get_time();
    const int view = view_nm();  // target radius: the static layer (map, rings) is built for it once the easing has arrived
    uint32_t now0 = lv_tick_get();
    const radar_look_t lk = look();
    const bool names_hidden = names_hidden_by_radius();
    static int8_t s_names_state = -1, s_labels_state = -1;  // last logged state; -1 = not logged yet
    if (s_names_state != (int8_t)names_hidden) {
        s_names_state = names_hidden;
        ESP_LOGI("radar", "map names %s: view %d nm, limit %u nm", names_hidden ? "hidden" : "shown", view, (unsigned)s_cfg.names_max_nm);
    }
    if (s_labels_state != (int8_t)label_hidden_by_radius()) {
        s_labels_state = label_hidden_by_radius();
        ESP_LOGI("radar", "aircraft labels %s: view %d nm, limit %u nm", s_labels_state ? "hidden" : "shown", view, (unsigned)s_cfg.label_max_nm);
    }
    uint64_t key = (uint64_t)*lk.rings * 4 + s_cfg.unit_dist + (names_hidden ? 0x80000u : 0);  // names are part of the cached layer; the radius is handled below (debounced)
    key = key * 1000003u + (uint32_t)((s_f.radius_nm > 0 && view > s_f.radius_nm) ? s_f.radius_nm : 0);  // data-range ring
    key = key * 1000003u + (uint64_t)(*lk.theme | (*lk.line_bright << 8) | (*lk.line_width << 16)) + ((uint64_t)*lk.map_layers << 24);  // look of map + radar face
    key = key * 1000003u + layer_bright_hash(lk.layer_bright);  // per-layer brightness
    key = key * 1000003u + items_now() + (s_in_saver ? 0x100u : 0) + ((uint64_t)face_pct() << 9);  // radar parts + brightness of the face
    key = key * 1000003u + flights_analog_key();  // the dial is part of the cached layer
    key = key * 1000003u + flights_meteo_key();   // so is the wind arrow on the ring
    int mv = map_view();
    key = flights_map_key(key, mv, &lk, s_f.center_lat, s_f.center_lon);
    const uint32_t gen = (mv & MV_TILES) ? maptiles_generation() : 0;
    // weather overlay: frame to show (the loop steps every 700 ms, 1.8 s on the newest frame), and the state the layer depends on
    const bool wx = wx_wanted();
    if (wx && weather_frame_count() > 0) {
        const int nf = weather_frame_count();
        if (s_cfg.wx_anim && nf > 1 && !s_in_saver) {  // no loop in the saver: the newest frame only
            if (s_wx_idx >= nf) s_wx_idx = nf - 1;
            if (now0 - s_wx_step_ms >= (s_wx_idx == nf - 1 ? 1800u : 700u)) {
                s_wx_idx = (s_wx_idx + 1) % nf;
                s_wx_step_ms = now0;
            }
        } else {
            s_wx_idx = nf - 1;
        }
    }
    const uint64_t wkey = wx ? 1u + ((uint64_t)wx_opacity_now() << 8) + ((uint64_t)weather_frame_time(s_wx_idx) << 16) : 0;
    const uint32_t ckey = wx_color_key();  // separate from wkey: the frame time already uses its upper bits
    const uint32_t wgen = wx ? weather_generation() : 0;
    if (view != s_seen_radius) { s_seen_radius = view; s_seen_radius_ms = now0; }
    // Rebuilding the static layer (map, rings, labels) is expensive: kind / center / saver changes rebuild at once, a zoom change
    // only after the radius was stable for 150 ms (dragging the arc), and arriving map tiles at most once per second.
    bool rebuild = key != s_static_key;
    if (!rebuild && view != s_static_radius && !zoom_animating() && now0 - s_seen_radius_ms >= 150) rebuild = true;
    if (!rebuild && (mv & MV_TILES)) {
        if (gen != s_static_gen && now0 - s_static_ms >= 1000) rebuild = true;
        else if (!s_map_complete && now0 - s_map_try_ms > 8000) rebuild = true;  // retry missing tiles now and then
    }
    bool wx_rebuild = false;  // only the weather changed: the cached map layer can be reused
    if (!rebuild && wx) {
        if (wkey != s_wx_key || ckey != s_wx_ckey) wx_rebuild = true;  // other frame, opacity, colour, or the overlay was just switched on
        else if (wgen != s_static_wgen && now0 - s_static_ms >= 1000) wx_rebuild = true;  // new tiles / frame list
        else if (!s_wx_complete && now0 - s_wx_try_ms > (s_in_saver ? WX_SAVER_RETRY_MS : 8000u)) wx_rebuild = true;  // retry missing tiles now and then
    }
    if (!rebuild && !wx && s_wx_key != 0 && s_wx_key != ~0ULL) wx_rebuild = true;  // overlay switched off: repaint without it
    if (rebuild || wx_rebuild) {
        draw_static_layer(!rebuild);
        s_wx_key = wkey;
        s_wx_ckey = ckey;
        s_static_gen = gen;
        s_static_wgen = wgen;
        s_static_key = key;
        s_static_radius = view;
        s_static_ms = now0;
        s_full = true;
        s_prev_n = 0;
        s_prev_head = -1;
    }
    if (s_full) {
        memcpy(s_cbuf, s_bg, CANVAS_SIZE * CANVAS_SIZE * 2);
        s_prev_n = 0;
        s_prev_head = -1;
    }
    for (int i = 0; i < s_prev_n; i++) restore_rect(&s_prev[i]);  // erase last frame's icons / labels / trails

    uint32_t now = lv_tick_get();
    float sweep_deg = 0;
    if (sweep_on()) {
        sweep_deg = fmodf((float)now / (*lk.sweep_s * 1000.0f) * 360.0f, 360.0f);
        const bool clock_sweep = flights_analog_sweep_deg(&sweep_deg);  // radar clock: one turn a minute, in step with the seconds
        const float pos = sweep_deg * (256.0f / 360.0f);
        wedge_update((int)pos & 255, (int)((pos - floorf(pos)) * 256.0f) & 255, *lk.sweep_style == SWEEP_BEAM ? 3 : WEDGE_N, clock_sweep ? CLOCK_SWEEP_TAIL_PCT : 100);
    } else if (s_prev_head >= 0) {
        wedge_update(-1, 0, 0, 100);  // sweep was switched off: remove the old wedge
    }

    int cx = CANVAS_SIZE / 2, cy = CANVAS_SIZE / 2;
    const bool labels_hidden = label_hidden_by_radius();  // evaluated per frame: s_lab[] stays radius-independent
    const float radius_f = zoom_view_nm_f();  // the animated radius: aircraft glide while the static layer waits for the end
    const int radius = (int)(radius_f + 0.5f);
    float scale = (float)R_PX / radius_f;
    bool blink = (now / 400) % 2 == 0;
    rect_t *cur = s_cur_rects;
    int cur_n = 0;
    // every aircraft gets its icon at every zoom; only when more than ICON_MAX are shown do the farthest ones (the list is sorted
    // by distance) fall back to plain dots, unless they carry a label / are selected / are in an alert state
    enum { ICON_MAX = 70, ICON_NEW_PER_FRAME = 4 };  // new sprite masks rasterized per frame
    const bool lod = s_f.count > ICON_MAX;
    update_label_set();

    draw_canvas_clock(cur, &cur_n);
    draw_analog_hands(cur, &cur_n);  // under the trails and icons: aircraft fly over the hands
    if (shows(RADAR_I_AIRCRAFT) && shows(RADAR_I_TRAILS)) draw_trails((uint16_t *)s_cbuf, &lk, cx, cy, scale, radius, lod, cur, &cur_n);  // under the icons

    // --- aircraft icons: cached sprite masks blended straight into the canvas (far ones first, near ones on top)
    static int16_t s_ax[FLIGHTS_MAX], s_ay[FLIGHTS_MAX];
    static bool s_vis[FLIGHTS_MAX];
    const bool show_ac = shows(RADAR_I_AIRCRAFT);
    {
        uint16_t *cbuf = (uint16_t *)s_cbuf;
        // wide views (500 nm and more) use the smallest sprite so that many icons stay readable
        const int ssz = radius >= 500 ? 1 : (*lk.icon_size >= 1 && *lk.icon_size <= 3 ? *lk.icon_size : 2);
        // few aircraft in view (close zoom) get larger icons; the count uses the distance from the center, not the extrapolated position
        int in_view = 0;
        if (show_ac)
            for (int i = 0; i < s_f.count; i++)
                if (s_f.list[i].dist_nm <= radius) in_view++;
        fi_frame_begin(ICON_NEW_PER_FRAME, ssz - 1, fi_boost_for_count(in_view));
        const flight_smooth_t *sp = flights_smooth_params(s_cfg.smooth);
        const bool anim = s_anim && show_ac && sp->heading_tau_s > 0;  // drawn heading, fades
        if (anim) {
            anim_begin(now, sp);
            draw_fades(cbuf, now, sp, cx, cy, scale, radius, cur, &cur_n);
        } else {
            anim_reset();
        }
        const uint32_t fade_in_ms = (uint32_t)(sp->fade_s * 1000.0f);
        for (int i = s_f.count - 1; i >= 0; i--) {
            const aircraft_t *a = &s_f.list[i];
            s_vis[i] = false;
            ac_anim_t *as = anim && s_anim->slot[i] >= 0 ? &s_anim->st[s_anim->slot[i]] : NULL;
            if (as) as->vis = false;
            if (!show_ac) continue;
            float ee, nn;
            flights_extrapolate_lvl(a, s_cfg.smooth ? snap_age_s() : 0, s_cfg.smooth, &ee, &nn);
            if (hypotf(ee, nn) > radius * 1.04f) continue;
            const float xf = (float)cx + ee * scale, yf = (float)cy - nn * scale;
            int x = cx + (int)lroundf(ee * scale), y = cy - (int)lroundf(nn * scale);
            s_ax[i] = (int16_t)x;
            s_ay[i] = (int16_t)y;
            s_vis[i] = true;
            uint32_t opa = 255;
            if (sweep_on()) {  // echo: bright when the sweep has just passed, then fades
                float brg = atan2f(ee, nn) * 180.0f / (float)M_PI;
                if (brg < 0) brg += 360;
                float delta = fmodf(sweep_deg - brg + 360.0f, 360.0f);  // degrees since the sweep passed
                if (*lk.sweep_style == SWEEP_DUAL) delta = fmodf(delta, 180.0f);  // two beams: the nearer one counts
                opa = (uint32_t)(255.0f * (0.28f + 0.72f * expf(-delta / 150.0f)));
            }
            if (lod && i >= ICON_MAX && !s_lab[i] && !(s_sel[0] && !strcmp(a->hex, s_sel)) &&
                !(a->flags & (FLIGHT_F_EMERGENCY | FLIGHT_F_HIGHLIGHT)) && !(s_f.alert && !strcmp(a->hex, s_f.alert_hex))) {
                draw_dot(cbuf, x, y, aircraft_color(a), opa);
                add_dyn(cur, &cur_n, x - 2, y - 2, x + 2, y + 2);
                continue;
            }
            if (as && fade_in_ms) {  // new aircraft: fade in
                const uint32_t born = now - as->born_ms;
                if (born < fade_in_ms) opa = opa * born / fade_in_ms;
            }
            const int hb = heading_step(as ? as->hdg : a->track, sp->fine_heading);
            const bool heavy = a->cat[0] == 'A' && a->cat[1] == '5';
            const fi_kind_t kind = fi_kind_of(a);
            const uint8_t *m = fi_sprite_get(kind, heavy, hb);
            if (!m) {  // sprite not ready yet (or no memory): a dot for now
                draw_dot(cbuf, x, y, aircraft_color(a), opa);
                add_dyn(cur, &cur_n, x - 2, y - 2, x + 2, y + 2);
                continue;
            }
            uint32_t rgb = aircraft_color(a);
            uint16_t col = (uint16_t)(((rgb >> 8) & 0xF800) | ((rgb >> 5) & 0x07E0) | ((rgb >> 3) & 0x001F));
            if (as) { as->vis = true; as->e = ee; as->n = nn; as->col = col; as->kind = (uint8_t)kind; as->heavy = heavy; }
            if (sp->subpixel) {  // the icon sits on the exact position: the rectangle follows the floor, the mask the fraction
                const int xs = (int)floorf(xf), ys = (int)floorf(yf);
                blit_mask_sub(cbuf, m, xs, ys, frac16(xf), frac16(yf), col, opa);
                add_dyn(cur, &cur_n, xs - FI_SPR_C, ys - FI_SPR_C, xs + FI_SPR_C, ys + FI_SPR_C);
            } else {
                blit_mask(cbuf, m, x, y, col, opa);
                add_dyn(cur, &cur_n, x - FI_SPR_C, y - FI_SPR_C, x + FI_SPR_C, y + FI_SPR_C);
            }
        }
    }

    lv_layer_t layer_s;
    lv_canvas_init_layer(s_radar, &layer_s);
    lv_layer_t *layer = &layer_s;
    lv_draw_arc_dsc_t arc;
    lv_draw_arc_dsc_init(&arc);
    arc.start_angle = 0; arc.end_angle = 360;

    // --- selection / alert rings and labels (few objects, drawn with LVGL)
    for (int i = s_f.count - 1; i >= 0; i--) {
        if (!s_vis[i]) continue;
        const aircraft_t *a = &s_f.list[i];
        int x = s_ax[i], y = s_ay[i];
        bool sel = s_sel[0] && !strcmp(a->hex, s_sel);
        bool alert = s_f.alert && !strcmp(a->hex, s_f.alert_hex);
        if (sel || alert || (a->flags & (FLIGHT_F_EMERGENCY | FLIGHT_F_HIGHLIGHT))) {
            arc.center.x = x; arc.center.y = y;
            arc.radius = alert ? (blink ? 17 : 14) : 15;
            arc.width = 2;
            arc.opa = LV_OPA_COVER;
            arc.color = sel ? lv_color_white() : (a->flags & FLIGHT_F_EMERGENCY) ? lv_color_hex(0xff4d4d)
                        : alert ? lv_color_hex(0xffa030) : lv_color_hex(0xffe066);
            if (!((a->flags & FLIGHT_F_EMERGENCY) && !blink)) lv_draw_arc(layer, &arc);
        }
        // labels
        if (*lk.labels != LABEL_NONE && ((s_lab[i] && !labels_hidden) || sel) && shows(RADAR_I_LABELS)) {
            char alt[16], t[32];
            flights_fmt_alt(&s_cfg, a, alt, sizeof(alt));
            switch (*lk.labels) {
            case LABEL_TYPE: snprintf(t, sizeof(t), "%s", a->type[0] ? a->type : a->callsign); break;
            case LABEL_ALT: snprintf(t, sizeof(t), "%s", alt); break;
            case LABEL_CALLSIGN_ALT: snprintf(t, sizeof(t), "%s %s", a->callsign, alt); break;
            default: snprintf(t, sizeof(t), "%s", a->callsign);
            }
            draw_text(layer, t, x + 12, y - 8, sel ? 0xffffff : 0xa0a8b2, LV_OPA_COVER, UI_FONT_S);
            add_dyn(cur, &cur_n, x + 10, y - 10, x + 10 + 132, y + 12);
        }
    }
    lv_canvas_finish_layer(s_radar, layer);

    // --- tell LVGL what changed
    static int last_tx, last_ty;
    int tx = lv_obj_get_style_translate_x(s_radar, 0), ty = lv_obj_get_style_translate_y(s_radar, 0);
    bool moved = tx != last_tx || ty != last_ty;  // only while the picture glides; otherwise partial updates suffice
    last_tx = tx;
    last_ty = ty;
    if (s_full || moved) {
        bg_image_overlay_changed(NULL);
        lv_obj_invalidate(s_radar);
    } else {
        invalidate_dirty(s_prev, s_prev_n, cur, cur_n);
    }
    memcpy(s_prev, cur, cur_n * sizeof(rect_t));
    s_prev_n = cur_n;
    s_full = false;
    if (s_dyn_over) {  // too many moving parts to track: repaint the whole canvas next frame
        s_dyn_over = false;
        s_full = true;
        bg_image_overlay_changed(NULL);
        lv_obj_invalidate(s_radar);
    }

    static int64_t acc_us, last_log;
    static int frames;
    // per 45-degree sweep sector (0 = north, 4 = south): frame count and render time, to see whether one direction is slower
    static int sec_n[PERF_SECTORS], sec_max[PERF_SECTORS];
    static int64_t sec_us[PERF_SECTORS];
    static int full_frames, worst_us, worst_deg, cur_max;
    int64_t took = esp_timer_get_time() - t_start;
    s_render_ema_us = s_render_ema_us ? (s_render_ema_us * 7 + (int)took) / 8 : (int)took;
    s_fps_frames++;
    acc_us += took;
    frames++;
    const int sec = (int)(sweep_deg / (360.0f / PERF_SECTORS)) % PERF_SECTORS;
    sec_n[sec]++;
    sec_us[sec] += took;
    if (took > sec_max[sec]) sec_max[sec] = (int)took;
    if (s_full || moved) full_frames++;
    if (cur_n > cur_max) cur_max = cur_n;
    if (took > worst_us) { worst_us = (int)took; worst_deg = (int)sweep_deg; }
    if (esp_timer_get_time() - last_log > 5000000) {
        ESP_LOGI("radar", "PERF: %d frames in 5 s, avg render %d us (%d aircraft), worst %d us at %d deg, full %d, dyn rects max %d",
                 frames, (int)(acc_us / frames), s_f.count, worst_us, worst_deg, full_frames, cur_max);
        char b[PERF_SECTORS * 16];
        int len = 0;
        for (int i = 0; i < PERF_SECTORS && len < (int)sizeof(b); i++)
            len += snprintf(b + len, sizeof(b) - len, " %d:%d/%d", i * 360 / PERF_SECTORS, sec_n[i] ? (int)(sec_us[i] / sec_n[i]) : 0, sec_max[i]);
        ESP_LOGI("radar", "PERF sectors (deg:avg/max us):%s", b);
        acc_us = 0; frames = 0; last_log = esp_timer_get_time();
        memset(sec_n, 0, sizeof(sec_n)); memset(sec_max, 0, sizeof(sec_max)); memset(sec_us, 0, sizeof(sec_us));
        full_frames = worst_us = worst_deg = cur_max = 0;
    }
}

// ---------- UI update ----------
static void update_card(void)
{
    const aircraft_t *a = find_sel();
    if (s_show_list) a = NULL;
    flights_card_update(a, &s_cfg);
}

#define LIST_ROWS 24  // nearest aircraft in the (scrollable) list
static void cell(int r, int c, const char *t)  // only touch the table when the text changed (spares allocations)
{
    const char *o = lv_table_get_cell_value(s_table, r, c);
    if (!o || strcmp(o, t)) lv_table_set_cell_value(s_table, r, c, t);
}

static void update_list(void)
{
    char head[16];
    snprintf(head, sizeof(head), "%s", flights_unit_dist(&s_cfg));
    cell(0, 3, head);
    if (lv_table_get_row_count(s_table) != LIST_ROWS + 1) lv_table_set_row_count(s_table, LIST_ROWS + 1);
    for (int r = 0; r < LIST_ROWS; r++) {
        if (r < s_f.count) {
            const aircraft_t *a = &s_f.list[r];
            char alt[16], d[12];
            flights_fmt_alt(&s_cfg, a, alt, sizeof(alt));
            float dv = s_cfg.unit_dist == UNIT_DIST_KM ? a->dist_nm * 1.852f : s_cfg.unit_dist == UNIT_DIST_MI ? a->dist_nm * 1.15078f : a->dist_nm;
            snprintf(d, sizeof(d), "%.1f", dv);
            cell(r + 1, 0, a->callsign);
            cell(r + 1, 1, a->type);
            cell(r + 1, 2, alt);
            cell(r + 1, 3, d);
        } else {
            for (int c = 0; c < 4; c++) cell(r + 1, c, "");
        }
    }
}


// Smooth sweep: aim for 25 fps, but never spend more than ~40% of the time rendering (the idle task, Wi-Fi and the watchdog need the rest)
static void frame_tick(lv_timer_t *t)
{
    if (s_show_list) return;
    flights_render_radar();
    uint32_t want = (uint32_t)(s_render_ema_us * 5 / 2000);
    if (want < s_base_ms) want = s_base_ms;
    if (want > 1000) want = 1000;
    if (s_frame && (want > s_cur_ms + 8 || want + 8 < s_cur_ms)) { s_cur_ms = want; lv_timer_set_period(s_frame, want); }
}

// Frame period follows what actually moves: a 10-30 s sweep needs few frames, aircraft move well under a pixel per second,
// and the dimmed screensaver needs even fewer. Idle time between frames also lets the idle task (and the watchdog) run.
static void apply_frame_rate(void)
{
    if (!s_frame) return;
    uint32_t ms;
    // at 30+ s per turn the beam moves well under a degree per frame, so a few frames per second look just as smooth
    if (s_in_saver) ms = sweep_on() ? 100 : shows(RADAR_I_AIRCRAFT) ? 600 : 1000;  // no sweep, no aircraft: nothing moves
    else if (sweep_on()) ms = FRAME_MS;
    else if (s_cfg.smooth || s_f.alert || shows(RADAR_I_TRAILS)) ms = 400;
    else ms = 1000;
    // the smoother levels redraw faster, but only while something moves (a corrected position, a turn, a fade are all in motion too)
    const flight_smooth_t *sp = flights_smooth_params(s_cfg.smooth);
    if (sp->frame_ms && sp->frame_ms < ms && shows(RADAR_I_AIRCRAFT)) {
        bool moving = s_anim && s_anim->n_fade > 0;
        for (int i = 0; i < s_f.count && !moving; i++) moving = flights_aircraft_moves(&s_f.list[i]);
        if (moving) ms = sp->frame_ms;
    }
    if (ms == s_base_ms) return;  // unchanged: leave the timer alone, or frame_tick's slow-down would be undone every second
    s_base_ms = ms;
    uint32_t adaptive = (uint32_t)(s_render_ema_us * 5 / 2000);  // same bound as frame_tick: at most ~40% of the time spent rendering
    if (adaptive > 1000) adaptive = 1000;
    s_cur_ms = ms > adaptive ? ms : adaptive;
    lv_timer_set_period(s_frame, s_cur_ms);
}

static lv_obj_t *mk_label(lv_obj_t *p, const lv_font_t *f, uint32_t col);

// ---------- statistics overlay (long press on the radar; tap = next page, last tap closes) ----------
static lv_obj_t *s_scr;
static lv_obj_t *s_stats, *s_stats_t, *s_stats_k, *s_stats_v;
static int s_stats_page;           // 0 = hidden, 1 = radar, 2 = system
static bool s_long_fired;          // a long press just opened the overlay: swallow the CLICKED event that follows its release
static uint32_t s_fps_prev_frames, s_fps_prev_ms;

static void stats_update(void)
{
    if (!s_stats || !s_stats_page) return;
    char k[256], v[256], t[24];
    const uint32_t now = lv_tick_get();
    if (s_stats_page == 1) {
        settings_t st;
        settings_get(&st);
        const int fetch = s_f.radius_nm, view = view_nm();
        char wx[28];
        strlcpy(wx, TR("off", "wył."), sizeof(wx));
        if (s_cfg.wx_mode) {
            const int nf = weather_frame_count();
            const uint32_t ft = nf > 0 ? weather_frame_time(nf - 1) : 0;
            if (ft) {
                time_t tt = (time_t)ft;
                struct tm tmv;
                localtime_r(&tt, &tmv);
                snprintf(wx, sizeof(wx), TR("%02d:%02d (%d fr.)", "%02d:%02d (%d kl.)"), tmv.tm_hour, tmv.tm_min, nf);
            } else {
                snprintf(wx, sizeof(wx), "%s", TR("loading...", "ładowanie..."));
            }
        }
        char fs[64];  // clipped to the column width below (25 bytes, never inside a two-byte Polish letter)
        feed_status_text(fs, sizeof(fs));
        if (strlen(fs) > 25) {
            fs[25] = 0;
            if ((uint8_t)fs[24] >= 0xC0) fs[24] = 0;
        }
        char age[12] = "--";
        if (s_f.age_ms != UINT32_MAX) snprintf(age, sizeof(age), "%u s", (unsigned)(s_f.age_ms / 1000));
        char src[40];  // the feed in use; the configured one too when another feed has taken over
        const char *used = flights_source_name(flights_source_in_use()), *set = flights_source_name(s_cfg.source);
        if (strcmp(used, set)) snprintf(src, sizeof(src), TR("%s (set %s)", "%s (wybrane %s)"), used, set);
        else strlcpy(src, used, sizeof(src));
        snprintf(k, sizeof(k), "%s", TR("Aircraft\nLimit\nData radius\nView radius\nSource\nRefresh\nLast update\nFeed\nWeather",
                                        "Samoloty\nLimit\nPromień danych\nPromień widoku\nŹródło\nOdświeżanie\nAktualizacja\nDane\nPogoda"));
        snprintf(v, sizeof(v), TR("%d / %d\n%u\n%d nm / %d km\n%d nm / %d km\n%s\n%u s\n%s ago\n%s\nRainViewer %s",
                                  "%d / %d\n%u\n%d nm / %d km\n%d nm / %d km\n%s\n%u s\n%s temu\n%s\nRainViewer %s"),
                 s_f.count, s_f.total, (unsigned)s_cfg.max_aircraft, fetch, (int)(fetch * 1.852f + 0.5f), view,
                 (int)(view * 1.852f + 0.5f),
                 src, (unsigned)st.refresh_s, age, fs, wx);
        snprintf(t, sizeof(t), "Radar  1/2");
    } else {
        wifi_status_t w;
        wifi_mgr_get_status(&w);
        const uint32_t dt = now - s_fps_prev_ms;
        const int fps = dt > 200 ? (int)((s_fps_frames - s_fps_prev_frames) * 1000u / dt) : 0;
        s_fps_prev_ms = now;
        s_fps_prev_frames = s_fps_frames;
        const uint32_t up = (uint32_t)(esp_timer_get_time() / 1000000);
        char ws[16] = "--";
        if (w.sta_connected) snprintf(ws, sizeof(ws), "%d dBm", w.rssi);
        snprintf(k, sizeof(k), "%s", TR("Map\nMap tiles\nRender\nFrame rate\nInternal RAM\nPSRAM\nWi-Fi\nUptime",
                                        "Mapa\nKafelki mapy\nRenderowanie\nKlatki/s\nRAM wewn.\nPSRAM\nWi-Fi\nCzas pracy"));
        snprintf(v, sizeof(v), TR("%s%s\n%s\n%.1f ms\n%d fps\n%u KB free\n%.1f MB free\n%s\n%uh %02um",
                                  "%s%s\n%s\n%.1f ms\n%d kl./s\n%u KB wolne\n%.1f MB wolne\n%s\n%u godz. %02u min"),
                 map_kind_name(s_in_saver ? s_cfg.saver_map_kind : s_cfg.map_kind),
                 s_cfg.map_mode ? "" : TR(" (off)", " (wył.)"),
                 s_map_complete ? TR("complete", "gotowa") : TR("loading", "ładowanie"), s_render_ema_us / 1000.0f, fps,
                 (unsigned)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024),
                 heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1048576.0, ws, (unsigned)(up / 3600), (unsigned)((up / 60) % 60));
        snprintf(t, sizeof(t), "System  2/2");
    }
    if (strcmp(lv_label_get_text(s_stats_t), t)) lv_label_set_text(s_stats_t, t);
    if (strcmp(lv_label_get_text(s_stats_k), k)) lv_label_set_text(s_stats_k, k);
    if (strcmp(lv_label_get_text(s_stats_v), v)) lv_label_set_text(s_stats_v, v);
}

static void stats_hide(void)
{
    s_stats_page = 0;
    if (s_stats) lv_obj_add_flag(s_stats, LV_OBJ_FLAG_HIDDEN);
}

static void stats_click(lv_event_t *e)
{
    if (++s_stats_page > 2) stats_hide();
    else stats_update();
}

static void stats_open(void)
{
    if (!s_scr) return;
    if (!s_stats) {  // created on first use: no cost while the overlay is never opened
        s_stats = lv_obj_create(s_scr);
        lv_obj_set_size(s_stats, 304, 232);
        lv_obj_align(s_stats, LV_ALIGN_CENTER, 0, 0);
        lv_obj_set_style_bg_color(s_stats, lv_color_black(), 0);
        lv_obj_set_style_bg_opa(s_stats, LV_OPA_80, 0);
        lv_obj_set_style_border_color(s_stats, lv_color_hex(0x3a424c), 0);
        lv_obj_set_style_border_width(s_stats, 1, 0);
        lv_obj_set_style_radius(s_stats, 18, 0);
        lv_obj_set_style_pad_all(s_stats, 0, 0);
        lv_obj_remove_flag(s_stats, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_add_flag(s_stats, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_event_cb(s_stats, stats_click, LV_EVENT_CLICKED, NULL);
        s_stats_t = mk_label(s_stats, UI_FONT_S, 0x3ddc84);
        lv_obj_align(s_stats_t, LV_ALIGN_TOP_MID, 0, 12);
        s_stats_k = mk_label(s_stats, UI_FONT_S, 0x8b929c);
        lv_obj_set_width(s_stats_k, 120);
        lv_obj_set_style_text_line_space(s_stats_k, 5, 0);
        lv_obj_align(s_stats_k, LV_ALIGN_TOP_LEFT, 22, 38);
        s_stats_v = mk_label(s_stats, UI_FONT_S, 0xe8eaed);
        lv_obj_set_width(s_stats_v, 150);
        lv_obj_set_style_text_align(s_stats_v, LV_TEXT_ALIGN_RIGHT, 0);
        lv_obj_set_style_text_line_space(s_stats_v, 5, 0);
        lv_obj_align(s_stats_v, LV_ALIGN_TOP_RIGHT, -22, 38);
        launcher_fit_apply_active();  // the launcher's screen-fit shift also applies to objects created later
    }
    lv_obj_remove_flag(s_stats, LV_OBJ_FLAG_HIDDEN);
    s_stats_page = 1;
    stats_update();
}

// The statistics open only on a deliberate hold: the finger must stay within ~20 px for a full second (LVGL's own long-press time is
// 400 ms, far too short: slow taps and the start of a swipe fired it). Fired from LV_EVENT_LONG_PRESSED_REPEAT, which repeats while held.
// Hold rule (detail_open == DETAIL_OPEN_LONG): after CARD_HOLD_MS a hold that started on an aircraft (within PICK_RADIUS_PX) selects it
// and opens its card; a hold on empty space keeps waiting and opens the statistics at STATS_HOLD_MS. So the two holds never collide:
// the card fires first and swallows the rest of that press. In DETAIL_OPEN_TAP mode every hold is a statistics hold.
#define CARD_HOLD_MS 380  // just under LVGL's 400 ms first long-press event, so the card opens on that event instead of the next repeat
#define STATS_HOLD_MS 1000
#define HOLD_SLOP_SQ 400      // 20 px: more movement is a swipe, not a hold
#define PICK_RADIUS_PX 36
static uint32_t s_press_t0;
static lv_point_t s_press_p;
static bool s_press_dropped;  // the press started while the screen was dimmed: it only woke the screen and must not act on the radar

// index of the aircraft nearest to screen point p within PICK_RADIUS_PX, or -1
static int pick_aircraft(lv_point_t p)
{
    lv_area_t ar;
    lv_obj_get_coords(s_radar, &ar);
    int cx = (ar.x1 + ar.x2) / 2, cy = (ar.y1 + ar.y2) / 2;
    const float scale = (float)R_PX / view_nm();
    int best = -1, bestd = PICK_RADIUS_PX * PICK_RADIUS_PX;
    for (int i = 0; i < s_f.count; i++) {
        int x, y;
        to_screen(&s_f.list[i], cx, cy, scale, s_cfg.smooth, &x, &y);
        int d = (x - p.x) * (x - p.x) + (y - p.y) * (y - p.y);
        if (d < bestd) { bestd = d; best = i; }
    }
    return best;
}

static void radar_press(lv_event_t *e)
{
    s_press_t0 = lv_tick_get();
    lv_indev_get_point(lv_indev_active(), &s_press_p);
    s_long_fired = false;
    // the launcher polls the idle state every 250 ms, so the saver is still marked active when the waking finger lands
    s_press_dropped = s_in_saver || launcher_saver_active();
    if (s_press_dropped) {
        flights_note_wake_touch_dropped();
        ESP_LOGI("radar", "touch that woke the screen ignored (%u so far)", (unsigned)flights_wake_touches_dropped());  // rare: once per wake
    }
}

static void radar_long(lv_event_t *e)
{
    if (s_show_list || s_press_dropped || s_in_saver || s_long_fired) return;
    const uint32_t held = lv_tick_elaps(s_press_t0);
    if (held < CARD_HOLD_MS) return;
    lv_point_t p;
    lv_indev_get_point(lv_indev_active(), &p);
    int dx = p.x - s_press_p.x, dy = p.y - s_press_p.y;
    if (dx * dx + dy * dy > HOLD_SLOP_SQ) return;  // the finger is moving: a swipe, not a hold
    if (s_cfg.detail_open == DETAIL_OPEN_LONG) {
        const int best = pick_aircraft(s_press_p);
        if (best >= 0) {
            s_long_fired = true;
            strlcpy(s_sel, s_f.list[best].hex, sizeof(s_sel));
            ESP_LOGI("radar", "details opened via long press: %s", s_sel);
            update_card();
            flights_render_radar();
            return;
        }
    }
    if (held < STATS_HOLD_MS) return;
    s_long_fired = true;
    stats_open();
}

void flights_view_refresh(lv_timer_t *t)
{
    flights_get(&s_f);
    flights_cfg_get(&s_cfg);
    if (s_cfg.wx_mode && !s_wx_started && weather_start() == ESP_OK) s_wx_started = true;  // lazy: no task while the overlay is unused
    if (s_wx_started) weather_set_enabled(wx_wanted());
    s_snap_ms = lv_tick_get() - (s_f.age_ms == UINT32_MAX ? 0 : s_f.age_ms);
    apply_map_brightness();
    if (t) zoom_on_cfg(&s_cfg, &s_f, s_show_list || s_sel[0]);  // timer tick only: the zoom code itself calls this function with NULL
    char b[96] = "";
    uint32_t sc = 0;
    if (s_f.alert) {
        const aircraft_t *al = NULL;
        for (int i = 0; i < s_f.count; i++)
            if (!strcmp(s_f.list[i].hex, s_f.alert_hex)) al = &s_f.list[i];
        char d[16] = "";
        if (al) flights_fmt_dist(&s_cfg, al->dist_nm, d, sizeof(d));
        snprintf(b, sizeof(b), LV_SYMBOL_WARNING " %s %s", al ? al->callsign : "?", d);
        sc = 0xffa030;
    } else if (s_f.sim && !(s_in_saver && s_sv_hide_text)) {
        // night: nothing is requested, the aircraft are computed from the last real data
        snprintf(b, sizeof(b), "SIM %u min", (unsigned)(s_f.sim_age_s / 60));
        sc = STATUS_COL_NOT_LIVE;
    } else if (s_f.demo_reason > FLIGHT_DEMO_SETTING && !s_in_saver) {
        // artificial traffic the radar switched to by itself. Not in the screensaver: the fixed text would sit there for hours.
        snprintf(b, sizeof(b), "%s", s_f.demo_reason == FLIGHT_DEMO_NO_WIFI ? TR("DEMO - no Wi-Fi", "DEMO - brak Wi-Fi") : "DEMO");
        sc = STATUS_COL_NOT_LIVE;
    } else if (!s_f.ok && (s_f.age_ms == UINT32_MAX || s_f.age_ms > NO_DATA_AFTER_MS)) {  // one failed request is not "no data" yet
        snprintf(b, sizeof(b), "%s", TR("No data", "Brak danych"));  // details are in the statistics overlay (long press)
        sc = 0xffc247;
    }
    if (b[0]) {  // the status line is only for the proximity alert and a failing feed
        if (strcmp(lv_label_get_text(s_status), b)) lv_label_set_text(s_status, b);  // only touch the label when its text changed
        if (sc != s_status_col) { s_status_col = sc; lv_obj_set_style_text_color(s_status, lv_color_hex(sc), 0); }
        lv_obj_remove_flag(s_status, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_add_flag(s_status, LV_OBJ_FLAG_HIDDEN);
    }
    if (s_stats_page) stats_update();
    if (s_sel[0] && !find_sel()) s_sel[0] = 0;
    if (s_show_list) update_list();  // the table is only worth updating while it is visible (set_view fills it when it opens)
    if (s_sel[0] || flights_card_visible()) update_card();
    apply_frame_rate();
    // the radar itself is redrawn by frame_tick
}

static void set_view(bool list)
{
    s_show_list = list;
    if (list) stats_hide();
    if (list) update_list();
    if (list) { lv_obj_add_flag(s_radar, LV_OBJ_FLAG_HIDDEN); lv_obj_remove_flag(s_list_box, LV_OBJ_FLAG_HIDDEN); }
    else { lv_obj_remove_flag(s_radar, LV_OBJ_FLAG_HIDDEN); lv_obj_add_flag(s_list_box, LV_OBJ_FLAG_HIDDEN); }
    bg_image_overlay_changed(NULL);  // the picture's composite hides / shows with the canvas
    if (!list) flights_render_radar();
    update_card();
}

// ---------- events ----------
static void radar_click(lv_event_t *e)
{
    if (s_long_fired) { s_long_fired = false; return; }  // the release of the long press that opened the statistics or a card
    if (s_press_dropped) return;  // the touch that woke the screen: no select, no deselect
    lv_point_t p;
    lv_indev_get_point(lv_indev_active(), &p);
    const int best = pick_aircraft(p);
    if (s_cfg.detail_open == DETAIL_OPEN_LONG) {
        if (best >= 0) return;  // a tap on an aircraft does nothing in long-press mode
        s_sel[0] = 0;           // a tap on empty space still closes the card
    } else if (best >= 0 && strcmp(s_sel, s_f.list[best].hex)) {
        strlcpy(s_sel, s_f.list[best].hex, sizeof(s_sel));
        ESP_LOGI("radar", "details opened via tap: %s", s_sel);
    } else {
        s_sel[0] = 0;  // tap on empty space or on the selected aircraft clears the selection
    }
    update_card();
    flights_render_radar();
}

static void table_click(lv_event_t *e)
{
    uint32_t row, col;
    lv_table_get_selected_cell(s_table, &row, &col);
    if (row >= 1 && (int)row - 1 < s_f.count) {
        strlcpy(s_sel, s_f.list[row - 1].hex, sizeof(s_sel));
        set_view(false);
        flights_render_radar();
    }
}

bool flights_list_shown(void) { return s_show_list; }

static void gesture(lv_event_t *e)
{
    lv_dir_t d = lv_indev_get_gesture_dir(lv_indev_active());
    if (d == LV_DIR_LEFT) {
        zoom_hide();
        set_view(true);
    } else if (d == LV_DIR_RIGHT) {
        if (s_show_list) set_view(false);
        else zoom_show();  // swipe right on the radar: the zoom slider slides in on the left rim
    }
}

// ---------- create / destroy ----------
static lv_obj_t *mk_label(lv_obj_t *p, const lv_font_t *f, uint32_t col)
{
    lv_obj_t *l = lv_label_create(p);
    lv_obj_set_style_text_font(l, f, 0);
    lv_obj_set_style_text_color(l, lv_color_hex(col), 0);
    return l;
}

static void canvas_deleted(lv_event_t *e);

// screensaver clock: small dim time at the top, center or bottom of the radar (moves with the burn-in drift because it is a child of the screen)
static lv_obj_t *s_saver_clock;
static lv_timer_t *s_clock_timer;

static int s_clock_sz = -1;  // size applied to the label (ui_cfg_t.saver_clock_size)
static int s_clock_pos = -1; // position applied to the label (ui_cfg_t.radar_clock_pos)
static int s_clock_pct = -1; // brightness applied to the label (ui_cfg_t.saver_detail)
static int s_clock_style = -1; // digital_style applied to the label (ui_cfg_t.digital_style)
#define SAVER_CLOCK_RGB 0x9aa3ad
#define SAVER_CLOCK_TOP_DY (-150)         // label center above the screen center; the bottom position mirrors it
#define SAVER_CLOCK_TOP_DY_LARGE (-135)   // large size (taller label)
#define SAVER_CLOCK_FIXED_W 230           // label width in the fixed positions (centered text)
#define SAVER_CLOCK_OWN_CLEAR 22         // center position: free pixels between the label and the own-position mark / ring cross

// meeting chip: small label under the clock (above it at the bottom position), a child of the screen like the clock
static lv_obj_t *s_cal_chip;
static int s_chip_pct = -1;        // brightness applied to the chip text
static int s_chip_y = INT32_MIN;   // vertical offset applied to the chip (LV_ALIGN_CENTER)
static bool s_chip_on;             // chip shown now
static bool s_chip_bounce_tr;      // chip carries a bounce translate that must be cleared when the mode ends
#define CAL_CHIP_RGB 0xd9953a      // reminder accent
#define CAL_CHIP_DIM_PCT 85        // a bit dimmer than the clock
#define CAL_CHIP_GAP 2             // px between the clock text box and the chip
#define CAL_CHIP_MAXW SAVER_CLOCK_FIXED_W
#define CAL_CHIP_TEXT_MAX 96

static bool s_clk_over;            // the clock is drawn into the canvas (the label stays hidden)
static int s_clk_ox, s_clk_oy;     // bounce offset in canvas mode
static int s_clk_base_cy;          // canvas row of the clock center without the bounce offset

static int clock_half_h(int sz) { return (sz >= 2 ? 28 : 16) * (sz == 3 ? 384 : 256) / 256; }  // label half height after scaling (= pivot y * scale)

static int clock_dy(int sz, int pos)
{
    return ui_clock_dy(pos, sz == 3 ? SAVER_CLOCK_TOP_DY_LARGE : SAVER_CLOCK_TOP_DY, -(clock_half_h(sz) + SAVER_CLOCK_OWN_CLEAR));
}

static void apply_clock_size(int sz, int pos)
{
    if ((sz == s_clock_sz && pos == s_clock_pos) || !s_saver_clock) return;
    const bool big = sz >= 2;
    s_clock_pos = pos;
    if (sz != s_clock_sz) {
        s_clock_sz = sz;
        lv_obj_set_style_text_font(s_saver_clock, big ? UI_FONT_XL : UI_FONT_L, 0);
        lv_obj_set_style_text_align(s_saver_clock, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_set_style_transform_scale(s_saver_clock, sz == 3 ? 384 : 256, 0);  // 3 = large: the 48 px font at 150%
    }
    lv_obj_set_style_translate_x(s_saver_clock, 0, 0);
    lv_obj_set_style_translate_y(s_saver_clock, 0, 0);
    if (pos == CLOCK_POS_BOUNCE) {
        // the label hugs its text so each step dirties only the text box; bounce_measure sets the pivot, bounce_timer_cb the translate
        lv_obj_set_width(s_saver_clock, LV_SIZE_CONTENT);
        lv_obj_align(s_saver_clock, LV_ALIGN_CENTER, 0, 0);
        return;
    }
    lv_obj_set_width(s_saver_clock, SAVER_CLOCK_FIXED_W);
    lv_obj_set_style_transform_pivot_x(s_saver_clock, SAVER_CLOCK_FIXED_W / 2, 0);
    lv_obj_set_style_transform_pivot_y(s_saver_clock, big ? 28 : 16, 0);
    lv_obj_align(s_saver_clock, LV_ALIGN_CENTER, 0, clock_dy(sz, pos));
}

// bouncing mode: a fast timer that exists only while the saver shows the clock in that mode
#define SAVER_CLOCK_BOUNCE_MS 33  // ~30 fps: about 1 px per step at 20-30 px/s
static lv_timer_t *s_bounce_timer;
static ui_bounce_t s_bnc;

// the chip is not part of the label box, so it is added symmetrically around the clock center (the box stays centered on the clock)
static void bounce_add_chip(int *w, int *h)
{
    if (!s_chip_on || !s_cal_chip) return;
    lv_obj_update_layout(s_cal_chip);
    const int cw = lv_obj_get_width(s_cal_chip), ch = lv_obj_get_height(s_cal_chip);
    if (cw > *w) *w = cw;
    *h += 2 * (ch + CAL_CHIP_GAP);
}

static void bounce_measure(int *w, int *h)
{
    if (s_clk_over) {  // the label is hidden: its layout is not trusted, the text metrics are the box
        *w = s_clk.w + 2 * CLOCK_BOX_PAD;
        *h = s_clk.h;
    } else {
        lv_obj_update_layout(s_saver_clock);
        const int sc = lv_obj_get_style_transform_scale_x(s_saver_clock, 0);
        const int w0 = lv_obj_get_width(s_saver_clock), h0 = lv_obj_get_height(s_saver_clock);
        // the text width changes with the minute: keep the scale pivot at the center of the hugging box
        if (lv_obj_get_style_transform_pivot_x(s_saver_clock, 0) != w0 / 2) lv_obj_set_style_transform_pivot_x(s_saver_clock, w0 / 2, 0);
        if (lv_obj_get_style_transform_pivot_y(s_saver_clock, 0) != h0 / 2) lv_obj_set_style_transform_pivot_y(s_saver_clock, h0 / 2, 0);
        *w = w0 * sc / 256;
        *h = h0 * sc / 256;
    }
    bounce_add_chip(w, h);
}

static void set_translate(lv_obj_t *o, int x, int y)
{
    if (lv_obj_get_style_translate_x(o, 0) != x) lv_obj_set_style_translate_x(o, x, 0);
    if (lv_obj_get_style_translate_y(o, 0) != y) lv_obj_set_style_translate_y(o, y, 0);
}

// translate style: no layout pass, and an axis whose integer pixel did not change is not touched (no invalidation).
// Canvas mode: the clock moves by redrawing its small rectangle (a render pass restores the old box and draws the new one).
static void bounce_timer_cb(lv_timer_t *t)
{
    (void)t;
    if (!s_saver_clock) return;
    ui_bounce_step(&s_bnc);
    const int x = ui_bounce_x(&s_bnc), y = ui_bounce_y(&s_bnc);
    if (s_cal_chip && s_chip_on) { set_translate(s_cal_chip, x, y); s_chip_bounce_tr = true; }
    if (s_clk_over) {
        if (x != s_clk_ox || y != s_clk_oy) {
            s_clk_ox = x;
            s_clk_oy = y;
            if (s_clk.on) {
                s_clk.cx = UI_CENTER + x;
                s_clk.cy = s_clk_base_cy + y;
                if (!s_show_list) flights_render_radar();
            }
        }
        return;
    }
    set_translate(s_saver_clock, x, y);
}

static void bounce_stop(void)
{
    if (!s_bounce_timer) return;
    lv_timer_delete(s_bounce_timer);
    s_bounce_timer = NULL;
    ESP_LOGI("radar", "bounce clock stopped");
}

// called once a second after the label text and size are up to date; want = saver active, clock visible, bouncing mode
static void bounce_sync(bool want, int speed_pct)
{
    if (!want || !s_saver_clock) { bounce_stop(); return; }
    int w, h;
    bounce_measure(&w, &h);
    if (s_bounce_timer) { ui_bounce_set_size(&s_bnc, w, h); return; }
    s_bounce_timer = lv_timer_create(bounce_timer_cb, SAVER_CLOCK_BOUNCE_MS, NULL);
    if (!s_bounce_timer) { ESP_LOGW("radar", "bounce clock: no memory for the timer"); return; }
    ui_bounce_start(&s_bnc, w, h, speed_pct);
    ESP_LOGI("radar", "bounce clock started (box %dx%d, speed %d%%)", w, h, s_bnc.speed_pct);
}

// screensaver parts may change from the panel while the saver runs: pick them up (once a second, from the clock tick)
static void saver_cfg_refresh(const ui_cfg_t *u, bool night)
{
    uint8_t items = u->saver_items;
    s_sv_hide_text = night && u->night_hide_radar_text;
    if (s_sv_hide_text) items &= (uint8_t) ~(RADAR_I_LABELS | RADAR_I_COMPASS);
    const bool items_changed = items != s_sv_items;
    s_sv_items = items;
    s_sv_detail = u->saver_detail;
    if (items_changed) apply_frame_rate();
}

static void chip_text(const cal_pin_t *p, char *out, size_t n)
{
    const int64_t d = p->start - (int64_t)time(NULL);
    if (d > 0) snprintf(out, n, TR("in %d min  %s", "za %d min  %s"), (int)((d + 59) / 60), p->title);
    else if (d > -60) snprintf(out, n, TR("now  %s", "teraz  %s"), p->title);
    else snprintf(out, n, TR("started %d min ago  %s", "od %d min  %s"), (int)(-d / 60), p->title);
}

static void chip_hide(void)
{
    if (!s_cal_chip) return;
    if (s_chip_on) ESP_LOGI("radar", "meeting chip hidden");
    s_chip_on = false;
    lv_obj_add_flag(s_cal_chip, LV_OBJ_FLAG_HIDDEN);
}

// Once a second while the clock is visible: show the pinned meeting under the clock (above it at the bottom position), or hide it.
// clk_h = height of the clock text box, dy = its center above / below the screen center (0 while bouncing).
static void chip_update(const ui_cfg_t *u, int pos, int dy, int clk_h)
{
    cal_pin_t pin;
    if (!s_cal_chip || !u->cal_chip || !calfeed_pinned(&pin)) { chip_hide(); return; }
    if (!s_chip_on) ESP_LOGI("radar", "meeting chip shown");
    s_chip_on = true;
    char txt[CAL_CHIP_TEXT_MAX];
    chip_text(&pin, txt, sizeof(txt));
    if (strcmp(lv_label_get_text(s_cal_chip), txt)) lv_label_set_text(s_cal_chip, txt);
    const int pct = face_pct() * CAL_CHIP_DIM_PCT / 100;
    if (pct != s_chip_pct) {
        s_chip_pct = pct;
        lv_obj_set_style_text_color(s_cal_chip, lv_color_hex(dim_rgb(CAL_CHIP_RGB, pct)), 0);
    }
    const int off = clk_h / 2 + CAL_CHIP_GAP + lv_font_get_line_height(UI_FONT_S) / 2;
    const int y = pos == UI_CLOCK_BOTTOM ? dy - off : dy + off;
    if (y != s_chip_y) {
        s_chip_y = y;
        lv_obj_align(s_cal_chip, LV_ALIGN_CENTER, 0, y);
    }
    if (pos != CLOCK_POS_BOUNCE && s_chip_bounce_tr) { set_translate(s_cal_chip, 0, 0); s_chip_bounce_tr = false; }
    lv_obj_remove_flag(s_cal_chip, LV_OBJ_FLAG_HIDDEN);
}

static void clock_hide(void)
{
    lv_obj_add_flag(s_saver_clock, LV_OBJ_FLAG_HIDDEN);
    chip_hide();
    bounce_sync(false, 0);
    s_clk_ox = s_clk_oy = 0;
    if (s_clk.on) {  // erase the canvas clock now: the radar may not render for a while
        s_clk.on = false;
        if (!s_show_list) flights_render_radar();
    }
}

// canvas mode: build the new draw state, and render only when something about it changed (text, font, colour, place)
static void clock_canvas_update(const char *txt, int sz, int pos, int style)
{
    canvas_clock_t n = {0};
    n.on = true;
    strlcpy(n.txt, txt, sizeof(n.txt));
    n.font = sz >= 2 ? UI_FONT_XL : UI_FONT_L;
    // digital clock style: 0 = default (white), 1 = neon (cyan), 2 = amber (orange VFD)
    uint32_t rgb = SAVER_CLOCK_RGB;
    if (style == 1) rgb = 0x00ffff;
    else if (style == 2) rgb = 0xff9f43;
    n.rgb = dim_rgb(rgb, face_pct());
    lv_point_t ts;
    lv_text_get_size(&ts, n.txt, n.font, 0, 0, LV_COORD_MAX, LV_TEXT_FLAG_NONE);
    n.w = ts.x;
    n.h = lv_font_get_line_height(n.font);
    s_clk_base_cy = UI_CENTER + (pos == CLOCK_POS_BOUNCE ? 0 : clock_dy(sz, pos));
    n.cx = UI_CENTER + s_clk_ox;
    n.cy = s_clk_base_cy + s_clk_oy;
    if (s_clk.on && s_clk.font == n.font && s_clk.rgb == n.rgb && s_clk.cx == n.cx && s_clk.cy == n.cy && s_clk.w == n.w &&
        s_clk.h == n.h && !strcmp(s_clk.txt, n.txt) && s_clock_style == style)
        return;
    s_clk = n;
    s_clock_style = style;
    if (!s_show_list) flights_render_radar();
}

// Bottom edge (px below the screen center) of the fixed-position clock block for the weather widget: the clock box plus the meeting
// chip, which hangs below the clock except at the bottom position (it sits above it there). Uses the chip state of the last tick.
static int clock_block_bottom(int sz, int pos)
{
    int bottom = clock_dy(sz, pos) + clock_half_h(sz);
    if (s_chip_on && pos != UI_CLOCK_BOTTOM) bottom += CAL_CHIP_GAP + lv_font_get_line_height(UI_FONT_S);
    return bottom;
}

// Weather widget step. Runs after the chip update, so the block it anchors to is the one on screen now. It moves out of the way of the
// bottom digital clock; it is hidden with the list view and in the night-hidden saver.
static void weather_step(const ui_cfg_t *u, bool digital, bool bounce, int sz)
{
    flights_meteo_set_clock_block(digital && !bounce, clock_block_bottom(sz, u->radar_clock_pos));
    if (flights_meteo_tick(s_in_saver, face_pct(), s_show_list || (s_in_saver && s_sv_hide_text),
                           digital && u->radar_clock_pos == UI_CLOCK_BOTTOM) && !s_show_list)
        flights_render_radar();
}

static void saver_clock_tick(lv_timer_t *t)
{
    struct tm tm;
    if (!s_saver_clock) return;
    ui_cfg_t u;
    uicfg_get(&u);
    const bool night = timesync_is_night_cfg(&u);
    if (s_in_saver) saver_cfg_refresh(&u, night);  // the timer also ticks while awake (bounce mode): keep the saver state untouched then
    const bool night_off = night && u.night_hide_saver_clock;
    const bool bounce = u.radar_clock_pos == CLOCK_POS_BOUNCE;
    const int size = s_in_saver ? u.saver_clock_size : u.awake_clock_size;  // each mode has its own size, the position is shared
    const bool have_time = timesync_get(&tm);
    // analog hands: render only when what they show changed (state, style, minute, or the second with the second hand)
    if (flights_analog_update(have_time ? &tm : NULL, &u, size, night_off, s_cbuf && s_bg && s_dyn, face_pct(), sweep_on()) && !s_show_list)
        flights_render_radar();
    // analog only: no digital clock, no bounce, and no chip (it is positioned relative to the digital clock)
    const bool digital = size != 0 && !night_off && have_time && u.radar_clock_kind != RADAR_CLOCK_ANALOG;
    if (!digital) { clock_hide(); weather_step(&u, false, bounce, size); return; }
    const bool over = u.aircraft_over_clock && s_cbuf && s_bg && s_dyn;  // no canvas: the label stays
    if (over != s_clk_over) {
        ESP_LOGI("radar", "radar clock %s", over ? "drawn into the canvas (aircraft over it)" : "back to the label");
        s_clk_over = over;
        if (!over && s_clk.on) { s_clk.on = false; if (!s_show_list) flights_render_radar(); }  // erase the canvas copy
    }
    // large = the 48 px font at 150 % as a label; the canvas path cannot scale, so large equals medium there
    const int sz = (over && size == 3) ? 2 : size;
    if (!bounce) s_clk_ox = s_clk_oy = 0;
    apply_clock_size(sz, u.radar_clock_pos);
    if (s_bounce_timer && s_bnc.speed_pct != ui_bounce_clamp_pct(u.bounce_speed)) {
        ESP_LOGI("radar", "bounce clock speed %d%% -> %d%%", s_bnc.speed_pct, ui_bounce_clamp_pct(u.bounce_speed));
        ui_bounce_set_speed(&s_bnc, u.bounce_speed);
    }
    if (s_clock_pct != face_pct() || s_clock_style != u.digital_style) {
        s_clock_pct = face_pct();
        s_clock_style = u.digital_style;
        uint32_t rgb = SAVER_CLOCK_RGB;
        if (u.digital_style == 1) rgb = 0x00ffff;
        else if (u.digital_style == 2) rgb = 0xff9f43;
        lv_obj_set_style_text_color(s_saver_clock, lv_color_hex(dim_rgb(rgb, s_clock_pct)), 0);
    }
    char b[16];
    strftime(b, sizeof(b), u.clock_24h ? "%H:%M" : "%I:%M", &tm);
    const char *p = (!u.clock_24h && b[0] == '0') ? b + 1 : b;
    if (over) {
        lv_obj_add_flag(s_saver_clock, LV_OBJ_FLAG_HIDDEN);
        clock_canvas_update(p, sz, u.radar_clock_pos, u.digital_style);
    } else {
        if (strcmp(lv_label_get_text(s_saver_clock), p)) lv_label_set_text(s_saver_clock, p);
        lv_obj_remove_flag(s_saver_clock, LV_OBJ_FLAG_HIDDEN);
    }
    // the chip stays a label above the canvas (it is small), also in canvas mode
    chip_update(&u, u.radar_clock_pos, u.radar_clock_pos == CLOCK_POS_BOUNCE ? 0 : clock_dy(sz, u.radar_clock_pos),
                2 * clock_half_h(sz));
    weather_step(&u, true, bounce, sz);
    bounce_sync(bounce, u.bounce_speed);
}

// the launcher tells the screensaver app when it is dimmed and when a touch woke it
static void flights_on_saver(bool active)
{
    s_in_saver = active;
    apply_map_brightness();  // the saver has its own basemap brightness
    if (active) stats_hide();
    if (s_wx_started) weather_set_enabled(wx_wanted());  // off in the saver unless mode 2: no traffic, tiles are kept for a few minutes
    if (s_cfg.wx_mode == WX_AWAKE_SAVER)
        ESP_LOGI("radar", "saver weather overlay %s (frames %d)", wx_saver_view() ? "on" : "off", weather_frame_count());
    saver_clock_tick(NULL);  // the clock timer runs always: the bouncing clock is also shown while the radar is awake
    apply_frame_rate();
    zoom_on_saver();  // hidden while dimmed and after waking up too: swipe right to bring it back
}

static void flights_create(lv_obj_t *scr)
{
    if (!s_fp) s_fp = heap_caps_calloc(1, sizeof(*s_fp), MALLOC_CAP_SPIRAM);
    if (!s_fp) return;  // no memory: leave an empty black screen rather than crash
    memset(&s_f, 0, sizeof(s_f));
    flights_cfg_get(&s_cfg);
    s_in_saver = false;
    apply_map_brightness();
    { ui_cfg_t fu; uicfg_get(&fu); s_rpx = 233 - fu.fit_inset - 3; }  // screen fit: radar edge ring radius; 3 px less so the burn-in drift (+-3 px) never leaves the fitted area
    s_snap_ms = lv_tick_get();
    s_sel[0] = 0;
    s_show_list = false;
    s_status_col = 0;

    s_cbuf = heap_caps_aligned_alloc(64, CANVAS_SIZE * CANVAS_SIZE * 2, MALLOC_CAP_SPIRAM);
    if (!s_cbuf) ESP_LOGE("radar", "canvas buffer of %d B not allocated (PSRAM free %u B): the radar stays blank", CANVAS_SIZE * CANVAS_SIZE * 2,
                          (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
    bg_image_show(scr, BG_SCENE_RADAR);  // background picture: created first, so it lies under the canvas
    s_radar = lv_canvas_create(scr);
    bg_image_overlay(s_radar);  // the canvas is RGB565 and opaque: over a PNG it blends additively (black = see-through), over a GIF the
                                // picture composes the radar itself and wants every canvas change reported (bg_image_overlay_changed)
    if (s_cbuf) lv_canvas_set_buffer(s_radar, s_cbuf, CANVAS_SIZE, CANVAS_SIZE, LV_COLOR_FORMAT_RGB565);
    if (!tables_init()) {
        ESP_LOGE("radar", "tables_init failed (a radar table did not fit in PSRAM, free %u B): radar tables released", (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
        tables_free();
    }
    s_full = true;
    lv_obj_center(s_radar);
    lv_obj_add_flag(s_radar, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(s_radar, radar_click, LV_EVENT_CLICKED, NULL);
    lv_obj_add_event_cb(s_radar, radar_press, LV_EVENT_PRESSED, NULL);
    lv_obj_add_event_cb(s_radar, radar_long, LV_EVENT_LONG_PRESSED_REPEAT, NULL);
    s_scr = scr;
    s_stats = s_stats_t = s_stats_k = s_stats_v = NULL;
    s_stats_page = 0;
    s_long_fired = false;
    lv_obj_add_event_cb(s_radar, canvas_deleted, LV_EVENT_DELETE, s_cbuf);

    // detail card (hidden until an aircraft is selected)
    flights_card_create(scr);

    // list view
    s_list_box = lv_obj_create(scr);
    lv_obj_set_size(s_list_box, 330, 330);
    lv_obj_center(s_list_box);
    lv_obj_set_style_bg_opa(s_list_box, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(s_list_box, 0, 0);
    lv_obj_set_style_pad_all(s_list_box, 0, 0);
    lv_obj_add_flag(s_list_box, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scroll_dir(s_list_box, LV_DIR_VER);  // up to LIST_ROWS aircraft, scroll with a vertical swipe
    lv_obj_add_flag(s_list_box, LV_OBJ_FLAG_HIDDEN);
    s_table = lv_table_create(s_list_box);
    lv_table_set_column_count(s_table, 4);
    lv_table_set_column_width(s_table, 0, 110);
    lv_table_set_column_width(s_table, 1, 60);
    lv_table_set_column_width(s_table, 2, 95);
    lv_table_set_column_width(s_table, 3, 65);
    lv_obj_set_style_bg_opa(s_table, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(s_table, 0, 0);
    lv_obj_set_style_bg_opa(s_table, LV_OPA_TRANSP, LV_PART_ITEMS);
    lv_obj_set_style_border_width(s_table, 0, LV_PART_ITEMS);
    lv_obj_set_style_text_color(s_table, lv_color_white(), LV_PART_ITEMS);
    lv_obj_set_style_text_font(s_table, UI_FONT_S, LV_PART_ITEMS);
    lv_obj_set_style_pad_top(s_table, 8, LV_PART_ITEMS);
    lv_obj_set_style_pad_bottom(s_table, 8, LV_PART_ITEMS);
    lv_obj_set_style_bg_color(s_table, lv_color_hex(0x1c2128), LV_PART_ITEMS | LV_STATE_PRESSED);
    lv_obj_align(s_table, LV_ALIGN_TOP_MID, 0, 0);
    lv_table_set_row_count(s_table, LIST_ROWS + 1);
    lv_table_set_cell_value(s_table, 0, 0, TR("Callsign", "Lot"));
    lv_table_set_cell_value(s_table, 0, 1, TR("Type", "Typ"));
    lv_table_set_cell_value(s_table, 0, 2, TR("Alt", "Wys."));
    lv_table_set_cell_value(s_table, 0, 3, "nm");
    lv_obj_add_event_cb(s_table, table_click, LV_EVENT_CLICKED, NULL);

    s_status = mk_label(scr, UI_FONT_S, 0x8b929c);
    lv_obj_add_flag(s_status, LV_OBJ_FLAG_HIDDEN);  // shown only for a proximity alert or a failing feed
    lv_label_set_text(s_status, "");
    lv_label_set_long_mode(s_status, LV_LABEL_LONG_DOT);
    lv_obj_set_width(s_status, ui_chord_w(UI_CENTER + 200, 4));  // fits the chord of the circle at that height
    lv_obj_set_style_text_align(s_status, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(s_status, LV_ALIGN_CENTER, 0, 190);

    zoom_create(scr, R_PX);  // rim slider along the left edge, hidden until a swipe to the right

    s_saver_clock = lv_label_create(scr);
    s_clock_sz = -1;
    s_clock_pos = -1;
    lv_obj_set_style_text_color(s_saver_clock, lv_color_hex(SAVER_CLOCK_RGB), 0);
    lv_label_set_text(s_saver_clock, "");
    apply_clock_size(1, UI_CLOCK_TOP);
    lv_obj_add_flag(s_saver_clock, LV_OBJ_FLAG_HIDDEN);
    lv_obj_remove_flag(s_saver_clock, LV_OBJ_FLAG_CLICKABLE);  // never blocks touches on the radar
    memset(&s_clk, 0, sizeof(s_clk));
    flights_analog_reset();
    s_clk_over = false;
    s_clk_ox = s_clk_oy = 0;
    s_chip_pct = -1;
    s_chip_y = INT32_MIN;
    s_chip_on = false;
    s_chip_bounce_tr = false;
    s_cal_chip = mk_label(scr, UI_FONT_S, CAL_CHIP_RGB);
    lv_label_set_text(s_cal_chip, "");
    lv_label_set_long_mode(s_cal_chip, LV_LABEL_LONG_DOT);
    lv_obj_set_width(s_cal_chip, LV_SIZE_CONTENT);
    lv_obj_set_style_max_width(s_cal_chip, CAL_CHIP_MAXW, 0);  // longer titles end in "..."
    lv_obj_set_style_text_align(s_cal_chip, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_add_flag(s_cal_chip, LV_OBJ_FLAG_HIDDEN);
    lv_obj_remove_flag(s_cal_chip, LV_OBJ_FLAG_CLICKABLE);  // never blocks touches on the radar
    flights_meteo_create(scr);
    s_clock_timer = lv_timer_create(saver_clock_tick, 1000, NULL);

    lv_obj_add_event_cb(scr, gesture, LV_EVENT_GESTURE, NULL);
    s_timer = lv_timer_create(flights_view_refresh, 1000, NULL);
    s_frame = lv_timer_create(frame_tick, FRAME_MS, NULL);
    flights_view_refresh(s_timer);
    flights_render_radar();  // first frame right away (refresh no longer renders)
}

static void flights_destroy(void)
{
    flights_set_selected_hex("");  // the feed parser and the route lookup stop following the card's aircraft
    if (s_wx_started) weather_set_enabled(false);
    if (s_timer) { lv_timer_delete(s_timer); s_timer = NULL; }
    if (s_frame) { lv_timer_delete(s_frame); s_frame = NULL; }
    if (s_clock_timer) { lv_timer_delete(s_clock_timer); s_clock_timer = NULL; }
    bounce_stop();
    s_saver_clock = NULL;
    s_cal_chip = NULL;
    flights_meteo_destroy();
    s_chip_on = false;
    s_clk.on = false;
    flights_analog_reset();
    s_stats =s_stats_t = s_stats_k = s_stats_v = NULL;  // the objects die with the screen
    s_stats_page = 0;
    s_scr = NULL;
    zoom_destroy();  // may commit a pending zoom, which sets the view radius: so this comes after it
    flights_set_view_nm(0);  // radar closed: back to the plain fetch radius
}

// the canvas outlives destroy() while the screen fades out: free its pixels only when the canvas is deleted
static void canvas_deleted(lv_event_t *e)
{
    // runs when a Flights screen is deleted, possibly after a new instance already exists (fast app switch):
    // free only what belongs to the dying canvas
    lv_obj_t *dying = lv_event_get_target_obj(e);
    if (dying != s_radar) { heap_caps_free(lv_event_get_user_data(e)); return; }
    if (s_cbuf) { heap_caps_free(s_cbuf); s_cbuf = NULL; }
    tables_free();
    s_radar = NULL;
}

const app_t APP_FLIGHTS = {.name = "Flights", .name_pl = "Loty", .icon = LV_SYMBOL_EYE_OPEN, .color = 0x0a5fb4,
                           .create = flights_create, .destroy = flights_destroy, .screensaver = true,
                           .draw_icon = launcher_icon_radar, .on_saver = flights_on_saver};
