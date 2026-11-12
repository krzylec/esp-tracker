#pragma once
#include <stdbool.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define NOTIFY_TITLE_MAX 40
#define NOTIFY_TEXT_MAX 96

/** Creates the 250 ms LVGL timer that shows queued toasts. Call after launcher_start(). */
esp_err_t notify_start(void);
/** Queues a toast (any task, never blocks long; strings are copied and truncated). The oldest item is dropped when 8 are queued.
 *  wake = true: wakes a dimmed screen / screensaver to show it; false: waits in the queue until the screen is awake again. */
void notify_push(const char *title, const char *text, bool wake);
/** Drops the queue and hides the current toast (any task). */
void notify_clear(void);

#ifdef __cplusplus
}
#endif
