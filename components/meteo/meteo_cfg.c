// Weather config: NVS blob "meteocfg", sanitize, migration by blob length, deferred write (500 ms, esp_timer task = internal stack).
#include <stddef.h>
#include <string.h>
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "meteo_internal.h"
#include "nvs.h"

static const char *TAG = "meteo";

#define NS "tracker"
#define KEY "meteocfg"
#define WRITE_DELAY_US 500000
#define CFG_V1_LEN 12  // first stored layout; a shorter blob is not ours

static SemaphoreHandle_t s_mx;
static esp_timer_handle_t s_wtimer;
static meteo_cfg_t s_cfg;
static bool s_pending;   // a change is not yet in NVS; plain flag: set by meteo_cfg_set, cleared by write_now

// The on-device Settings cycles these values; every entry path (API, NVS, UI) snaps to them.
static const uint8_t k_refresh_steps[] = {10, 15, 20, 30, 60};

static uint8_t snap_refresh(uint8_t v, uint8_t def)
{
    if (v < METEO_REFRESH_MIN || v > METEO_REFRESH_MAX) return def;
    uint8_t best = k_refresh_steps[0];
    for (size_t i = 1; i < sizeof(k_refresh_steps); i++) {
        int dn = (int)v - best, dc = (int)v - k_refresh_steps[i];
        if ((dc < 0 ? -dc : dc) < (dn < 0 ? -dn : dn)) best = k_refresh_steps[i];
    }
    return best;
}

void meteo_cfg_defaults(meteo_cfg_t *out)
{
    *out = (meteo_cfg_t){.enabled = 1, .refresh_min = METEO_REFRESH_DEF, .unit_temp = METEO_TEMP_C, .unit_wind = METEO_WIND_KMH,
                         .unit_press = METEO_PRESS_HPA, .radar_widget = METEO_WIDGET_TEMP, .radar_widget_saver = 0, .wind_ring = 1,
                         .rain_alert = 1, .rain_alert_mm10 = METEO_RAIN_MM10_DEF, .aqi_on = 0, .reserved = 0,
                         .widget_size = METEO_WSIZE_DEF, .wx_icon = {METEO_WI_TEMP}, .widget_bright = METEO_WBRIGHT_DEF, .widget_pos = METEO_WPOS_AUTO,
                         .scale_ver = METEO_SCALE_V2};
}

static uint8_t clamp_u8(uint8_t v, uint8_t lo, uint8_t hi, uint8_t def) { return v < lo || v > hi ? def : v; }

uint8_t meteo_scale_migrate(uint8_t old_pct)
{
    const int v = (old_pct * 100 + 75) / 150;   // rounded
    return (uint8_t)(v < METEO_WSIZE_MIN ? METEO_WSIZE_MIN : v > METEO_WSIZE_MAX ? METEO_WSIZE_MAX : v);
}

// Single place that makes any config (NVS, API, UI) valid.
static void sanitize(meteo_cfg_t *c)
{
    meteo_cfg_t d;
    meteo_cfg_defaults(&d);
    c->enabled = c->enabled ? 1 : 0;
    c->refresh_min = snap_refresh(c->refresh_min, d.refresh_min);
    c->unit_temp = clamp_u8(c->unit_temp, 0, METEO_TEMP_COUNT - 1, d.unit_temp);
    c->unit_wind = clamp_u8(c->unit_wind, 0, METEO_WIND_COUNT - 1, d.unit_wind);
    c->unit_press = clamp_u8(c->unit_press, 0, METEO_PRESS_COUNT - 1, d.unit_press);
    c->radar_widget = clamp_u8(c->radar_widget, 0, METEO_WIDGET_COUNT - 1, d.radar_widget);
    c->radar_widget_saver = c->radar_widget_saver ? 1 : 0;
    c->wind_ring = c->wind_ring ? 1 : 0;
    c->rain_alert = c->rain_alert ? 1 : 0;
    c->rain_alert_mm10 = clamp_u8(c->rain_alert_mm10, METEO_RAIN_MM10_MIN, METEO_RAIN_MM10_MAX, d.rain_alert_mm10);
    c->aqi_on = c->aqi_on ? 1 : 0;
    c->reserved = 0;
    c->widget_size = clamp_u8(c->widget_size, METEO_WSIZE_MIN, METEO_WSIZE_MAX, d.widget_size);
    c->widget_bright = clamp_u8(c->widget_bright, METEO_WBRIGHT_MIN, METEO_WBRIGHT_MAX, d.widget_bright);
    c->widget_pos = clamp_u8(c->widget_pos, 0, METEO_WPOS_COUNT - 1, d.widget_pos);
    for (int i = 0; i < METEO_ICON_SLOTS; i++) {
        c->wx_icon[i] = clamp_u8(c->wx_icon[i], 0, METEO_WI_COUNT - 1, METEO_WI_NONE);
        for (int j = 0; j < i; j++)
            if (c->wx_icon[i] && c->wx_icon[i] == c->wx_icon[j]) c->wx_icon[i] = METEO_WI_NONE;  // one widget once
    }
    // the marker belongs to the code: values from NVS were migrated before this, API / UI copies carry it from meteo_cfg_get
    c->scale_ver = METEO_SCALE_V2;
    c->widget_flags &= METEO_WF_MASK;
}

static void write_now(void)
{
    meteo_cfg_t c;
    xSemaphoreTake(s_mx, portMAX_DELAY);
    c = s_cfg;
    s_pending = false;
    xSemaphoreGive(s_mx);
    nvs_handle_t h;
    esp_err_t e = nvs_open(NS, NVS_READWRITE, &h);
    if (e != ESP_OK) { ESP_LOGE(TAG, "NVS open for write failed: %s", esp_err_to_name(e)); return; }
    e = nvs_set_blob(h, KEY, &c, sizeof(c));
    if (e == ESP_OK) e = nvs_commit(h);
    if (e != ESP_OK) ESP_LOGE(TAG, "NVS write failed: %s", esp_err_to_name(e));
    nvs_close(h);
}

static void write_cb(void *arg) { (void)arg; write_now(); }

static void load_config(void)
{
    meteo_cfg_defaults(&s_cfg);
    nvs_handle_t h;
    if (nvs_open(NS, NVS_READONLY, &h) != ESP_OK) return;
    meteo_cfg_t tmp;
    meteo_cfg_defaults(&tmp);
    size_t len = sizeof(tmp);
    // A shorter (older) blob keeps the defaults for fields appended later; a longer one fails with INVALID_LENGTH and is ignored.
    if (nvs_get_blob(h, KEY, &tmp, &len) == ESP_OK && len >= CFG_V1_LEN && len <= sizeof(tmp)) {
        if (len < offsetof(meteo_cfg_t, widget_size)) {
            // v1 blob: the widget mode chose what the radar showed, the strip slots carry it now
            tmp.wx_icon[0] = tmp.radar_widget != METEO_WIDGET_OFF ? METEO_WI_TEMP : METEO_WI_NONE;
            tmp.wx_icon[1] = tmp.radar_widget == METEO_WIDGET_TEMP_WIND ? METEO_WI_WIND : METEO_WI_NONE;
        }
        // A blob that holds widget_size but not the v2 marker (old wx_line bytes, or too short to have the field) is in the v1 scale.
        const bool v1_scale = len > offsetof(meteo_cfg_t, widget_size) && (len <= offsetof(meteo_cfg_t, scale_ver) || tmp.scale_ver != METEO_SCALE_V2);
        if (v1_scale) {
            tmp.widget_flags = 0;   // the byte held an old wx_line id before the marker existed
            const uint8_t old_pct = tmp.widget_size;
            if (old_pct >= METEO_WSIZE_V1_MIN && old_pct <= METEO_WSIZE_V1_MAX) {   // anything else is corrupt: sanitize() resets it
                tmp.widget_size = meteo_scale_migrate(old_pct);
                ESP_LOGI(TAG, "meteo: scale migrated old=%u new=%u", (unsigned)old_pct, (unsigned)tmp.widget_size);
            }
        }
        sanitize(&tmp);
        s_cfg = tmp;
        if (v1_scale) {
            // saved through the normal deferred write (esp_timer task); meteo_flush() writes it too if the timer fails
            s_pending = true;
            const esp_err_t e = esp_timer_start_once(s_wtimer, WRITE_DELAY_US);
            if (e != ESP_OK) ESP_LOGE(TAG, "migrated config write not armed, stays pending until flush: %s", esp_err_to_name(e));
        }
    }
    nvs_close(h);
}

esp_err_t meteo_cfg_init(void)
{
    if (s_mx) return ESP_OK;
    SemaphoreHandle_t mx = xSemaphoreCreateMutex();
    const esp_timer_create_args_t wa = {.callback = write_cb, .name = "meteo_save"};
    esp_err_t e = mx ? esp_timer_create(&wa, &s_wtimer) : ESP_ERR_NO_MEM;
    if (e != ESP_OK) {
        if (mx) vSemaphoreDelete(mx);
        s_wtimer = NULL;
        return e;
    }
    s_mx = mx;
    load_config();
    return ESP_OK;
}

void meteo_cfg_get(meteo_cfg_t *out)
{
    if (!s_mx) { meteo_cfg_defaults(out); return; }
    xSemaphoreTake(s_mx, portMAX_DELAY);
    *out = s_cfg;
    xSemaphoreGive(s_mx);
}

esp_err_t meteo_cfg_set(const meteo_cfg_t *in)
{
    if (!s_mx || !in) return ESP_ERR_INVALID_STATE;
    meteo_cfg_t tmp = *in, old;
    sanitize(&tmp);
    xSemaphoreTake(s_mx, portMAX_DELAY);
    old = s_cfg;
    s_cfg = tmp;
    xSemaphoreGive(s_mx);
    s_pending = true;           // meteo_flush() writes it even when the delayed write could not be armed
    esp_err_t e = esp_timer_stop(s_wtimer);   // a newer change re-arms the delay
    if (e != ESP_OK && e != ESP_ERR_INVALID_STATE) ESP_LOGE(TAG, "write timer stop failed: %s", esp_err_to_name(e));
    e = esp_timer_start_once(s_wtimer, WRITE_DELAY_US);
    if (e != ESP_OK) ESP_LOGE(TAG, "write timer start failed, change stays pending until flush: %s", esp_err_to_name(e));
    meteo_on_cfg_changed(&old, &tmp);
    return ESP_OK;
}

void meteo_flush(void)
{
    if (!s_wtimer) return;
    if (esp_timer_is_active(s_wtimer)) esp_timer_stop(s_wtimer);
    if (s_pending) write_now();
}
