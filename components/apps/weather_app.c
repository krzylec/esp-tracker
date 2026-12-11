// Weather app with four pages (swipe left / right): Now, Hours, Days, Rain + air. Data comes from components/meteo; the pages are
// drawn from one static snapshot in LV_EVENT_DRAW_MAIN callbacks and invalidated only when the data generation or the minute changes.
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "apps_internal.h"
#include "meteo.h"
#include "weather_icons.h"

#define ACCENT 0x4dd0ff
#define MUTED 0x8b929c
#define GREY 0x6b7280
#define WARM 0xffb066
#define COOL 0x7fb8ff
#define RAIN_BLUE 0x4dabf7
#define GOOD_GREEN 0x3ddc84
#define TICK_MS 500
#define REFRESH_TIMEOUT_MS 15000  // "Refreshing..." ends even when the download fails and the generation never moves
#define SCR_CX 233
#define STALE_ICON_PCT 55
#define HOUR_S 3600
#define RAIN_STEP_S 900  // the rain forecast steps in 15 minutes

static const char *const TAG = "weather_app";

// page 1 rows (centers, px from the top of the 466 px screen)
#define NOW_DESC_Y 52
#define NOW_ICON_Y 118
#define NOW_ICON_SIZE 84
#define NOW_TEMP_Y 205
#define NOW_FEELS_Y 256
#define NOW_WIND_Y 290
#define NOW_RH_Y 322
#define NOW_SUN_Y 354
#define NOW_AGE_Y 384
#define TEMP_LABEL_W 160
#define TEMP_SCALE 384  // 1.5x
#define ARROW_R 9
#define TEXT_GAP 8

// page 2 chart
#define CH_X0 58
#define CH_X1 408
#define CH_T_TOP 140
#define CH_T_BOT 300
#define CH_BASE 322
#define CH_BAR_MAX 48
#define CH_MIN_SPAN10 10  // keep at least 1 degree of range so a flat day does not stretch noise

// page 3 rows
#define DAY_Y0 90
#define DAY_PITCH 42

// page 4
#define RAIN_BASE_Y 170
#define RAIN_BAR_MAX 70
#define RAIN_BAR_W 28
#define RAIN_BAR_GAP 6
#define RAIN_MIN_SCALE_MM10 10  // 1.0 mm per 15 min at least, so drizzle does not look like a downpour
#define AQI_BAR_X 113
#define AQI_SEG_W 40
#define AQI_BAR_Y 325

enum { PG_NOW, PG_HOURS, PG_DAYS, PG_AIR, PG_N };

static lv_obj_t *s_pg[PG_N], *s_canvas[PG_N], *s_temp;
static lv_obj_t *s_dots, *s_dot[PG_N];
static int s_page;
static lv_timer_t *s_timer;

static meteo_data_t *s_d;  // ~1 KB snapshot in PSRAM while the app is open; NULL = allocation failed or app closed
static uint32_t s_gen;
static int64_t s_minute;
static bool s_dirty;
static char s_reason[64];
static bool s_refreshing;
static uint32_t s_refresh_gen, s_refresh_t0;

// European AQI bands: upper bound (inclusive) of the band, colour, name
static const struct { int16_t max; uint32_t col; const char *name[LANG_COUNT]; } AQI_BANDS[] = {
    {20, 0x50f0e6, I18N_PAIR("Good", "Bardzo dobra")}, {40, 0x50ccaa, I18N_PAIR("Fair", "Dobra")},
    {60, 0xf0e641, I18N_PAIR("Moderate", "Umiarkowana")}, {80, 0xff5050, I18N_PAIR("Poor", "Zła")},
    {100, 0x960032, I18N_PAIR("Very poor", "Bardzo zła")}, {INT16_MAX, 0x7d2181, I18N_PAIR("Extremely poor", "Skrajnie zła")},
};
#define AQI_BANDS_N ((int)(sizeof(AQI_BANDS) / sizeof(AQI_BANDS[0])))

// ---------- helpers ----------
static void set_vis(lv_obj_t *o, bool v)
{
    if (v) lv_obj_remove_flag(o, LV_OBJ_FLAG_HIDDEN); else lv_obj_add_flag(o, LV_OBJ_FLAG_HIDDEN);
}

static void set_text(lv_obj_t *l, const char *t)
{
    if (strcmp(lv_label_get_text(l), t)) lv_label_set_text(l, t);
}

static lv_obj_t *mk_page(lv_obj_t *scr)
{
    lv_obj_t *p = lv_obj_create(scr);  // transparent full-screen container (the launcher shifts it as a whole for screen fit / drift)
    lv_obj_set_size(p, 466, 466);
    lv_obj_set_pos(p, 0, 0);
    lv_obj_set_style_bg_opa(p, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(p, 0, 0);
    lv_obj_set_style_pad_all(p, 0, 0);
    lv_obj_remove_flag(p, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_remove_flag(p, LV_OBJ_FLAG_CLICKABLE);
    return p;
}

// Text in the box x1..x2 whose vertical center is cy.
static void txt(lv_layer_t *l, const char *s, int x1, int x2, int cy, const lv_font_t *f, uint32_t col, lv_text_align_t al)
{
    lv_draw_label_dsc_t d;
    lv_draw_label_dsc_init(&d);
    d.text = s;
    d.text_local = 1;  // the draw task outlives the caller's stack buffer
    d.font = f;
    d.color = lv_color_hex(col);
    d.align = al;
    const int top = cy - (int)lv_font_get_line_height(f) / 2;
    lv_area_t a = {x1, top, x2, top + (int)lv_font_get_line_height(f)};
    lv_draw_label(l, &d, &a);
}

static void txt_c(lv_layer_t *l, const char *s, int cy, const lv_font_t *f, uint32_t col)
{
    txt(l, s, SCR_CX - 180, SCR_CX + 180, cy, f, col, LV_TEXT_ALIGN_CENTER);
}

static int text_w(const char *s, const lv_font_t *f)
{
    lv_point_t ts;
    lv_text_get_size(&ts, s, f, 0, 0, LV_COORD_MAX, LV_TEXT_FLAG_NONE);
    return ts.x;
}

static void fill_rect(lv_layer_t *l, int x1, int y1, int x2, int y2, uint32_t col, lv_opa_t opa, int radius)
{
    lv_draw_rect_dsc_t d;
    lv_draw_rect_dsc_init(&d);
    d.bg_color = lv_color_hex(col);
    d.bg_opa = opa;
    d.radius = radius;
    d.border_width = 0;
    lv_area_t a = {x1, y1, x2, y2};
    lv_draw_rect(l, &d, &a);
}

static void seg(lv_layer_t *l, int x1, int y1, int x2, int y2, int w, uint32_t col)
{
    lv_draw_line_dsc_t d;
    lv_draw_line_dsc_init(&d);
    d.p1 = (lv_point_precise_t){x1, y1};
    d.p2 = (lv_point_precise_t){x2, y2};
    d.width = w;
    d.color = lv_color_hex(col);
    d.round_start = d.round_end = 1;
    lv_draw_line(l, &d);
}

static void fill_tri(lv_layer_t *l, lv_point_precise_t a, lv_point_precise_t b, lv_point_precise_t c, uint32_t col)
{
    lv_draw_triangle_dsc_t d;
    lv_draw_triangle_dsc_init(&d);
    d.p[0] = a; d.p[1] = b; d.p[2] = c;
    d.color = lv_color_hex(col);
    lv_draw_triangle(l, &d);
}

static void fmt_hm(char *buf, size_t n, int64_t t)
{
    time_t tt = (time_t)t;
    struct tm tm;
    if (t <= 0 || !localtime_r(&tt, &tm)) { snprintf(buf, n, "--:--"); return; }
    snprintf(buf, n, "%02d:%02d", tm.tm_hour, tm.tm_min);
}

// Arrow centered at (cx, cy) pointing `to_deg` clockwise from the top.
static void arrow(lv_layer_t *l, int cx, int cy, int r, int to_deg, uint32_t col)
{
    const float a = (float)to_deg * 0.01745329252f;
    const float dx = sinf(a), dy = -cosf(a), px = -dy, py = dx;  // direction and its perpendicular
    const lv_point_precise_t tip = {cx + (int)lroundf(dx * (float)r), cy + (int)lroundf(dy * (float)r)};
    const float hx = (float)tip.x - dx * (float)r * 0.9f, hy = (float)tip.y - dy * (float)r * 0.9f;
    seg(l, cx - (int)lroundf(dx * (float)r), cy - (int)lroundf(dy * (float)r), (int)lroundf(hx), (int)lroundf(hy), 3, col);
    fill_tri(l, tip, (lv_point_precise_t){(int)lroundf(hx + px * (float)r * 0.55f), (int)lroundf(hy + py * (float)r * 0.55f)},
             (lv_point_precise_t){(int)lroundf(hx - px * (float)r * 0.55f), (int)lroundf(hy - py * (float)r * 0.55f)}, col);
}

// Index of today's entry (same local date as now); *is_today = false when the data no longer contains today, then the first
// future day is returned. n when nothing is left.
static int today_index(int n, int64_t now, bool *is_today)
{
    time_t tn = (time_t)now;
    struct tm a;
    *is_today = false;
    if (localtime_r(&tn, &a)) {
        for (int i = 0; i < n; i++) {
            time_t td = (time_t)s_d->day[i].day;
            struct tm b;
            if (localtime_r(&td, &b) && b.tm_year == a.tm_year && b.tm_yday == a.tm_yday) { *is_today = true; return i; }
        }
    }
    for (int i = 0; i < n; i++) if (s_d->day[i].day > now) return i;
    return n;
}

// ---------- page 1: Now ----------
static void age_text(char *buf, size_t n)
{
    int64_t age = (int64_t)time(NULL) - s_d->fetched;
    if (age < 0) age = 0;
    const int min = (int)(age / 60);
    char when[32];
    if (min < 1) snprintf(when, sizeof(when), "%s", TR("just now", "przed chwilą"));
    else if (min < 120) snprintf(when, sizeof(when), TR("%d min ago", "%d min temu"), min);
    else snprintf(when, sizeof(when), TR("%d h ago", "%d godz. temu"), min / 60);
    snprintf(buf, n, TR("%supdated %s", "%saktualizacja %s"), meteo_is_stale(s_d) ? TR("Old data: ", "Stare dane, ") : "", when);
}

static void draw_now_wind(lv_layer_t *l, const meteo_now_t *n, bool stale)
{
    char w[24], g[24], row[64];
    meteo_fmt_wind(w, sizeof(w), n->wind_kmh10);
    meteo_fmt_wind(g, sizeof(g), n->gust_kmh10);
    if (n->gust_kmh10 > n->wind_kmh10) snprintf(row, sizeof(row), TR("%s  gust %s", "%s  porywy %s"), w, g);
    else snprintf(row, sizeof(row), "%s", w);
    const int tw = text_w(row, UI_FONT_M);
    const int x0 = SCR_CX - (2 * ARROW_R + TEXT_GAP + tw) / 2;
    const uint32_t col = stale ? GREY : 0xffffff;
    arrow(l, x0 + ARROW_R, NOW_WIND_Y, ARROW_R, ((int)n->wind_dir + 180) % 360, stale ? GREY : ACCENT);  // pointing where it blows to
    txt(l, row, x0 + 2 * ARROW_R + TEXT_GAP, SCR_CX + 200, NOW_WIND_Y, UI_FONT_M, col, LV_TEXT_ALIGN_LEFT);
}

static void draw_now_temp_suffix(lv_layer_t *l, bool stale)
{
    // the number is a label scaled 1.5x around its center; the ring and unit letter follow its right edge
    const int half = text_w(lv_label_get_text(s_temp), UI_FONT_XL) * TEMP_SCALE / 256 / 2;
    const int rx = SCR_CX + half + 12;
    wx_degree_draw(l, rx, NOW_TEMP_Y - 20, 6, lv_color_hex(stale ? GREY : 0xffffff));
    txt(l, meteo_temp_unit(), rx + 8, rx + 48, NOW_TEMP_Y - 12, UI_FONT_L, stale ? GREY : 0xffffff, LV_TEXT_ALIGN_LEFT);
}

static void draw_now(lv_layer_t *l)
{
    const meteo_now_t *n = &s_d->now;
    const bool stale = meteo_is_stale(s_d);
    char b[64], t[16];
    txt_c(l, meteo_code_label(n->code), NOW_DESC_Y, UI_FONT_M, 0xffffff);
    wx_icon_draw(l, meteo_code_icon(n->code, n->is_day != 0), SCR_CX, NOW_ICON_Y, NOW_ICON_SIZE, stale ? STALE_ICON_PCT : 100);
    draw_now_temp_suffix(l, stale);
    meteo_fmt_temp(t, sizeof(t), n->feels_c10);
    snprintf(b, sizeof(b), TR("Feels like %s %s", "Odczuwalna %s %s"), t, meteo_temp_unit());
    txt_c(l, b, NOW_FEELS_Y, UI_FONT_M, MUTED);
    draw_now_wind(l, n, stale);
    meteo_fmt_press(t, sizeof(t), n->press_hpa10);
    snprintf(b, sizeof(b), TR("Humidity %d%%   %s", "Wilgotność %d%%   %s"), n->rh, t);
    txt_c(l, b, NOW_RH_Y, UI_FONT_M, MUTED);
    const int nd = s_d->n_days > METEO_DAYS ? METEO_DAYS : s_d->n_days;
    bool is_today;
    const int di = today_index(nd, (int64_t)time(NULL), &is_today);
    if (di < nd && s_d->day[di].sunrise > 0) {
        char rise[8], set[8];
        fmt_hm(rise, sizeof(rise), s_d->day[di].sunrise);
        fmt_hm(set, sizeof(set), s_d->day[di].sunset);
        snprintf(b, sizeof(b), TR("Sunrise %s   Sunset %s", "Wschód %s   Zachód %s"), rise, set);
        txt_c(l, b, NOW_SUN_Y, UI_FONT_S, 0xffc83d);
    }
    if (s_refreshing) txt_c(l, TR("Refreshing...", "Odświeżanie..."), NOW_AGE_Y, UI_FONT_S, ACCENT);
    else { age_text(b, sizeof(b)); txt_c(l, b, NOW_AGE_Y, UI_FONT_S, stale ? GREY : MUTED); }
}

// ---------- page 2: Hours ----------
// The snapshot may be hours old: hours that already ended are skipped so the first bar is the current hour.
static int first_hour(int n, int64_t now)
{
    int i = 0;
    while (i < n && s_d->hour[i].t + HOUR_S <= now) i++;
    return i;
}

static int hour_x(int i, int n) { return CH_X0 + (2 * i + 1) * (CH_X1 - CH_X0) / (2 * n); }

static void hours_bars(lv_layer_t *l, const meteo_hour_t *h, int n)
{
    const int bw = (CH_X1 - CH_X0) / n * 2 / 3 < 3 ? 3 : (CH_X1 - CH_X0) / n * 2 / 3;
    seg(l, CH_X0, CH_BASE, CH_X1, CH_BASE, 1, 0x2a313b);
    for (int i = 0; i < n; i++) {
        const int bar = h[i].pop * CH_BAR_MAX / 100;
        if (bar < 1) continue;
        const int x = hour_x(i, n);
        fill_rect(l, x - bw / 2, CH_BASE - bar, x + bw / 2, CH_BASE - 1, RAIN_BLUE, LV_OPA_50, 2);
    }
}

static void hours_line(lv_layer_t *l, const meteo_hour_t *h, int n, int mn, int mx)
{
    int px = 0, py = 0;
    for (int i = 0; i < n; i++) {
        const int x = hour_x(i, n);
        const int y = CH_T_BOT - (h[i].temp_c10 - mn) * (CH_T_BOT - CH_T_TOP) / (mx - mn);
        if (i > 0) seg(l, px, py, x, y, 3, WARM);
        px = x; py = y;
    }
}

static void hours_labels(lv_layer_t *l, const meteo_hour_t *h, int n)
{
    for (int i = 0; i < n; i++) {
        time_t tt = (time_t)h[i].t;
        struct tm tm;
        if (!localtime_r(&tt, &tm) || tm.tm_hour % 3) continue;
        char b[4];
        snprintf(b, sizeof(b), "%02d", tm.tm_hour);
        txt(l, b, hour_x(i, n) - 15, hour_x(i, n) + 15, CH_BASE + 16, UI_FONT_S, MUTED, LV_TEXT_ALIGN_CENTER);
    }
}

static void draw_hours(lv_layer_t *l)
{
    const int total = s_d->n_hours > METEO_HOURS ? METEO_HOURS : s_d->n_hours;
    const int first = first_hour(total, (int64_t)time(NULL));
    const int n = total - first;
    const meteo_hour_t *h = &s_d->hour[first];
    if (n < 2) { txt_c(l, TR("No hourly data", "Brak danych godzinowych"), 233, UI_FONT_M, MUTED); return; }
    int mn = INT16_MAX, mx = INT16_MIN;
    for (int i = 0; i < n; i++) {
        if (h[i].temp_c10 < mn) mn = h[i].temp_c10;
        if (h[i].temp_c10 > mx) mx = h[i].temp_c10;
    }
    char lo[12], hi[12], b[48];
    meteo_fmt_temp(lo, sizeof(lo), mn);
    meteo_fmt_temp(hi, sizeof(hi), mx);
    txt_c(l, TR("Next 24 hours", "Najbliższe 24 godz."), 70, UI_FONT_M, 0xffffff);
    snprintf(b, sizeof(b), TR("Min %s   Max %s %s", "Min %s   Maks. %s %s"), lo, hi, meteo_temp_unit());
    txt_c(l, b, 104, UI_FONT_S, WARM);
    if (mx - mn < CH_MIN_SPAN10) mx = mn + CH_MIN_SPAN10;
    hours_bars(l, h, n);
    hours_line(l, h, n, mn, mx);
    hours_labels(l, h, n);
    txt_c(l, TR("Bars: chance of rain", "Słupki: szansa na deszcz"), CH_BASE + 46, UI_FONT_S, RAIN_BLUE);
}

// ---------- page 3: Days ----------
static void day_name(char *buf, size_t n, const meteo_day_t *d, bool today)
{
    time_t tt = (time_t)d->day;
    struct tm tm;
    if (today) snprintf(buf, n, "%s", TR("Today", "Dziś"));
    else if (localtime_r(&tt, &tm)) snprintf(buf, n, "%s", i18n_weekday(tm.tm_wday, true));
    else snprintf(buf, n, "-");
}

static void draw_days(lv_layer_t *l)
{
    const int total = s_d->n_days > METEO_DAYS ? METEO_DAYS : s_d->n_days;
    bool is_today;
    const int first = today_index(total, (int64_t)time(NULL), &is_today);
    if (first >= total) { txt_c(l, TR("No daily data", "Brak danych dziennych"), 233, UI_FONT_M, MUTED); return; }
    for (int i = first; i < total; i++) {
        const meteo_day_t *d = &s_d->day[i];
        const bool today = is_today && i == first;
        const int y = DAY_Y0 + (i - first) * DAY_PITCH;
        char name[12], lo[12], hi[12], rain[8];
        day_name(name, sizeof(name), d, today);
        meteo_fmt_temp(lo, sizeof(lo), d->tmin_c10);
        meteo_fmt_temp(hi, sizeof(hi), d->tmax_c10);
        snprintf(rain, sizeof(rain), "%d%%", d->pop);
        txt(l, name, 78, 145, y, UI_FONT_M, today ? ACCENT : 0xffffff, LV_TEXT_ALIGN_LEFT);
        wx_icon_draw(l, meteo_code_icon(d->code, true), 172, y, 28, 100);
        txt(l, lo, 195, 245, y, UI_FONT_M, COOL, LV_TEXT_ALIGN_RIGHT);
        txt(l, hi, 255, 305, y, UI_FONT_M, WARM, LV_TEXT_ALIGN_LEFT);
        txt(l, rain, 330, 395, y, UI_FONT_M, d->pop >= 30 ? RAIN_BLUE : GREY, LV_TEXT_ALIGN_RIGHT);
    }
}

// ---------- page 4: Rain + air ----------
// Slots already in the past are dropped: slot 0 on screen is the quarter-hour that contains now. Slots beyond the data stay empty.
static int rain_offset(int64_t now)
{
    if (now <= s_d->rain.t0) return 0;
    const int64_t off = (now - s_d->rain.t0) / RAIN_STEP_S;
    return off > METEO_RAIN15 ? METEO_RAIN15 : (int)off;
}

static void rain_bars(lv_layer_t *l, int off, int x0, int scale)
{
    for (int i = 0; i < METEO_RAIN15; i++) {
        const int x = x0 + i * (RAIN_BAR_W + RAIN_BAR_GAP);
        if (i + off >= METEO_RAIN15) {  // no data for this slot (old snapshot)
            fill_rect(l, x, RAIN_BASE_Y - 1, x + RAIN_BAR_W - 1, RAIN_BASE_Y, GREY, LV_OPA_40, 0);
            continue;
        }
        const uint16_t mm = s_d->rain.mm10[i + off];
        int h = mm * RAIN_BAR_MAX / scale;
        if (mm && h < 2) h = 2;
        fill_rect(l, x, RAIN_BASE_Y - h, x + RAIN_BAR_W - 1, RAIN_BASE_Y, RAIN_BLUE, LV_OPA_COVER, 3);
    }
}

static void draw_rain(lv_layer_t *l)
{
    const int off = rain_offset((int64_t)time(NULL));
    uint16_t peak = 0;
    for (int i = off; i < METEO_RAIN15; i++) if (s_d->rain.mm10[i] > peak) peak = s_d->rain.mm10[i];
    txt_c(l, TR("Rain, next 2 hours", "Deszcz w ciągu 2 godz."), 70, UI_FONT_M, 0xffffff);
    const int total = METEO_RAIN15 * (RAIN_BAR_W + RAIN_BAR_GAP) - RAIN_BAR_GAP, x0 = SCR_CX - total / 2;
    if (off >= METEO_RAIN15) txt_c(l, TR("No rain data", "Brak danych o deszczu"), 135, UI_FONT_M, MUTED);
    else if (peak == 0) txt_c(l, TR("No rain expected", "Bez deszczu"), 135, UI_FONT_M, GOOD_GREEN);
    else {
        const int scale = peak < RAIN_MIN_SCALE_MM10 ? RAIN_MIN_SCALE_MM10 : peak;
        rain_bars(l, off, x0, scale);
        char b[40];
        snprintf(b, sizeof(b), TR("Scale: up to %d.%d mm per 15 min", "Skala: do %d.%d mm na 15 min"), scale / 10, scale % 10);
        txt_c(l, b, RAIN_BASE_Y + 36, UI_FONT_S, MUTED);
    }
    seg(l, x0, RAIN_BASE_Y + 3, x0 + total, RAIN_BASE_Y + 3, 1, 0x2a313b);
    txt(l, TR("now", "teraz"), x0, x0 + 60, RAIN_BASE_Y + 16, UI_FONT_S, MUTED, LV_TEXT_ALIGN_LEFT);
    const int x1h = x0 + 4 * (RAIN_BAR_W + RAIN_BAR_GAP) - RAIN_BAR_GAP / 2;
    txt(l, "+1 h", x1h - 30, x1h + 30, RAIN_BASE_Y + 16, UI_FONT_S, MUTED, LV_TEXT_ALIGN_CENTER);
}

static int aqi_band(int aqi)
{
    int i = 0;
    while (i < AQI_BANDS_N - 1 && aqi > AQI_BANDS[i].max) i++;
    return i;
}

static void draw_air(lv_layer_t *l)
{
    if (s_d->aqi == METEO_AQI_NONE) {
        txt_c(l, TR("Air quality is off", "Jakość powietrza wyłączona"), 270, UI_FONT_M, MUTED);
        txt_c(l, TR("(Weather settings)", "(Ustawienia pogody)"), 298, UI_FONT_S, GREY);
        return;
    }
    const int band = aqi_band(s_d->aqi);
    char b[48];
    txt_c(l, TR("Air quality (EAQI)", "Jakość powietrza (EAQI)"), 240, UI_FONT_S, MUTED);
    snprintf(b, sizeof(b), "%d", s_d->aqi);
    txt(l, b, SCR_CX - 160, SCR_CX - 10, 285, UI_FONT_XL, AQI_BANDS[band].col, LV_TEXT_ALIGN_RIGHT);
    txt(l, i18n_pick(AQI_BANDS[band].name), SCR_CX + 10, SCR_CX + 180, 285, UI_FONT_M, AQI_BANDS[band].col, LV_TEXT_ALIGN_LEFT);
    for (int i = 0; i < AQI_BANDS_N; i++)
        fill_rect(l, AQI_BAR_X + i * AQI_SEG_W, AQI_BAR_Y, AQI_BAR_X + (i + 1) * AQI_SEG_W - 3, AQI_BAR_Y + 7, AQI_BANDS[i].col,
                  i == band ? LV_OPA_COVER : LV_OPA_40, 3);
    const int mx = AQI_BAR_X + band * AQI_SEG_W + AQI_SEG_W / 2 - 1;
    fill_tri(l, (lv_point_precise_t){mx, AQI_BAR_Y - 2}, (lv_point_precise_t){mx - 5, AQI_BAR_Y - 10},
             (lv_point_precise_t){mx + 5, AQI_BAR_Y - 10}, 0xffffff);
    if (s_d->pm25_10 || s_d->pm10_10) {
        snprintf(b, sizeof(b), "PM2.5 %u.%u   PM10 %u.%u ug/m3", s_d->pm25_10 / 10, s_d->pm25_10 % 10, s_d->pm10_10 / 10, s_d->pm10_10 % 10);
        txt_c(l, b, 355, UI_FONT_S, MUTED);
    }
}

static void draw_air_page(lv_layer_t *l)
{
    draw_rain(l);
    draw_air(l);
}

// ---------- canvases ----------
typedef void (*page_draw_fn_t)(lv_layer_t *l);
static const page_draw_fn_t PAGE_DRAW[PG_N] = {[PG_NOW] = draw_now, [PG_HOURS] = draw_hours, [PG_DAYS] = draw_days, [PG_AIR] = draw_air_page};

static void canvas_cb(lv_event_t *e)
{
    lv_layer_t *l = lv_event_get_layer(e);
    const int pg = (int)(intptr_t)lv_event_get_user_data(e);
    if (pg < 0 || pg >= PG_N) return;
    if (!s_d || !s_d->valid) {
        lv_draw_label_dsc_t d;
        lv_draw_label_dsc_init(&d);
        d.text = s_d ? meteo_reason() : TR("No memory", "Brak pamięci");
        d.text_local = 1;
        d.font = UI_FONT_M;
        d.color = lv_color_hex(MUTED);
        d.align = LV_TEXT_ALIGN_CENTER;
        lv_area_t a = {SCR_CX - 150, 190, SCR_CX + 150, 280};
        lv_draw_label(l, &d, &a);
        return;
    }
    PAGE_DRAW[pg](l);
}

static lv_obj_t *mk_canvas(lv_obj_t *page, int pg)
{
    lv_obj_t *c = lv_obj_create(page);
    lv_obj_set_size(c, 466, 466);
    lv_obj_set_pos(c, 0, 0);
    lv_obj_set_style_bg_opa(c, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(c, 0, 0);
    lv_obj_set_style_pad_all(c, 0, 0);
    lv_obj_remove_flag(c, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_remove_flag(c, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(c, canvas_cb, LV_EVENT_DRAW_MAIN, (void *)(intptr_t)pg);
    return c;
}

// ---------- state, refresh, pages ----------
static void invalidate_all(void)
{
    for (int i = 0; i < PG_N; i++) if (s_canvas[i]) lv_obj_invalidate(s_canvas[i]);
}

static void reload(void)
{
    if (!s_d) return;
    if (!meteo_get(s_d)) s_d->valid = false;
    snprintf(s_reason, sizeof(s_reason), "%s", meteo_reason());
    if (s_d->valid) {
        char b[16];
        meteo_fmt_temp(b, sizeof(b), s_d->now.temp_c10);
        set_text(s_temp, b);
    }
    set_vis(s_temp, s_d->valid);
    invalidate_all();
}

static void tick(lv_timer_t *t)
{
    (void)t;
    if (!s_d) return;
    const uint32_t g = meteo_generation();
    const int64_t m = (int64_t)time(NULL) / 60;
    bool change = s_dirty || g != s_gen || m != s_minute || (!s_d->valid && strcmp(meteo_reason(), s_reason) != 0);
    if (s_refreshing && (g != s_refresh_gen || lv_tick_elaps(s_refresh_t0) > REFRESH_TIMEOUT_MS)) {
        s_refreshing = false;
        change = true;
    }
    if (!change) return;
    s_dirty = false;
    s_gen = g;
    s_minute = m;
    reload();
}

static void tap_cb(lv_event_t *e)
{
    (void)e;
    if (s_refreshing) return;
    s_refreshing = true;
    s_refresh_gen = meteo_generation();
    s_refresh_t0 = lv_tick_get();
    meteo_refresh_now();
    invalidate_all();
}

static void dots_update(void)
{
    for (int i = 0; i < PG_N; i++) lv_obj_set_style_bg_color(s_dot[i], lv_color_hex(i == s_page ? ACCENT : 0x3a4250), 0);
}

static void show_page(int i)
{
    if (i < 0 || i >= PG_N) return;
    s_page = i;
    for (int k = 0; k < PG_N; k++) set_vis(s_pg[k], k == i);
    dots_update();
}

static void gesture_cb(lv_event_t *e)
{
    (void)e;
    const lv_dir_t d = lv_indev_get_gesture_dir(lv_indev_active());
    if (d == LV_DIR_LEFT) show_page(s_page + 1);
    else if (d == LV_DIR_RIGHT) show_page(s_page - 1);
}

static void build_dots(lv_obj_t *scr)
{
    s_dots = lv_obj_create(scr);  // page dots above the bottom exit strip
    lv_obj_set_size(s_dots, 80, 12);
    lv_obj_align(s_dots, LV_ALIGN_TOP_MID, 0, 420);
    lv_obj_set_style_bg_opa(s_dots, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(s_dots, 0, 0);
    lv_obj_set_style_pad_all(s_dots, 0, 0);
    lv_obj_remove_flag(s_dots, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_remove_flag(s_dots, LV_OBJ_FLAG_CLICKABLE);
    for (int i = 0; i < PG_N; i++) {
        s_dot[i] = lv_obj_create(s_dots);
        lv_obj_set_size(s_dot[i], 8, 8);
        lv_obj_set_pos(s_dot[i], 4 + i * 18, 2);
        lv_obj_set_style_radius(s_dot[i], LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_border_width(s_dot[i], 0, 0);
        lv_obj_set_style_bg_opa(s_dot[i], LV_OPA_COVER, 0);
        lv_obj_remove_flag(s_dot[i], LV_OBJ_FLAG_CLICKABLE);
    }
}

// The big temperature is a real label (the 48 px font scaled 1.5x in place); everything else is drawn.
static void build_temp_label(lv_obj_t *page)
{
    s_temp = lv_label_create(page);
    lv_obj_set_style_text_font(s_temp, UI_FONT_XL, 0);
    lv_obj_set_style_text_color(s_temp, lv_color_white(), 0);
    lv_obj_set_style_text_align(s_temp, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_width(s_temp, TEMP_LABEL_W);
    lv_label_set_text(s_temp, "");
    lv_obj_align(s_temp, LV_ALIGN_TOP_MID, 0, NOW_TEMP_Y - (int)lv_font_get_line_height(UI_FONT_XL) / 2);
    lv_obj_update_layout(s_temp);
    lv_obj_set_style_transform_pivot_x(s_temp, TEMP_LABEL_W / 2, 0);
    lv_obj_set_style_transform_pivot_y(s_temp, lv_obj_get_height(s_temp) / 2, 0);
    lv_obj_set_style_transform_scale(s_temp, TEMP_SCALE, 0);
    lv_obj_remove_flag(s_temp, LV_OBJ_FLAG_CLICKABLE);
}

static void weather_create(lv_obj_t *scr)
{
    s_page = PG_NOW;
    s_dirty = true;
    s_refreshing = false;
    s_reason[0] = '\0';
    s_d = heap_caps_calloc(1, sizeof(*s_d), MALLOC_CAP_SPIRAM);
    if (!s_d) ESP_LOGE(TAG, "no PSRAM for the weather snapshot (%u bytes)", (unsigned)sizeof(*s_d));
    lv_obj_add_event_cb(scr, gesture_cb, LV_EVENT_GESTURE, NULL);
    for (int i = 0; i < PG_N; i++) {
        s_pg[i] = mk_page(scr);
        s_canvas[i] = mk_canvas(s_pg[i], i);
    }
    build_temp_label(s_pg[PG_NOW]);
    lv_obj_add_flag(s_pg[PG_NOW], LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(s_pg[PG_NOW], tap_cb, LV_EVENT_SHORT_CLICKED, NULL);
    build_dots(scr);
    show_page(PG_NOW);
    s_timer = lv_timer_create(tick, TICK_MS, NULL);
    tick(NULL);
}

static void weather_destroy(void)
{
    if (s_timer) { lv_timer_delete(s_timer); s_timer = NULL; }
    heap_caps_free(s_d);
    s_d = NULL;
    // the launcher deletes the screen and all objects on it: drop every pointer to them
    memset(s_pg, 0, sizeof(s_pg));
    memset(s_canvas, 0, sizeof(s_canvas));
    memset(s_dot, 0, sizeof(s_dot));
    s_dots = s_temp = NULL;
    s_page = PG_NOW;
    s_refreshing = false;
}

const app_t APP_WEATHER = {.name = "Weather", .name_pl = "Pogoda", .icon = LV_SYMBOL_IMAGE, .color = ACCENT, .create = weather_create,
                           .destroy = weather_destroy, .draw_icon = wx_tile_icon_draw};
