// Weather on the radar: temperature / wind widget and the wind arrow on the edge ring.
//
// Placement of the widget (one object, two groups: temperature at the left end, wind at the right end):
//   * normally in the lower corners of the glass, W_DY below the screen center: that row is free of the compass letters (S sits
//     on the vertical axis), the vertical ring labels (x >= center + 7), the analog dial indices (they live in the outer 15 % of the
//     radius, the widget corners are about 181 px from the center) and of the top / center clock and its meeting chip;
//   * the bottom digital clock (and the chip above it) occupies that row, so the widget moves to the mirrored upper corners;
//   * the bouncing clock may drift over the widget: it is a moving overlay by design and the widget is small.
#include <math.h>
#include <string.h>
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "meteo.h"
#include "weather_icons.h"
#include "flights_meteo.h"

#define TAG "radar"

#define W_W 226            // object width: both groups stay inside the glass at the corner rows
#define W_H 28
#define W_DY 128           // object center above / below the screen center
#define ICON_SIZE 20
#define GAP 4              // px between the icon / arrow and its text
#define DEG_R 3            // radius of the degree ring
#define DEG_RAISE 7        // degree ring center above the text center (it sits at the top of the digits)
#define ARROW_R 8          // widget wind arrow: tip distance from its center
#define ARROW_BACK_R 6     // distance of the two base corners
#define ARROW_BACK_DEG 140 // angle of the base corners from the tip direction
#define ARROW_W (2 * ARROW_R)
#define RGB_TEXT 0xe8eaed
#define RGB_STALE 0x7d848c // old data is shown grey
#define RGB_WIND 0x5ab4e6
#define STALE_ICON_PCT 55
#define PCT_MAX 200
#define RING_GAP 3         // ring arrow: base distance inside the edge ring
#define RING_LEN 12
#define RING_HALF_W 5
#define RING_STEP_DEG 10   // the wind direction is shown (and keyed) in 10 degree steps
#define RING_STEPS (360 / RING_STEP_DEG)

#define FONT_TEMP (&lv_font_montserrat_20)
#define FONT_WIND (&lv_font_montserrat_14)

typedef struct {
    bool show, stale;
    uint8_t mode;     // METEO_WIDGET_*
    int pct, dy;
    uint32_t gen;
} view_t;

typedef struct {
    meteo_icon_t icon;
    char temp[8], wind[16];
    int temp_w, unit_w, wind_w;     // text widths, measured once per snapshot
    lv_point_t arrow[3];            // wind arrow relative to its center
} texts_t;

static lv_obj_t *s_obj;
static meteo_data_t *s_data;   // snapshot buffer (~1 KB, PSRAM)
static view_t s_v;             // what the object draws now
static texts_t s_t;
static bool s_loaded;          // s_data_gen is valid
static uint32_t s_data_gen;
static bool s_have;            // the snapshot is usable (weather on, data valid)
static int s_ring;             // 0 = no arrow, otherwise direction step + 1

static uint32_t scale_rgb(uint32_t c, int pct)
{
    uint32_t out = 0;
    for (int sh = 0; sh <= 16; sh += 8) {
        const uint32_t v = ((c >> sh) & 255) * (uint32_t)pct / 100;
        out |= (v > 255 ? 255 : v) << sh;
    }
    return out;
}

static int text_w(const char *txt, const lv_font_t *font)
{
    lv_point_t ts;
    lv_text_get_size(&ts, txt, font, 0, 0, LV_COORD_MAX, LV_TEXT_FLAG_NONE);
    return ts.x;
}

static void draw_label(lv_layer_t *l, const char *txt, int x, int cy, int w, const lv_font_t *font, uint32_t rgb)
{
    lv_draw_label_dsc_t d;
    lv_draw_label_dsc_init(&d);
    d.text = txt;
    d.text_local = 1;  // the draw task may run after the next tick changed the buffer
    d.font = font;
    d.color = lv_color_hex(rgb);
    const int h = lv_font_get_line_height(font);
    const lv_area_t a = {x, cy - h / 2, x + w + 2, cy - h / 2 + h};
    lv_draw_label(l, &d, &a);
}

static void tri(lv_layer_t *l, const lv_point_t p[3], int ox, int oy, uint32_t rgb)
{
    lv_draw_triangle_dsc_t d;
    lv_draw_triangle_dsc_init(&d);
    for (int i = 0; i < 3; i++) d.p[i] = (lv_point_precise_t){.x = p[i].x + ox, .y = p[i].y + oy};
    d.color = lv_color_hex(rgb);
    lv_draw_triangle(l, &d);
}

static void draw_temp(lv_layer_t *l, int x0, int cy, uint32_t rgb)
{
    const int pct = s_v.stale ? STALE_ICON_PCT * s_v.pct / 100 : s_v.pct;
    wx_icon_draw(l, s_t.icon, x0 + ICON_SIZE / 2, cy, ICON_SIZE, (uint8_t)(pct < 1 ? 1 : pct));
    const int tx = x0 + ICON_SIZE + GAP;
    draw_label(l, s_t.temp, tx, cy, s_t.temp_w, FONT_TEMP, rgb);
    const int rx = tx + s_t.temp_w + DEG_R + 2;
    wx_degree_draw(l, rx, cy - DEG_RAISE, DEG_R, lv_color_hex(rgb));
    draw_label(l, meteo_temp_unit(), rx + DEG_R + 2, cy, s_t.unit_w, FONT_TEMP, rgb);
}

static void draw_wind(lv_layer_t *l, int x_end, int cy, uint32_t rgb)
{
    const int tx = x_end - s_t.wind_w;
    draw_label(l, s_t.wind, tx, cy, s_t.wind_w, FONT_WIND, rgb);
    tri(l, s_t.arrow, tx - GAP - ARROW_W / 2, cy, scale_rgb(RGB_WIND, s_v.stale ? STALE_ICON_PCT * s_v.pct / 100 : s_v.pct));
}

static void draw_cb(lv_event_t *e)
{
    lv_layer_t *l = lv_event_get_layer(e);
    lv_area_t a;
    lv_obj_get_coords(lv_event_get_target_obj(e), &a);
    const int cy = (a.y1 + a.y2) / 2;
    const uint32_t rgb = scale_rgb(s_v.stale ? RGB_STALE : RGB_TEXT, s_v.pct);
    draw_temp(l, a.x1, cy, rgb);
    if (s_v.mode == METEO_WIDGET_TEMP_WIND) draw_wind(l, a.x2, cy, rgb);
}

// the arrow points where the wind blows to (the wind direction is where it comes from)
static void build_arrow(int from_deg)
{
    const float to = (float)(from_deg + 180) * (float)M_PI / 180.0f;
    const float back = (float)ARROW_BACK_DEG * (float)M_PI / 180.0f;
    const float ang[3] = {to, to + back, to - back};
    const float rad[3] = {ARROW_R, ARROW_BACK_R, ARROW_BACK_R};
    for (int i = 0; i < 3; i++) {
        s_t.arrow[i].x = (int32_t)lroundf(sinf(ang[i]) * rad[i]);
        s_t.arrow[i].y = (int32_t)lroundf(-cosf(ang[i]) * rad[i]);
    }
}

static void build_texts(void)
{
    const meteo_now_t *n = &s_data->now;
    s_t.icon = meteo_code_icon(n->code, n->is_day != 0);
    meteo_fmt_temp(s_t.temp, sizeof(s_t.temp), n->temp_c10);
    meteo_fmt_wind(s_t.wind, sizeof(s_t.wind), n->wind_kmh10);
    s_t.temp_w = text_w(s_t.temp, FONT_TEMP);
    s_t.unit_w = text_w(meteo_temp_unit(), FONT_TEMP);
    s_t.wind_w = text_w(s_t.wind, FONT_WIND);
    build_arrow(n->wind_dir < 360 ? n->wind_dir : 0);
}

// New snapshot or config: meteo_generation() moves on both, so this runs at most every refresh period
static void load_data(const meteo_cfg_t *c)
{
    const uint32_t gen = meteo_generation();
    if (s_loaded && gen == s_data_gen) return;
    s_loaded = true;
    s_data_gen = gen;
    s_have = c->enabled && s_data && meteo_get(s_data) && s_data->valid;
    if (s_have) build_texts();
}

static const char *hide_reason(const meteo_cfg_t *c, bool in_saver, bool hidden)
{
    if (!c->enabled) return "weather off";
    if (c->radar_widget == METEO_WIDGET_OFF) return "widget off";
    if (!s_have) return "no data";
    if (hidden) return "list view or night";
    if (in_saver && !c->radar_widget_saver) return "not in the screensaver";
    return NULL;
}

static bool view_same(const view_t *a, const view_t *b)
{
    return a->show == b->show && a->stale == b->stale && a->mode == b->mode && a->pct == b->pct && a->dy == b->dy && a->gen == b->gen;
}

static void apply_view(const view_t *n, const char *why)
{
    if (view_same(&s_v, n)) return;
    if (s_v.show != n->show || (n->show && s_v.mode != n->mode))
        ESP_LOGI(TAG, "weather widget %s (mode %u%s%s)", n->show ? "shown" : "hidden", (unsigned)n->mode, why ? ", " : "", why ? why : "");
    const bool moved = s_v.dy != n->dy;
    s_v = *n;
    if (moved) lv_obj_align(s_obj, LV_ALIGN_CENTER, 0, n->dy);
    if (n->show) lv_obj_remove_flag(s_obj, LV_OBJ_FLAG_HIDDEN);
    else lv_obj_add_flag(s_obj, LV_OBJ_FLAG_HIDDEN);
    lv_obj_invalidate(s_obj);
}

static bool update_ring(const meteo_cfg_t *c)
{
    const bool on = c->enabled && c->wind_ring && s_have && s_data->now.wind_dir < 360;
    const int r = on ? ((s_data->now.wind_dir + RING_STEP_DEG / 2) / RING_STEP_DEG) % RING_STEPS + 1 : 0;
    if (r == s_ring) return false;
    if ((r != 0) != (s_ring != 0)) {
        const char *why = r ? "wind data available" : !c->enabled ? "weather off" : !c->wind_ring ? "ring option off"
                                                       : !s_have ? "no valid data" : "wind direction unknown";
        ESP_LOGI(TAG, "wind arrow on the ring: %s (%s)", r ? "shown" : "hidden", why);
    } else {
        ESP_LOGD(TAG, "wind arrow on the ring: direction step %d", r - 1);
    }
    s_ring = r;
    return true;
}

bool flights_meteo_tick(bool in_saver, int pct, bool hidden, bool clock_bottom)
{
    if (!s_obj) return false;
    meteo_cfg_t c;
    meteo_cfg_get(&c);
    load_data(&c);
    const char *why = hide_reason(&c, in_saver, hidden);
    const view_t n = {.show = why == NULL, .stale = s_have && meteo_is_stale(s_data), .mode = c.radar_widget,
                      .pct = pct < 1 ? 1 : pct > PCT_MAX ? PCT_MAX : pct, .dy = clock_bottom ? -W_DY : W_DY, .gen = s_data_gen};
    apply_view(&n, why);
    return update_ring(&c);
}

uint32_t flights_meteo_key(void) { return (uint32_t)s_ring; }

void flights_meteo_draw_ring(lv_layer_t *layer, int cx, int cy, int rpx, int pct)
{
    if (!s_ring) return;
    const float a = (float)((s_ring - 1) * RING_STEP_DEG) * (float)M_PI / 180.0f;
    const float ux = sinf(a), uy = -cosf(a);  // from the center to the side the wind comes from
    const float bx = cx + ux * (rpx - RING_GAP), by = cy + uy * (rpx - RING_GAP);
    const float tx = cx + ux * (rpx - RING_GAP - RING_LEN), ty = cy + uy * (rpx - RING_GAP - RING_LEN);
    const lv_point_t p[3] = {{(int32_t)lroundf(tx), (int32_t)lroundf(ty)},
                             {(int32_t)lroundf(bx - uy * RING_HALF_W), (int32_t)lroundf(by + ux * RING_HALF_W)},
                             {(int32_t)lroundf(bx + uy * RING_HALF_W), (int32_t)lroundf(by - ux * RING_HALF_W)}};
    tri(layer, p, 0, 0, scale_rgb(RGB_WIND, pct));  // tip inward: the wind blows toward the center
}

void flights_meteo_create(lv_obj_t *scr)
{
    memset(&s_v, 0, sizeof(s_v));
    memset(&s_t, 0, sizeof(s_t));
    s_loaded = false;
    s_have = false;
    s_ring = 0;
    if (!s_data) {
        s_data = heap_caps_malloc(sizeof(*s_data), MALLOC_CAP_SPIRAM);
        if (!s_data) ESP_LOGW(TAG, "weather widget: no memory for the snapshot, it stays off");
    }
    s_obj = lv_obj_create(scr);
    lv_obj_remove_style_all(s_obj);
    lv_obj_set_size(s_obj, W_W, W_H);
    lv_obj_align(s_obj, LV_ALIGN_CENTER, 0, W_DY);
    lv_obj_remove_flag(s_obj, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);  // never blocks touches on the radar
    lv_obj_add_flag(s_obj, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_event_cb(s_obj, draw_cb, LV_EVENT_DRAW_MAIN, NULL);
}

void flights_meteo_destroy(void)
{
    s_obj = NULL;  // dies with the screen
    s_have = false;
    s_ring = 0;
    heap_caps_free(s_data);
    s_data = NULL;
}
