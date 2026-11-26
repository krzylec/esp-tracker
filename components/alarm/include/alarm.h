#pragma once
// Alarms and a countdown timer that live outside the Clock app, so they ring whatever is on the screen (also in the screensaver).
// Time comes from timesync (SNTP). Ringing = repeated beeps (sound component) + a flashing full-screen overlay on the LVGL top layer.
// Thread rules: alarm_get/alarm_set are thread-safe (the NVS write is deferred by 500 ms and runs in the esp_timer task).
// Everything else (timer functions, alarm_dismiss/alarm_snooze) must be called from the LVGL thread (UI event callbacks).
#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define ALARM_COUNT 3

typedef struct {
    uint8_t hour;   // 0..23
    uint8_t min;    // 0..59
    uint8_t days;   // weekday mask: bit0 = Monday ... bit6 = Sunday, 0 = every day
    uint8_t on;     // 1 = enabled
    char label[16]; // optional name shown on the ringing screen; printable ASCII only (alarm_set drops other bytes: the fonts lack the glyphs)
} alarm_entry_t;

typedef struct {
    alarm_entry_t a[ALARM_COUNT];
    uint8_t world_tz[3];  // time zone indices (settings_tz_*) of the three world clocks in the Clock app
    uint8_t snooze_min;   // snooze length 1..30 minutes (default 5)
} alarm_cfg_t;

typedef enum { ALARM_TIMER_IDLE = 0, ALARM_TIMER_RUNNING, ALARM_TIMER_PAUSED, ALARM_TIMER_DONE } alarm_timer_state_t;

typedef struct {
    alarm_timer_state_t state;
    uint32_t total_s;      // duration it was started with (plus any added time)
    uint32_t remaining_s;  // seconds left (rounded up); 0 when idle or done
} alarm_timer_t;

/** Loads the config from NVS (key "alarms") and registers a 500 ms LVGL timer that checks the alarms and the timer.
 *  Call once after the display and launcher are running and after timesync_start(). */
esp_err_t alarm_start(void);

void alarm_get(alarm_cfg_t *out);
/** Validates, stores and saves (deferred) the config. */
esp_err_t alarm_set(const alarm_cfg_t *in);
/** Writes a pending config change to NVS now (call before a restart). */
void alarm_flush(void);

/** Countdown timer (LVGL thread). It keeps running when the Clock app is closed and rings when it reaches zero. */
void alarm_timer_start(uint32_t seconds);
void alarm_timer_pause(void);
void alarm_timer_resume(void);
void alarm_timer_reset(void);
void alarm_timer_add(uint32_t seconds);  // idle/done: starts a timer of that length; running/paused: adds the time
void alarm_timer_state(alarm_timer_t *out);

/** True while an alarm or the timer is ringing. */
bool alarm_ringing(void);
/** Stops the ringing (tap on the overlay). */
void alarm_dismiss(void);
/** Stops the ringing and rings again after snooze_min minutes (long press on the overlay). */
void alarm_snooze(void);

#ifdef __cplusplus
}
#endif
