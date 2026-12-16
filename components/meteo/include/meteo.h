#pragma once
// Open-Meteo weather (api.open-meteo.com, free, no key, CC BY 4.0): current conditions, 2 h rain in 15-min steps, 24 h, 7 days,
// optional air quality. Data only, no UI. A worker task (PSRAM stack) downloads for the radar center; readers take a snapshot.
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

// ---------- configuration (NVS blob "meteocfg": append fields at the end only, migrate by blob length) ----------
enum { METEO_TEMP_C, METEO_TEMP_F, METEO_TEMP_COUNT };
enum { METEO_WIND_KMH, METEO_WIND_MS, METEO_WIND_KT, METEO_WIND_MPH, METEO_WIND_COUNT };
enum { METEO_PRESS_HPA, METEO_PRESS_INHG, METEO_PRESS_COUNT };
enum { METEO_WIDGET_OFF, METEO_WIDGET_TEMP, METEO_WIDGET_TEMP_WIND, METEO_WIDGET_COUNT };

// Radar widget content: a strip of up to METEO_ICON_SLOTS widgets with an icon. Ids are stored.
enum { METEO_WI_NONE, METEO_WI_TEMP, METEO_WI_WIND, METEO_WI_HUMIDITY, METEO_WI_PRESSURE, METEO_WI_RAIN_CHANCE, METEO_WI_FEELS,
       METEO_WI_UV, METEO_WI_AQI, METEO_WI_CLOUD, METEO_WI_COUNT };
#define METEO_ICON_SLOTS 3

#define METEO_REFRESH_MIN 10
#define METEO_REFRESH_MAX 60
#define METEO_REFRESH_DEF 15
// Widget scale, per-cent of the base size. Scale v2 (since 0.65): 100 is the old 150 % maximum, v1 values are old * 100 / 150.
// meteo_cfg_t.widget_flags: bits are "off" switches so that a zero byte (every older blob) keeps the default behaviour
#define METEO_WF_NO_BIG_FIRST 0x01   // set = all strip widgets look alike; clear = the widget in slot 1 is drawn big
#define METEO_WF_MASK 0x01
#define METEO_SCALE_V2 0xA5   // marker in meteo_cfg_t.scale_ver, far from any old wx_line id
#define METEO_WSIZE_V1_MIN 40   // range of the old scale (stored blobs, old backups)
#define METEO_WSIZE_V1_MAX 150
#define METEO_WSIZE_MIN 50
#define METEO_WSIZE_MAX 150
#define METEO_WSIZE_DEF 100
#define METEO_WBRIGHT_MIN 20
#define METEO_WBRIGHT_MAX 100
#define METEO_WBRIGHT_DEF 100
// radar widget position: AUTO = opposite to the clock, UNDER_DATE = right below the clock block, TOP / BOTTOM = fixed rows
enum { METEO_WPOS_AUTO, METEO_WPOS_UNDER_DATE, METEO_WPOS_TOP, METEO_WPOS_BOTTOM, METEO_WPOS_COUNT };
#define METEO_RAIN_MM10_MIN 1   // 0.1 mm per 15 min
#define METEO_RAIN_MM10_MAX 50    // 5.0 mm
#define METEO_RAIN_MM10_DEF 2

typedef struct {
    uint8_t enabled;             // default 1 (needs no key)
    uint8_t refresh_min;         // METEO_REFRESH_MIN..MAX, default METEO_REFRESH_DEF
    uint8_t unit_temp;           // METEO_TEMP_*, default C
    uint8_t unit_wind;           // METEO_WIND_*, default km/h
    uint8_t unit_press;          // METEO_PRESS_*, default hPa
    uint8_t radar_widget;        // METEO_WIDGET_*, default METEO_WIDGET_TEMP
    uint8_t radar_widget_saver;  // 1 = widget also in the screensaver (dimmed), default 0
    uint8_t wind_ring;           // 1 = wind arrow on the radar edge ring, default 1
    uint8_t rain_alert;          // 1 = toast when rain starts within 60 min, default 1
    uint8_t rain_alert_mm10;     // threshold per 15 min [0.1 mm], METEO_RAIN_MM10_MIN..MAX, default METEO_RAIN_MM10_DEF
    uint8_t aqi_on;              // 1 = also fetch air quality, default 0
    uint8_t reserved;            // keeps the size even; always 0
    // appended in v2 (an older 12-byte blob keeps the defaults for these)
    uint8_t widget_size;         // radar widget scale in per-cent, METEO_WSIZE_MIN..MAX, default METEO_WSIZE_DEF
    uint8_t wx_icon[METEO_ICON_SLOTS];  // strip widgets with an icon, METEO_WI_* (0 = empty), default {temperature, -, -}
    uint8_t scale_ver;           // was wx_line[0] (ids 0..N, never METEO_SCALE_V2): METEO_SCALE_V2 = widget_size is in the v2 scale
    uint8_t widget_flags;        // METEO_WF_* bits (was wx_line[1], zero in every older blob = defaults)
    uint8_t widget_bright;       // radar widget brightness in per-cent of the radar face, METEO_WBRIGHT_MIN..MAX, default 100
    uint8_t widget_pos;          // METEO_WPOS_*, default AUTO (was reserved2: older blobs hold 0 = AUTO)
} meteo_cfg_t;
_Static_assert(sizeof(meteo_cfg_t) == 20, "meteo_cfg_t is stored as an NVS blob: append fields at the end only");

/** Pure: widget_size of the v1 scale (old maximum 150) converted to the v2 scale (old 150 = 100), clamped to METEO_WSIZE_MIN..MAX. */
uint8_t meteo_scale_migrate(uint8_t old_pct);

/** Factory values (nothing is saved). */
void meteo_cfg_defaults(meteo_cfg_t *out);
/** Thread-safe. */
void meteo_cfg_get(meteo_cfg_t *out);
/** Thread-safe. Sanitizes, applies at once (wakes the task: enable, units) and schedules a deferred NVS write (500 ms). */
esp_err_t meteo_cfg_set(const meteo_cfg_t *in);
/** Writes a pending change now (before a restart). */
void meteo_flush(void);

// ---------- lifecycle ----------
/** Loads the config and starts the worker task (PSRAM stack). Call after Wi-Fi, timesync and settings. */
esp_err_t meteo_start(void);
/** No new downloads while paused (firmware upload: no second TLS session). A running one finishes. */
void meteo_set_paused(bool paused);
/** Requests an immediate download (also resets the back-off). */
void meteo_refresh_now(void);

// ---------- data (all temperatures in 0.1 C, wind in 0.1 km/h, pressure in 0.1 hPa, rain in 0.1 mm, times unix seconds) ----------
#define METEO_HOURS 24
#define METEO_DAYS 7
#define METEO_RAIN15 8   // next 2 h in 15-min steps
#define METEO_AQI_NONE (-1)

typedef struct {
    int64_t t;
    int16_t temp_c10, feels_c10;
    uint8_t rh, cloud, code, is_day;  // code = WMO weather code
    uint16_t wind_kmh10, gust_kmh10, wind_dir;  // wind_dir: degrees the wind comes FROM, 0..359
    uint16_t press_hpa10;
    uint16_t precip_mm10;
} meteo_now_t;

typedef struct { int64_t t; int16_t temp_c10; uint8_t pop, code; uint16_t wind_kmh10; } meteo_hour_t;
typedef struct { int64_t day, sunrise, sunset; int16_t tmin_c10, tmax_c10; uint8_t pop, code, uv10; } meteo_day_t;
typedef struct { int64_t t0; uint16_t mm10[METEO_RAIN15]; } meteo_rain15_t;

typedef struct {
    bool valid;
    meteo_now_t now;
    meteo_hour_t hour[METEO_HOURS];
    meteo_day_t day[METEO_DAYS];
    uint8_t n_hours, n_days;      // entries filled
    meteo_rain15_t rain;
    int16_t aqi;                  // European AQI, METEO_AQI_NONE when off / unknown
    uint16_t pm25_10, pm10_10;    // 0.1 ug/m3
    int64_t fetched;              // unix seconds of the last good download
} meteo_data_t;

/** Thread-safe copy (~1 KB: keep it static or in PSRAM, not on a small stack). false = no data yet. */
bool meteo_get(meteo_data_t *out);
/** Bumps on every new snapshot and config change: UIs redraw only when it moved. Cheap. */
uint32_t meteo_generation(void);
/** True when the data is older than 3 x refresh_min (show it greyed with its age). */
bool meteo_is_stale(const meteo_data_t *d);

// ---------- status / diagnostics ----------
typedef struct {
    bool enabled, paused;
    int64_t last_ok, last_try;    // unix seconds, 0 = never
    int last_http;                // HTTP status of the last try, 0 = none
    char last_err[48];            // "" when the last try was good; never contains secrets or full coordinates
    uint32_t bytes, parse_ms;
    uint32_t fetch_ok, fetch_fail;
    uint32_t backoff_s, next_in_s;
    int16_t lat100, lon100;       // request coordinates rounded to 0.01 degree (x100)
    bool aqi_ok;
    uint32_t alerts_sent;
} meteo_status_t;
void meteo_status(meteo_status_t *out);
/** Short reason for UIs when there is no data: "Weather is off", "Wi-Fi needed", "Loading...", or the last error.
 *  LVGL thread only (one static buffer); other threads use meteo_reason_copy. */
const char *meteo_reason(void);
/** Thread-safe variant of meteo_reason into the caller's buffer. */
void meteo_reason_copy(char *buf, size_t n);

// ---------- presentation helpers (tables, units from the config) ----------
/** English description of a WMO code ("Clear sky", "Light rain", ...); "Unknown" outside the table. */
const char *meteo_code_text(int wmo);
/** Same description in the UI language (device screens; the web API keeps the English one). LVGL thread. */
const char *meteo_code_label(int wmo);
typedef enum { METEO_ICON_SUN, METEO_ICON_MOON, METEO_ICON_PARTLY_DAY, METEO_ICON_PARTLY_NIGHT, METEO_ICON_CLOUD, METEO_ICON_FOG,
               METEO_ICON_DRIZZLE, METEO_ICON_RAIN, METEO_ICON_SNOW, METEO_ICON_THUNDER, METEO_ICON_COUNT } meteo_icon_t;
meteo_icon_t meteo_code_icon(int wmo, bool day);
/** Number only, no unit or degree sign (Montserrat has no U+00B0: the UI draws a small ring): "21", "-3", "70". Returns snprintf. */
int meteo_fmt_temp(char *buf, size_t n, int c10);
/** Unit letter for the temperature: "C" or "F". */
const char *meteo_temp_unit(void);
/** "12 km/h", "3.4 m/s", "7 kt", "8 mph". */
int meteo_fmt_wind(char *buf, size_t n, int kmh10);
/** "1013 hPa", "29.92 inHg". */
int meteo_fmt_press(char *buf, size_t n, int hpa10);

#ifdef __cplusplus
}
#endif
