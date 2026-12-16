// Internet radio in the panel: JSON for the station list and the player state, applied from the panel and from backups.
#include <string.h>
#include "webui_priv.h"
#include "radio.h"
#include "settings.h"
#include "cJSON.h"
#include "esp_log.h"

static const char *TAG = "webui";

static const char *const STATE_NAME[] = {"idle", "connecting", "buffering", "playing", "error"};

cJSON *webui_radio_stations_json(void)
{
    radio_station_t st[RADIO_MAX_STATIONS];
    const int n = radio_stations_get(st);
    cJSON *a = cJSON_CreateArray();
    for (int i = 0; i < n; i++) {
        cJSON *s = cJSON_CreateObject();
        cJSON_AddStringToObject(s, "name", st[i].name);
        cJSON_AddStringToObject(s, "url", st[i].url);
        cJSON_AddItemToArray(a, s);
    }
    return a;
}

cJSON *webui_radio_json(bool with_stations)
{
    radio_status_t rs;
    radio_get_status(&rs);
    ui_cfg_t u;
    uicfg_get(&u);
    cJSON *o = cJSON_CreateObject();
    if (with_stations) cJSON_AddItemToObject(o, "stations", webui_radio_stations_json());
    cJSON_AddStringToObject(o, "state", STATE_NAME[rs.state]);
    cJSON_AddNumberToObject(o, "station", rs.station);
    cJSON_AddNumberToObject(o, "volume", u.volume);
    cJSON_AddStringToObject(o, "error", rs.error);
    cJSON_AddNumberToObject(o, "bitrate_kbps", rs.bitrate_kbps);
    cJSON_AddNumberToObject(o, "sample_rate", rs.sample_rate);
    cJSON_AddNumberToObject(o, "buffer_pct", rs.buffer_pct);
    cJSON_AddNumberToObject(o, "bytes", rs.bytes);
    cJSON_AddNumberToObject(o, "underruns", rs.underruns);
    cJSON_AddNumberToObject(o, "decode_errors", rs.decode_errors);
    cJSON_AddNumberToObject(o, "reconnects", rs.reconnects);
    cJSON_AddNumberToObject(o, "http_status", rs.http_status);
    cJSON_AddNumberToObject(o, "radio_nvs_writes", rs.nvs_writes);
    cJSON_AddNumberToObject(o, "radio_nvs_errors", rs.nvs_errors);
    return o;
}

// Applies {"stations":[{name,url}...]}. ESP_ERR_INVALID_ARG: an entry has an over-long or invalid URL, or the list is empty.
esp_err_t webui_radio_apply_json(cJSON *j)
{
    cJSON *arr = cJSON_GetObjectItem(j, "stations");
    if (!cJSON_IsArray(arr)) return ESP_ERR_INVALID_ARG;
    radio_station_t st[RADIO_MAX_STATIONS];
    int n = 0;
    cJSON *it;
    cJSON_ArrayForEach(it, arr)
    {
        cJSON *nm = cJSON_GetObjectItem(it, "name"), *url = cJSON_GetObjectItem(it, "url");
        if (!cJSON_IsString(nm) || !cJSON_IsString(url)) continue;
        if (n >= RADIO_MAX_STATIONS) return ESP_ERR_INVALID_ARG;
        if (strlen(url->valuestring) >= RADIO_URL_LEN) return ESP_ERR_INVALID_ARG;  // a cut URL would point somewhere else
        memset(&st[n], 0, sizeof(st[n]));
        strlcpy(st[n].name, nm->valuestring, sizeof(st[n].name));  // a display name: cutting is harmless
        strlcpy(st[n].url, url->valuestring, sizeof(st[n].url));
        n++;
    }
    const esp_err_t r = radio_stations_set(st, n);
    if (r == ESP_OK) ESP_LOGI(TAG, "radio: %d station(s) saved", n);
    return r;
}
