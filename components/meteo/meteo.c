// Weather worker: schedule, back-off, snapshot, status, rain alert. HTTPS in fetch.c, JSON in parse.c, config in meteo_cfg.c.
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "gps.h"
#include "i18n.h"
#include "meteo_internal.h"
#include "notify.h"
#include "settings.h"
#include "timesync.h"
#include "wifi_mgr.h"

static const char *TAG = "meteo";

#define TASK_STACK_BYTES 16384        // TLS handshake + cJSON; the stack lives in PSRAM and the task never writes flash
#define TASK_PRIO 2
#define TASK_CORE 0
#define IDLE_TICK_MS 30000            // re-check Wi-Fi / enable while there is nothing to do
#define MAX_WAIT_MS 60000             // also the period of the "location moved" check
#define BACKOFF_BASE_S 60
#define BACKOFF_MAX_S 1800
#define MOVE_KM 5.0
#define KM_PER_DEG 111.2
#define STALE_FACTOR 3
#define URL_BYTES 768
#define MIN_VALID_UNIX 1700000000LL   // before time sync the clock is near 1970
#define US_PER_S 1000000LL
#define REASON_OFF "Weather is off"
#define REASON_WIFI "Wi-Fi needed"
#define REASON_LOADING "Loading..."
#define REASON_NO_LOCATION "No location set"
#define REASON_TOO_LARGE "Answer too large"
#define RAIN_LOOKAHEAD_SLOTS 4        // 15-min steps after the current one: the next 60 minutes
#define RAIN_REARM_S (2 * 3600)
#define SECS_PER_QUARTER 900

#define FORECAST_URL_FMT                                                                                                  \
    "https://api.open-meteo.com/v1/forecast?latitude=%s&longitude=%s"                                                      \
    "&current=temperature_2m,apparent_temperature,relative_humidity_2m,weather_code,is_day,wind_speed_10m,wind_direction_10m," \
    "wind_gusts_10m,pressure_msl,cloud_cover,precipitation"                                                                \
    "&minutely_15=precipitation&forecast_minutely_15=8"                                                                    \
    "&hourly=temperature_2m,precipitation_probability,weather_code,wind_speed_10m&forecast_hours=24"                       \
    "&daily=weather_code,temperature_2m_max,temperature_2m_min,precipitation_probability_max,sunrise,sunset,uv_index_max"  \
    "&forecast_days=7&timeformat=unixtime&timezone=auto"
#define AQI_URL_FMT                                                                                                       \
    "https://air-quality-api.open-meteo.com/v1/air-quality?latitude=%s&longitude=%s"                                       \
    "&current=european_aqi,pm2_5,pm10&timeformat=unixtime&timezone=auto"

static SemaphoreHandle_t s_mx;        // guards everything below
static TaskHandle_t s_task;
static meteo_data_t *s_data;          // published snapshot (PSRAM)
static meteo_data_t *s_stage;         // parse target, only touched by the task (PSRAM)
static meteo_status_t s_st;           // enabled / paused / next_in_s are filled on demand
static uint32_t s_gen;
static bool s_force = true;           // fetch at the next opportunity
static int64_t s_next_us, s_last_try_us;
static uint32_t s_backoff_s;
static volatile bool s_paused;
static volatile bool s_wifi_up;
static char s_reason[METEO_ERR_LEN];  // meteo_reason(): single reader (LVGL thread)

// Task-only state.
static bool s_have_fetch_loc;
static double s_fetch_lat, s_fetch_lon;
static bool s_alert_armed = true;
static int64_t s_last_wet;            // unix seconds of the last forecast that showed rain

static void wake_task(void)
{
    if (s_task) xTaskNotifyGive(s_task);
}

void meteo_on_cfg_changed(const meteo_cfg_t *old_cfg, const meteo_cfg_t *new_cfg)
{
    if (!s_mx) return;
    xSemaphoreTake(s_mx, portMAX_DELAY);
    s_gen++;
    if ((new_cfg->enabled && !old_cfg->enabled) || (new_cfg->aqi_on && !old_cfg->aqi_on)) {
        s_force = true;
        s_backoff_s = 0;
    } else if (new_cfg->refresh_min != old_cfg->refresh_min && !s_backoff_s && s_next_us) {
        s_next_us = s_last_try_us + (int64_t)new_cfg->refresh_min * 60 * US_PER_S;
    }
    if (!new_cfg->aqi_on && s_data) { s_data->aqi = METEO_AQI_NONE; s_data->pm25_10 = s_data->pm10_10 = 0; s_st.aqi_ok = false; }
    xSemaphoreGive(s_mx);
    wake_task();
}

void meteo_set_paused(bool paused)
{
    s_paused = paused;
    if (!paused) wake_task();
}

void meteo_refresh_now(void)
{
    if (!s_mx) return;
    xSemaphoreTake(s_mx, portMAX_DELAY);
    s_force = true;
    s_backoff_s = 0;
    xSemaphoreGive(s_mx);
    wake_task();
}

// ---------- data access ----------
bool meteo_get(meteo_data_t *out)
{
    if (!s_mx) return false;
    xSemaphoreTake(s_mx, portMAX_DELAY);
    bool ok = s_data->valid;
    if (ok) *out = *s_data;
    xSemaphoreGive(s_mx);
    return ok;
}

uint32_t meteo_generation(void) { return s_gen; }

bool meteo_is_stale(const meteo_data_t *d)
{
    meteo_cfg_t c;
    meteo_cfg_get(&c);
    return !d->valid || (int64_t)time(NULL) - d->fetched > (int64_t)STALE_FACTOR * c.refresh_min * 60;
}

void meteo_status(meteo_status_t *out)
{
    meteo_cfg_t c;
    meteo_cfg_get(&c);
    memset(out, 0, sizeof(*out));
    if (!s_mx) return;
    xSemaphoreTake(s_mx, portMAX_DELAY);
    *out = s_st;
    out->backoff_s = s_backoff_s;
    int64_t left = s_next_us - esp_timer_get_time();
    out->next_in_s = s_force ? 0 : (left > 0 ? (uint32_t)(left / US_PER_S) : 0);
    xSemaphoreGive(s_mx);
    out->enabled = c.enabled;
    out->paused = s_paused;
}

// Thread-safe: copies the text into the caller's buffer under the mutex.
void meteo_reason_copy(char *buf, size_t n)
{
    if (!buf || !n) return;
    meteo_cfg_t c;
    meteo_cfg_get(&c);
    const char *fixed = !c.enabled ? REASON_OFF : !s_wifi_up ? REASON_WIFI : !s_mx ? REASON_LOADING : NULL;
    if (fixed) { strlcpy(buf, fixed, n); return; }
    xSemaphoreTake(s_mx, portMAX_DELAY);
    strlcpy(buf, s_st.last_err[0] ? s_st.last_err : REASON_LOADING, n);
    xSemaphoreGive(s_mx);
}

// LVGL thread only: not safe against a second reader, the result lives in one static buffer (use meteo_reason_copy elsewhere)
const char *meteo_reason(void)
{
    meteo_reason_copy(s_reason, sizeof(s_reason));
    if (!i18n_is_pl()) return s_reason;
    // The stored reasons are English (also served by the API); the device shows the Polish form of the fixed ones.
    static const char *const k_reason[][LANG_COUNT] = {
        I18N_PAIR(REASON_OFF, "Pogoda wyłączona"),
        I18N_PAIR(REASON_WIFI, "Wymagane Wi-Fi"),
        I18N_PAIR(REASON_LOADING, "Wczytywanie..."),
        I18N_PAIR(REASON_NO_LOCATION, "Brak lokalizacji"),
        I18N_PAIR(REASON_TOO_LARGE, "Odpowiedź za duża"),
    };
    for (size_t i = 0; i < sizeof(k_reason) / sizeof(k_reason[0]); i++)
        if (strcmp(s_reason, k_reason[i][LANG_EN]) == 0) { strlcpy(s_reason, k_reason[i][LANG_PL], sizeof(s_reason)); break; }
    return s_reason;
}

// ---------- rain alert ----------
static void rain_alert_check(const meteo_cfg_t *cfg, const meteo_data_t *d, int64_t now)
{
    const uint16_t thr = cfg->rain_alert_mm10;
    bool wet = d->now.precip_mm10 > 0 || d->rain.mm10[0] >= thr;
    int hit = 0;
    for (int k = 1; k < METEO_RAIN15; k++) {
        if (d->rain.mm10[k] < thr) continue;
        wet = true;
        if (!hit && k <= RAIN_LOOKAHEAD_SLOTS) hit = k;
    }
    if (!s_alert_armed && s_last_wet && now - s_last_wet >= RAIN_REARM_S) s_alert_armed = true;
    if (cfg->rain_alert && s_alert_armed && d->rain.mm10[0] < thr && hit) {
        ui_cfg_t u;
        uicfg_get(&u);
        int mm10 = d->rain.mm10[hit];
        int mins = (int)((d->rain.t0 + (int64_t)hit * SECS_PER_QUARTER - now + 30) / 60);
        if (mins < 1) mins = 1;
        if (timesync_is_night_cfg(&u)) {
            ESP_LOGI(TAG, "rain alert suppressed at night (~%d min, %d.%d mm)", mins, mm10 / 10, mm10 % 10);
        } else {
            char text[64];
            snprintf(text, sizeof(text), TR("Rain in ~%d min (%d.%d mm)", "Deszcz za ok. %d min (%d.%d mm)"), mins, mm10 / 10, mm10 % 10);
            notify_push(TR("Rain", "Deszcz"), text, true);
            s_alert_armed = false;
            xSemaphoreTake(s_mx, portMAX_DELAY);
            s_st.alerts_sent++;
            xSemaphoreGive(s_mx);
            ESP_LOGI(TAG, "rain alert sent: ~%d min, %d.%d mm", mins, mm10 / 10, mm10 % 10);
        }
    }
    if (wet) s_last_wet = now;
}

// ---------- one download cycle ----------
static void fmt_coord(char *buf, size_t n, int v100)
{
    snprintf(buf, n, "%s%d.%02d", v100 < 0 ? "-" : "", abs(v100) / 100, abs(v100) % 100);
}

static void describe_failure(esp_err_t e, int http, char *err, size_t n)
{
    if (e == ESP_ERR_INVALID_SIZE) snprintf(err, n, "%s", REASON_TOO_LARGE);
    else if (http > 0 && http != 200) snprintf(err, n, "HTTP %d", http);
    else snprintf(err, n, "Network: %s", esp_err_to_name(e));
}

static void record_failure(int http, const char *err)
{
    int64_t now_us = esp_timer_get_time();
    xSemaphoreTake(s_mx, portMAX_DELAY);
    s_backoff_s = s_backoff_s ? (s_backoff_s * 2 > BACKOFF_MAX_S ? BACKOFF_MAX_S : s_backoff_s * 2) : BACKOFF_BASE_S;
    s_next_us = now_us + (int64_t)s_backoff_s * US_PER_S;
    s_st.last_http = http;
    s_st.fetch_fail++;
    strlcpy(s_st.last_err, err, sizeof(s_st.last_err));
    uint32_t backoff = s_backoff_s;
    xSemaphoreGive(s_mx);
    ESP_LOGW(TAG, "update failed: %s (HTTP %d), retry in %u s", err, http, (unsigned)backoff);
}

// Downloads and parses the forecast into s_stage. On failure err is filled and *http holds the status.
static bool load_forecast(const char *lat, const char *lon, int *http, uint32_t *bytes, uint32_t *parse_ms, char *err)
{
    char url[URL_BYTES];
    meteo_dl_t dl;
    snprintf(url, sizeof(url), FORECAST_URL_FMT, lat, lon);
    esp_err_t e = meteo_fetch(url, &dl);
    *http = dl.status;
    if (e != ESP_OK) { describe_failure(e, dl.status, err, METEO_ERR_LEN); return false; }
    *bytes = (uint32_t)dl.len;
    int64_t t0 = esp_timer_get_time();
    bool ok = meteo_parse_forecast(dl.buf, (int64_t)time(NULL), s_stage, err, METEO_ERR_LEN);
    *parse_ms = (uint32_t)((esp_timer_get_time() - t0) / 1000);
    meteo_dl_free(&dl);
    return ok;
}

// Optional second call; a failure only costs the air-quality block.
static bool load_aqi(const char *lat, const char *lon)
{
    char url[URL_BYTES], err[METEO_ERR_LEN] = "";
    meteo_dl_t dl;
    snprintf(url, sizeof(url), AQI_URL_FMT, lat, lon);
    esp_err_t e = meteo_fetch(url, &dl);
    if (e != ESP_OK) { describe_failure(e, dl.status, err, sizeof(err)); }
    else {
        bool ok = meteo_parse_aqi(dl.buf, s_stage, err, sizeof(err));
        meteo_dl_free(&dl);
        if (ok) return true;
    }
    ESP_LOGW(TAG, "air quality skipped: %s", err);
    return false;
}

static void commit_ok(const meteo_cfg_t *cfg, int64_t now, uint32_t bytes, uint32_t parse_ms, bool aqi_ok)
{
    int64_t now_us = esp_timer_get_time();
    xSemaphoreTake(s_mx, portMAX_DELAY);
    if (!aqi_ok && cfg->aqi_on) {  // keep the last good air quality; status.aqi_ok still reports the failure
        s_stage->aqi = s_data->aqi;
        s_stage->pm25_10 = s_data->pm25_10;
        s_stage->pm10_10 = s_data->pm10_10;
    }
    *s_data = *s_stage;
    s_data->fetched = now;
    s_gen++;
    s_backoff_s = 0;
    s_next_us = now_us + (int64_t)cfg->refresh_min * 60 * US_PER_S;
    s_st.last_ok = now;
    s_st.last_http = 200;
    s_st.last_err[0] = 0;
    s_st.bytes = bytes;
    s_st.parse_ms = parse_ms;
    s_st.fetch_ok++;
    s_st.aqi_ok = aqi_ok;
    xSemaphoreGive(s_mx);
    ESP_LOGI(TAG, "update ok: %u bytes, parse %u ms, %d h, %d d%s", (unsigned)bytes, (unsigned)parse_ms, s_stage->n_hours,
             s_stage->n_days, cfg->aqi_on ? (aqi_ok ? ", aqi ok" : ", aqi failed") : "");
}

static void run_cycle(const meteo_cfg_t *cfg, double lat, double lon)
{
    int lat100 = (int)lround(lat * 100), lon100 = (int)lround(lon * 100);
    char slat[16], slon[16], err[METEO_ERR_LEN] = "";
    fmt_coord(slat, sizeof(slat), lat100);
    fmt_coord(slon, sizeof(slon), lon100);
    xSemaphoreTake(s_mx, portMAX_DELAY);
    s_force = false;
    s_last_try_us = esp_timer_get_time();
    s_st.last_try = (int64_t)time(NULL);
    s_st.lat100 = (int16_t)lat100;
    s_st.lon100 = (int16_t)lon100;
    xSemaphoreGive(s_mx);
    s_have_fetch_loc = true;
    s_fetch_lat = lat;
    s_fetch_lon = lon;

    int http = 0;
    uint32_t bytes = 0, parse_ms = 0;
    if (!load_forecast(slat, slon, &http, &bytes, &parse_ms, err)) { record_failure(http, err); return; }
    // No second TLS handshake once paused (the old air quality is kept).
    bool aqi_ok = cfg->aqi_on && !s_paused && load_aqi(slat, slon);
    int64_t now = (int64_t)time(NULL);
    commit_ok(cfg, now, bytes, parse_ms, aqi_ok);
    rain_alert_check(cfg, s_stage, now);
}

// ---------- task ----------
static bool location_valid(double *lat, double *lon)
{
    const char *src;  // required by location_get, not needed here
    location_get(lat, lon, &src);
    return *lat >= -90 && *lat <= 90 && *lon >= -180 && *lon <= 180 && (*lat != 0 || *lon != 0);
}

static bool moved_far(double lat, double lon)
{
    if (!s_have_fetch_loc) return false;
    double dy = (lat - s_fetch_lat) * KM_PER_DEG;
    double dx = (lon - s_fetch_lon) * KM_PER_DEG * cos(lat * M_PI / 180.0);
    return dx * dx + dy * dy > MOVE_KM * MOVE_KM;
}

// One scheduler step; returns how long the task may sleep.
static uint32_t schedule_step(void)
{
    meteo_cfg_t cfg;
    wifi_status_t ws;
    double lat, lon;
    meteo_cfg_get(&cfg);
    wifi_mgr_get_status(&ws);
    s_wifi_up = ws.sta_connected;
    if (!cfg.enabled || s_paused || !ws.sta_connected || (int64_t)time(NULL) < MIN_VALID_UNIX) return IDLE_TICK_MS;
    if (!location_valid(&lat, &lon)) {
        xSemaphoreTake(s_mx, portMAX_DELAY);
        strlcpy(s_st.last_err, REASON_NO_LOCATION, sizeof(s_st.last_err));
        xSemaphoreGive(s_mx);
        return IDLE_TICK_MS;
    }
    if (moved_far(lat, lon)) {
        ESP_LOGI(TAG, "location moved over %d km, refreshing", (int)MOVE_KM);
        meteo_refresh_now();
    }
    xSemaphoreTake(s_mx, portMAX_DELAY);
    int64_t left_us = s_force ? 0 : s_next_us - esp_timer_get_time();
    xSemaphoreGive(s_mx);
    if (left_us <= 0) {
        run_cycle(&cfg, lat, lon);
        return 0;
    }
    int64_t ms = left_us / 1000 + 1;
    return ms > MAX_WAIT_MS ? MAX_WAIT_MS : (uint32_t)ms;
}

static void meteo_task(void *arg)
{
    (void)arg;
    for (;;) {
        uint32_t wait_ms = schedule_step();
        if (wait_ms) ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(wait_ms));
    }
}

esp_err_t meteo_start(void)
{
    if (s_mx) return ESP_OK;
    esp_err_t e = meteo_cfg_init();
    if (e != ESP_OK) { ESP_LOGE(TAG, "config init failed: %s", esp_err_to_name(e)); return e; }
    s_mx = xSemaphoreCreateMutex();
    s_data = heap_caps_calloc(1, sizeof(*s_data), MALLOC_CAP_SPIRAM);
    s_stage = heap_caps_calloc(1, sizeof(*s_stage), MALLOC_CAP_SPIRAM);
    if (s_data) s_data->aqi = METEO_AQI_NONE;
    if (s_mx && s_data && s_stage &&
        xTaskCreatePinnedToCoreWithCaps(meteo_task, "meteo", TASK_STACK_BYTES, NULL, TASK_PRIO, &s_task, TASK_CORE,
                                        MALLOC_CAP_SPIRAM) == pdPASS) {
        meteo_cfg_t c;
        meteo_cfg_get(&c);
        ESP_LOGI(TAG, "weather ready (%s)", c.enabled ? "on" : "off");
        return ESP_OK;
    }
    ESP_LOGE(TAG, "init failed (out of memory)");
    SemaphoreHandle_t mx = s_mx;
    s_task = NULL;
    s_mx = NULL;  // marks "not started" for the public calls
    if (mx) vSemaphoreDelete(mx);
    heap_caps_free(s_data);
    heap_caps_free(s_stage);
    s_data = s_stage = NULL;
    return ESP_ERR_NO_MEM;
}
