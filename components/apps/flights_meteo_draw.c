// Content of the radar weather widget. One scale value drives every size.
// The strip: up to METEO_ICON_SLOTS widgets with an icon and a short value (temperature, wind, humidity, ...), chosen from a pool in the config.
// All geometry is computed once per snapshot / config change in wxw_build(); wxw_draw() only paints.
#include <math.h>
#include <stdio.h>
#include <string.h>
#include "esp_log.h"
#include "flights_meteo_priv.h"
#include "ui_theme.h"
#include "weather_icons.h"

#define TAG "radar"

// base metrics at 100 %. Scale v2 (METEO_SCALE_V2): 100 % is what used to be the 150 % maximum, so every px base is the old one x 1.5
// and metrics_make(pct) gives the same picture as the old metrics_make(pct * 1.5).
#define B_ICON 63
#define B_GAP 12             // icon to its text
#define B_DEG_R 9            // degree ring radius
#define B_DEG_RAISE 21       // degree ring center above the text center (it sits at the top of the digits)
#define B_ARROW_R 26         // wind arrow: tip distance from its center
#define B_ARROW_BACK_R 20    // distance of the two base corners
#define B_MAIN_H 84
#define B_MAIN_W 551
#define B_ITEM_GAP 30
#define ARROW_BACK_DEG 140   // angle of the base corners from the tip direction
#define SECONDARY_PCT 75     // icons of the non-temperature strip widgets, per-cent of the temperature icon
#define SCALE_STEP 5         // in v2 units: about 7.5 points of the old scale
#define GLASS_R 233          // radius of the round glass in px
#define EDGE_MARGIN 8        // keep this much between a row end and the glass edge
#define MAX_SPREAD_GAPS 4    // strip widgets spread over the row, but never further apart than this many item gaps
#define RGB_TEXT 0xe8eaed
#define RGB_STALE 0x7d848c   // old data is shown grey
#define STALE_ICON_PCT 55

typedef struct { int max_pct; const lv_font_t *temp, *wind; } font_step_t;
// fonts come in fixed sizes: the widget picks the nearest one for the scale instead of stretching glyphs
static const font_step_t FONT_STEPS[] = {
    {66, UI_FONT_L, UI_FONT_M},   // old threshold 99 / 1.5; the old first step (52 -> 34) lies below METEO_WSIZE_MIN
    {1000, UI_FONT_XL, UI_FONT_L},
};

typedef struct {
    int pct, icon, gap, deg_r, deg_raise, arrow_r, arrow_back_r, main_h, main_w, item_gap;
    const lv_font_t *f_temp, *f_wind;
} metrics_t;

// ---------- strip widgets ----------
typedef enum { SK_WEATHER, SK_ARROW, SK_GLYPH } sw_kind_t;

typedef struct {
    sw_kind_t kind;
    bool big;           // slot 1 with "enlarge first": big font and full icon (set by collect_strip, not by the type)
    bool deg;           // the value is a temperature: ring and unit letter follow the number
    wx_glyph_t glyph;
    meteo_icon_t icon;
    int wind_dir;
    char txt[24];
    int tw, uw, iw, w;  // measured per scale
    lv_point_t arrow[3];
} sw_t;

typedef bool (*sw_build_fn)(sw_t *s, const meteo_data_t *d);

typedef struct {
    lv_layer_t *l;
    const metrics_t *m;
    uint32_t rgb;       // text
    int dim;            // brightness of the accent colors, per-cent
} dctx_t;

static metrics_t s_m;
static sw_t s_sw[METEO_ICON_SLOTS];
static int s_sw_n;
static int s_w, s_h, s_dropped;
static int s_max_fit = METEO_WSIZE_MAX;   // largest scale at which the strip fits, as of the last build (for the layout log)

// ---------- helpers ----------
uint32_t wxw_scale_rgb(uint32_t c, int pct)
{
    uint32_t out = 0;
    for (int sh = 0; sh <= 16; sh += 8) {
        const uint32_t v = ((c >> sh) & 255) * (uint32_t)pct / 100;
        out |= (v > 255 ? 255 : v) << sh;
    }
    return out;
}

void wxw_tri(lv_layer_t *l, const lv_point_t p[3], int ox, int oy, uint32_t rgb)
{
    lv_draw_triangle_dsc_t d;
    lv_draw_triangle_dsc_init(&d);
    for (int i = 0; i < 3; i++) d.p[i] = (lv_point_precise_t){.x = p[i].x + ox, .y = p[i].y + oy};
    d.color = lv_color_hex(rgb);
    lv_draw_triangle(l, &d);
}

static int sc(int base, int pct) { return (base * pct + 50) / 100; }
static int at_least(int v, int lo) { return v < lo ? lo : v; }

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

static int isqrt(int v)
{
    int r = 0;
    while ((r + 1) * (r + 1) <= v) r++;
    return r;
}

// Usable width of a row whose outer edge is d px from the screen center (the glass is round).
static int row_limit(int d)
{
    if (d >= GLASS_R) return 0;
    return 2 * isqrt(GLASS_R * GLASS_R - d * d) - 2 * EDGE_MARGIN;
}

static void metrics_make(metrics_t *m, int pct)
{
    const font_step_t *fs = &FONT_STEPS[0];
    while (pct > fs->max_pct && fs < &FONT_STEPS[sizeof(FONT_STEPS) / sizeof(FONT_STEPS[0]) - 1]) fs++;
    m->pct = pct;
    m->icon = sc(B_ICON, pct);
    m->gap = sc(B_GAP, pct);
    m->deg_r = at_least(sc(B_DEG_R, pct), 2);
    m->deg_raise = sc(B_DEG_RAISE, pct);
    m->arrow_r = sc(B_ARROW_R, pct);
    m->arrow_back_r = sc(B_ARROW_BACK_R, pct);
    m->f_temp = fs->temp;
    m->f_wind = fs->wind;
    m->main_h = at_least(sc(B_MAIN_H, pct), lv_font_get_line_height(fs->temp));
    m->main_w = sc(B_MAIN_W, pct);
    m->item_gap = sc(B_ITEM_GAP, pct);
}

// ---------- strip widget builders (false = no data, the widget is skipped) ----------
static void sw_init(sw_t *s, sw_kind_t kind, bool deg)
{
    memset(s, 0, sizeof(*s));
    s->kind = kind;
    s->deg = deg;
}

static bool sw_temp(sw_t *s, const meteo_data_t *d)
{
    sw_init(s, SK_WEATHER, true);
    s->icon = meteo_code_icon(d->now.code, d->now.is_day != 0);
    meteo_fmt_temp(s->txt, sizeof(s->txt), d->now.temp_c10);
    return true;
}

static bool sw_wind(sw_t *s, const meteo_data_t *d)
{
    sw_init(s, SK_ARROW, false);
    s->wind_dir = d->now.wind_dir < 360 ? d->now.wind_dir : 0;
    meteo_fmt_wind(s->txt, sizeof(s->txt), d->now.wind_kmh10);
    return true;
}

static bool sw_humidity(sw_t *s, const meteo_data_t *d)
{
    sw_init(s, SK_GLYPH, false);
    s->glyph = WX_GLYPH_DROP;
    snprintf(s->txt, sizeof(s->txt), "%u%%", (unsigned)d->now.rh);
    return true;
}

static bool sw_pressure(sw_t *s, const meteo_data_t *d)
{
    sw_init(s, SK_GLYPH, false);
    s->glyph = WX_GLYPH_GAUGE;
    meteo_fmt_press(s->txt, sizeof(s->txt), d->now.press_hpa10);
    return true;
}

static bool sw_rain_chance(sw_t *s, const meteo_data_t *d)
{
    if (d->n_hours == 0) return false;
    sw_init(s, SK_WEATHER, false);
    s->icon = METEO_ICON_RAIN;
    snprintf(s->txt, sizeof(s->txt), "%u%%", (unsigned)d->hour[0].pop);
    return true;
}

static bool sw_feels(sw_t *s, const meteo_data_t *d)
{
    sw_init(s, SK_GLYPH, true);
    s->glyph = WX_GLYPH_THERMO;
    meteo_fmt_temp(s->txt, sizeof(s->txt), d->now.feels_c10);
    return true;
}

static bool sw_uv(sw_t *s, const meteo_data_t *d)
{
    if (d->n_days == 0) return false;
    sw_init(s, SK_GLYPH, false);
    s->glyph = WX_GLYPH_SUN;
    snprintf(s->txt, sizeof(s->txt), "%u", (unsigned)((d->day[0].uv10 + 5) / 10));
    return true;
}

static bool sw_aqi(sw_t *s, const meteo_data_t *d)
{
    if (d->aqi == METEO_AQI_NONE) return false;
    sw_init(s, SK_GLYPH, false);
    s->glyph = WX_GLYPH_AIR;
    snprintf(s->txt, sizeof(s->txt), "%d", (int)d->aqi);
    return true;
}

static bool sw_cloud(sw_t *s, const meteo_data_t *d)
{
    sw_init(s, SK_GLYPH, false);
    s->glyph = WX_GLYPH_CLOUD;
    snprintf(s->txt, sizeof(s->txt), "%u%%", (unsigned)d->now.cloud);
    return true;
}

static const sw_build_fn SW_BUILD[METEO_WI_COUNT] = {
    [METEO_WI_TEMP] = sw_temp, [METEO_WI_WIND] = sw_wind, [METEO_WI_HUMIDITY] = sw_humidity, [METEO_WI_PRESSURE] = sw_pressure,
    [METEO_WI_RAIN_CHANCE] = sw_rain_chance, [METEO_WI_FEELS] = sw_feels, [METEO_WI_UV] = sw_uv, [METEO_WI_AQI] = sw_aqi,
    [METEO_WI_CLOUD] = sw_cloud,
};

// the arrow points where the wind blows to (the wind direction is where it comes from)
static void build_arrow(sw_t *s, const metrics_t *m)
{
    const float to = (float)(s->wind_dir + 180) * (float)M_PI / 180.0f;
    const float back = (float)ARROW_BACK_DEG * (float)M_PI / 180.0f;
    const float ang[3] = {to, to + back, to - back};
    const float rad[3] = {(float)m->arrow_r, (float)m->arrow_back_r, (float)m->arrow_back_r};
    for (int i = 0; i < 3; i++) {
        s->arrow[i].x = (int32_t)lroundf(sinf(ang[i]) * rad[i]);
        s->arrow[i].y = (int32_t)lroundf(-cosf(ang[i]) * rad[i]);
    }
}

static const lv_font_t *sw_font(const sw_t *s, const metrics_t *m) { return s->big ? m->f_temp : m->f_wind; }
static int sw_deg_r(const sw_t *s, const metrics_t *m) { return s->big ? m->deg_r : at_least(m->deg_r * 2 / 3, 2); }
static int sw_icon(const sw_t *s, const metrics_t *m) { return s->big ? m->icon : m->icon * SECONDARY_PCT / 100; }

static void sw_measure(sw_t *s, const metrics_t *m)
{
    const lv_font_t *f = sw_font(s, m);
    s->tw = text_w(s->txt, f);
    s->uw = s->deg ? text_w(meteo_temp_unit(), f) : 0;
    s->iw = s->kind == SK_ARROW ? 2 * m->arrow_r : sw_icon(s, m);
    s->w = s->iw + m->gap + s->tw + (s->deg ? 2 * sw_deg_r(s, m) + 4 + s->uw : 0);
    if (s->kind == SK_ARROW) build_arrow(s, m);
}

static void sw_draw(const dctx_t *c, const sw_t *s, int x, int cy)
{
    const metrics_t *m = c->m;
    const lv_font_t *f = sw_font(s, m);
    const uint8_t dim = (uint8_t)(c->dim < 1 ? 1 : c->dim);
    const int ic = x + s->iw / 2;
    if (s->kind == SK_WEATHER) wx_icon_draw(c->l, s->icon, ic, cy, s->iw, dim);
    else if (s->kind == SK_GLYPH) wx_glyph_draw(c->l, s->glyph, ic, cy, s->iw, dim);
    else wxw_tri(c->l, s->arrow, ic, cy, wxw_scale_rgb(WXW_RGB_WIND, c->dim));
    const int tx = x + s->iw + m->gap;
    draw_label(c->l, s->txt, tx, cy, s->tw, f, c->rgb);
    if (!s->deg) return;
    const int dr = sw_deg_r(s, m);
    const int rx = tx + s->tw + dr + 2;
    wx_degree_draw(c->l, rx, cy - (s->big ? m->deg_raise : m->deg_raise * 2 / 3), dr, lv_color_hex(c->rgb));
    draw_label(c->l, meteo_temp_unit(), rx + dr + 2, cy, s->uw, f, c->rgb);
}

// ---------- layout ----------
static int strip_limit_of(const metrics_t *m) { return row_limit(WXW_DY + m->main_h / 2); }
static int strip_limit(void) { return strip_limit_of(&s_m); }

static bool strip_fits(const sw_t *sw, int n, const metrics_t *m)
{
    int need = 0;
    for (int i = 0; i < n; i++) need += sw[i].w + (i ? m->item_gap : 0);
    return need <= strip_limit_of(m);
}

// Builds the chosen strip widgets that have data (in slot order) into sw; empty slots and missing data are skipped.
// Returns their count; *dropped (when given) counts the skipped ones, which are then logged too.
static int collect_strip(sw_t *sw, const meteo_data_t *d, const meteo_cfg_t *c, int *dropped)
{
    int n = 0;
    for (int i = 0; i < METEO_ICON_SLOTS; i++) {
        const uint8_t id = c->wx_icon[i];
        if (id == METEO_WI_NONE || id >= METEO_WI_COUNT || !SW_BUILD[id]) continue;
        if (SW_BUILD[id](&sw[n], d)) {
            sw[n].big = i == 0 && !(c->widget_flags & METEO_WF_NO_BIG_FIRST);   // tied to slot 1: if it has no data nobody is big
            n++;
        } else if (dropped) {
            (*dropped)++;
            ESP_LOGI(TAG, "weather widget: strip widget %u skipped (no data)", (unsigned)id);
        }
    }
    return n;
}

// Measures the strip at pct and shrinks in SCALE_STEP until it fits the glass (or METEO_WSIZE_MIN); leaves m / sw measured at the result.
static int fit_scale(int pct, sw_t *sw, int n, metrics_t *m)
{
    for (;; pct -= SCALE_STEP) {
        metrics_make(m, pct);
        for (int i = 0; i < n; i++) sw_measure(&sw[i], m);
        if (strip_fits(sw, n, m) || pct - SCALE_STEP < METEO_WSIZE_MIN) return pct;
    }
}

int wxw_max_fit_pct(const meteo_data_t *d, const meteo_cfg_t *c)
{
    sw_t sw[METEO_ICON_SLOTS];   // local copies: the live layout is not touched
    metrics_t m;
    const int n = collect_strip(sw, d, c, NULL);
    return fit_scale(METEO_WSIZE_MAX, sw, n, &m);
}

// The scale that is shown: the asked one, or the largest that fits when the asked one does not. Both come from the same 5 % ladder
// (fit_scale steps down from the top), so a slider at the cap shows eff == max. A smaller scale always fits when a larger one does.
static int effective_pct(int asked, int max_fit) { return asked < max_fit ? asked : max_fit; }

void wxw_fit_report(const meteo_data_t *d, const meteo_cfg_t *c, int *max_fit, int *eff)
{
    *max_fit = wxw_max_fit_pct(d, c);
    *eff = effective_pct(c->widget_size, *max_fit);
}

static const char *wxw_pos_name(int pos)
{
    static const char *const NAMES[METEO_WPOS_COUNT] = {
        [METEO_WPOS_AUTO] = "auto", [METEO_WPOS_UNDER_DATE] = "under clock", [METEO_WPOS_TOP] = "top", [METEO_WPOS_BOTTOM] = "bottom"};
    return pos >= 0 && pos < METEO_WPOS_COUNT ? NAMES[pos] : "?";
}

// Logged only when the outcome differs from the previous build (a new snapshot with the same layout stays silent).
static void log_layout(unsigned asked, int pos, bool big_first)
{
    static int last[8] = {-1};
    const int now[8] = {s_m.pct, (int)asked, s_sw_n, s_dropped, s_w, s_h, pos, big_first};
    if (memcmp(last, now, sizeof(now)) == 0) return;
    memcpy(last, now, sizeof(now));
    ESP_LOGI(TAG, "weather widget layout: scale %d%% (asked %u%%, max fit %d%%), %d strip widget(s), %d skipped, %dx%d px, position %s, enlarge first %s",
             s_m.pct, asked, s_max_fit, s_sw_n, s_dropped, s_w, s_h, wxw_pos_name(pos), big_first ? "on" : "off");
}

// Largest |dy| (above or below the center) at which the strip row (s_w wide, s_h high) still fits the round glass.
int wxw_dy_limit(void)
{
    int d = GLASS_R;
    while (d > 0 && row_limit(d + s_h / 2) < s_w) d--;
    return d;
}

void wxw_build(const meteo_data_t *d, const meteo_cfg_t *c)
{
    s_dropped = 0;
    s_sw_n = collect_strip(s_sw, d, c, &s_dropped);
    s_max_fit = wxw_max_fit_pct(d, c);
    fit_scale(effective_pct(c->widget_size, s_max_fit), s_sw, s_sw_n, &s_m);
    s_w = at_least(s_sw_n ? (s_m.main_w < strip_limit() ? s_m.main_w : strip_limit()) : 0, 1);
    s_h = at_least(s_sw_n ? s_m.main_h : 0, 1);
    log_layout(c->widget_size, c->widget_pos, !(c->widget_flags & METEO_WF_NO_BIG_FIRST));
}

bool wxw_empty(void) { return s_sw_n == 0; }
int wxw_width(void) { return s_w; }
int wxw_height(void) { return s_h; }

// Strip widgets spread over the row; the group is centered and the gaps are capped so two widgets do not drift apart.
static void draw_strip(const dctx_t *c, int cx, int cy)
{
    int sum = 0;
    for (int i = 0; i < s_sw_n; i++) sum += s_sw[i].w;
    const int row_w = s_m.main_w < strip_limit() ? s_m.main_w : strip_limit();
    int gap = s_sw_n > 1 ? (row_w - sum) / (s_sw_n - 1) : 0;
    if (gap > s_m.item_gap * MAX_SPREAD_GAPS) gap = s_m.item_gap * MAX_SPREAD_GAPS;
    if (gap < s_m.item_gap) gap = s_m.item_gap;
    int x = cx - (sum + gap * (s_sw_n - 1)) / 2;
    for (int i = 0; i < s_sw_n; i++) {
        sw_draw(c, &s_sw[i], x, cy);
        x += s_sw[i].w + gap;
    }
}

void wxw_draw(lv_layer_t *l, const lv_area_t *a, bool stale, int pct)
{
    const dctx_t c = {.l = l, .m = &s_m, .rgb = wxw_scale_rgb(stale ? RGB_STALE : RGB_TEXT, pct),
                      .dim = stale ? STALE_ICON_PCT * pct / 100 : pct};
    if (s_sw_n) draw_strip(&c, (a->x1 + a->x2) / 2, (a->y1 + a->y2) / 2);
}
