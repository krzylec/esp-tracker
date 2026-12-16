// ESP Tracker: settings (NVS), Wi-Fi, web panel, GPS, launcher with apps.
#include <stdatomic.h>
#include "esp_log.h"
#include "bsp/esp-bsp.h"
#include "lvgl.h"
#include "settings.h"
#include "wifi_mgr.h"
#include "webui.h"
#include "gps.h"
#include "flights.h"
#include "maptiles.h"
#include "imu.h"
#include "power.h"
#include "orient.h"
#include "launcher.h"
#include "timesync.h"
#include "alarm.h"
#include "notify.h"
#include "calfeed.h"
#include "ha.h"
#include "pcmon.h"
#include "meteo.h"
#include "apps.h"
#include "radio.h"
#include "esp_ota_ops.h"
#include "bootguard.h"
#include "esp_timer.h"

static const char *TAG = "tracker";

#define MARK_VALID_AFTER_US (20 * 1000000LL)  // the image must also survive this long
#define MARK_VALID_GIVEUP_US (90 * 1000000LL)
#define MARK_VALID_POLL_US (1000000LL)

static atomic_bool s_wifi_up, s_webui_up;
static esp_timer_handle_t s_valid_timer;

static void on_settings_changed(const settings_t *s)
{
    launcher_refresh_brightness();
    orient_set_mode(s->rotation);
}

// A service whose failure only removes its own feature: log why and go on, instead of rebooting into the same fault.
static void optional_service(const char *name, esp_err_t err)
{
    if (err != ESP_OK) ESP_LOGE(TAG, "%s failed to start: %s - continuing without it", name, esp_err_to_name(err));
}

// After an OTA update the new image stays "pending verify": if it crashes before this marks it valid, the bootloader rolls back.
// It is marked only once the services the device cannot do without are really up (not merely after a fixed time) and start-up is
// complete. This is the only place that cancels the rollback.
static void mark_valid_cb(void *arg)
{
    const int64_t now = esp_timer_get_time();
    const bool ready = atomic_load(&s_wifi_up) && atomic_load(&s_webui_up) && bootguard_startup_is_done();
    if (ready && now >= MARK_VALID_AFTER_US) {
        esp_err_t err = esp_ota_mark_app_valid_cancel_rollback();
        if (err == ESP_OK) ESP_LOGI(TAG, "firmware marked valid");
        else ESP_LOGW(TAG, "marking the firmware valid failed: %s", esp_err_to_name(err));
        esp_timer_stop(s_valid_timer);
    } else if (now >= MARK_VALID_GIVEUP_US) {
        ESP_LOGW(TAG, "firmware NOT marked valid: wifi %d, webui %d, startup complete %d", (int)atomic_load(&s_wifi_up),
                 (int)atomic_load(&s_webui_up), (int)bootguard_startup_is_done());
        esp_timer_stop(s_valid_timer);
    }
}

// Created before any step that can hang, so a stuck start-up leaves the image unvalidated (rollback) instead of validated by a bare timer.
static void start_mark_valid_timer(void)
{
    esp_timer_create_args_t va = {.callback = mark_valid_cb, .name = "mark_valid"};
    esp_err_t err = esp_timer_create(&va, &s_valid_timer);
    if (err == ESP_OK) err = esp_timer_start_periodic(s_valid_timer, MARK_VALID_POLL_US);
    if (err != ESP_OK) ESP_LOGE(TAG, "mark-valid timer not running (%s): the firmware stays unvalidated", esp_err_to_name(err));
}

void app_main(void)
{
    bootguard_start();  // before anything that can hang: a stuck display start is recovered by a restart
    start_mark_valid_timer();
    ESP_ERROR_CHECK(settings_init());  // mandatory: everything else reads the settings
    settings_t s;
    settings_get(&s);

    lv_display_t *disp = bsp_display_start();
    if (!disp) { ESP_LOGE(TAG, "display failed to start"); return; }
    esp_err_t bl = bsp_display_brightness_set(s.brightness);
    if (bl != ESP_OK) ESP_LOGW(TAG, "initial brightness not applied: %s (the launcher retries)", esp_err_to_name(bl));
    settings_set_listener(on_settings_changed);

    radio_init();  // station list + speaker hook; the stream itself only starts from the radio app or the panel
    apps_register_all();
    launcher_start();
    bootguard_ui_up();
    ESP_LOGI(TAG, "ui ok");

    imu_start();  // optional: the game reports "No IMU" if the sensor is missing
    optional_service("power", power_start());
    orient_start(s.rotation);
    optional_service("gps", gps_start());
    optional_service("flights", flights_start());
    esp_err_t wifi_err = wifi_mgr_start();
    optional_service("wifi", wifi_err);
    atomic_store(&s_wifi_up, wifi_err == ESP_OK);
    ha_start();  // Home Assistant client (idle until configured in the panel)
    timesync_start();  // SNTP: the clock shows the time once the network is up
    pcmon_start();     // PC monitor: reads the stats lines sent by tools/pc_agent.py over USB
    alarm_start();     // alarms + countdown timer (ring whatever is on the screen)
    notify_start();    // toast overlay for notifications
    calfeed_start();   // calendar (iCal) notifications; idle until enabled in the panel
    optional_service("meteo", meteo_start());  // Open-Meteo weather for the radar center; idle until Wi-Fi is up
    optional_service("maptiles", maptiles_start());  // map tile cache + downloader (needs Wi-Fi only when a tile is not cached yet)
    esp_err_t web_err = webui_start();
    optional_service("webui", web_err);
    atomic_store(&s_webui_up, web_err == ESP_OK);
    launcher_open_start_app();  // last: the start app may use any of the services above
    // Wi-Fi and the panel are what the device cannot do without (settings, OTA): without them the guard stays armed, restarts, and an
    // unvalidated OTA image rolls back.
    if (wifi_err == ESP_OK && web_err == ESP_OK) {
        bootguard_startup_done();
        ESP_LOGI(TAG, "startup complete");
    } else {
        ESP_LOGE(TAG, "startup incomplete (wifi %s, webui %s): boot guard stays armed", esp_err_to_name(wifi_err), esp_err_to_name(web_err));
    }
}
