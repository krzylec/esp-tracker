#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define CAL_SRC_COUNT 2
#define CAL_URL_MAX 384

typedef struct {
    uint8_t enabled;        // master switch, default 0
    uint8_t wake_screen;    // default 1: notification wakes the screen
    uint8_t lead_min;       // minutes before start, 1..60, default 10
    uint8_t refresh_min;    // download interval, 2..60, default 10
    uint8_t quiet_on;       // 1 = no notifications between quiet_from and quiet_to (local hours)
    uint8_t quiet_from;     // 0..23, default 22
    uint8_t quiet_to;       // 0..23, default 7
    uint8_t reserved;
    char url[CAL_SRC_COUNT][CAL_URL_MAX]; // empty = source unused
} cal_cfg_t;
_Static_assert(sizeof(cal_cfg_t) == 8 + CAL_SRC_COUNT * CAL_URL_MAX, "cal_cfg_t is stored as an NVS blob: append fields at the end only");

typedef struct {
    bool enabled;
    uint8_t sources_ok;
    uint8_t sources_err;
    uint16_t events;
    int64_t last_sync;      // unix seconds, 0 = never
    char last_error[48];
} calfeed_status_t;

/** Loads the config from NVS key "calcfg" and starts the sync task (PSRAM stack). Call after Wi-Fi and timesync. */
esp_err_t calfeed_start(void);
/** Thread-safe. */
void calfeed_get(cal_cfg_t *out);
/** Thread-safe. Sanitizes, applies at once (wakes the task) and schedules a deferred NVS write (500 ms). */
esp_err_t calfeed_set(const cal_cfg_t *in);
/** Writes a pending change now (before a restart). */
void calfeed_flush(void);
/** Requests an immediate download. */
void calfeed_sync_now(void);
void calfeed_status(calfeed_status_t *out);
/** Upper bound of the events the cache holds (all sources together): size the buffer of calfeed_events_range() with it. */
#define CAL_CACHE_EVENTS 320

typedef struct {
    int64_t start;          // unix seconds (UTC); all-day events: local midnight of the first day
    char title[56];
    uint8_t src;            // source index 0..CAL_SRC_COUNT-1
    // fields below were appended: callers that only know start/title/src keep working
    uint8_t all_day;        // 1 = whole days; end is the local midnight after the last day
    int64_t end;            // unix seconds; == start when the feed gave no end
    char location[40];
    char description[64];
} cal_event_view_t;

/** Thread-safe copy of the cached timed events of all sources from local midnight of today to 48 h from now, sorted by start
 *  (all-day events are left out). Needs time sync (else 0). Returns the count (<= max). Strings are as in the feed (UTF-8). */
int calfeed_events(cal_event_view_t *out, int max);
/** Thread-safe copy of the cached events (timed and all-day) that overlap [from, to) (unix seconds), sorted by start. Returns the count (<= max).
 *  Strings are folded to ASCII for the device fonts. Recurring events are expanded (DAILY / WEEKLY rules only). */
int calfeed_events_range(int64_t from, int64_t to, cal_event_view_t *out, int max);
/** The time span the cache can answer for: [*from, *to). False when nothing was synced yet (or the time is not set). */
bool calfeed_coverage(int64_t *from, int64_t *to);
/** In place: transliterates UTF-8 Latin letters (Polish and other accents) to ASCII and drops other non-ASCII sequences. */
void calfeed_fold_ascii(char *s);
/** Blocks up to timeout_ms for one download of the saved URLs; works with the feed off and then announces nothing.
 *  ESP_OK = every configured source worked, ESP_FAIL = see calfeed_status().last_error, ESP_ERR_TIMEOUT,
 *  ESP_ERR_INVALID_STATE = busy or not started. */
esp_err_t calfeed_test(uint32_t timeout_ms);
/** Disables, clears URLs and cached events, clears notifications and erases the NVS key. Thread-safe, short. */
void calfeed_wipe(void);

#ifdef __cplusplus
}
#endif
