#pragma once
#include <stdbool.h>
#include <time.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/** Starts SNTP (pool.ntp.org). The time zone comes from ui_cfg_t.tz. Call after Wi-Fi was started. */
esp_err_t timesync_start(void);
/** Local time in the configured zone. Returns false until the clock was set by SNTP. */
bool timesync_get(struct tm *out);
/** True when night mode is on and the local time is inside the configured night hours. */
bool timesync_is_night(void);

#ifdef __cplusplus
}
#endif
