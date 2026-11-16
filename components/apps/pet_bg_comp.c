#include "pet_bg_comp.h"
#include <string.h>
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"

static const char *TAG = "pet_comp";

#define COMP_ALIGN 64
#define TIME_CHECK_MASK 7       // look at the clock every 8 rows

static inline int floor_div(int a, int b) { return a >= 0 ? a / b : -((-a + b - 1) / b); }

static inline uint16_t pack565(uint32_t r, uint32_t g, uint32_t b) { return (uint16_t)(((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3)); }

// Straight-alpha blend of one source pixel over an RGB565 destination pixel (0 < a < 255).
static inline uint16_t blend565(uint16_t d, lv_color32_t c)
{
    const uint32_t dr = ((d >> 11) << 3) | (d >> 13), dg = (((d >> 5) & 0x3f) << 2) | ((d >> 9) & 3), db = ((d & 0x1f) << 3) | ((d >> 2) & 7);
    const uint32_t a = c.alpha, ia = 255 - a;
    return pack565((c.red * a + dr * ia + 127) / 255, (c.green * a + dg * ia + 127) / 255, (c.blue * a + db * ia + 127) / 255);
}

// Span of one art pixel as `z` screen pixels, clipped to the columns [cx0, cx1) of the pass.
#define ZOOM_SPAN(x0, xs, xe) \
    const int xs = (x0) < cx0 ? cx0 : (x0); \
    const int xe = (x0) + z > cx1 ? cx1 : (x0) + z

// One screen row of one entry, columns [cx0, cx1) only. `ay` is the art row that the screen row falls on.
static void compose_row(uint16_t *dst, const pet_comp_entry_t *e, int ay, int cx0, int cx1)
{
    const lv_image_dsc_t *img = e->img;
    const int w = (int)img->header.w, z = e->zoom;
    int first = floor_div(cx0 - e->ox, z), last = floor_div(cx1 - 1 - e->ox, z);
    if (first < 0) first = 0;
    if (last > w - 1) last = w - 1;
    const uint8_t *row = img->data + (size_t)ay * img->header.stride;
    if (img->header.cf == LV_COLOR_FORMAT_RGB565) {
        const uint16_t *src = (const uint16_t *)row;
        for (int ax = first; ax <= last; ax++) {
            const int x0 = e->ox + ax * z;
            ZOOM_SPAN(x0, xs, xe);
            for (int x = xs; x < xe; x++) dst[x] = src[ax];
        }
        return;
    }
    const lv_color32_t *src = (const lv_color32_t *)row;
    for (int ax = first; ax <= last; ax++) {
        const lv_color32_t c = src[ax];
        if (c.alpha == 0) continue;  // sparse layers: most pixels are skipped without touching the destination
        const int x0 = e->ox + ax * z;
        ZOOM_SPAN(x0, xs, xe);
        if (c.alpha == 255) {
            const uint16_t p = pack565(c.red, c.green, c.blue);
            for (int x = xs; x < xe; x++) dst[x] = p;
        } else {
            for (int x = xs; x < xe; x++) dst[x] = blend565(dst[x], c);
        }
    }
}

static void compose_screen_row(pet_comp_t *c, int y)
{
    uint16_t *dst = c->pix + (size_t)y * (c->dsc.header.stride / sizeof(uint16_t));
    for (int i = 0; i < c->n; i++) {
        const pet_comp_entry_t *e = &c->entry[i];
        const int ly = y - e->oy;
        if (ly < 0 || ly >= (int)e->img->header.h * e->zoom) continue;
        compose_row(dst, e, ly / e->zoom, c->area.x0, c->area.x1);
    }
}

bool pet_comp_init(pet_comp_t *c)
{
    memset(c, 0, sizeof(*c));
    const uint32_t stride = lv_draw_buf_width_to_stride(PET_COMP_SIDE, LV_COLOR_FORMAT_RGB565);
    const size_t size = (size_t)stride * PET_COMP_SIDE;
    c->pix = heap_caps_aligned_calloc(COMP_ALIGN, 1, size, MALLOC_CAP_SPIRAM);
    if (!c->pix) {
        ESP_LOGW(TAG, "no PSRAM for the %u byte background composite (psram_free=%u, largest=%u): per-layer path", (unsigned)size,
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM), (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM));
        return false;
    }
    c->dsc.header.magic = LV_IMAGE_HEADER_MAGIC;
    c->dsc.header.cf = LV_COLOR_FORMAT_RGB565;
    c->dsc.header.w = PET_COMP_SIDE;
    c->dsc.header.h = PET_COMP_SIDE;
    c->dsc.header.stride = stride;
    c->dsc.data_size = (uint32_t)size;
    c->dsc.data = (const uint8_t *)c->pix;
    return true;
}

void pet_comp_begin(pet_comp_t *c, pet_comp_rect_t area)
{
    if (area.x0 < 0) area.x0 = 0;
    if (area.y0 < 0) area.y0 = 0;
    if (area.x1 > PET_COMP_SIDE) area.x1 = PET_COMP_SIDE;
    if (area.y1 > PET_COMP_SIDE) area.y1 = PET_COMP_SIDE;
    if (area.x1 <= area.x0 || area.y1 <= area.y0) area = (pet_comp_rect_t){0, 0, 0, 0};  // nothing to do: the pass finishes at once
    c->area = area;
    c->row = area.y0;
    c->running = true;
}

bool pet_comp_run(pet_comp_t *c, uint32_t budget_us)
{
    if (!c->running) return true;
    const int64_t t0 = esp_timer_get_time();
    while (c->row < c->area.y1) {
        compose_screen_row(c, c->row++);
        if ((c->row & TIME_CHECK_MASK) == 0 && esp_timer_get_time() - t0 >= (int64_t)budget_us) break;
    }
    if (c->row < c->area.y1) return false;
    c->running = false;
    return true;
}
