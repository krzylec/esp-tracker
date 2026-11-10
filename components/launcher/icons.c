// Vector launcher icons drawn with LVGL draw primitives (no image assets).
// Every icon is designed on a 56x56 grid and scaled to the given area; it is drawn in one color
// (plus lower-opacity variants of it) on a dark background. Square line ends and corners: the phosphor pixel look of ui_theme.h.
#include <math.h>
#include "launcher.h"

typedef struct {
    lv_layer_t *layer;
    int cx, cy;    // icon center in screen coordinates
    float k;       // pixels per grid unit
    lv_color_t col;
} ic_t;

static int u(const ic_t *c, float v) { return (int)lroundf(v * c->k); }

static void ic_init(ic_t *c, lv_layer_t *layer, const lv_area_t *area, uint32_t color)
{
    c->layer = layer;
    c->cx = (area->x1 + area->x2 + 1) / 2;
    c->cy = (area->y1 + area->y2 + 1) / 2;
    int w = area->x2 - area->x1 + 1, h = area->y2 - area->y1 + 1;
    c->k = (float)(w < h ? w : h) / 56.0f;
    c->col = lv_color_hex(color);
}

// Ring or arc segment around (x, y) in grid units; angles in degrees (0 = 3 o'clock, clockwise).
static void ic_arc(const ic_t *c, float x, float y, float r, float w, int a0, int a1, lv_opa_t opa)
{
    lv_draw_arc_dsc_t d;
    lv_draw_arc_dsc_init(&d);
    d.center.x = c->cx + u(c, x);
    d.center.y = c->cy + u(c, y);
    int rr = u(c, r), ww = u(c, w);
    if (rr < 1) rr = 1;
    if (ww < 1) ww = 1;
    if (ww > rr) ww = rr;
    d.radius = (uint16_t)rr;
    d.width = (uint16_t)ww;
    d.start_angle = a0;
    d.end_angle = a1;
    d.color = c->col;
    d.opa = opa;
    lv_draw_arc(c->layer, &d);
}

static void ic_ring(const ic_t *c, float x, float y, float r, float w, lv_opa_t opa)
{
    ic_arc(c, x, y, r, w, 0, 360, opa);
}

static void ic_dot(const ic_t *c, float x, float y, float r, lv_opa_t opa)
{
    ic_arc(c, x, y, r, r, 0, 360, opa);  // width == radius fills the disc
}

static void ic_line(const ic_t *c, float x1, float y1, float x2, float y2, float w, lv_opa_t opa, bool round)
{
    lv_draw_line_dsc_t d;
    lv_draw_line_dsc_init(&d);
    d.p1.x = c->cx + u(c, x1);
    d.p1.y = c->cy + u(c, y1);
    d.p2.x = c->cx + u(c, x2);
    d.p2.y = c->cy + u(c, y2);
    int ww = u(c, w);
    d.width = ww < 1 ? 1 : ww;
    d.color = c->col;
    d.opa = opa;
    d.round_start = d.round_end = round;
    lv_draw_line(c->layer, &d);
}

// Rounded rectangle from (x1,y1) to (x2,y2) in grid units, filled or outlined.
static void ic_rect(const ic_t *c, float x1, float y1, float x2, float y2, float radius, float border, lv_opa_t opa)
{
    lv_draw_rect_dsc_t d;
    lv_draw_rect_dsc_init(&d);
    d.radius = u(c, radius);
    if (border > 0) {
        d.bg_opa = LV_OPA_TRANSP;
        int bw = u(c, border);
        d.border_width = bw < 1 ? 1 : bw;
        d.border_color = c->col;
        d.border_opa = opa;
    } else {
        d.bg_color = c->col;
        d.bg_opa = opa;
    }
    lv_area_t a = {c->cx + u(c, x1), c->cy + u(c, y1), c->cx + u(c, x2) - 1, c->cy + u(c, y2) - 1};
    lv_draw_rect(c->layer, &d, &a);
}

static void ic_tri(const ic_t *c, float x1, float y1, float x2, float y2, float x3, float y3, lv_opa_t opa)
{
    lv_draw_triangle_dsc_t d;
    lv_draw_triangle_dsc_init(&d);
    d.p[0].x = c->cx + u(c, x1); d.p[0].y = c->cy + u(c, y1);
    d.p[1].x = c->cx + u(c, x2); d.p[1].y = c->cy + u(c, y2);
    d.p[2].x = c->cx + u(c, x3); d.p[2].y = c->cy + u(c, y3);
    d.color = c->col;
    d.opa = opa;
    lv_draw_triangle(c->layer, &d);
}

// Flights: radar scope with range rings, a sweep arm with a fading wedge and an aircraft blip.
void launcher_icon_radar(lv_layer_t *layer, const lv_area_t *area, uint32_t color)
{
    ic_t c;
    ic_init(&c, layer, area, color);
    ic_ring(&c, 0, 0, 26, 2, LV_OPA_COVER);
    ic_ring(&c, 0, 0, 17, 1.2f, LV_OPA_50);
    ic_ring(&c, 0, 0, 8, 1.2f, LV_OPA_50);
    ic_arc(&c, 0, 0, 25, 25, 295, 320, LV_OPA_30);          // sweep wedge (trailing the arm)
    ic_line(&c, 0, 0, 17.6f, -17.6f, 2, LV_OPA_COVER, false); // sweep arm at -45 deg
    ic_dot(&c, 0, 0, 2.2f, LV_OPA_COVER);
    // small aircraft, nose up-left: fuselage + wings + tail
    ic_line(&c, -10, 11, -10, 4, 1.8f, LV_OPA_COVER, false);
    ic_tri(&c, -15, 9, -10, 5, -5, 9, LV_OPA_COVER);
    ic_tri(&c, -12, 12, -10, 10, -8, 12, LV_OPA_COVER);
}

// Calc: calculator body, display and a 3x3 key grid.
void launcher_icon_calc(lv_layer_t *layer, const lv_area_t *area, uint32_t color)
{
    ic_t c;
    ic_init(&c, layer, area, color);
    ic_rect(&c, -19, -25, 19, 25, 0, 2, LV_OPA_COVER);
    ic_rect(&c, -13, -19, 13, -9, 0, 0, LV_OPA_COVER);  // display
    for (int row = 0; row < 3; row++) {
        for (int col = 0; col < 3; col++) {
            float x = -9 + col * 9, y = -1 + row * 9;
            ic_rect(&c, x - 3, y - 3, x + 3, y + 3, 0, 0, col == 2 ? LV_OPA_COVER : LV_OPA_70);
        }
    }
}

// Game: ball rolling inside a ring (tilt), faint crosshair as the level reference.
void launcher_icon_ball(lv_layer_t *layer, const lv_area_t *area, uint32_t color)
{
    ic_t c;
    ic_init(&c, layer, area, color);
    ic_ring(&c, 0, 0, 26, 2, LV_OPA_COVER);
    ic_line(&c, -17, 0, 17, 0, 1, LV_OPA_30, false);
    ic_line(&c, 0, -17, 0, 17, 1, LV_OPA_30, false);
    ic_dot(&c, 7, 6, 9, LV_OPA_COVER);
    ic_dot(&c, 4, 3, 2.2f, LV_OPA_30);  // faint highlight, painted in the icon color at low opacity
}

// GPS: map pin outline with a center dot.
void launcher_icon_pin(lv_layer_t *layer, const lv_area_t *area, uint32_t color)
{
    ic_t c;
    ic_init(&c, layer, area, color);
    ic_ring(&c, 0, -7, 14, 3, LV_OPA_COVER);
    ic_line(&c, -12.2f, 0.5f, 0, 22, 3, LV_OPA_COVER, false);
    ic_line(&c, 12.2f, 0.5f, 0, 22, 3, LV_OPA_COVER, false);
    ic_dot(&c, 0, -7, 4.5f, LV_OPA_COVER);
}

// Info: letter "i" inside a ring.
void launcher_icon_info(lv_layer_t *layer, const lv_area_t *area, uint32_t color)
{
    ic_t c;
    ic_init(&c, layer, area, color);
    ic_ring(&c, 0, 0, 26, 3, LV_OPA_COVER);
    ic_dot(&c, 0, -11, 3.2f, LV_OPA_COVER);
    ic_rect(&c, -3, -4, 3, 14, 0, 0, LV_OPA_COVER);
}

// Settings: three level bars (like sliders).
void launcher_icon_bars(lv_layer_t *layer, const lv_area_t *area, uint32_t color)
{
    ic_t c;
    ic_init(&c, layer, area, color);
    ic_rect(&c, -18, -4, -10, 20, 0, 0, LV_OPA_COVER);
    ic_rect(&c, -4, -20, 4, 20, 0, 0, LV_OPA_COVER);
    ic_rect(&c, 10, -11, 18, 20, 0, 0, LV_OPA_COVER);
}
