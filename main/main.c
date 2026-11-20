// ESP Tracker: settings (NVS), Wi-Fi, web panel, GPS, launcher with apps.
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
#include "apps.h"
#include "esp_ota_ops.h"
#include "bootguard.h"
#include "esp_timer.h"

static const char *TAG = "tracker";

static void on_settings_changed(const settings_t *s)
{
    launcher_refresh_brightness();
    orient_set_mode(s->rotation);
}

// After an OTA update the new image stays "pending verify": if it crashes before this runs, the bootloader rolls back.
static void mark_valid_cb(void *arg)
{
    if (esp_ota_mark_app_valid_cancel_rollback() == ESP_OK) ESP_LOGI(TAG, "firmware marked valid");
}

void app_main(void)
{
    bootguard_start();  // before anything that can hang: a stuck display start is recovered by a restart
    ESP_ERROR_CHECK(settings_init());
    settings_t s;
    settings_get(&s);

    lv_display_t *disp = bsp_display_start();
    if (!disp) { ESP_LOGE(TAG, "display failed to start"); return; }
    bsp_display_brightness_set(s.brightness);
    settings_set_listener(on_settings_changed);

    apps_register_all();
    launcher_start();
    bootguard_ui_up();
    ESP_LOGI(TAG, "ui ok");

    imu_start();  // optional: the game reports "No IMU" if the sensor is missing
    power_start();
    orient_start(s.rotation);
    ESP_ERROR_CHECK(gps_start());
    ESP_ERROR_CHECK(flights_start());
    ESP_ERROR_CHECK(wifi_mgr_start());
    ha_start();  // Home Assistant client (idle until configured in the panel)
    timesync_start();  // SNTP: the clock shows the time once the network is up
    pcmon_start();     // PC monitor: reads the stats lines sent by tools/pc_agent.py over USB
    alarm_start();     // alarms + countdown timer (ring whatever is on the screen)
    notify_start();    // toast overlay for notifications
    calfeed_start();   // calendar (iCal) notifications; idle until enabled in the panel
    maptiles_start();  // map tile cache + downloader (needs Wi-Fi only when a tile is not cached yet)
    ESP_ERROR_CHECK(webui_start());
    static esp_timer_handle_t valid_timer;
    esp_timer_create_args_t va = {.callback = mark_valid_cb, .name = "mark_valid"};
    if (esp_timer_create(&va, &valid_timer) == ESP_OK) esp_timer_start_once(valid_timer, 20 * 1000000LL);
    launcher_open_start_app();  // last: the start app may use any of the services above
    ESP_LOGI(TAG, "startup complete");
}
