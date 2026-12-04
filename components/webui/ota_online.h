#pragma once
// Internal to the webui component: online firmware update from GitHub Releases (check, then signed install).
#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

typedef enum { OTA_ONLINE_IDLE, OTA_ONLINE_CHECKING, OTA_ONLINE_DOWNLOADING, OTA_ONLINE_INSTALLING, OTA_ONLINE_ERROR } ota_online_state_t;

typedef struct {
    char current[24];
    char latest[24];  // "" until a check succeeded
    bool available;   // newer, with a usable image and signature asset
    char notes[608];
    uint32_t size;
    int checked_ago_s;  // -1 when never
    ota_online_state_t state;
    int progress;  // 0-100 while downloading
    char error[96];
} ota_online_info_t;

typedef struct {
    esp_err_t last_check;
    int last_http_status;
    esp_err_t last_install;
    uint32_t bytes;
    uint32_t ms;
    char reason[96];
} ota_online_diag_t;

void ota_online_get(ota_online_info_t *out);
void ota_online_diag(ota_online_diag_t *out);
/** Starts an asynchronous check. ESP_ERR_INVALID_STATE: an update operation is running; ESP_ERR_NOT_FINISHED: rate limited
 *  (one per 30 s); ESP_ERR_NO_MEM: no worker. */
esp_err_t ota_online_check(void);
/** Starts installing the release cached by the last successful check (the caller never supplies a URL).
 *  ESP_ERR_NOT_FOUND: nothing newer cached; ESP_ERR_INVALID_STATE: busy; ESP_ERR_NO_MEM: no worker. */
esp_err_t ota_online_install(void);
