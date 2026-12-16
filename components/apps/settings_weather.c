// Settings page "Weather": Open-Meteo options (units, refresh, radar widget, rain alert, air quality).
// Every row edits one byte of meteo_cfg_t through a table; meteo_cfg_set() sanitizes and defers the NVS write, so it is safe from LVGL.
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include "esp_log.h"
#include "meteo.h"
#include "flights_meteo_priv.h"
#include "settings_internal.h"

#define SECONDS_PER_MIN 60

typedef struct {
    const char *label[LANG_COUNT];
    size_t off;                  // offsetof(meteo_cfg_t, field), all fields are uint8_t
    const char *const (*names)[LANG_COUNT];  // one pair per choice
    const uint8_t *values;       // value of each choice, NULL = the value is the index
    uint8_t n;
} cycle_def_t;

typedef struct {
    const char *label[LANG_COUNT];
    size_t off;
    bool invert;                 // the byte is an "off" switch (METEO_WF_NO_BIG_FIRST): shown on when it is 0
} switch_def_t;

static const uint8_t REFRESH_VALUES[] = {10, 15, 20, 30, 60};
static const char *const REFRESH_NAMES[][LANG_COUNT] = {
    I18N_PAIR("10 min", "10 min"), I18N_PAIR("15 min", "15 min"), I18N_PAIR("20 min", "20 min"), I18N_PAIR("30 min", "30 min"),
    I18N_PAIR("60 min", "60 min")};
static const char *const TEMP_NAMES[METEO_TEMP_COUNT][LANG_COUNT] = {
    I18N_PAIR("Celsius", "Celsjusz"), I18N_PAIR("Fahrenheit", "Fahrenheit")};
static const char *const WIND_NAMES[METEO_WIND_COUNT][LANG_COUNT] = {
    I18N_PAIR("km/h", "km/h"), I18N_PAIR("m/s", "m/s"), I18N_PAIR("knots", "węzły"), I18N_PAIR("mph", "mph")};
static const char *const PRESS_NAMES[METEO_PRESS_COUNT][LANG_COUNT] = {
    I18N_PAIR("hPa", "hPa"), I18N_PAIR("inHg", "inHg")};
static const char *const ICON_NAMES[METEO_WI_COUNT][LANG_COUNT] = {
    [METEO_WI_NONE] = I18N_PAIR("-", "-"), [METEO_WI_TEMP] = I18N_PAIR("Temperature", "Temperatura"),
    [METEO_WI_WIND] = I18N_PAIR("Wind", "Wiatr"), [METEO_WI_HUMIDITY] = I18N_PAIR("Humidity", "Wilgotność"),
    [METEO_WI_PRESSURE] = I18N_PAIR("Pressure", "Ciśnienie"), [METEO_WI_RAIN_CHANCE] = I18N_PAIR("Rain chance", "Szansa deszczu"),
    [METEO_WI_FEELS] = I18N_PAIR("Feels like", "Odczuwalna"), [METEO_WI_UV] = I18N_PAIR("UV index", "Indeks UV"),
    [METEO_WI_AQI] = I18N_PAIR("Air quality", "Jakość powietrza"), [METEO_WI_CLOUD] = I18N_PAIR("Cloud cover", "Zachmurzenie")};

static const char *const POS_NAMES[METEO_WPOS_COUNT][LANG_COUNT] = {
    [METEO_WPOS_AUTO] = I18N_PAIR("Auto", "Auto"), [METEO_WPOS_UNDER_DATE] = I18N_PAIR("Under clock", "Pod zegarem"),
    [METEO_WPOS_TOP] = I18N_PAIR("Top", "Góra"), [METEO_WPOS_BOTTOM] = I18N_PAIR("Bottom", "Dół")};

#define N_OF(a) ((uint8_t)(sizeof(a) / sizeof((a)[0])))
// the row index travels in the action id (A_METEO_CYCLE), so it indexes this table in set_meteo_cycle()
static const cycle_def_t CYCLES[] = {
    {I18N_PAIR("Refresh every", "Odświeżaj co"), offsetof(meteo_cfg_t, refresh_min), REFRESH_NAMES, REFRESH_VALUES, N_OF(REFRESH_VALUES)},
    {I18N_PAIR("Temperature", "Temperatura"), offsetof(meteo_cfg_t, unit_temp), TEMP_NAMES, NULL, METEO_TEMP_COUNT},
    {I18N_PAIR("Wind", "Wiatr"), offsetof(meteo_cfg_t, unit_wind), WIND_NAMES, NULL, METEO_WIND_COUNT},
    {I18N_PAIR("Pressure", "Ciśnienie"), offsetof(meteo_cfg_t, unit_press), PRESS_NAMES, NULL, METEO_PRESS_COUNT},
    {I18N_PAIR("Icon 1", "Ikona 1"), offsetof(meteo_cfg_t, wx_icon[0]), ICON_NAMES, NULL, METEO_WI_COUNT},
    {I18N_PAIR("Icon 2", "Ikona 2"), offsetof(meteo_cfg_t, wx_icon[1]), ICON_NAMES, NULL, METEO_WI_COUNT},
    {I18N_PAIR("Icon 3", "Ikona 3"), offsetof(meteo_cfg_t, wx_icon[2]), ICON_NAMES, NULL, METEO_WI_COUNT},
    {I18N_PAIR("Position", "Pozycja"), offsetof(meteo_cfg_t, widget_pos), POS_NAMES, NULL, METEO_WPOS_COUNT},
};
#define CYCLE_N ((int)N_OF(CYCLES))
#define CYCLE_UNITS_END 4      // rows 0..3 are on the Weather page, the rest on the Radar widgets page
#define CYCLE_ICON_FIRST 4
#define CYCLE_ICON_END (CYCLE_ICON_FIRST + METEO_ICON_SLOTS)   // the icon rows are [FIRST, END)
#define CYCLE_POS CYCLE_ICON_END
_Static_assert(CYCLE_N == CYCLE_POS + 1, "keep in step with CYCLES[]");

enum { SWF_ENABLED, SWF_SAVER, SWF_WIND_RING, SWF_RAIN_ALERT, SWF_AQI, SWF_RADAR, SWF_BIG_FIRST };  // indexes into SWITCHES (carried by SW_METEO)
static const switch_def_t SWITCHES[] = {
    [SWF_ENABLED] = {I18N_PAIR("Weather", "Pogoda"), offsetof(meteo_cfg_t, enabled)},
    [SWF_SAVER] = {I18N_PAIR("In the screensaver", "W wygaszaczu"), offsetof(meteo_cfg_t, radar_widget_saver)},
    [SWF_WIND_RING] = {I18N_PAIR("Wind arrow on the edge", "Strzałka wiatru na brzegu"), offsetof(meteo_cfg_t, wind_ring)},
    [SWF_RAIN_ALERT] = {I18N_PAIR("Rain alert", "Ostrzeżenie o deszczu"), offsetof(meteo_cfg_t, rain_alert)},
    [SWF_AQI] = {I18N_PAIR("Air quality", "Jakość powietrza"), offsetof(meteo_cfg_t, aqi_on)},
    [SWF_RADAR] = {I18N_PAIR("Widget on the radar", "Widżet na radarze"), offsetof(meteo_cfg_t, radar_widget)},
    [SWF_BIG_FIRST] = {I18N_PAIR("Enlarge first", "Powiększ pierwszy"), offsetof(meteo_cfg_t, widget_flags), true},
};
#define SWITCH_N ((int)N_OF(SWITCHES))

static uint8_t *field(meteo_cfg_t *c, size_t off) { return (uint8_t *)c + off; }

static void commit(const meteo_cfg_t *c)
{
    const esp_err_t err = meteo_cfg_set(c);
    if (err != ESP_OK) ESP_LOGW("settings", "weather settings not saved: %s", esp_err_to_name(err));
}

static int choice_index(const cycle_def_t *d, uint8_t v)
{
    for (int i = 0; i < d->n; i++) if ((d->values ? d->values[i] : i) == v) return i;
    return 0;  // a value the table does not know: shown as the first choice, the next tap moves on
}

// A strip widget may be chosen once: the icon rows skip what another slot already shows
// (the config sanitizer would blank a duplicate, so the tap would look dead).
static bool used_by_sibling(meteo_cfg_t *c, int idx, uint8_t v)
{
    if (idx < CYCLE_ICON_FIRST || idx >= CYCLE_ICON_END || v == 0) return false;
    for (int k = CYCLE_ICON_FIRST; k < CYCLE_ICON_END; k++) if (k != idx && *field(c, CYCLES[k].off) == v) return true;
    return false;
}

void set_meteo_cycle(int idx)
{
    if (idx < 0 || idx >= CYCLE_N) return;
    const cycle_def_t *d = &CYCLES[idx];
    meteo_cfg_t c;
    meteo_cfg_get(&c);
    uint8_t *v = field(&c, d->off);
    int cur = choice_index(d, *v);
    for (int tries = 0; tries < d->n; tries++) {
        cur = (cur + 1) % d->n;
        if (!used_by_sibling(&c, idx, d->values ? d->values[cur] : (uint8_t)cur)) break;
    }
    *v = d->values ? d->values[cur] : (uint8_t)cur;
    commit(&c);
}

void set_meteo_switch(int idx, bool on)
{
    if (idx < 0 || idx >= SWITCH_N) return;
    meteo_cfg_t c;
    meteo_cfg_get(&c);
    *field(&c, SWITCHES[idx].off) = (on != SWITCHES[idx].invert) ? 1 : 0;
    commit(&c);
    // shows or hides the rows that depend on it; the big-first switch moves the size cap
    if (idx == SWF_ENABLED || idx == SWF_RAIN_ALERT || idx == SWF_RADAR || idx == SWF_BIG_FIRST) set_rebuild_async();
}

void set_meteo_rain(int mm10)
{
    if (mm10 < METEO_RAIN_MM10_MIN || mm10 > METEO_RAIN_MM10_MAX) return;
    meteo_cfg_t c;
    meteo_cfg_get(&c);
    c.rain_alert_mm10 = (uint8_t)mm10;
    commit(&c);
}

void set_meteo_size(int pct)
{
    if (pct < METEO_WSIZE_MIN || pct > METEO_WSIZE_MAX) return;
    meteo_cfg_t c;
    meteo_cfg_get(&c);
    c.widget_size = (uint8_t)pct;
    commit(&c);
}

void set_meteo_bright(int pct)
{
    if (pct < METEO_WBRIGHT_MIN || pct > METEO_WBRIGHT_MAX) return;
    meteo_cfg_t c;
    meteo_cfg_get(&c);
    c.widget_bright = (uint8_t)pct;
    commit(&c);
}

void set_meteo_live_text(char *b, size_t n)
{
    meteo_status_t st;
    meteo_status(&st);
    if (!st.enabled || st.last_ok <= 0) {
        snprintf(b, n, "%s", meteo_reason());
        return;
    }
    int64_t min = ((int64_t)time(NULL) - st.last_ok) / SECONDS_PER_MIN;
    if (min < 0) min = 0;  // the clock was corrected after the download
    if (min == 0) snprintf(b, n, "%s", TR("Updated just now", "Zaktualizowano przed chwilą"));
    else snprintf(b, n, TR("Updated %d min ago", "Zaktualizowano %d min temu"), (int)min);
    if (st.last_err[0]) {
        const size_t len = strlen(b);
        snprintf(b + len, n - len, "\n%s", st.last_err);
    }
}

static void cycle_row(meteo_cfg_t *c, int i)
{
    const cycle_def_t *d = &CYCLES[i];
    row_text(i18n_pick(d->label), i18n_pick(d->names[choice_index(d, *field(c, d->off))]), A_METEO_CYCLE | (i << 8));
}

static void switch_row(meteo_cfg_t *c, int sw)
{
    row_switch(i18n_pick(SWITCHES[sw].label), SW_METEO | (sw << 8), (*field(c, SWITCHES[sw].off) != 0) != SWITCHES[sw].invert);
}

// The strip stops growing once it fills the glass, so the slider ends there; the stored value stays as the user set it.
static void size_row(const meteo_cfg_t *c)
{
    int cap = METEO_WSIZE_MAX;
    meteo_data_t d;
    if (meteo_get(&d) && d.valid) cap = wxw_max_fit_pct(&d, c);
    const int shown = c->widget_size > cap ? cap : c->widget_size;
    row_slider(TR("Size", "Rozmiar"), SL_METEO_SIZE, METEO_WSIZE_MIN, cap, shown);
    if (c->widget_size > cap) {
        char b[48];
        snprintf(b, sizeof(b), TR("Max for chosen widgets: %d%%", "Maks. dla wybranych widgetów: %d%%"), cap);
        row_info(b, UI_COL_MUTED);
    }
}

// What the radar shows: the widget on / off, its size, the icon strip (3 slots), the screensaver and the
// wind arrow on the edge ring.
void set_page_meteo_widget(void)
{
    meteo_cfg_t c;
    meteo_cfg_get(&c);
    row_back();
    switch_row(&c, SWF_RADAR);
    if (c.radar_widget != METEO_WIDGET_OFF) {
        size_row(&c);
        row_slider(TR("Brightness", "Jasność"), SL_METEO_BRIGHT, METEO_WBRIGHT_MIN, METEO_WBRIGHT_MAX, c.widget_bright);
        for (int i = CYCLE_ICON_FIRST; i < CYCLE_ICON_END; i++) cycle_row(&c, i);
        cycle_row(&c, CYCLE_POS);
        switch_row(&c, SWF_BIG_FIRST);
        switch_row(&c, SWF_SAVER);
    }
    switch_row(&c, SWF_WIND_RING);
}

void set_page_meteo(void)
{
    meteo_cfg_t c;
    meteo_cfg_get(&c);
    row_back();
    row_switch(i18n_pick(SWITCHES[SWF_ENABLED].label), SW_METEO | (SWF_ENABLED << 8), c.enabled != 0);
    if (c.enabled) {
        for (int i = 0; i < CYCLE_UNITS_END; i++) cycle_row(&c, i);
        row_text(TR("Radar widgets", "Widżety radaru"), ">", NAV(P_METEO_WIDGET, 0));
        row_switch(i18n_pick(SWITCHES[SWF_RAIN_ALERT].label), SW_METEO | (SWF_RAIN_ALERT << 8), c.rain_alert != 0);
        if (c.rain_alert) row_slider(TR("Rain threshold", "Próg opadów"), SL_METEO_RAIN, METEO_RAIN_MM10_MIN, METEO_RAIN_MM10_MAX, c.rain_alert_mm10);
        row_switch(i18n_pick(SWITCHES[SWF_AQI].label), SW_METEO | (SWF_AQI << 8), c.aqi_on != 0);
        row_text(TR("Refresh now", "Odśwież teraz"), "", A_METEO_NOW);
    }
    set_add_live(UI_COL_MUTED);
}
