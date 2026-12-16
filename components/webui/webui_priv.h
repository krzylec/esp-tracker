#pragma once
// Internal to the webui component: shared limits and the background jobs behind the slow panel endpoints.
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"
#include "bg_image.h"
#include "wifi_mgr.h"
#include "ha.h"

// Largest JSON request body: one limit for every JSON endpoint and for /api/restore. Sized for the worst-case backup file
// (settings, display, radar with its 40 + 96 byte strings, 16 menu entries, alarms, calendar, 8 Home Assistant favorites, about 8 KB).
#define WEBUI_JSON_MAX 16384
// Largest accepted /api/bg upload body: a few files' worth, so that an oversized upload is still drained and answered with the reason.
#define WEBUI_BG_BODY_MAX (4 * BG_FILE_MAX)

#define WEBUI_WIFI_SCAN_MAX 20
#define WEBUI_HA_LIST_MAX 100

// Slow work (calendar test up to 25 s, Wi-Fi scan, Home Assistant device search) runs in a short-lived task so that no HTTP server
// thread is blocked: the panel starts a job with POST and polls the result with GET.
typedef enum { JOB_CAL_TEST, JOB_WIFI_SCAN, JOB_HA_LIST, JOB_KINDS } job_kind_t;
typedef enum { JOB_IDLE, JOB_RUNNING, JOB_DONE } job_state_t;

// Firmware update state shared by the manual upload (webui.c) and the online update (ota_online.c): one operation at a time.
/** True when the caller now owns the update slot; false when an update is already running. */
bool ota_busy_acquire(void);
void ota_busy_release(void);
/** Records the outcome of the last firmware write for /api/diag. */
void ota_note(esp_err_t r);
void ota_diag_get(esp_err_t *result, int64_t *ms);
/** Flushes NVS and restarts in 1.5 s (so that the HTTP answer still goes out). Only one update can run, so one timer. */
void ota_schedule_restart(void);

esp_err_t webui_jobs_init(void);
/** Starts the job; a job of this kind that is already running is left alone (ESP_OK). ESP_ERR_NO_MEM when no task or buffer. */
esp_err_t webui_job_start(job_kind_t k);
/** State of the last run; *result is its esp_err_t once JOB_DONE. */
job_state_t webui_job_state(job_kind_t k, esp_err_t *result);
/** Copy of the last Wi-Fi scan (count) and of the last Home Assistant search (count, or -1 and the reason in err). */
int webui_job_wifi_results(wifi_scan_entry_t *out, int max);
int webui_job_ha_results(ha_fav_t *out, int max, char *err, size_t err_len);

// Touch injection debug endpoint (webui_touch.c); webui.c does the origin and auth checks first.
#include "esp_http_server.h"
esp_err_t webui_touch_handle(httpd_req_t *req);

// Radio (webui_radio.c): station list + player state as JSON, and applying a station list from the panel or a backup.
#include "cJSON.h"
cJSON *webui_radio_stations_json(void);
cJSON *webui_radio_json(bool with_stations);  // /api/status gets the state only
esp_err_t webui_radio_apply_json(cJSON *j);
