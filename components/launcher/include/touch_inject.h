#pragma once
// Debug aid: injects touch events into LVGL through a virtual pointer indev, so a remote tester can click on the real board.
#include <stdint.h>
#include "esp_err.h"

typedef enum { TOUCH_ACT_TAP, TOUCH_ACT_DOWN, TOUCH_ACT_MOVE, TOUCH_ACT_UP } touch_act_t;

// Logical screen coordinates are 0..TOUCH_INJECT_MAX.
#define TOUCH_INJECT_MAX 465

/** Creates the virtual indev. Call once from the LVGL thread (or under bsp_display_lock) after the display exists. */
esp_err_t touch_inject_init(void);

/**
 * Thread-safe, never blocks, never takes the LVGL lock. TAP = press, short hold, release (done by the LVGL side).
 * ESP_ERR_INVALID_ARG: bad range or action; ESP_ERR_NOT_FINISHED: rate limit; ESP_ERR_NO_MEM: queue full;
 * ESP_ERR_INVALID_STATE: the injector is not initialised. Every refusal is counted as a drop.
 */
esp_err_t touch_inject(int x, int y, touch_act_t act);

/** Accepted and refused event counts since boot (either pointer may be NULL). */
void touch_inject_stats(uint32_t *ok, uint32_t *drop);
