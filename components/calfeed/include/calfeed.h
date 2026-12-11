#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define CAL_SRC_COUNT 3          // 0 = Google, 1 = Outlook, 2 = Outlook 2
#define CAL_URL_MAX 384

typedef struct {
    uint8_t enabled;        // master switch, default 0
    uint8_t wake_screen;    // default 1: notification wakes the screen
    uint8_t lead_min;       // minutes before start, 1..60, default 10
    uint8_t refresh_min;    // download interval, 2..60, default 10
    uint8_t quiet_on;       // 1 = no notifications between quiet_from and quiet_to (local hours)
    uint8_t quiet_from;     // 0..23, default 22
    uint8_t quiet_to;       // 0..23, default 7
    uint8_t lead2_min;      // second reminder, minutes before start, 0 = off, otherwise < lead_min (old blobs: 0)
    // Blob history: v1 had 2 URLs (8 + 2 * CAL_URL_MAX bytes), now 3. A shorter blob loads with the missing URLs empty.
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
    uint16_t skipped_rules; // recurring events left out by the last sync because their RRULE is not supported
    uint8_t pins;           // announced meetings currently kept for the radar clock chip
    uint8_t src_state[CAL_SRC_COUNT];   // result of the last sync per source: CAL_SRC_* below
} calfeed_status_t;
#define CAL_SRC_UNKNOWN 0       // not configured, not synced yet or no link
#define CAL_SRC_OK 1
#define CAL_SRC_ERR 2

#define CAL_PIN_TITLE_MAX 48
#define CAL_PIN_AFTER_S 300     // the chip stays this long after the meeting start
typedef struct {
    char hhmm[8];                    // local start time as shown in the toast
    char title[CAL_PIN_TITLE_MAX];   // ASCII-folded
    int64_t start;                   // unix seconds
} cal_pin_t;
/** Thread-safe, cheap. The announced meeting with the earliest start that is still inside [announce, start + CAL_PIN_AFTER_S];
 *  false when none. */
bool calfeed_pinned(cal_pin_t *out);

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
#define CAL_CACHE_EVENTS 480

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
 *  Strings are folded to ASCII for the device fonts. Recurring events are expanded (DAILY, WEEKLY, MONTHLY and YEARLY with INTERVAL, COUNT, UNTIL, BYDAY, BYMONTHDAY, BYMONTH). */
int calfeed_events_range(int64_t from, int64_t to, cal_event_view_t *out, int max);
/** Changes whenever the cached events change (sync, prune, config change, wipe): lets a UI skip a rebuild. Lock-free. */
uint32_t calfeed_cache_gen(void);
/** The time span the cache can answer for: [*from, *to). False when nothing was synced yet (or the time is not set). */
bool calfeed_coverage(int64_t *from, int64_t *to);
/** In place: keeps ASCII and the letters the device fonts draw (Polish), transliterates other accented Latin letters to ASCII
 *  and drops other non-ASCII sequences. */
void calfeed_fold_ascii(char *s);
/** Blocks up to timeout_ms for one download of the saved URLs; works with the feed off and then announces nothing.
 *  ESP_OK = every configured source worked, ESP_FAIL = see calfeed_status().last_error, ESP_ERR_TIMEOUT,
 *  ESP_ERR_INVALID_STATE = busy or not started. */
esp_err_t calfeed_test(uint32_t timeout_ms);
/** Offset from UTC in seconds of a POSIX TZ string (as in settings_tz_posix(): "CET-1CEST,M3.5.0,M10.5.0/3") at the given UTC time,
 *  DST included. Pure computation: does not touch the process TZ. False for a string it cannot read. */
bool calfeed_tz_offset(const char *posix_tz, int64_t utc, int32_t *off_sec);
/** Disables, clears URLs and cached events, clears notifications and erases the NVS key. Thread-safe, short. */
void calfeed_wipe(void);

#ifdef __cplusplus
}
#endif
