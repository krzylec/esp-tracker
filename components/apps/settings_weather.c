// Settings page "Weather": Open-Meteo options (units, refresh, radar widget, rain alert, air quality).
// Every row edits one byte of meteo_cfg_t through a table; meteo_cfg_set() sanitizes and defers the NVS write, so it is safe from LVGL.
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include "esp_log.h"
#include "meteo.h"
#include "settings_internal.h"

#define SECONDS_PER_MIN 60

typedef struct {
    const char *label;
    size_t off;                  // offsetof(meteo_cfg_t, field), all fields are uint8_t
    const char *const *names;    // one per choice
    const uint8_t *values;       // value of each choice, NULL = the value is the index
    uint8_t n;
} cycle_def_t;

typedef struct {
    const char *label;
    size_t off;
} switch_def_t;

static const uint8_t REFRESH_VALUES[] = {10, 15, 20, 30, 60};
static const char *const REFRESH_NAMES[] = {"10 min", "15 min", "20 min", "30 min", "60 min"};
static const char *const TEMP_NAMES[METEO_TEMP_COUNT] = {"Celsius", "Fahrenheit"};
static const char *const WIND_NAMES[METEO_WIND_COUNT] = {"km/h", "m/s", "knots", "mph"};
static const char *const PRESS_NAMES[METEO_PRESS_COUNT] = {"hPa", "inHg"};
static const char *const WIDGET_NAMES[METEO_WIDGET_COUNT] = {"Off", "Temperature", "Temp + wind"};

#define N_OF(a) ((uint8_t)(sizeof(a) / sizeof((a)[0])))
// the row index travels in the action id (A_METEO_CYCLE), so it indexes this table in set_meteo_cycle()
static const cycle_def_t CYCLES[] = {
    {"Refresh every", offsetof(meteo_cfg_t, refresh_min), REFRESH_NAMES, REFRESH_VALUES, N_OF(REFRESH_VALUES)},
    {"Temperature", offsetof(meteo_cfg_t, unit_temp), TEMP_NAMES, NULL, METEO_TEMP_COUNT},
    {"Wind", offsetof(meteo_cfg_t, unit_wind), WIND_NAMES, NULL, METEO_WIND_COUNT},
    {"Pressure", offsetof(meteo_cfg_t, unit_press), PRESS_NAMES, NULL, METEO_PRESS_COUNT},
    {"Radar widget", offsetof(meteo_cfg_t, radar_widget), WIDGET_NAMES, NULL, METEO_WIDGET_COUNT},
};
#define CYCLE_N ((int)N_OF(CYCLES))

enum { SWF_ENABLED, SWF_SAVER, SWF_WIND_RING, SWF_RAIN_ALERT, SWF_AQI };  // indexes into SWITCHES (carried by SW_METEO)
static const switch_def_t SWITCHES[] = {
    [SWF_ENABLED] = {"Weather", offsetof(meteo_cfg_t, enabled)},
    [SWF_SAVER] = {"In the screensaver", offsetof(meteo_cfg_t, radar_widget_saver)},
    [SWF_WIND_RING] = {"Wind arrow on the edge", offsetof(meteo_cfg_t, wind_ring)},
    [SWF_RAIN_ALERT] = {"Rain alert", offsetof(meteo_cfg_t, rain_alert)},
    [SWF_AQI] = {"Air quality", offsetof(meteo_cfg_t, aqi_on)},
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

void set_meteo_cycle(int idx)
{
    if (idx < 0 || idx >= CYCLE_N) return;
    const cycle_def_t *d = &CYCLES[idx];
    meteo_cfg_t c;
    meteo_cfg_get(&c);
    uint8_t *v = field(&c, d->off);
    const int next = (choice_index(d, *v) + 1) % d->n;
    *v = d->values ? d->values[next] : (uint8_t)next;
    commit(&c);
}

void set_meteo_switch(int idx, bool on)
{
    if (idx < 0 || idx >= SWITCH_N) return;
    meteo_cfg_t c;
    meteo_cfg_get(&c);
    *field(&c, SWITCHES[idx].off) = on ? 1 : 0;
    commit(&c);
    if (idx == SWF_ENABLED || idx == SWF_RAIN_ALERT) set_rebuild_async();  // shows or hides the rows that depend on it
}

void set_meteo_rain(int mm10)
{
    if (mm10 < METEO_RAIN_MM10_MIN || mm10 > METEO_RAIN_MM10_MAX) return;
    meteo_cfg_t c;
    meteo_cfg_get(&c);
    c.rain_alert_mm10 = (uint8_t)mm10;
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
    if (min == 0) snprintf(b, n, "Updated just now");
    else snprintf(b, n, "Updated %d min ago", (int)min);
    if (st.last_err[0]) {
        const size_t len = strlen(b);
        snprintf(b + len, n - len, "\n%s", st.last_err);
    }
}

void set_page_meteo(void)
{
    meteo_cfg_t c;
    meteo_cfg_get(&c);
    row_back();
    row_switch(SWITCHES[SWF_ENABLED].label, SW_METEO | (SWF_ENABLED << 8), c.enabled != 0);
    if (c.enabled) {
        for (int i = 0; i < CYCLE_N; i++) {
            const cycle_def_t *d = &CYCLES[i];
            row_text(d->label, d->names[choice_index(d, *field(&c, d->off))], A_METEO_CYCLE | (i << 8));
        }
        row_switch(SWITCHES[SWF_SAVER].label, SW_METEO | (SWF_SAVER << 8), c.radar_widget_saver != 0);
        row_switch(SWITCHES[SWF_WIND_RING].label, SW_METEO | (SWF_WIND_RING << 8), c.wind_ring != 0);
        row_switch(SWITCHES[SWF_RAIN_ALERT].label, SW_METEO | (SWF_RAIN_ALERT << 8), c.rain_alert != 0);
        if (c.rain_alert) row_slider("Rain threshold", SL_METEO_RAIN, METEO_RAIN_MM10_MIN, METEO_RAIN_MM10_MAX, c.rain_alert_mm10);
        row_switch(SWITCHES[SWF_AQI].label, SW_METEO | (SWF_AQI << 8), c.aqi_on != 0);
        row_text("Refresh now", "", A_METEO_NOW);
    }
    set_add_live(UI_COL_MUTED);
}
