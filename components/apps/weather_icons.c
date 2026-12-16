// Weather icons: every shape is a few discs, lines and triangles scaled from one size value, so the same code serves the
// 90 px icon on the Now page, the 28 px rows on the Days page and the 16..24 px radar widget.
#include "weather_icons.h"
#include <math.h>

#define COL_SUN 0xffc83d
#define COL_MOON 0xdfe6ee
#define MOON_R_PC 34       // outer radius of the crescent, per-cent of the icon size
#define MOON_W_PC 14       // stroke width (about 40% of the radius)
#define MOON_START_DEG 30  // LVGL angles: 0 = 3 o'clock, clockwise; the gap 270..30 faces the upper right
#define MOON_END_DEG 270
#define COL_CLOUD 0xc4ccd6
#define COL_CLOUD_DARK 0x8a96a3
#define COL_FOG 0x9aa5b1
#define COL_RAIN 0x4dabf7
#define COL_SNOW 0xeaf4ff
#define COL_BOLT 0xffd43b
#define SUN_RAYS 8
#define TWO_PI 6.2831853f

typedef void (*icon_fn_t)(lv_layer_t *l, int cx, int cy, int s, uint8_t pct);

static lv_color_t dim(uint32_t hex, uint8_t pct)
{
    if (pct > 100) pct = 100;
    return lv_color_make(((hex >> 16) & 0xff) * pct / 100, ((hex >> 8) & 0xff) * pct / 100, (hex & 0xff) * pct / 100);
}

// Fraction of the icon size in per-cent, at least 1 px.
static int pc(int s, int per_cent)
{
    int v = s * per_cent / 100;
    return v < 1 ? 1 : v;
}

static void disc(lv_layer_t *l, int cx, int cy, int r, lv_color_t c)
{
    lv_draw_arc_dsc_t d;
    lv_draw_arc_dsc_init(&d);
    d.center = (lv_point_t){cx, cy};
    d.radius = (uint16_t)r;
    d.width = r;  // width == radius fills the disc
    d.start_angle = 0;
    d.end_angle = 360;
    d.color = c;
    lv_draw_arc(l, &d);
}

static void line(lv_layer_t *l, int x1, int y1, int x2, int y2, int w, lv_color_t c)
{
    lv_draw_line_dsc_t d;
    lv_draw_line_dsc_init(&d);
    d.p1 = (lv_point_precise_t){x1, y1};
    d.p2 = (lv_point_precise_t){x2, y2};
    d.width = w < 1 ? 1 : w;
    d.color = c;
    d.round_start = d.round_end = 1;
    lv_draw_line(l, &d);
}

static void tri(lv_layer_t *l, int x1, int y1, int x2, int y2, int x3, int y3, lv_color_t c)
{
    lv_draw_triangle_dsc_t d;
    lv_draw_triangle_dsc_init(&d);
    d.p[0] = (lv_point_precise_t){x1, y1};
    d.p[1] = (lv_point_precise_t){x2, y2};
    d.p[2] = (lv_point_precise_t){x3, y3};
    d.color = c;
    lv_draw_triangle(l, &d);
}

static void rect(lv_layer_t *l, int x1, int y1, int x2, int y2, lv_color_t c)
{
    lv_draw_rect_dsc_t d;
    lv_draw_rect_dsc_init(&d);
    d.bg_color = c;
    d.bg_opa = LV_OPA_COVER;
    d.border_width = 0;
    lv_area_t a = {x1, y1, x2, y2};
    lv_draw_rect(l, &d, &a);
}

// ---------- parts ----------
static void sun_part(lv_layer_t *l, int cx, int cy, int s, lv_color_t c)
{
    disc(l, cx, cy, pc(s, 22), c);
    const int in = pc(s, 33), out = pc(s, 46), w = pc(s, 9);
    for (int i = 0; i < SUN_RAYS; i++) {
        const float a = TWO_PI * (float)i / SUN_RAYS;
        const float sn = sinf(a), cs = cosf(a);
        line(l, cx + (int)lroundf(sn * (float)in), cy - (int)lroundf(cs * (float)in),
             cx + (int)lroundf(sn * (float)out), cy - (int)lroundf(cs * (float)out), w, c);
    }
}

// Crescent as a thick round-capped arc open to the upper right. It is not cut out with a black disc, so the area around it stays
// transparent (the radar widget draws it over map tiles).
static void moon_part(lv_layer_t *l, int cx, int cy, int s, lv_color_t c)
{
    lv_draw_arc_dsc_t d;
    lv_draw_arc_dsc_init(&d);
    d.center = (lv_point_t){cx, cy};
    d.radius = (uint16_t)pc(s, MOON_R_PC);
    d.width = (uint16_t)pc(s, MOON_W_PC);
    d.start_angle = MOON_START_DEG;
    d.end_angle = MOON_END_DEG;
    d.rounded = 1;
    d.color = c;
    lv_draw_arc(l, &d);
}

// Three discs and a flat base; (cx, cy) is the middle of the body.
static void cloud_part(lv_layer_t *l, int cx, int cy, int s, lv_color_t c)
{
    disc(l, cx - pc(s, 20), cy + pc(s, 5), pc(s, 16), c);
    disc(l, cx - pc(s, 2), cy - pc(s, 7), pc(s, 22), c);
    disc(l, cx + pc(s, 21), cy + pc(s, 4), pc(s, 17), c);
    rect(l, cx - pc(s, 20), cy + pc(s, 5), cx + pc(s, 21), cy + pc(s, 21), c);
}

// Slanted strokes below a cloud whose base is at y = base.
static void drops_part(lv_layer_t *l, int cx, int base, int s, int n, int len_pc, int w_pc, lv_color_t c)
{
    const int step = pc(s, 22), slant = pc(s, 5), len = pc(s, len_pc), w = pc(s, w_pc);
    for (int i = 0; i < n; i++) {
        const int x = cx + (2 * i - (n - 1)) * step / 2;
        line(l, x + slant, base + pc(s, 8), x - slant / 2, base + pc(s, 8) + len, w, c);
    }
}

static void flakes_part(lv_layer_t *l, int cx, int base, int s, lv_color_t c)
{
    const int r = pc(s, 5), step = pc(s, 21);
    for (int i = 0; i < 3; i++) disc(l, cx + (i - 1) * step, base + pc(s, 14), r, c);
    for (int i = 0; i < 2; i++) disc(l, cx + (2 * i - 1) * step / 2, base + pc(s, 29), r, c);
}

// ---------- one function per icon id ----------
static void icon_sun(lv_layer_t *l, int cx, int cy, int s, uint8_t pct) { sun_part(l, cx, cy, s, dim(COL_SUN, pct)); }
static void icon_moon(lv_layer_t *l, int cx, int cy, int s, uint8_t pct) { moon_part(l, cx, cy, s, dim(COL_MOON, pct)); }

static void icon_partly_day(lv_layer_t *l, int cx, int cy, int s, uint8_t pct)
{
    sun_part(l, cx - pc(s, 16), cy - pc(s, 16), pc(s, 62), dim(COL_SUN, pct));
    cloud_part(l, cx + pc(s, 5), cy + pc(s, 10), pc(s, 85), dim(COL_CLOUD, pct));
}

static void icon_partly_night(lv_layer_t *l, int cx, int cy, int s, uint8_t pct)
{
    moon_part(l, cx - pc(s, 16), cy - pc(s, 16), pc(s, 62), dim(COL_MOON, pct));
    cloud_part(l, cx + pc(s, 5), cy + pc(s, 10), pc(s, 85), dim(COL_CLOUD, pct));
}

static void icon_cloud(lv_layer_t *l, int cx, int cy, int s, uint8_t pct) { cloud_part(l, cx, cy, pc(s, 105), dim(COL_CLOUD, pct)); }

static void icon_fog(lv_layer_t *l, int cx, int cy, int s, uint8_t pct)
{
    static const struct { int dy, half; } ROWS[] = {{-24, 38}, {-8, 30}, {8, 38}, {24, 24}};  // per-cent of s
    const lv_color_t c = dim(COL_FOG, pct);
    const int w = s / 10 < 2 ? 2 : s / 10;
    for (size_t i = 0; i < sizeof(ROWS) / sizeof(ROWS[0]); i++)
        line(l, cx - pc(s, ROWS[i].half), cy + s * ROWS[i].dy / 100, cx + pc(s, ROWS[i].half), cy + s * ROWS[i].dy / 100, w, c);
}

static void icon_drizzle(lv_layer_t *l, int cx, int cy, int s, uint8_t pct)
{
    cloud_part(l, cx, cy - pc(s, 14), pc(s, 90), dim(COL_CLOUD, pct));
    drops_part(l, cx, cy + pc(s, 5), s, 3, 14, 5, dim(COL_RAIN, pct));
}

static void icon_rain(lv_layer_t *l, int cx, int cy, int s, uint8_t pct)
{
    cloud_part(l, cx, cy - pc(s, 14), pc(s, 90), dim(COL_CLOUD, pct));
    drops_part(l, cx, cy + pc(s, 5), s, 3, 22, 7, dim(COL_RAIN, pct));
}

static void icon_snow(lv_layer_t *l, int cx, int cy, int s, uint8_t pct)
{
    cloud_part(l, cx, cy - pc(s, 14), pc(s, 90), dim(COL_CLOUD, pct));
    flakes_part(l, cx, cy + pc(s, 5), s, dim(COL_SNOW, pct));
}

static void icon_thunder(lv_layer_t *l, int cx, int cy, int s, uint8_t pct)
{
    const lv_color_t b = dim(COL_BOLT, pct);
    cloud_part(l, cx, cy - pc(s, 14), pc(s, 90), dim(COL_CLOUD_DARK, pct));
    tri(l, cx + pc(s, 4), cy + pc(s, 6), cx - pc(s, 12), cy + pc(s, 28), cx + pc(s, 4), cy + pc(s, 28), b);
    tri(l, cx - pc(s, 4), cy + pc(s, 24), cx + pc(s, 12), cy + pc(s, 24), cx - pc(s, 6), cy + pc(s, 46), b);
}

static const icon_fn_t ICONS[METEO_ICON_COUNT] = {
    [METEO_ICON_SUN] = icon_sun,
    [METEO_ICON_MOON] = icon_moon,
    [METEO_ICON_PARTLY_DAY] = icon_partly_day,
    [METEO_ICON_PARTLY_NIGHT] = icon_partly_night,
    [METEO_ICON_CLOUD] = icon_cloud,
    [METEO_ICON_FOG] = icon_fog,
    [METEO_ICON_DRIZZLE] = icon_drizzle,
    [METEO_ICON_RAIN] = icon_rain,
    [METEO_ICON_SNOW] = icon_snow,
    [METEO_ICON_THUNDER] = icon_thunder,
};

void wx_icon_draw(lv_layer_t *l, meteo_icon_t icon, int cx, int cy, int size, uint8_t pct)
{
    if (!l || (unsigned)icon >= METEO_ICON_COUNT || size < 8) return;
    ICONS[icon](l, cx, cy, size, pct);
}

// ---------- glyphs of the radar strip ----------
#define COL_THERMO 0xff7a6b
#define COL_GAUGE 0xb8c4d0
#define COL_AIR 0x69db7c

static void arc_ring(lv_layer_t *l, int cx, int cy, int r, int w, int a0, int a1, bool round, lv_color_t c)
{
    lv_draw_arc_dsc_t d;
    lv_draw_arc_dsc_init(&d);
    d.center = (lv_point_t){cx, cy};
    d.radius = (uint16_t)r;
    d.width = (uint16_t)w;
    d.start_angle = (lv_value_precise_t)a0;
    d.end_angle = (lv_value_precise_t)a1;
    d.rounded = round ? 1 : 0;
    d.color = c;
    lv_draw_arc(l, &d);
}

static void glyph_drop(lv_layer_t *l, int cx, int cy, int s, uint8_t pct)
{
    const lv_color_t c = dim(COL_RAIN, pct);
    disc(l, cx, cy + pc(s, 12), pc(s, 24), c);
    tri(l, cx, cy - pc(s, 42), cx - pc(s, 21), cy + pc(s, 4), cx + pc(s, 21), cy + pc(s, 4), c);
}

static void glyph_gauge(lv_layer_t *l, int cx, int cy, int s, uint8_t pct)
{
    const lv_color_t c = dim(COL_GAUGE, pct);
    arc_ring(l, cx, cy, pc(s, 44), pc(s, 11), 135, 45, true, c);  // open at the bottom
    line(l, cx, cy, cx + pc(s, 20), cy - pc(s, 24), pc(s, 10), dim(COL_SUN, pct));
    disc(l, cx, cy, pc(s, 8), c);
}

static void glyph_thermo(lv_layer_t *l, int cx, int cy, int s, uint8_t pct)
{
    const lv_color_t c = dim(COL_THERMO, pct);
    line(l, cx, cy - pc(s, 34), cx, cy + pc(s, 12), pc(s, 17), c);
    disc(l, cx, cy + pc(s, 26), pc(s, 21), c);
}

static void glyph_air(lv_layer_t *l, int cx, int cy, int s, uint8_t pct)
{
    const lv_color_t c = dim(COL_AIR, pct);
    arc_ring(l, cx, cy, pc(s, 42), pc(s, 11), 0, 360, false, c);
    disc(l, cx, cy, pc(s, 15), c);
}

static void glyph_sun(lv_layer_t *l, int cx, int cy, int s, uint8_t pct) { sun_part(l, cx, cy, s, dim(COL_SUN, pct)); }
static void glyph_cloud(lv_layer_t *l, int cx, int cy, int s, uint8_t pct) { cloud_part(l, cx, cy, pc(s, 105), dim(COL_CLOUD, pct)); }

static const icon_fn_t GLYPHS[WX_GLYPH_COUNT] = {
    [WX_GLYPH_DROP] = glyph_drop, [WX_GLYPH_GAUGE] = glyph_gauge, [WX_GLYPH_THERMO] = glyph_thermo,
    [WX_GLYPH_SUN] = glyph_sun, [WX_GLYPH_AIR] = glyph_air, [WX_GLYPH_CLOUD] = glyph_cloud,
};

void wx_glyph_draw(lv_layer_t *l, wx_glyph_t g, int cx, int cy, int size, uint8_t pct)
{
    if (!l || (unsigned)g >= WX_GLYPH_COUNT || size < 8) return;
    GLYPHS[g](l, cx, cy, size, pct);
}

void wx_degree_draw(lv_layer_t *l, int x, int y, int r, lv_color_t c)
{
    if (!l || r < 2) return;
    lv_draw_arc_dsc_t d;
    lv_draw_arc_dsc_init(&d);
    d.center = (lv_point_t){x, y};
    d.radius = (uint16_t)r;
    d.width = r / 3 < 2 ? 2 : r / 3;
    d.start_angle = 0;
    d.end_angle = 360;
    d.color = c;
    lv_draw_arc(l, &d);
}

void wx_tile_icon_draw(lv_layer_t *l, const lv_area_t *area, uint32_t color)
{
    const int cx = (area->x1 + area->x2) / 2, cy = (area->y1 + area->y2) / 2, s = area->x2 - area->x1;
    const lv_color_t c = lv_color_hex(color);
    sun_part(l, cx - pc(s, 12), cy - pc(s, 14), pc(s, 80), c);
    cloud_part(l, cx + pc(s, 4), cy + pc(s, 10), pc(s, 82), lv_color_black());  // gap so the cloud reads against the sun
    cloud_part(l, cx + pc(s, 4), cy + pc(s, 10), pc(s, 72), c);
}
