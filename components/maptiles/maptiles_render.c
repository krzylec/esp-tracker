// Paints stored tiles into the radar canvas.
//
// Two stored tile layouts (see maptiles_fetch.c): gray tiles are 256x256 at 4 bits and go through a 16-entry lookup table (dim,
// slightly blue night map); imagery tiles are 128x128 RGB565 covering the same area, sampled bilinearly (so scaled 2x) and
// darkened. The painters pick the pixel format through a function table, never per pixel by an if-chain.
//
// Projections: Web Mercator tiles under a radar that is centered on lat/lon. Narrow views map screen pixels linearly. Wide views
// (>= MT_AZ_MIN_NM) use an azimuthal equidistant projection like the radar and the vector map: each screen pixel is mapped back
// to Mercator world coordinates through a coarse grid (inverse projection at every AZ_STEP-th pixel, bilinear in between).
#include <math.h>
#include <string.h>
#include "maptiles.h"
#include "maptiles_internal.h"
#include "esp_heap_caps.h"
#include "esp_log.h"

static const char *TAG = "maptiles";

#define AZ_STEP 8
#define NM_PER_RAD_F 3440.065f
#define COLOR_GAIN_256 140   // imagery darkening in 1/256 at map_bright 100 % (0.55 of the photo; 0.82 at the default 150 %)

// tile zoom level and the screen/tile scale for a view
typedef struct { int z; double Xc, Yc, step; } view_t;

static bool view_for(view_t *v, double lat, double lon, float px_per_nm)
{
    if (px_per_nm <= 0 || fabs(lat) > 80.0) return false;
    const double cosl = cos(lat * M_PI / 180.0);
    const double mpp_need = 1852.0 / px_per_nm;  // meters per screen pixel
    int z = (int)lround(log2(156543.03392 * cosl / mpp_need) + 0.25);  // one tile pixel is 0.6 .. 1.2 screen pixels: thin lines are not skipped
    if (z < 2) z = 2;
    const int zmax = mt_zmax();
    if (z > zmax) z = zmax;
    const double world = (double)(1 << z) * MT_TILE;
    const double lr = lat * M_PI / 180.0;
    v->z = z;
    v->Xc = (lon + 180.0) / 360.0 * world;
    v->Yc = (1.0 - log(tan(lr) + 1.0 / cos(lr)) / M_PI) / 2.0 * world;
    v->step = mpp_need / (156543.03392 * cosl / (double)(1 << z));  // tile pixels per screen pixel
    return true;
}

// ---------- azimuthal projection ----------
typedef struct { float lat0, lon0, sl0, cl0, px_per_nm, world, Xc, Yc; } az_t;

// world-pixel offset (dX, dY from the center) of the screen offset (dx right, dy down) in pixels
static void az_node(const az_t *a, float dx, float dy, float *oX, float *oY)
{
    const float x = dx / a->px_per_nm / NM_PER_RAD_F, y = -dy / a->px_per_nm / NM_PER_RAD_F;  // radians, y = north
    const float rho = hypotf(x, y);
    float lat = a->lat0, lon = a->lon0;
    if (rho > 1e-7f) {
        const float sc = sinf(rho), cc = cosf(rho);
        float s = cc * a->sl0 + y * sc * a->cl0 / rho;
        if (s > 1) s = 1;
        if (s < -1) s = -1;
        lat = asinf(s);
        lon = a->lon0 + atan2f(x * sc, rho * a->cl0 * cc - y * a->sl0 * sc);
    }
    const float lim = 1.4844f;  // 85.05 degrees, the edge of the Web Mercator map
    if (lat > lim) lat = lim;
    if (lat < -lim) lat = -lim;
    float X = (lon / (2.0f * (float)M_PI) + 0.5f) * a->world;
    float Y = (1.0f - logf(tanf(lat) + 1.0f / cosf(lat)) / (float)M_PI) * 0.5f * a->world;
    float dX = X - a->Xc;
    while (dX > a->world * 0.5f) dX -= a->world;
    while (dX < -a->world * 0.5f) dX += a->world;
    *oX = dX;
    *oY = Y - a->Yc;
}

static void az_init(az_t *a, const view_t *v, double lat, double lon, float px_per_nm)
{
    a->lat0 = (float)(lat * M_PI / 180.0);
    a->lon0 = (float)(lon * M_PI / 180.0);
    a->sl0 = sinf(a->lat0);
    a->cl0 = cosf(a->lat0);
    a->px_per_nm = px_per_nm;
    a->world = (float)((double)(1 << v->z) * MT_TILE);
    a->Xc = (float)v->Xc;
    a->Yc = (float)v->Yc;
}

// ---------- tile lists for the prefetch ----------
static void add_unique(mt_req_t *list, int *n, int max, int z, int x, int y)
{
    for (int k = 0; k < *n; k++)
        if (list[k].z == z && list[k].x == x && list[k].y == y) return;
    if (*n < max) list[(*n)++] = (mt_req_t){z, x, y};
}

// wide view: the tiles under a sampled grid of the radar disk
static void collect_wide(const view_t *v, double lat, double lon, int radius_px, float px_per_nm, mt_req_t *list, int *n, int max)
{
    az_t az;
    az_init(&az, v, lat, lon, px_per_nm);
    const int ntiles = 1 << v->z;
    for (int sy = -radius_px; sy <= radius_px + 8; sy += 10) {
        for (int sx = -radius_px; sx <= radius_px + 8; sx += 10) {
            if (sx * sx + sy * sy > (radius_px + 10) * (radius_px + 10)) continue;
            float dX, dY;
            az_node(&az, (float)sx, (float)sy, &dX, &dY);
            float X = az.Xc + dX, Y = az.Yc + dY;
            if (X < 0) X += az.world;
            if (X >= az.world) X -= az.world;
            if (Y < 0 || Y >= az.world) continue;
            add_unique(list, n, max, v->z, (int)(X / MT_TILE) % ntiles, (int)(Y / MT_TILE));
        }
    }
}

// narrow view: the rectangle of tiles that covers the screen
static void collect_narrow(const view_t *v, int screen_px, mt_req_t *list, int *n, int max)
{
    const int ntiles = 1 << v->z;
    const double half = screen_px / 2.0 * v->step;  // half of the screen in tile pixels
    const int x0 = (int)floor((v->Xc - half) / MT_TILE), x1 = (int)floor((v->Xc + half) / MT_TILE);
    const int y0 = (int)floor((v->Yc - half) / MT_TILE), y1 = (int)floor((v->Yc + half) / MT_TILE);
    for (int ty = y0; ty <= y1; ty++) {
        if (ty < 0 || ty >= ntiles) continue;
        for (int tx = x0; tx <= x1; tx++) add_unique(list, n, max, v->z, ((tx % ntiles) + ntiles) % ntiles, ty);
    }
}

int mt_collect_tiles(double lat, double lon, int radius_px, int screen_px, int radius_nm, mt_req_t *list, int n, int max)
{
    view_t v;
    const float px_per_nm = radius_nm > 0 ? (float)radius_px / radius_nm : 0.0f;
    if (!view_for(&v, lat, lon, px_per_nm)) return n;
    if (radius_nm >= MT_AZ_MIN_NM) collect_wide(&v, lat, lon, radius_px, px_per_nm, list, &n, max);
    else collect_narrow(&v, screen_px, list, &n, max);
    return n;
}

// ---------- pixel formats ----------
typedef struct { uint16_t lut[16]; int gain; } pix_ctx_t;
// lx, ly: position inside the 256x256 tile area, in tile pixels (0..256)
typedef uint16_t (*pix_fn)(const pix_ctx_t *c, const uint8_t *tile, float lx, float ly);

static uint16_t pix_gray(const pix_ctx_t *c, const uint8_t *tile, float lx, float ly)
{
    const int px = (((int)ly & (MT_TILE - 1)) << 8) + ((int)lx & (MT_TILE - 1));
    return c->lut[(tile[px >> 1] >> ((px & 1) << 2)) & 15];
}

static int mix4(int a, int b, int c, int d, int w00, int w10, int w01, int w11) { return (a * w00 + b * w10 + c * w01 + d * w11) >> 8; }

static uint16_t pix_color(const pix_ctx_t *c, const uint8_t *tile, float lx, float ly)
{
    const float max = (float)(MT_COLOR_DIM - 1);
    float u = lx * 0.5f - 0.5f, v = ly * 0.5f - 0.5f;  // sample centers sit at half pixels
    u = u < 0 ? 0 : u > max ? max : u;
    v = v < 0 ? 0 : v > max ? max : v;
    const int i0 = (int)u, j0 = (int)v;
    const int i1 = i0 < MT_COLOR_DIM - 1 ? i0 + 1 : i0, j1 = j0 < MT_COLOR_DIM - 1 ? j0 + 1 : j0;
    const int fu = (int)((u - (float)i0) * 16.0f), fv = (int)((v - (float)j0) * 16.0f);  // 0..15
    const int w00 = (16 - fu) * (16 - fv), w10 = fu * (16 - fv), w01 = (16 - fu) * fv, w11 = fu * fv;  // sum 256
    const uint16_t *t = (const uint16_t *)tile;
    const uint16_t p00 = t[j0 * MT_COLOR_DIM + i0], p10 = t[j0 * MT_COLOR_DIM + i1];
    const uint16_t p01 = t[j1 * MT_COLOR_DIM + i0], p11 = t[j1 * MT_COLOR_DIM + i1];
    int r = mix4(p00 >> 11, p10 >> 11, p01 >> 11, p11 >> 11, w00, w10, w01, w11);
    int g = mix4((p00 >> 5) & 63, (p10 >> 5) & 63, (p01 >> 5) & 63, (p11 >> 5) & 63, w00, w10, w01, w11);
    int b = mix4(p00 & 31, p10 & 31, p01 & 31, p11 & 31, w00, w10, w01, w11);
    r = (r * c->gain) >> 8;
    g = (g * c->gain) >> 8;
    b = (b * c->gain) >> 8;
    if (r > 31) r = 31;
    if (g > 63) g = 63;
    if (b > 31) b = 31;
    return (uint16_t)((r << 11) | (g << 5) | b);
}

static const pix_fn PIX_FN[2] = {pix_gray, pix_color};  // index: mt_cur_color()

// 4-bit level -> night-map color: a dim, slightly blue basemap (vectors are drawn brighter on top of it)
static void ctx_init(pix_ctx_t *c)
{
    const int bright = g_mt_bright;
    for (int i = 0; i < 16; i++) {
        int g = i * 8 + (i > 9 ? (i - 9) * 10 : 0);  // roads and labels (high levels) pop: up to 180 at 100 %
        g = g * bright / 100;
        if (g > 255) g = 255;
        int r = (g * 3) >> 2, b = g + (g >> 2);
        if (b > 255) b = 255;
        c->lut[i] = (uint16_t)(((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3));
    }
    c->gain = bright * COLOR_GAIN_256 / 100;
}

// ---------- painters ----------
typedef struct {
    uint16_t *dst;
    int w, cx, cy, radius_px;
    double lat, lon;
    float px_per_nm;
    view_t v;
    pix_ctx_t ctx;
    pix_fn fn;
} paint_t;

// Narrow view: screen pixels map linearly to tile pixels. Returns true when tiles are still missing.
static bool paint_mercator(const paint_t *p)
{
    const view_t *v = &p->v;
    const int ntiles = 1 << v->z;
    const float step = (float)v->step;
    const int tx0 = (int)floor(v->Xc / MT_TILE), ty0 = (int)floor(v->Yc / MT_TILE);
    const float relX = (float)(v->Xc - (double)tx0 * MT_TILE), relY = (float)(v->Yc - (double)ty0 * MT_TILE);
    bool missing = false;
    xSemaphoreTake(g_mt_mx, portMAX_DELAY);
    const uint8_t *cur = NULL;
    int cur_tx = INT32_MIN, cur_ty = INT32_MIN;
    for (int y = p->cy - p->radius_px; y <= p->cy + p->radius_px; y++) {
        if (y < 0 || y >= p->w) continue;
        const int dy = y - p->cy;
        const int half = (int)sqrtf((float)(p->radius_px * p->radius_px - dy * dy));
        const float Yp = relY + dy * step;
        const int ty_off = (int)floorf(Yp / MT_TILE);
        const int ty = ty0 + ty_off;
        if (ty < 0 || ty >= ntiles) continue;
        const float ly = Yp - ty_off * (float)MT_TILE;
        uint16_t *row = p->dst + y * p->w;
        for (int x = p->cx - half; x <= p->cx + half; x++) {
            if (x < 0 || x >= p->w) continue;
            const float Xp = relX + (x - p->cx) * step;
            const int tx_off = (int)floorf(Xp / MT_TILE);
            const int tx = tx0 + tx_off;
            if (tx != cur_tx || ty != cur_ty) {
                cur_tx = tx;
                cur_ty = ty;
                bool wait;
                cur = mt_tile_get(v->z, ((tx % ntiles) + ntiles) % ntiles, ty, &wait);
                if (!cur && wait) missing = true;
            }
            if (cur) row[x] = p->fn(&p->ctx, cur, Xp - tx_off * (float)MT_TILE, ly);
        }
    }
    xSemaphoreGive(g_mt_mx);
    return missing;
}

static void az_fill_nodes(const az_t *az, float *nodes, int ng, int x0, int y0, int cx, int cy)
{
    for (int j = 0; j < ng; j++)
        for (int i = 0; i < ng; i++)
            az_node(az, (float)(x0 + i * AZ_STEP - cx), (float)(y0 + j * AZ_STEP - cy), &nodes[(j * ng + i) * 2], &nodes[(j * ng + i) * 2 + 1]);
}

typedef struct { const uint8_t *t; int tx, ty; } tile_cursor_t;

// One screen row of the azimuthal painter (g_mt_mx held). Returns true when a tile is still missing.
static bool az_row(const paint_t *p, const az_t *az, const float *nodes, int ng, int x0, int y0, int y, tile_cursor_t *cur)
{
    const int ntiles = 1 << p->v.z;
    const int dy = y - p->cy;
    const int half = (int)sqrtf((float)(p->radius_px * p->radius_px - dy * dy));
    const int j = (y - y0) / AZ_STEP;
    const float v1 = (float)((y - y0) - j * AZ_STEP) * (1.0f / AZ_STEP), v0 = 1.0f - v1;
    uint16_t *row = p->dst + y * p->w;
    bool miss = false;
    for (int x = p->cx - half; x <= p->cx + half; x++) {
        if (x < 0 || x >= p->w) continue;
        const int i = (x - x0) / AZ_STEP;
        const float u1 = (float)((x - x0) - i * AZ_STEP) * (1.0f / AZ_STEP), u0 = 1.0f - u1;
        const float *n00 = &nodes[(j * ng + i) * 2], *n10 = n00 + 2, *n01 = n00 + ng * 2, *n11 = n01 + 2;
        const float w00 = u0 * v0, w10 = u1 * v0, w01 = u0 * v1, w11 = u1 * v1;
        float X = az->Xc + n00[0] * w00 + n10[0] * w10 + n01[0] * w01 + n11[0] * w11;
        const float Y = az->Yc + n00[1] * w00 + n10[1] * w10 + n01[1] * w01 + n11[1] * w11;
        if (X < 0) X += az->world;
        if (X >= az->world) X -= az->world;
        if (Y < 0 || Y >= az->world) continue;
        const int tx = (int)X >> 8, ty = (int)Y >> 8;
        if (tx != cur->tx || ty != cur->ty) {
            cur->tx = tx;
            cur->ty = ty;
            bool wait;
            cur->t = mt_tile_get(p->v.z, tx % ntiles, ty, &wait);
            if (!cur->t && wait) miss = true;
        }
        if (cur->t) row[x] = p->fn(&p->ctx, cur->t, X - (float)(tx * MT_TILE), Y - (float)(ty * MT_TILE));
    }
    return miss;
}

// Wide view: azimuthal-aware painter. Returns true when tiles are still missing.
static bool paint_azimuth(const paint_t *p)
{
    az_t az;
    az_init(&az, &p->v, p->lat, p->lon, p->px_per_nm);
    const int x0 = p->cx - p->radius_px - 1, y0 = p->cy - p->radius_px - 1;
    const int ng = (2 * p->radius_px + 2) / AZ_STEP + 3;  // nodes per side
    float *nodes = heap_caps_malloc((size_t)ng * ng * 2 * sizeof(float), MALLOC_CAP_SPIRAM);
    if (!nodes) {
        ESP_LOGW(TAG, "wide map view skipped: no memory for the projection grid");
        return false;
    }
    az_fill_nodes(&az, nodes, ng, x0, y0, p->cx, p->cy);
    bool miss = false;
    tile_cursor_t cur = {NULL, INT32_MIN, INT32_MIN};
    xSemaphoreTake(g_mt_mx, portMAX_DELAY);
    for (int y = p->cy - p->radius_px; y <= p->cy + p->radius_px; y++) {
        if (y < 0 || y >= p->w) continue;
        if (az_row(p, &az, nodes, ng, x0, y0, y, &cur)) miss = true;
    }
    xSemaphoreGive(g_mt_mx);
    heap_caps_free(nodes);
    return miss;
}

void maptiles_render(uint16_t *dst, int w, int cx, int cy, int radius_px, double lat, double lon, float px_per_nm,
                     bool *complete)
{
    if (complete) *complete = true;
    paint_t p = {.dst = dst, .w = w, .cx = cx, .cy = cy, .radius_px = radius_px, .lat = lat, .lon = lon, .px_per_nm = px_per_nm};
    if (!g_mt_ready || !view_for(&p.v, lat, lon, px_per_nm)) return;
    ctx_init(&p.ctx);
    p.fn = PIX_FN[mt_cur_color() ? 1 : 0];
    const bool missing = radius_px / px_per_nm >= MT_AZ_MIN_NM ? paint_azimuth(&p) : paint_mercator(&p);
    ESP_LOGD(TAG, "paint z=%d center %.4f,%.4f: %s", p.v.z, lat, lon, missing ? "tiles missing (requested)" : "complete");
    if (complete) *complete = !missing;
}
