// Offline vector map from an embedded binary (Natural Earth 10m layers, OurAirports airports). Format VMP2, little endian:
//   header  u32 magic 0x32504D56, u32 nrec[8], u32 ncity, u32 napt  (44 bytes)
//   records grouped by kind: 0 coast, 1 country border, 2 admin-1 border, 3 river, 4 road, 5 lake ring, 6 urban ring, 7 runway (2-point records);
//           each {u16 npts, int16 bbox minlon,minlat,maxlon,maxlat (centi-deg), int32 lon0_e4, int32 lat0_e4,
//           (npts-1) x (int16 dlon, int16 dlat) in 1e-4 degree}; rings (5, 6) are closed implicitly
//   cities  {int16 lon, int16 lat (centi-deg), u8 rank, u8 namelen, name};  airports {int32 lon_e5, int32 lat_e5, u8 kind, char icao[4]}
// The data is read in place from flash (tools/build_mapdata.py writes it). Rendering runs only when the radar view changes (the
// caller caches the result). Vertices closer than ~1 px to the previous one are skipped before any trigonometry, so the cost
// follows the number of visible pixels, not the detail of the data.
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include "vectormap.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"

static const char *TAG = "vectormap";
static vm_stats_t s_stats;
static int64_t s_last_log_us;

static portMUX_TYPE s_stats_mux = portMUX_INITIALIZER_UNLOCKED;  // the web server reads what the LVGL thread writes

void vectormap_get_stats(vm_stats_t *out)
{
    if (!out) return;
    portENTER_CRITICAL(&s_stats_mux);
    *out = s_stats;
    portEXIT_CRITICAL(&s_stats_mux);
}

extern const uint8_t world_start[] asm("_binary_world_bin_start");
extern const uint8_t world_end[] asm("_binary_world_bin_end");

#define MAGIC 0x32504D56u
#define NM_PER_RAD 3440.065f
#define APT_SIZE 13
#define N_KINDS 8
#define HDR_BYTES 44
#define REC_HDR 18
#define RING_MAX 1500  // keep in sync with tools/build_mapdata.py
#define URBAN_MAX_NM 250     // built-up areas are drawn up to this view radius
#define URBAN_FILL_ALPHA 9   // 0..32
#define LAKE_FILL_ALPHA 22
#define LABEL_BIG_H 22       // box height of the large (rank 0-1) city labels, montserrat 20
#define LABEL_BIG_CHAR_W 10
#define LABEL_SMALL_CHAR_W 7
#define STATS_LOG_MIN_US 3000000LL  // the view-change log is rate limited

enum { K_COAST, K_BORDER, K_ADMIN1, K_RIVER, K_ROAD, K_LAKE, K_URBAN, K_RUNWAY };

#define RGB565(r, g, b) ((uint16_t)((((r) >> 3) << 11) | (((g) >> 2) << 5) | ((b) >> 3)))

#define DIM_BORDER_PCT 72  // saver borders: 18/25 of the line brightness, as the old fixed 18% vs 25% pair (keeps migrated looks)

static int s_theme_idx;
static unsigned s_layers = VM_L_ALL;
static int s_bright = 100, s_width = 2, s_saver_pct = 100;

// per-layer brightness, index = bit position of the VM_L_* layer
enum { VM_LI_COAST, VM_LI_BORDER, VM_LI_ADMIN, VM_LI_RIVER, VM_LI_LAKE, VM_LI_ROAD, VM_LI_RUNWAY, VM_LI_CITY, VM_LI_AIRPORT };
_Static_assert(VM_LI_AIRPORT + 1 == VM_L_COUNT, "layer index enum must match VM_L_COUNT");
#define LAYER_PCT_MIN 20
#define LAYER_PCT_MAX 200
static int s_layer_pct[VM_L_COUNT] = {100, 100, 100, 100, 100, 100, 100, 100, 100};

void vectormap_set_style(int theme, unsigned layers, int line_bright_pct, int line_width, int saver_pct, const uint8_t *layer_bright)
{
    for (int i = 0; i < VM_L_COUNT; i++) {
        int p = layer_bright ? layer_bright[i] : 100;
        s_layer_pct[i] = p < LAYER_PCT_MIN ? LAYER_PCT_MIN : p > LAYER_PCT_MAX ? LAYER_PCT_MAX : p;
    }
    s_saver_pct = saver_pct < 20 ? 20 : saver_pct > 200 ? 200 : saver_pct;
    s_theme_idx = theme;
    s_layers = layers & VM_L_ALL;
    s_bright = line_bright_pct < 20 ? 20 : line_bright_pct > 200 ? 200 : line_bright_pct;
    s_width = line_width < 1 || line_width > 3 ? 2 : line_width;
}

// vm_col565 takes any non-negative pct (channels saturate at 255); layer * line brightness spans 4..400 %
uint16_t vm_col565(uint32_t hex, int pct)
{
    if (pct < 0) pct = 0;
    int r = (int)((hex >> 16) & 255) * pct / 100, g = (int)((hex >> 8) & 255) * pct / 100, b = (int)(hex & 255) * pct / 100;
    if (r > 255) r = 255;
    if (g > 255) g = 255;
    if (b > 255) b = 255;
    return RGB565(r, g, b);
}

static bool s_tried, s_ok;
static uint32_t s_nrec[N_KINDS], s_first[N_KINDS + 1], s_n_city, s_n_apt, s_city_off, s_apt_off;
static uint32_t *s_off;     // byte offset of every record (PSRAM), indexed by s_first[kind] + i
static int16_t *s_ring;     // projected ring vertices x,y (PSRAM)

static inline int rd16(const uint8_t *p) { int16_t v; memcpy(&v, p, 2); return v; }
static inline uint32_t rdu16(const uint8_t *p) { uint16_t v; memcpy(&v, p, 2); return v; }
static inline int32_t rd32(const uint8_t *p) { int32_t v; memcpy(&v, p, 4); return v; }

// label placement work areas: small, but static internal RAM is scarce, so they live in PSRAM next to the index
typedef struct { int x1, y1, x2, y2; } box_t;
typedef struct { const uint8_t *q; int16_t px, py; int32_t d2; } cand_t;
enum { MAX_CAND = 96 };
static box_t *s_boxes;   // VM_MAX_LABELS
static cand_t *s_cand;   // MAX_CAND

static void map_free(void)
{
    heap_caps_free(s_off);
    heap_caps_free(s_ring);
    heap_caps_free(s_boxes);
    heap_caps_free(s_cand);
    s_off = NULL;
    s_ring = NULL;
    s_boxes = NULL;
    s_cand = NULL;
}

static bool map_init(void)
{
    if (s_tried) return s_ok;
    s_tried = true;
    size_t len = world_end - world_start;
    if (len < HDR_BYTES) { ESP_LOGW(TAG, "no map data"); return false; }
    uint32_t hdr[11];
    memcpy(hdr, world_start, HDR_BYTES);
    if (hdr[0] != MAGIC) { ESP_LOGW(TAG, "bad map magic (rebuild world.bin with tools/build_mapdata.py)"); return false; }
    // the header is data too (a stale world.bin): every count must fit the blob before it sizes an allocation or a loop
    const size_t max_recs = len / REC_HDR;
    uint32_t total = 0;
    for (int k = 0; k < N_KINDS; k++) {
        if (hdr[1 + k] > max_recs || total + hdr[1 + k] > max_recs) { ESP_LOGW(TAG, "map header: record count %u does not fit the data", (unsigned)hdr[1 + k]); return false; }
        s_nrec[k] = hdr[1 + k]; s_first[k] = total; total += s_nrec[k];
    }
    s_first[N_KINDS] = total;
    s_n_city = hdr[1 + N_KINDS]; s_n_apt = hdr[2 + N_KINDS];
    if (s_n_city > len / 6 || s_n_apt > len / APT_SIZE) { ESP_LOGW(TAG, "map header: city / airport count does not fit the data"); return false; }
    s_off = heap_caps_malloc((total ? total : 1) * sizeof(uint32_t), MALLOC_CAP_SPIRAM);
    s_ring = heap_caps_malloc(RING_MAX * 2 * sizeof(int16_t), MALLOC_CAP_SPIRAM);
    s_boxes = heap_caps_malloc(VM_MAX_LABELS * sizeof(box_t), MALLOC_CAP_SPIRAM);
    s_cand = heap_caps_malloc(MAX_CAND * sizeof(cand_t), MALLOC_CAP_SPIRAM);
    if (!s_off || !s_ring || !s_boxes || !s_cand) { ESP_LOGW(TAG, "map: no PSRAM for the index"); map_free(); return false; }
    size_t pos = HDR_BYTES;
    for (uint32_t i = 0; i < total; i++) {
        if (pos + REC_HDR > len) { map_free(); return false; }
        const uint32_t nv = rdu16(world_start + pos);  // vertices of the record; the first one is in the record header
        // no RING_MAX here: long coastlines and rivers legitimately exceed it, only fills (ring_collect) are bounded by it
        if (nv < 1 || pos + REC_HDR + (size_t)(nv - 1) * 4 > len) {
            ESP_LOGW(TAG, "map: record %u has a bad vertex count %u", (unsigned)i, (unsigned)nv);
            map_free();
            return false;
        }
        s_off[i] = pos;
        pos += REC_HDR + (size_t)(nv - 1) * 4;
    }
    s_city_off = pos;
    for (uint32_t i = 0; i < s_n_city; i++) {
        if (pos + 6 > len) { map_free(); return false; }
        pos += 6 + world_start[pos + 5];
    }
    s_apt_off = pos;
    if (pos + (size_t)s_n_apt * APT_SIZE > len) { ESP_LOGW(TAG, "map: airport table is cut off"); map_free(); return false; }
    ESP_LOGI(TAG, "map: %u records, %u cities, %u airports, %u bytes", (unsigned)total, (unsigned)s_n_city, (unsigned)s_n_apt,
             (unsigned)len);
    s_ok = true;
    return true;
}

typedef struct {
    uint16_t *dst;
    int w, cx, cy, R;
    int R2;
    float lat0, lon0, sl0, cl0, scale;
    float lat_lo, lat_hi, dlon;
    bool all_lon;
    int thr;  // vertices closer than this (1e-4 degree) to the last kept one are skipped
    int wd;   // line width setting 1..3
} view_t;

static const float DEG = 0.017453292519943295f;

static inline float wrap_pi(float a)
{
    if (a > (float)M_PI || a < -(float)M_PI) {  // rare (the data is within +-pi, the view center may not be): no unbounded loop
        a = fmodf(a, 2 * (float)M_PI);
        if (a > (float)M_PI) a -= 2 * (float)M_PI;
        else if (a < -(float)M_PI) a += 2 * (float)M_PI;
    }
    return a;
}

// vertex inside the generous window around the view? (cheap test before any trigonometry)
static inline bool in_window(const view_t *v, float phi, float lam)
{
    if (phi < v->lat_lo || phi > v->lat_hi) return false;
    return v->all_lon || fabsf(wrap_pi(lam - v->lon0)) <= v->dlon;
}

static inline void project(const view_t *v, float phi, float lam, int *px, int *py)
{
    float dl = wrap_pi(lam - v->lon0);
    float sp = sinf(phi), cp = cosf(phi), cd = cosf(dl), sd = sinf(dl);
    float cosc = v->sl0 * sp + v->cl0 * cp * cd;
    if (cosc > 1) cosc = 1;
    if (cosc < -1) cosc = -1;
    float s = sqrtf(1 - cosc * cosc);
    float k = s < 1e-5f ? 1.0f : acosf(cosc) / s;
    float x = k * cp * sd, y = k * (v->cl0 * sp - v->sl0 * cp * cd);
    float fx = v->cx + x * v->scale, fy = v->cy - y * v->scale;
    if (fx > 30000) fx = 30000;
    if (fx < -30000) fx = -30000;
    if (fy > 30000) fy = 30000;
    if (fy < -30000) fy = -30000;
    *px = (int)fx;
    *py = (int)fy;
}

static inline void put(const view_t *v, int x, int y, uint16_t col)
{
    int dx = x - v->cx, dy = y - v->cy;
    if (dx * dx + dy * dy > v->R2 || x < 0 || y < 0 || x >= v->w || y >= v->w) return;
    v->dst[y * v->w + x] = col;
}

// RGB565 blend with alpha 0..32 (32 = opaque)
static inline uint16_t blend565(uint16_t d, uint16_t s, uint32_t a)
{
    uint32_t D = (d | ((uint32_t)d << 16)) & 0x07E0F81F, S = (s | ((uint32_t)s << 16)) & 0x07E0F81F;
    uint32_t r = ((((S - D) * a) >> 5) + D) & 0x07E0F81F;
    return (uint16_t)(r | (r >> 16));
}

static inline void put_a(const view_t *v, int x, int y, uint16_t col, int a)
{
    if (a <= 0) return;
    int dx = x - v->cx, dy = y - v->cy;
    if (dx * dx + dy * dy > v->R2 || x < 0 || y < 0 || x >= v->w || y >= v->w) return;
    uint16_t *p = &v->dst[y * v->w + x];
    *p = blend565(*p, col, a > 32 ? 32 : a);
}

// Liang-Barsky: cut the segment to the disk's bounding box, so long off-screen segments cost nothing. False = fully outside.
static bool clip_seg(const view_t *v, int *px0, int *py0, int *px1, int *py1)
{
    int x0 = *px0, y0 = *py0, x1 = *px1, y1 = *py1;
    int lo_x = v->cx - v->R, hi_x = v->cx + v->R, lo_y = v->cy - v->R, hi_y = v->cy + v->R;
    if ((x0 < lo_x && x1 < lo_x) || (x0 > hi_x && x1 > hi_x) || (y0 < lo_y && y1 < lo_y) || (y0 > hi_y && y1 > hi_y)) return false;
    float fx0 = x0, fy0 = y0, ddx = (float)(x1 - x0), ddy = (float)(y1 - y0), t0 = 0, t1 = 1;
    const float p[4] = {-ddx, ddx, -ddy, ddy};
    const float q[4] = {fx0 - lo_x, hi_x - fx0, fy0 - lo_y, hi_y - fy0};
    for (int i = 0; i < 4; i++) {
        if (p[i] == 0) { if (q[i] < 0) return false; continue; }
        float t = q[i] / p[i];
        if (p[i] < 0) { if (t > t1) return false; if (t > t0) t0 = t; }
        else { if (t < t0) return false; if (t < t1) t1 = t; }
    }
    *px1 = (int)(fx0 + t1 * ddx + 0.5f); *py1 = (int)(fy0 + t1 * ddy + 0.5f);
    *px0 = (int)(fx0 + t0 * ddx + 0.5f); *py0 = (int)(fy0 + t0 * ddy + 0.5f);
    return true;
}

// Bresenham; dash > 0 draws `dash` pixels on, `dash` off
static void line(const view_t *v, int x0, int y0, int x1, int y1, uint16_t col, int dash)
{
    if (!clip_seg(v, &x0, &y0, &x1, &y1)) return;
    int dx = abs(x1 - x0), sx = x0 < x1 ? 1 : -1;
    int dy = -abs(y1 - y0), sy = y0 < y1 ? 1 : -1;
    int err = dx + dy, n = 0;
    for (;;) {
        if (!dash || ((n / dash) & 1) == 0) put(v, x0, y0, col);
        n++;
        if (x0 == x1 && y0 == y1) break;
        int e2 = 2 * err;
        if (e2 >= dy) { err += dy; x0 += sx; }
        if (e2 <= dx) { err += dx; y0 += sy; }
    }
}

// Xiaolin Wu anti-aliased line blended over the existing pixels; wt = overall weight 0..32
static void line_aa(const view_t *v, int x0, int y0, int x1, int y1, uint16_t col, int wt)
{
    if (!clip_seg(v, &x0, &y0, &x1, &y1)) return;
    bool steep = abs(y1 - y0) > abs(x1 - x0);
    if (steep) { int t = x0; x0 = y0; y0 = t; t = x1; x1 = y1; y1 = t; }
    if (x0 > x1) { int t = x0; x0 = x1; x1 = t; t = y0; y0 = y1; y1 = t; }
    int dx = x1 - x0, dy = y1 - y0;
    int32_t grad = dx == 0 ? 0 : (int32_t)(((int64_t)dy << 16) / dx);
    int32_t y = (int32_t)y0 << 16;
    for (int x = x0; x <= x1; x++, y += grad) {
        int yi = y >> 16, fr = (y >> 11) & 31;  // fraction in 1/32
        int a1 = wt * (32 - fr) >> 5, a2 = wt * fr >> 5;
        if (steep) { put_a(v, yi, x, col, a1); put_a(v, yi + 1, x, col, a2); }
        else { put_a(v, x, yi, col, a1); put_a(v, x, yi + 1, col, a2); }
    }
}

static bool lon_overlap(const view_t *v, float a, float b)  // bbox [a,b] (rad) vs the window around lon0, with wrap
{
    if (v->all_lon) return true;
    for (int k = -1; k <= 1; k++) {
        float lo = a + k * 2 * (float)M_PI, hi = b + k * 2 * (float)M_PI;
        if (hi >= v->lon0 - v->dlon && lo <= v->lon0 + v->dlon) return true;
    }
    return false;
}

// bbox of a record (centi-degrees) vs the view window
static bool rec_visible(const view_t *v, const uint8_t *r)
{
    float lat_min = rd16(r + 4) * 0.01f * DEG, lat_max = rd16(r + 8) * 0.01f * DEG;
    if (lat_max < v->lat_lo || lat_min > v->lat_hi) return false;
    return lon_overlap(v, rd16(r + 2) * 0.01f * DEG, rd16(r + 6) * 0.01f * DEG);
}

enum { ST_COAST, ST_BORDER, ST_ADMIN, ST_RIVER, ST_ROAD, ST_LAKE_OUT, ST_URBAN_OUT, ST_COUNT };

typedef struct { uint16_t col[ST_COUNT]; } palette_t;

static void draw_seg(const view_t *v, int style, const palette_t *pal, int x0, int y0, int x1, int y1)
{
    switch (style) {
    case ST_COAST: {  // width 2 (default): a full-weight AA line plus a softer one beside it; 1 = thin, 3 = bold
        const bool st = abs(y1 - y0) > abs(x1 - x0);
        line_aa(v, x0, y0, x1, y1, pal->col[style], 32);
        if (v->wd >= 2) {
            if (st) line_aa(v, x0 + 1, y0, x1 + 1, y1, pal->col[style], v->wd >= 3 ? 32 : 14);
            else line_aa(v, x0, y0 + 1, x1, y1 + 1, pal->col[style], v->wd >= 3 ? 32 : 14);
        }
        if (v->wd >= 3) {
            if (st) line_aa(v, x0 - 1, y0, x1 - 1, y1, pal->col[style], 14);
            else line_aa(v, x0, y0 - 1, x1, y1 - 1, pal->col[style], 14);
        }
        break;
    }
    case ST_RIVER:
        line_aa(v, x0, y0, x1, y1, pal->col[style], v->wd == 1 ? 16 : 24);
        if (v->wd >= 3) {
            if (abs(y1 - y0) > abs(x1 - x0)) line_aa(v, x0 + 1, y0, x1 + 1, y1, pal->col[style], 16);
            else line_aa(v, x0, y0 + 1, x1, y1 + 1, pal->col[style], 16);
        }
        break;
    case ST_LAKE_OUT: line_aa(v, x0, y0, x1, y1, pal->col[style], 26); break;
    case ST_URBAN_OUT: line_aa(v, x0, y0, x1, y1, pal->col[style], 24); break;
    case ST_BORDER:  line(v, x0, y0, x1, y1, pal->col[style], v->wd >= 3 ? 8 : 4); break;
    case ST_ADMIN:   line(v, x0, y0, x1, y1, pal->col[style], v->wd >= 3 ? 4 : 2); break;
    default:         line(v, x0, y0, x1, y1, pal->col[style], 0); break;
    }
}

// Draws one polyline record, skipping vertices closer than v->thr to the last kept vertex
static void draw_poly(const view_t *v, const uint8_t *r, int style, const palette_t *pal, bool closed)
{
    int npts = (int)rdu16(r);
    int32_t x = rd32(r + 10), y = rd32(r + 14), lx = x, ly = y;
    const uint8_t *dl = r + REC_HDR;
    bool prev_ok = false, first_ok = false;
    int ppx = 0, ppy = 0, fpx = 0, fpy = 0;
    for (int k = 0; k < npts; k++) {
        if (k > 0) {
            x += rd16(dl); y += rd16(dl + 2); dl += 4;
            if (k != npts - 1 && abs(x - lx) < v->thr && abs(y - ly) < v->thr) continue;
            lx = x; ly = y;
        }
        float lam = x * 1e-4f * DEG, phi = y * 1e-4f * DEG;
        if (!in_window(v, phi, lam)) { prev_ok = false; continue; }
        int px, py;
        project(v, phi, lam, &px, &py);
        if (prev_ok) draw_seg(v, style, pal, ppx, ppy, px, py);
        if (!first_ok) { fpx = px; fpy = py; first_ok = true; }
        ppx = px; ppy = py; prev_ok = true;
    }
    if (closed && prev_ok && first_ok) draw_seg(v, style, pal, ppx, ppy, fpx, fpy);
}

// Projects a ring into s_ring (all kept vertices, also outside the window: the fill needs the whole shape). Returns the count.
static int ring_collect(const view_t *v, const uint8_t *r)
{
    int npts = (int)rdu16(r);
    for (int thr = v->thr; thr <= v->thr * 16; thr *= 2) {
        int32_t x = rd32(r + 10), y = rd32(r + 14), lx = x, ly = y;
        const uint8_t *dl = r + REC_HDR;
        int n = 0;
        bool overflow = false;
        for (int k = 0; k < npts; k++) {
            if (k > 0) {
                x += rd16(dl); y += rd16(dl + 2); dl += 4;
                if (k != npts - 1 && abs(x - lx) < thr && abs(y - ly) < thr) continue;
                lx = x; ly = y;
            }
            if (n >= RING_MAX) { overflow = true; break; }
            int px, py;
            project(v, y * 1e-4f * DEG, x * 1e-4f * DEG, &px, &py);
            s_ring[2 * n] = (int16_t)px; s_ring[2 * n + 1] = (int16_t)py;
            n++;
        }
        if (!overflow) return n;
    }
    return 0;
}

static inline int isqrt_i(int n)
{
    int r = (int)sqrtf((float)n);
    return r;
}

// Even-odd scanline fill of s_ring[0..n) blended with alpha (0..32), clipped to the radar disk
static void fill_ring(const view_t *v, int n, uint16_t col, int alpha)
{
    int ymin = 100000, ymax = -100000;
    for (int i = 0; i < n; i++) {
        int y = s_ring[2 * i + 1];
        if (y < ymin) ymin = y;
        if (y > ymax) ymax = y;
    }
    if (ymin < v->cy - v->R) ymin = v->cy - v->R;
    if (ymax > v->cy + v->R) ymax = v->cy + v->R;
    if (ymin < 0) ymin = 0;
    if (ymax >= v->w) ymax = v->w - 1;
    int xs[64];
    for (int y = ymin; y <= ymax; y++) {
        int dy = y - v->cy;
        int half = isqrt_i(v->R2 - dy * dy);
        int cnt = 0;
        for (int i = 0, j = n - 1; i < n; j = i++) {
            int y0 = s_ring[2 * j + 1], y1 = s_ring[2 * i + 1];
            if ((y0 <= y && y < y1) || (y1 <= y && y < y0)) {
                int x0 = s_ring[2 * j], x1 = s_ring[2 * i];
                int x = x0 + (int)(((int64_t)(y - y0) * (x1 - x0)) / (y1 - y0));
                if (cnt < 64) {  // insertion sort
                    int k = cnt++;
                    while (k > 0 && xs[k - 1] > x) { xs[k] = xs[k - 1]; k--; }
                    xs[k] = x;
                }
            }
        }
        uint16_t *row = v->dst + y * v->w;
        for (int k = 0; k + 1 < cnt; k += 2) {
            int xa = xs[k] < v->cx - half ? v->cx - half : xs[k];
            int xb = xs[k + 1] > v->cx + half ? v->cx + half : xs[k + 1];
            if (xa < 0) xa = 0;
            if (xb >= v->w) xb = v->w - 1;
            for (int x = xa; x <= xb; x++) row[x] = blend565(row[x], col, alpha);
        }
    }
}



static bool box_free(const box_t *b, int n, const box_t *c)
{
    for (int i = 0; i < n; i++)
        if (c->x1 < b[i].x2 && c->x2 > b[i].x1 && c->y1 < b[i].y2 && c->y2 > b[i].y1) return false;
    return true;
}

static bool box_in_disk(const view_t *v, const box_t *c)
{
    int xs[2] = {c->x1, c->x2}, ys[2] = {c->y1, c->y2};
    int r = v->R - 3;
    for (int i = 0; i < 2; i++)
        for (int j = 0; j < 2; j++) {
            int dx = xs[i] - v->cx, dy = ys[j] - v->cy;
            if (dx * dx + dy * dy > r * r) return false;
        }
    return true;
}

static void add_label(const view_t *v, vm_label_t *labels, box_t *boxes, int *n, int max, int px, int py, const char *name,
                      int len, bool airport, int rank, bool big)
{
    if (*n >= max) return;
    if (len > 15) len = 15;
    const int half_h = big ? LABEL_BIG_H / 2 : 7, char_w = big ? LABEL_BIG_CHAR_W : LABEL_SMALL_CHAR_W;
    box_t c = {px + 5, py - half_h, px + 5 + len * char_w + 2, py + half_h};
    if (c.x1 - v->cx < 30 && c.x2 - v->cx > -30 && abs(py - v->cy) < 30) return;  // keep the center (own position) clear
    if (!box_in_disk(v, &c) || !box_free(boxes, *n, &c)) return;
    boxes[*n] = c;
    labels[*n].x = (int16_t)c.x1;
    labels[*n].y = (int16_t)(big ? py - half_h : py - 8);
    labels[*n].airport = airport;
    labels[*n].rank = (uint8_t)rank;
    memcpy(labels[*n].text, name, len);
    labels[*n].text[len] = 0;
    (*n)++;
}

// all records of one line kind
static void draw_kind(const view_t *v, int kind, int style, const palette_t *pal)
{
    for (uint32_t i = s_first[kind]; i < s_first[kind + 1]; i++) {
        const uint8_t *r = world_start + s_off[i];
        if (!rec_visible(v, r)) continue;
        draw_poly(v, r, style, pal, false);
    }
}

// Runways: the two ends are joined by a bright strip (thicker when zoomed in); long runways get a soft outline at close range.
static void draw_runways(const view_t *v, int view_nm, const vm_theme_t *th, int pct)
{
    const uint16_t strip = vm_col565(th->runway, pct), outline = vm_col565(th->runway_edge, pct);
    const int w = view_nm <= 10 ? 3 : 2;
    for (uint32_t i = s_first[K_RUNWAY]; i < s_first[K_RUNWAY + 1]; i++) {
        const uint8_t *r = world_start + s_off[i];
        if (!rec_visible(v, r)) continue;
        int32_t x0 = rd32(r + 10), y0 = rd32(r + 14);
        int32_t x1 = x0 + rd16(r + REC_HDR), y1 = y0 + rd16(r + REC_HDR + 2);
        float lam0 = x0 * 1e-4f * DEG, phi0 = y0 * 1e-4f * DEG, lam1 = x1 * 1e-4f * DEG, phi1 = y1 * 1e-4f * DEG;
        if (!in_window(v, phi0, lam0) || !in_window(v, phi1, lam1)) continue;
        int ax, ay, bx, by;
        project(v, phi0, lam0, &ax, &ay);
        project(v, phi1, lam1, &bx, &by);
        // length in meters from the geometry (1e-4 degree = 11.1 m of latitude, longitude scaled by cos(lat))
        float dy_m = (y1 - y0) * 11.13f, dx_m = (x1 - x0) * 11.13f * cosf(phi0);
        float len_m = sqrtf(dx_m * dx_m + dy_m * dy_m);
        float fx = (float)(bx - ax), fy = (float)(by - ay), fl = sqrtf(fx * fx + fy * fy);
        float nx = fl > 0.5f ? -fy / fl : 0.0f, ny = fl > 0.5f ? fx / fl : 1.0f;  // unit normal
        if (view_nm <= 25 && len_m > 2500.0f) {  // outline: one dim pixel row on each side of the strip
            const int os[2] = {-(w / 2) - 1, w - w / 2};
            for (int k = 0; k < 2; k++) {
                int ox = (int)lroundf(nx * os[k]), oy = (int)lroundf(ny * os[k]);
                line(v, ax + ox, ay + oy, bx + ox, by + oy, outline, 0);
            }
        }
        for (int o = -(w / 2); o < w - w / 2; o++) {
            int ox = (int)lroundf(nx * o), oy = (int)lroundf(ny * o);
            line(v, ax + ox, ay + oy, bx + ox, by + oy, strip, 0);
        }
    }
}

// all records of one ring kind: soft fill and optional outline; returns the number of rings drawn
static int draw_rings(const view_t *v, int kind, uint16_t fill, int alpha, int outline_style, const palette_t *pal, bool do_fill)
{
    int drawn = 0;
    for (uint32_t i = s_first[kind]; i < s_first[kind + 1]; i++) {
        const uint8_t *r = world_start + s_off[i];
        if (!rec_visible(v, r)) continue;
        int ext = (rd16(r + 6) - rd16(r + 2)) * 100;  // 1e-4 degree
        int exty = (rd16(r + 8) - rd16(r + 4)) * 100;
        if (ext < v->thr && exty < v->thr) continue;  // smaller than a pixel
        if (do_fill) {
            int n = ring_collect(v, r);
            if (n >= 3) fill_ring(v, n, fill, alpha);
        }
        if (outline_style >= 0) draw_poly(v, r, outline_style, pal, true);
        drawn++;
    }
    return drawn;
}

int vectormap_render(uint16_t *dst, int w, int cx, int cy, int radius_px, double lat, double lon, float px_per_nm,
                     int view_nm, unsigned flags, vm_label_t *labels, int max_labels)
{
    if (!dst || !map_init()) return 0;
    const int64_t t_start_us = esp_timer_get_time();
    int urban_drawn = 0;
    const bool dim = (flags & VM_F_DIM) != 0;
    const bool fills = (flags & VM_F_NOFILL) == 0;
    if (max_labels > VM_MAX_LABELS) max_labels = VM_MAX_LABELS;
    if (!labels) max_labels = 0;

    view_t v = {.dst = dst, .w = w, .cx = cx, .cy = cy, .R = radius_px, .R2 = radius_px * radius_px};
    v.lat0 = (float)lat * DEG;
    v.lon0 = (float)lon * DEG;
    v.sl0 = sinf(v.lat0);
    v.cl0 = cosf(v.lat0);
    v.scale = NM_PER_RAD * px_per_nm;
    float rho = (radius_px / px_per_nm) / NM_PER_RAD;  // angular radius of the view
    float m = rho * 1.5f + 0.02f;                       // generous margin so that edge segments are not lost
    v.lat_lo = v.lat0 - m;
    v.lat_hi = v.lat0 + m;
    v.all_lon = v.lat_hi >= (float)M_PI / 2 || v.lat_lo <= -(float)M_PI / 2 || sinf(m) >= v.cl0;
    v.dlon = v.all_lon ? (float)M_PI : asinf(sinf(m) / v.cl0);
    // 1 degree of latitude = 60 nm: a vertex step below ~1 px is invisible, so skip such vertices before projecting them
    float step_deg = 1.0f / (60.0f * (px_per_nm > 0.001f ? px_per_nm : 0.001f));
    v.thr = (int)(step_deg * 1e4f);
    if (v.thr < 1) v.thr = 1;

    const vm_theme_t *th = vm_theme_get(s_theme_idx);
    v.wd = s_width;
    // effective brightness of a layer = overall line brightness * the layer's own (both percent)
    int ep[VM_L_COUNT];
    for (int i = 0; i < VM_L_COUNT; i++) ep[i] = s_bright * s_layer_pct[i] / 100;
    palette_t pal;
    pal.col[ST_COAST] = vm_col565(th->coast, ep[VM_LI_COAST]);
    pal.col[ST_BORDER] = vm_col565(th->border, ep[VM_LI_BORDER]);
    pal.col[ST_ADMIN] = vm_col565(th->admin, ep[VM_LI_ADMIN]);
    pal.col[ST_RIVER] = vm_col565(th->river, ep[VM_LI_RIVER]);
    pal.col[ST_ROAD] = vm_col565(th->road, ep[VM_LI_ROAD]);
    pal.col[ST_LAKE_OUT] = vm_col565(th->lake, ep[VM_LI_LAKE]);
    pal.col[ST_URBAN_OUT] = vm_col565(th->urban, ep[VM_LI_CITY]);
    if (dim) {  // the saver lines follow the same brightness / width / layers settings; borders keep their old softer look
        pal.col[ST_BORDER] = vm_col565(th->border, ep[VM_LI_BORDER] * DIM_BORDER_PCT / 100);
    }
    const int sp = s_saver_pct;  // saver detail level: dims markers and names only (the lines have their own brightness)

    if (!dim || (flags & VM_F_LINES)) {
        // level of detail by view radius; fills first, then lines from faint to bright; each layer can be switched off
        // built-up areas (simplified, size-limited rings from the data builder) belong to the city layer; water is drawn over them
        if ((s_layers & VM_L_CITY) && view_nm <= URBAN_MAX_NM)
            urban_drawn = draw_rings(&v, K_URBAN, vm_col565(th->urban_fill, ep[VM_LI_CITY]), URBAN_FILL_ALPHA, ST_URBAN_OUT, &pal, fills);
        if ((s_layers & VM_L_LAKE) && view_nm <= 250)
            draw_rings(&v, K_LAKE, vm_col565(th->lake_fill, ep[VM_LI_LAKE]), LAKE_FILL_ALPHA, ST_LAKE_OUT, &pal, fills);
        if ((s_layers & VM_L_RIVER) && view_nm <= 250) draw_kind(&v, K_RIVER, ST_RIVER, &pal);
        if ((s_layers & VM_L_ROAD) && view_nm <= 100) draw_kind(&v, K_ROAD, ST_ROAD, &pal);
        if ((s_layers & VM_L_ADMIN) && view_nm <= 500) draw_kind(&v, K_ADMIN1, ST_ADMIN, &pal);
        if (s_layers & VM_L_BORDER) draw_kind(&v, K_BORDER, ST_BORDER, &pal);
        if (s_layers & VM_L_COAST) draw_kind(&v, K_COAST, ST_COAST, &pal);
        if ((s_layers & VM_L_RUNWAY) && view_nm <= 60) draw_runways(&v, view_nm, th, ep[VM_LI_RUNWAY]);
    }
    // screensaver (dim): only the selected items; markers and names dimmed (the burn-in drift moves them)
    // ---- cities and airports ----
    box_t *const boxes = s_boxes;
    int n = 0;
    const uint16_t apt_col = vm_col565(th->airport, (dim ? 53 * sp / 100 : 100) * s_layer_pct[VM_LI_AIRPORT] / 100);
    const bool want_cities = dim ? (flags & VM_F_CITIES) != 0 : (s_layers & VM_L_CITY) != 0;
    const bool want_apts = dim ? (flags & VM_F_AIRPORTS) != 0 : (s_layers & VM_L_AIRPORT) != 0;
    // Level of detail by view radius. Saver: rank 0 always, rank 1 up to 250 nm, never the small ones.
    // Awake (the map carries no raster names, so places come from here): rank 0 always, 1 to 1000 nm, 2 to 500 nm, 3 to 120 nm.
    const int max_rank = dim ? (view_nm <= 250 ? 1 : 0) : (view_nm <= 120 ? 3 : view_nm <= 500 ? 2 : view_nm <= 1000 ? 1 : 0);
    // dot color / size per rank (index 0..3)
    const int dp = (dim ? 32 * sp / 100 : 100) * s_layer_pct[VM_LI_CITY] / 100;  // screensaver: dimmed
    const uint16_t dot_col[4] = {vm_col565(th->city[0], dp), vm_col565(th->city[1], dp), vm_col565(th->city[2], dp), vm_col565(th->city[3], dp)};


    cand_t *const cand = s_cand;
    for (int pass = 0; want_cities && pass <= max_rank; pass++) {
        // collect this rank's visible towns, keep the MAX_CAND nearest to the center (they get labels first)
        int nc = 0;
        const uint8_t *q = world_start + s_city_off;
        for (uint32_t i = 0; i < s_n_city; i++) {
            int nl = q[5];
            if (q[4] == pass) {
                float lam = rd16(q) * 0.01f * DEG, phi = rd16(q + 2) * 0.01f * DEG;
                if (in_window(&v, phi, lam)) {
                    int px, py;
                    project(&v, phi, lam, &px, &py);
                    int dx = px - cx, dy = py - cy;
                    int d2 = dx * dx + dy * dy;
                    if (d2 <= (radius_px - 5) * (radius_px - 5)) {
                        // insertion sort by distance; when the list is full the farthest candidate drops out
                        int pos = -1;
                        if (nc < MAX_CAND) pos = nc++;
                        else if (cand[MAX_CAND - 1].d2 > d2) pos = MAX_CAND - 1;
                        if (pos >= 0) {
                            while (pos > 0 && cand[pos - 1].d2 > d2) { cand[pos] = cand[pos - 1]; pos--; }
                            cand[pos] = (cand_t){q, (int16_t)px, (int16_t)py, d2};
                        }
                    }
                }
            }
            q += 6 + nl;
        }
        for (int k = 0; k < nc; k++) {
            const uint8_t *cq = cand[k].q;
            const int px = cand[k].px, py = cand[k].py, nl = cq[5];
            const uint16_t col = dot_col[pass];
            if (pass <= 1) {  // large cities: a filled disc, radius 3 (rank 0) or 2 (rank 1)
                const int rr = pass == 0 ? 3 : 2;
                for (int a = -rr; a <= rr; a++)
                    for (int b = -rr; b <= rr; b++)
                        if (a * a + b * b <= rr * rr + 1) put(&v, px + a, py + b, col);
            } else if (pass == 2) {
                for (int a = -1; a <= 1; a++)
                    for (int b = -1; b <= 1; b++) put(&v, px + a, py + b, col);
            } else {
                put(&v, px, py, col); put(&v, px + 1, py, col); put(&v, px, py + 1, col); put(&v, px + 1, py + 1, col);
            }
            add_label(&v, labels, boxes, &n, max_labels, px, py, (const char *)cq + 6, nl, false, pass, !dim && pass <= 1);
        }
    }
    const int max_kind = !want_apts ? -1 : view_nm <= 60 ? 1 : view_nm <= 250 ? 0 : -1;  // no airports on the continental views
    for (int pass = 0; pass <= max_kind; pass++) {
        const uint8_t *q = world_start + s_apt_off;
        for (uint32_t i = 0; i < s_n_apt; i++, q += APT_SIZE) {
            if (q[8] != pass) continue;
            float lam = rd32(q) * 1e-5f * DEG, phi = rd32(q + 4) * 1e-5f * DEG;
            if (!in_window(&v, phi, lam)) continue;
            int px, py;
            project(&v, phi, lam, &px, &py);
            int dx = px - cx, dy = py - cy;
            if (dx * dx + dy * dy > (radius_px - 5) * (radius_px - 5)) continue;
            static const int8_t RING[8][2] = {{-2, 0}, {2, 0}, {0, -2}, {0, 2}, {-1, -1}, {1, -1}, {-1, 1}, {1, 1}};
            for (int k = 0; k < 8; k++) put(&v, px + RING[k][0], py + RING[k][1], apt_col);
            add_label(&v, labels, boxes, &n, max_labels, px, py, (const char *)q + 9, 4, true, 0, false);
        }
    }
    const int64_t now_us = esp_timer_get_time();
    portENTER_CRITICAL(&s_stats_mux);
    s_stats = (vm_stats_t){.urban_rings = (uint16_t)urban_drawn, .labels = (uint16_t)n, .render_ms = (uint32_t)((now_us - t_start_us) / 1000)};
    portEXIT_CRITICAL(&s_stats_mux);
    if (now_us - s_last_log_us >= STATS_LOG_MIN_US) {  // rate limited: renders happen on view changes only
        s_last_log_us = now_us;
        ESP_LOGI(TAG, "render %d nm: %u urban rings, %u labels, %u ms%s", view_nm, (unsigned)s_stats.urban_rings, (unsigned)s_stats.labels,
                 (unsigned)s_stats.render_ms, dim ? " (dim)" : "");
    }
    return n;
}
