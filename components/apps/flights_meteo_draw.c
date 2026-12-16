// Content of the radar weather widget. One scale value drives every size. Two parts, both chosen from pools in the config:
//   * the strip: up to METEO_ICON_SLOTS widgets with an icon and a short value (temperature, wind, humidity, ...);
//   * the lines: up to METEO_LINE_SLOTS rows of named text under (or over) the strip (rain bars, sun times, gusts, ...).
// All geometry is computed once per snapshot / config change in wxw_build(); wxw_draw() only paints.
#include <math.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include "esp_log.h"
#include "flights_meteo_priv.h"
#include "i18n.h"
#include "ui_theme.h"
#include "weather_icons.h"

#define TAG "radar"

// base metrics at 100 %
#define B_ICON 42
#define B_GAP 8              // icon to its text
#define B_DEG_R 6            // degree ring radius
#define B_DEG_RAISE 14       // degree ring center above the text center (it sits at the top of the digits)
#define B_ARROW_R 17         // wind arrow: tip distance from its center
#define B_ARROW_BACK_R 13    // distance of the two base corners
#define B_MAIN_H 56
#define B_MAIN_W 367
#define B_LINE_PAD 8         // line row height = font line + this
#define B_ITEM_GAP 20
#define B_BAR_W 7
#define B_BAR_GAP 3
#define B_BAR_MAX 22
#define ARROW_BACK_DEG 140   // angle of the base corners from the tip direction
#define SECONDARY_PCT 75     // icons of the non-temperature strip widgets, per-cent of the temperature icon
#define SCALE_STEP 5
#define GLASS_R 233          // radius of the round glass in px
#define EDGE_MARGIN 8        // keep this much between a row end and the glass edge
#define MAX_SPREAD_GAPS 4    // strip widgets spread over the row, but never further apart than this many item gaps
#define RGB_TEXT 0xe8eaed
#define RGB_STALE 0x7d848c   // old data is shown grey
#define RGB_RAIN 0x4dabf7
#define STALE_ICON_PCT 55
#define RAIN_FULL_MM10 20    // a 15-min step with this much rain draws a full bar
#define RAIN_MIN_BAR_PX 2

typedef struct { int max_pct; const lv_font_t *temp, *wind, *line; } font_step_t;
// fonts come in fixed sizes: the widget picks the nearest one for the scale instead of stretching glyphs
static const font_step_t FONT_STEPS[] = {
    {52, UI_FONT_M, UI_FONT_S, UI_FONT_S},
    {99, UI_FONT_L, UI_FONT_M, UI_FONT_S},
    {1000, UI_FONT_XL, UI_FONT_L, UI_FONT_M},
};

typedef struct {
    int pct, icon, gap, deg_r, deg_raise, arrow_r, arrow_back_r, main_h, main_w, line_h, item_gap, bar_w, bar_gap, bar_max;
    const lv_font_t *f_temp, *f_wind, *f_line;
} metrics_t;

// ---------- strip widgets ----------
typedef enum { SK_WEATHER, SK_ARROW, SK_GLYPH } sw_kind_t;

typedef struct {
    sw_kind_t kind;
    bool big;           // the temperature: big font and icon
    bool deg;           // the value is a temperature: ring and unit letter follow the number
    wx_glyph_t glyph;
    meteo_icon_t icon;
    int wind_dir;
    char txt[24];
    int tw, uw, iw, w;  // measured per scale
    lv_point_t arrow[3];
} sw_t;

typedef bool (*sw_build_fn)(sw_t *s, const meteo_data_t *d);

// ---------- text lines ----------
typedef struct {
    char pre[56], post[24];
    bool bars;
    uint8_t bar[METEO_RAIN15];   // 0..255
    const lv_font_t *font;
    int w;
} line_t;

typedef bool (*line_build_fn)(line_t *ln, const meteo_data_t *d);

typedef struct {
    lv_layer_t *l;
    const metrics_t *m;
    uint32_t rgb;       // text
    int dim;            // brightness of the accent colors, per-cent
} dctx_t;

static metrics_t s_m;
static sw_t s_sw[METEO_ICON_SLOTS];
static int s_sw_n;
static line_t s_ln[METEO_LINE_SLOTS];
static int s_ln_n, s_main_h, s_w, s_h, s_dropped;
// Published once per build for other tasks (the web panel): s_m itself changes while the fit loop runs.
static volatile int s_max_fit = METEO_WSIZE_MAX;   // largest scale at which the strip fits, as of the last build
static volatile int s_eff_pct;                      // scale the last build used, 0 before the first build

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
    m->f_line = fs->line;
    m->main_h = at_least(sc(B_MAIN_H, pct), lv_font_get_line_height(fs->temp));
    m->main_w = sc(B_MAIN_W, pct);
    m->line_h = lv_font_get_line_height(fs->line) + sc(B_LINE_PAD, pct);
    m->item_gap = sc(B_ITEM_GAP, pct);
    m->bar_w = at_least(sc(B_BAR_W, pct), 2);
    m->bar_gap = at_least(sc(B_BAR_GAP, pct), 1);
    m->bar_max = sc(B_BAR_MAX, pct);
}

static void fmt_clock(char *b, size_t n, int64_t t)
{
    struct tm tm;
    const time_t tt = (time_t)t;
    if (t > 0 && localtime_r(&tt, &tm)) snprintf(b, n, "%02d:%02d", tm.tm_hour, tm.tm_min);
    else snprintf(b, n, "--:--");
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
    s->big = true;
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

// ---------- line builders ----------
static int total_rain_mm10(const meteo_data_t *d)
{
    int sum = 0;
    for (int i = 0; i < METEO_RAIN15; i++) sum += d->rain.mm10[i];
    return sum;
}

static bool ln_rain(line_t *ln, const meteo_data_t *d)
{
    snprintf(ln->pre, sizeof(ln->pre), "%s", TR("Rain 2 h", "Deszcz 2 h"));
    ln->bars = true;
    for (int i = 0; i < METEO_RAIN15; i++) {
        const unsigned v = (unsigned)d->rain.mm10[i] * 255 / RAIN_FULL_MM10;
        ln->bar[i] = (uint8_t)(v > 255 ? 255 : v);
    }
    const int t = total_rain_mm10(d);
    if (t == 0) snprintf(ln->post, sizeof(ln->post), "%s", TR("none", "brak"));
    else snprintf(ln->post, sizeof(ln->post), "%d.%d mm", t / 10, t % 10);
    return true;
}

static bool ln_sun(line_t *ln, const meteo_data_t *d)
{
    if (d->n_days == 0) return false;
    char a[8], b[8];
    fmt_clock(a, sizeof(a), d->day[0].sunrise);
    fmt_clock(b, sizeof(b), d->day[0].sunset);
    snprintf(ln->pre, sizeof(ln->pre), "%s %s   %s %s", TR("Sunrise", "Wschód"), a, TR("Sunset", "Zachód"), b);
    return true;
}

static bool ln_feels_gust(line_t *ln, const meteo_data_t *d)
{
    char t[8], g[16];
    meteo_fmt_temp(t, sizeof(t), d->now.feels_c10);
    meteo_fmt_wind(g, sizeof(g), d->now.gust_kmh10);
    snprintf(ln->pre, sizeof(ln->pre), "%s %s%s   %s %s", TR("Feels like", "Odczuwalna"), t, meteo_temp_unit(), TR("Gusts", "Porywy"), g);
    return true;
}

static bool ln_today(line_t *ln, const meteo_data_t *d)
{
    if (d->n_days == 0) return false;
    char hi[8], lo[8];
    meteo_fmt_temp(hi, sizeof(hi), d->day[0].tmax_c10);
    meteo_fmt_temp(lo, sizeof(lo), d->day[0].tmin_c10);
    snprintf(ln->pre, sizeof(ln->pre), "%s %s / %s%s   %s %u%%", TR("Today", "Dziś"), hi, lo, meteo_temp_unit(), TR("rain", "deszcz"),
             (unsigned)d->day[0].pop);
    return true;
}

static bool ln_air(line_t *ln, const meteo_data_t *d)
{
    if (d->aqi == METEO_AQI_NONE) return false;
    snprintf(ln->pre, sizeof(ln->pre), "%s %d   PM2.5 %u", TR("Air quality", "Powietrze"), (int)d->aqi, (unsigned)(d->pm25_10 / 10));
    return true;
}

static bool ln_uv_cloud(line_t *ln, const meteo_data_t *d)
{
    if (d->n_days == 0) return false;
    snprintf(ln->pre, sizeof(ln->pre), "UV %u   %s %u%%", (unsigned)((d->day[0].uv10 + 5) / 10), TR("Cloud cover", "Zachmurzenie"),
             (unsigned)d->now.cloud);
    return true;
}

static bool ln_press_hum(line_t *ln, const meteo_data_t *d)
{
    char p[20];
    meteo_fmt_press(p, sizeof(p), d->now.press_hpa10);
    snprintf(ln->pre, sizeof(ln->pre), "%s %s   %s %u%%", TR("Pressure", "Ciśnienie"), p, TR("Humidity", "Wilgotność"), (unsigned)d->now.rh);
    return true;
}

static const line_build_fn LN_BUILD[METEO_WL_COUNT] = {
    [METEO_WL_RAIN2H] = ln_rain, [METEO_WL_SUN] = ln_sun, [METEO_WL_FEELS_GUST] = ln_feels_gust, [METEO_WL_TODAY] = ln_today,
    [METEO_WL_AIR] = ln_air, [METEO_WL_UV_CLOUD] = ln_uv_cloud, [METEO_WL_PRESS_HUM] = ln_press_hum,
};

static int bars_w(const metrics_t *m) { return METEO_RAIN15 * m->bar_w + (METEO_RAIN15 - 1) * m->bar_gap; }

static int line_w(const line_t *ln, const lv_font_t *f, const metrics_t *m)
{
    int w = text_w(ln->pre, f);
    if (ln->bars) w += m->gap + bars_w(m) + m->gap + text_w(ln->post, f);
    return w;
}

static void line_draw(const dctx_t *c, const line_t *ln, int cx, int cy)
{
    const metrics_t *m = c->m;
    int x = cx - ln->w / 2;
    const int pw = text_w(ln->pre, ln->font);
    draw_label(c->l, ln->pre, x, cy, pw, ln->font, c->rgb);
    if (!ln->bars) return;
    x += pw + m->gap;
    const int base = cy + m->bar_max / 2;
    for (int i = 0; i < METEO_RAIN15; i++) {
        const int scaled = ln->bar[i] * m->bar_max / 255;
        const int h = !ln->bar[i] ? 1 : scaled < RAIN_MIN_BAR_PX ? RAIN_MIN_BAR_PX : scaled;
        lv_draw_rect_dsc_t d;
        lv_draw_rect_dsc_init(&d);
        d.bg_color = lv_color_hex(wxw_scale_rgb(ln->bar[i] ? RGB_RAIN : RGB_STALE, c->dim));
        d.bg_opa = LV_OPA_COVER;
        const int bx = x + i * (m->bar_w + m->bar_gap);
        const lv_area_t a = {bx, base - h, bx + m->bar_w - 1, base};
        lv_draw_rect(c->l, &d, &a);
    }
    x += bars_w(m) + m->gap;
    draw_label(c->l, ln->post, x, cy, text_w(ln->post, ln->font), ln->font, c->rgb);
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

int wxw_effective_pct(void) { return s_eff_pct; }
int wxw_last_max_fit_pct(void) { return s_max_fit; }

// Lines move outward from the strip; the larger font is used when the line fits, else the smaller one, else it is dropped.
static void place_lines(const meteo_data_t *d, const meteo_cfg_t *c)
{
    s_ln_n = 0;
    for (int i = 0; i < METEO_LINE_SLOTS; i++) {
        const uint8_t id = c->wx_line[i];
        if (id == METEO_WL_NONE || id >= METEO_WL_COUNT || !LN_BUILD[id]) continue;
        line_t *ln = &s_ln[s_ln_n];
        memset(ln, 0, sizeof(*ln));
        if (!LN_BUILD[id](ln, d)) {
            s_dropped++;
            ESP_LOGI(TAG, "weather widget: line %u skipped (no data)", (unsigned)id);
            continue;
        }
        const int lim = row_limit(WXW_DY + s_main_h / 2 + (s_ln_n + 1) * s_m.line_h);
        const lv_font_t *fonts[2] = {s_m.f_line, UI_FONT_S};
        for (int k = 0; k < 2 && !ln->font; k++) {
            const int w = line_w(ln, fonts[k], &s_m);
            if (w <= lim) { ln->font = fonts[k]; ln->w = w; }
        }
        if (!ln->font) {
            s_dropped++;
            ESP_LOGI(TAG, "weather widget: line %u dropped (does not fit the glass)", (unsigned)id);
            continue;
        }
        s_ln_n++;
    }
}

// Logged only when the outcome differs from the previous build (a new snapshot with the same layout stays silent).
static void log_layout(unsigned asked)
{
    static int last[7] = {-1};
    const int now[7] = {s_m.pct, (int)asked, s_sw_n, s_ln_n, s_dropped, s_w, s_h};
    if (memcmp(last, now, sizeof(now)) == 0) return;
    memcpy(last, now, sizeof(now));
    ESP_LOGI(TAG, "weather widget layout: scale %d%% (asked %u%%, max fit %d%%), %d strip widget(s), %d line(s), %d skipped, %dx%d px",
             s_m.pct, asked, s_max_fit, s_sw_n, s_ln_n, s_dropped, s_w, s_h);
}

void wxw_build(const meteo_data_t *d, const meteo_cfg_t *c)
{
    s_dropped = 0;
    s_sw_n = collect_strip(s_sw, d, c, &s_dropped);
    s_max_fit = wxw_max_fit_pct(d, c);
    fit_scale(c->widget_size, s_sw, s_sw_n, &s_m);
    s_main_h = s_sw_n ? s_m.main_h : 0;   // no strip widget chosen: the lines start where the strip would be
    place_lines(d, c);
    int w = s_sw_n ? (s_m.main_w < strip_limit() ? s_m.main_w : strip_limit()) : 0;
    for (int i = 0; i < s_ln_n; i++) if (s_ln[i].w > w) w = s_ln[i].w;
    s_w = at_least(w, 1);
    s_h = at_least(s_main_h + s_ln_n * s_m.line_h, 1);
    s_eff_pct = s_m.pct;
    log_layout(c->widget_size);
}

bool wxw_empty(void) { return s_sw_n + s_ln_n == 0; }
int wxw_width(void) { return s_w; }
int wxw_height(void) { return s_h; }
int wxw_extra_height(void) { return s_ln_n * s_m.line_h; }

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

void wxw_draw(lv_layer_t *l, const lv_area_t *a, bool extras_below, bool stale, int pct)
{
    const dctx_t c = {.l = l, .m = &s_m, .rgb = wxw_scale_rgb(stale ? RGB_STALE : RGB_TEXT, pct),
                      .dim = stale ? STALE_ICON_PCT * pct / 100 : pct};
    const int cx = (a->x1 + a->x2) / 2;
    const int main_cy = extras_below ? a->y1 + s_main_h / 2 : a->y2 - s_main_h / 2;
    if (s_sw_n) draw_strip(&c, cx, main_cy);
    for (int r = 0; r < s_ln_n; r++) {
        const int off = s_main_h / 2 + r * s_m.line_h + s_m.line_h / 2;
        line_draw(&c, &s_ln[r], cx, extras_below ? main_cy + off : main_cy - off);
    }
}
