// The radar over an animated GIF, composed by the CPU instead of by LVGL.
//
// Why: the radar canvas (466 x 466 RGB565, PSRAM) blends additively over the picture, which LVGL does through its generic blend
// loop (a switch per pixel) for every strip of every refresh, and it keeps the canvas, the picture and the screen background in play
// for the whole refreshed area. Here one opaque RGB565 image the size of the GIF lies right above the canvas and holds the finished
// result: dim(GIF) + canvas with per-channel saturation, exactly what the additive blend produces on the black screen. LVGL then
// finds the image covering the refreshed area (cover check) and only copies it; nothing below it is drawn. The CPU composes only
// what changed: the rectangle of a new GIF frame, or the rectangles the radar reports as redrawn (bg_image_overlay_changed).
// Two pixels in 32 bits are not needed: a pixel is spread into the 0x07E0F81F layout (gaps between the channels), so a multiply or an
// add handles all three channels at once and the carries land in the gaps.
//
// Memory: one RGB565 buffer of the GIF's size (<= 240 x 240 = 115 KB) in PSRAM. Threading: LVGL thread only.
#include <string.h>
#include "bg_internal.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"

static const char *TAG = "bg_comp";

#define SPREAD_MASK 0x07E0F81Fu  // blue 0-4, red 11-15, green 21-26 (the 16 bit pixel with its green moved up by 16)
#define CARRY_RB 0x00010020u     // overflow bits of blue (bit 5) and red (bit 16) after an add
#define CARRY_G 0x08000000u      // overflow bit of green (bit 27)
#define DIM_FULL 32u             // dimming in 1/32 steps, the same quantisation LVGL's own mix uses

static struct {
    lv_obj_t *obj;               // the image (NULL = not open)
    lv_obj_t *canvas;            // radar canvas (NULL once detached)
    const uint8_t *gif;          // the GIF's frame canvas (NULL once detached)
    uint32_t gif_stride;
    uint8_t *pix;                // PSRAM
    lv_image_dsc_t dsc;
    uint16_t w, h;
    uint32_t dim;                // 0..DIM_FULL
    int32_t ox, oy;              // offset of the image on the canvas the pixels were composed for
    bool off_valid;
    uint32_t radar_calls, radar_us;
} c;

// ---------- pixel math ----------
static inline uint32_t spread(uint32_t p) { return (p | (p << 16)) & SPREAD_MASK; }
static inline uint16_t pack(uint32_t x) { return (uint16_t)(x | (x >> 16)); }
static inline uint32_t scale(uint32_t x, uint32_t a) { return ((x * a) >> 5) & SPREAD_MASK; }  // a <= 32: no channel spills into the next gap

// Per-channel saturating add of two spread pixels: the carry of a channel fills the channel with ones.
static inline uint32_t sat_add(uint32_t a, uint32_t b)
{
    const uint32_t s = a + b;
    const uint32_t rb = s & CARRY_RB, g = s & CARRY_G;
    return (s | (rb - (rb >> 5)) | (g - (g >> 6))) & SPREAD_MASK;
}

// d = dim(g) for n pixels.
static void span_dim(uint16_t *d, const uint16_t *g, int n, uint32_t a)
{
    if (a >= DIM_FULL) {
        memcpy(d, g, (size_t)n * 2);
        return;
    }
    for (int i = 0; i < n; i++) d[i] = pack(scale(spread(g[i]), a));
}

// d = dim(g) + cv for n pixels. Black radar pixels (most of them) add nothing.
static void span_add(uint16_t *d, const uint16_t *g, const uint16_t *cv, int n, uint32_t a)
{
    for (int i = 0; i < n; i++) {
        const uint32_t cp = cv[i];
        if (!cp) {
            d[i] = a >= DIM_FULL ? g[i] : pack(scale(spread(g[i]), a));
            continue;
        }
        uint32_t gs = spread(g[i]);
        if (a < DIM_FULL) gs = scale(gs, a);
        d[i] = pack(sat_add(gs, spread(cp)));
    }
}

// Where the image lies on the canvas: image pixel (x, y) is canvas pixel (x + ox, y + oy). Both objects get the same layout shifts
// (screen-fit offset, burn-in drift), so this is normally constant; it differs while one of them has not got a shift yet.
static void offset(int32_t *ox, int32_t *oy)
{
    lv_area_t ia, ca;
    lv_obj_get_coords(c.obj, &ia);
    lv_obj_get_coords(c.canvas, &ca);
    *ox = ia.x1 - ca.x1;
    *oy = ia.y1 - ca.y1;
}

// Composes the image area `r` (image pixels, inclusive, inside the image). When the offset to the canvas changed, the whole image
// is composed again and refreshed: what was composed before sits on the old offset.
static void compose(const lv_area_t *r)
{
    if (!c.obj || !c.canvas || !c.gif) return;
    const lv_draw_buf_t *cb = lv_canvas_get_draw_buf(c.canvas);
    if (!cb || !cb->data) return;
    int32_t ox, oy;
    offset(&ox, &oy);
    const lv_area_t all = {0, 0, c.w - 1, c.h - 1};
    const bool moved = c.off_valid && (ox != c.ox || oy != c.oy);
    c.ox = ox;
    c.oy = oy;
    c.off_valid = true;
    if (moved) r = &all;
    const int32_t cw = cb->header.w, ch = cb->header.h;
    const int32_t in_lo = LV_MAX(r->x1, -ox), in_hi = LV_MIN(r->x2, cw - 1 - ox);  // image columns that have a canvas pixel
    const uint32_t a = c.dim;
    for (int32_t y = r->y1; y <= r->y2; y++) {
        uint16_t *d = (uint16_t *)(c.pix + (size_t)y * c.dsc.header.stride);
        const uint16_t *g = (const uint16_t *)(c.gif + (size_t)y * c.gif_stride);
        const int32_t cy = y + oy;
        if (cy < 0 || cy >= ch || in_lo > in_hi) {
            span_dim(d + r->x1, g + r->x1, r->x2 - r->x1 + 1, a);
            continue;
        }
        const uint16_t *cv = (const uint16_t *)(cb->data + (size_t)cy * cb->header.stride);
        if (in_lo > r->x1) span_dim(d + r->x1, g + r->x1, in_lo - r->x1, a);
        span_add(d + in_lo, g + in_lo, cv + in_lo + ox, in_hi - in_lo + 1, a);
        if (in_hi < r->x2) span_dim(d + in_hi + 1, g + in_hi + 1, r->x2 - in_hi, a);
    }
    if (moved) lv_obj_invalidate(c.obj);
}

static void compose_all(void)
{
    const lv_area_t all = {0, 0, c.w - 1, c.h - 1};
    compose(&all);
}

// The image shows exactly while the canvas does: with the canvas hidden (list view) the GIF itself is drawn by LVGL.
static bool sync_hidden(void)
{
    const bool hide = !c.canvas || lv_obj_has_flag(c.canvas, LV_OBJ_FLAG_HIDDEN);
    if (hide != lv_obj_has_flag(c.obj, LV_OBJ_FLAG_HIDDEN)) {
        if (hide) lv_obj_add_flag(c.obj, LV_OBJ_FLAG_HIDDEN);
        else lv_obj_remove_flag(c.obj, LV_OBJ_FLAG_HIDDEN);
    }
    return !hide;
}

// ---------- life cycle ----------
static void deleted_cb(lv_event_t *e)
{
    if (lv_event_get_target(e) != c.obj) return;
    heap_caps_free(c.pix);
    memset(&c, 0, sizeof(c));
}

bool bg_comp_active(void) { return c.obj != NULL; }

bool bg_comp_open(lv_obj_t *parent, lv_obj_t *gif_obj, lv_obj_t *canvas, const lv_image_dsc_t *gif, uint8_t opa)
{
    if (c.obj) return true;
    if (!parent || !gif_obj || !canvas || !gif || !lv_obj_has_class(canvas, &lv_canvas_class)) return false;
    const lv_draw_buf_t *cb = lv_canvas_get_draw_buf(canvas);
    if (!cb || !cb->data || cb->header.cf != LV_COLOR_FORMAT_RGB565 || gif->header.cf != LV_COLOR_FORMAT_RGB565) {
        ESP_LOGW(TAG, "radar canvas or GIF is not RGB565: the canvas blends additively");
        return false;
    }
    memset(&c, 0, sizeof(c));
    c.w = (uint16_t)gif->header.w;
    c.h = (uint16_t)gif->header.h;
    const uint32_t stride = lv_draw_buf_width_to_stride(c.w, LV_COLOR_FORMAT_RGB565);
    const size_t size = (size_t)stride * c.h;
    c.pix = heap_caps_aligned_calloc(64, 1, size, MALLOC_CAP_SPIRAM);
    if (!c.pix) {
        ESP_LOGW(TAG, "no PSRAM for the %ux%u composite: the canvas blends additively", c.w, c.h);
        memset(&c, 0, sizeof(c));
        return false;
    }
    c.dsc.header.magic = LV_IMAGE_HEADER_MAGIC;
    c.dsc.header.cf = LV_COLOR_FORMAT_RGB565;
    c.dsc.header.w = c.w;
    c.dsc.header.h = c.h;
    c.dsc.header.stride = stride;
    c.dsc.data_size = (uint32_t)size;
    c.dsc.data = c.pix;
    c.obj = lv_image_create(parent);
    if (!c.obj) {
        heap_caps_free(c.pix);
        memset(&c, 0, sizeof(c));
        return false;
    }
    lv_obj_remove_flag(c.obj, LV_OBJ_FLAG_CLICKABLE);  // touches go to the radar canvas below
    lv_obj_add_event_cb(c.obj, deleted_cb, LV_EVENT_DELETE, NULL);
    lv_image_set_src(c.obj, &c.dsc);
    lv_obj_set_size(c.obj, c.w, c.h);
    lv_obj_align(c.obj, LV_ALIGN_CENTER, 0, 0);
    lv_obj_set_style_translate_x(c.obj, lv_obj_get_style_translate_x(gif_obj, 0), 0);  // same place as the GIF object
    lv_obj_set_style_translate_y(c.obj, lv_obj_get_style_translate_y(gif_obj, 0), 0);
    lv_obj_move_to_index(c.obj, lv_obj_get_index(canvas) + 1);  // directly above the canvas: cards and labels stay above it
    lv_obj_update_layout(c.obj);                                 // the coordinates are read right away
    c.canvas = canvas;
    c.gif = gif->data;
    c.gif_stride = gif->header.stride;
    c.dim = (opa + 4u) >> 3;
    if (c.dim > DIM_FULL) c.dim = DIM_FULL;
    sync_hidden();
    compose_all();
    ESP_LOGI(TAG, "GIF %ux%u composed with the radar by the CPU (%u KB PSRAM)", c.w, c.h, (unsigned)(size / 1024));
    return true;
}

void bg_comp_close(void)
{
    if (c.obj) lv_obj_delete(c.obj);  // deleted_cb frees the pixels
}

void bg_comp_detach(void)
{
    c.canvas = NULL;
    c.gif = NULL;
}

// ---------- updates ----------
void bg_comp_set_dim(uint8_t opa)
{
    if (!c.obj) return;
    uint32_t a = (opa + 4u) >> 3;
    if (a > DIM_FULL) a = DIM_FULL;
    if (a == c.dim) return;
    c.dim = a;
    compose_all();
    lv_obj_invalidate(c.obj);
}

void bg_comp_gif_changed(const lv_area_t *rect)
{
    if (!c.obj) return;
    lv_area_t r = *rect;  // the GIF frame area is clipped to the GIF already; the image has the same size
    if (r.x1 < 0) r.x1 = 0;
    if (r.y1 < 0) r.y1 = 0;
    if (r.x2 >= c.w) r.x2 = c.w - 1;
    if (r.y2 >= c.h) r.y2 = c.h - 1;
    if (r.x2 >= r.x1 && r.y2 >= r.y1) compose(&r);
}

void bg_comp_canvas_changed(const lv_area_t *rect)
{
    if (!c.obj) return;
    if (!sync_hidden()) return;  // hidden canvas: shown again with a full call
    const int64_t t0 = esp_timer_get_time();
    if (!rect) {
        compose_all();
    } else {
        int32_t ox, oy;
        offset(&ox, &oy);  // the canvas is there: sync_hidden() said so
        lv_area_t r = {rect->x1 - ox, rect->y1 - oy, rect->x2 - ox, rect->y2 - oy};  // canvas pixels -> image pixels
        if (r.x1 < 0) r.x1 = 0;
        if (r.y1 < 0) r.y1 = 0;
        if (r.x2 >= c.w) r.x2 = c.w - 1;
        if (r.y2 >= c.h) r.y2 = c.h - 1;
        if (r.x2 < r.x1 || r.y2 < r.y1) return;  // outside the picture: LVGL draws the canvas there as it is
        compose(&r);
    }
    c.radar_calls++;
    c.radar_us += (uint32_t)(esp_timer_get_time() - t0);
}

void bg_comp_take_radar_stats(uint32_t *calls, uint32_t *us)
{
    *calls = c.radar_calls;
    *us = c.radar_us;
    c.radar_calls = 0;
    c.radar_us = 0;
}
