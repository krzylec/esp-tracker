#include "pet_props.h"
#include <math.h>
#include <string.h>
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "pet_sprites.h"

static const char *TAG = "pet_props";

#define RUG_X 118                   // flattened round rug, centred under the pet's home position
#define RUG_Y 296
#define RUG_W 230
#define RUG_H 60
#define RUG_BORDER 4
#define RUG_FILL 0x5a3a3e
#define RUG_EDGE 0x7a5058

#define GLOW_R 85                   // lamp glow radius in screen px
#define GLOW_ZOOM 2                 // drawn at half resolution: the falloff is smooth, a quarter of the memory
#define GLOW_SIDE (GLOW_R * 2 / GLOW_ZOOM)
#define GLOW_COLOR 0xffc880
#define GLOW_PEAK_OPA 80            // strongest alpha at the lamp; smoothstep falloff to 0 at the rim (the old flat disc was 40)

#define WIN_W 100
#define WIN_H 72
#define WIN_RADIUS 14
#define WIN_FRAME 0x6b4a36
#define SKY_DAY 0x5e7a8c
#define SKY_NIGHT 0x141028
#define SUN_COLOR 0xf8d98a
#define MOON_COLOR 0xf5e6b0
// Discs in window pixels (centre x, centre y, radius): the moon is a disc with a sky-coloured disc over it.
#define SUN_CX 73
#define SUN_CY 25
#define SUN_R 13
#define MOON_CX 70
#define MOON_CY 26
#define MOON_R 14
#define MASK_CX 78
#define MASK_CY 20
#define MASK_R 12

#define PLANT_X 92
#define PLANT_Y 296
#define ICON_ZOOM 4                 // 16 px icons shown at 64 px
#define BYTES_PER_PX 4

static lv_image_dsc_t s_rug, s_glow, s_win;
static bool s_ready;

static float clamp01(float v) { return v < 0.f ? 0.f : (v > 1.f ? 1.f : v); }

static lv_color32_t rgba(uint32_t hex, float cover)
{
    return (lv_color32_t){.blue = hex & 0xff, .green = (hex >> 8) & 0xff, .red = (hex >> 16) & 0xff, .alpha = (uint8_t)(clamp01(cover) * 255.f + 0.5f)};
}

static uint8_t mix8(uint8_t a, uint8_t b, float t) { return (uint8_t)(a + (b - a) * t + 0.5f); }

static lv_color32_t mix_rgb(uint32_t from, uint32_t to, float t, float cover)
{
    const lv_color32_t a = rgba(from, 1.f), b = rgba(to, 1.f);
    lv_color32_t c = {.blue = mix8(a.blue, b.blue, t), .green = mix8(a.green, b.green, t), .red = mix8(a.red, b.red, t)};
    c.alpha = rgba(0, cover).alpha;
    return c;
}

static lv_color32_t *pix(lv_image_dsc_t *d, int x, int y) { return (lv_color32_t *)(d->data + (size_t)y * d->header.stride) + x; }

static void free_img(lv_image_dsc_t *d)
{
    heap_caps_free((void *)d->data);
    memset(d, 0, sizeof(*d));
}

static bool alloc_img(lv_image_dsc_t *d, int w, int h)
{
    const size_t bytes = (size_t)w * h * BYTES_PER_PX;
    void *p = heap_caps_calloc(1, bytes, MALLOC_CAP_SPIRAM);
    if (!p) return false;
    d->header.magic = LV_IMAGE_HEADER_MAGIC;
    d->header.cf = LV_COLOR_FORMAT_ARGB8888;
    d->header.w = (uint32_t)w;
    d->header.h = (uint32_t)h;
    d->header.stride = (uint32_t)w * BYTES_PER_PX;
    d->data_size = (uint32_t)bytes;
    d->data = p;
    return true;
}

// Stadium (a rounded rectangle whose radius is half its height) with a border, anti-aliased by the distance to its core segment.
static void render_rug(void)
{
    const float r = RUG_H / 2.f;
    for (int y = 0; y < RUG_H; y++) {
        for (int x = 0; x < RUG_W; x++) {
            const float px = x + 0.5f, py = y + 0.5f;
            const float cx = px < r ? r : (px > RUG_W - r ? RUG_W - r : px);
            const float d = hypotf(px - cx, py - r);
            *pix(&s_rug, x, y) = mix_rgb(RUG_FILL, RUG_EDGE, clamp01(d - (r - RUG_BORDER) + 0.5f), r - d + 0.5f);
        }
    }
}

// Same colour everywhere, alpha falls off from the lamp to the rim.
static void render_glow(void)
{
    for (int y = 0; y < GLOW_SIDE; y++) {
        for (int x = 0; x < GLOW_SIDE; x++) {
            const float dx = (x + 0.5f) * GLOW_ZOOM - GLOW_R, dy = (y + 0.5f) * GLOW_ZOOM - GLOW_R;
            const float s = clamp01(1.f - hypotf(dx, dy) / GLOW_R);
            *pix(&s_glow, x, y) = rgba(GLOW_COLOR, GLOW_PEAK_OPA / 255.f * s * s * (3.f - 2.f * s));
        }
    }
}

// Paints an anti-aliased disc over the (opaque) window pixels, keeping their alpha.
static void paint_disc(float cx, float cy, float r, uint32_t color)
{
    const lv_color32_t c = rgba(color, 1.f);
    for (int y = (int)(cy - r) - 1; y <= (int)(cy + r) + 1; y++) {
        for (int x = (int)(cx - r) - 1; x <= (int)(cx + r) + 1; x++) {
            if (x < 0 || y < 0 || x >= WIN_W || y >= WIN_H) continue;
            const float t = clamp01(r - hypotf(x + 0.5f - cx, y + 0.5f - cy) + 0.5f);
            lv_color32_t *p = pix(&s_win, x, y);
            p->blue = mix8(p->blue, c.blue, t);
            p->green = mix8(p->green, c.green, t);
            p->red = mix8(p->red, c.red, t);
        }
    }
}

void pet_props_render_window(bool night)
{
    if (!s_ready) return;
    const uint32_t sky = night ? SKY_NIGHT : SKY_DAY;
    const float hx = WIN_W / 2.f, hy = WIN_H / 2.f;
    for (int y = 0; y < WIN_H; y++) {
        for (int x = 0; x < WIN_W; x++) {
            // Signed distance to the rounded rectangle: negative inside.
            const float qx = fabsf(x + 0.5f - hx) - (hx - WIN_RADIUS), qy = fabsf(y + 0.5f - hy) - (hy - WIN_RADIUS);
            const float d = hypotf(fmaxf(qx, 0.f), fmaxf(qy, 0.f)) + fminf(fmaxf(qx, qy), 0.f) - WIN_RADIUS;
            *pix(&s_win, x, y) = mix_rgb(WIN_FRAME, sky, clamp01(-d - PET_ROOM_WIN_BORDER + 0.5f), 0.5f - d);
        }
    }
    if (night) {
        paint_disc(MOON_CX, MOON_CY, MOON_R, MOON_COLOR);
        paint_disc(MASK_CX, MASK_CY, MASK_R, sky);
    } else {
        paint_disc(SUN_CX, SUN_CY, SUN_R, SUN_COLOR);
    }
}

bool pet_props_init(void)
{
    if (s_ready) return true;
    if (!alloc_img(&s_rug, RUG_W, RUG_H) || !alloc_img(&s_glow, GLOW_SIDE, GLOW_SIDE) || !alloc_img(&s_win, WIN_W, WIN_H)) {
        ESP_LOGW(TAG, "no PSRAM for the room props (psram_free=%u, largest=%u): room without props",
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM), (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM));
        free_img(&s_rug);
        free_img(&s_glow);
        free_img(&s_win);
        return false;
    }
    render_rug();
    render_glow();
    s_ready = true;
    ESP_LOGI(TAG, "room props baked: %u bytes PSRAM", (unsigned)(s_rug.data_size + s_glow.data_size + s_win.data_size));
    return true;
}

static void add(pet_comp_entry_t *out, int *n, const lv_image_dsc_t *img, int ox, int oy, int zoom)
{
    if (img) out[(*n)++] = (pet_comp_entry_t){img, ox, oy, zoom};
}

int pet_props_fill(pet_comp_entry_t *out, bool lamp, bool window)
{
    if (!s_ready) return 0;
    const int half = PET_ICON_PX * ICON_ZOOM / 2;
    int n = 0;
    if (lamp) add(out, &n, &s_glow, PET_ROOM_LAMP_X - GLOW_R, PET_ROOM_LAMP_Y - GLOW_R, GLOW_ZOOM);
    if (window) add(out, &n, &s_win, PET_ROOM_WIN_X, PET_ROOM_WIN_Y, 1);
    add(out, &n, &s_rug, RUG_X, RUG_Y, 1);
    add(out, &n, pet_icon_img(PET_I_PLANT), PLANT_X - half, PLANT_Y - half, ICON_ZOOM);
    add(out, &n, pet_icon_img(lamp ? PET_I_LAMP_ON : PET_I_LAMP_OFF), PET_ROOM_LAMP_X - half, PET_ROOM_LAMP_Y - half, ICON_ZOOM);
    return n;
}

pet_comp_rect_t pet_props_lamp_rect(void)
{
    return (pet_comp_rect_t){PET_ROOM_LAMP_X - GLOW_R, PET_ROOM_LAMP_Y - GLOW_R, PET_ROOM_LAMP_X + GLOW_R, PET_ROOM_LAMP_Y + GLOW_R};
}
