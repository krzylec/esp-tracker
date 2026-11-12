#include "timesync.h"
#include "settings.h"
#include "esp_netif_sntp.h"
#include "esp_log.h"

static const char *TAG = "timesync";

esp_err_t timesync_start(void)
{
    esp_sntp_config_t cfg = ESP_NETIF_SNTP_DEFAULT_CONFIG("pool.ntp.org");
    esp_err_t r = esp_netif_sntp_init(&cfg);  // retries by itself until the network is up
    ESP_LOGI(TAG, "sntp started: %s", esp_err_to_name(r));
    return r;
}

bool timesync_get(struct tm *out)
{
    time_t now = time(NULL);
    if (now < 1700000000) return false;  // clock not set yet
    localtime_r(&now, out);
    return true;
}

bool timesync_is_night_cfg(const ui_cfg_t *u)
{
    struct tm t;
    if (!u->night_on || u->night_start_h == u->night_end_h || !timesync_get(&t)) return false;
    const int h = t.tm_hour;
    return u->night_start_h < u->night_end_h ? (h >= u->night_start_h && h < u->night_end_h)
                                             : (h >= u->night_start_h || h < u->night_end_h);
}

bool timesync_is_night(void)
{
    ui_cfg_t u;
    uicfg_get(&u);
    return timesync_is_night_cfg(&u);
}
