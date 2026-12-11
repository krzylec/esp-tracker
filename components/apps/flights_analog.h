#pragma once
// Analog clock on the radar (awake and screensaver): state decided once a second by the clock tick, dial baked into the cached static
// layer, hands drawn per frame into the canvas. Internal to the apps component; the drawing itself is aface_* (analog_face.h).
#include <stdbool.h>
#include <stdint.h>
#include <time.h>
#include "lvgl.h"
#include "settings.h"

/** Decide whether the analog clock is shown (and log/report why not), and remember the time to draw.
 *  tm == NULL means no valid time. canvas = the radar canvas, its static layer and the dirty list all exist.
 *  Returns true when what is drawn changed (state, style, brightness, minute, or second with the second hand), so the radar must render. */
bool flights_analog_update(const struct tm *tm, const ui_cfg_t *u, int size, bool night_off, bool canvas, int pct, bool radar_sweep);

/** The radar's own sweep stands in for the second hand (analog_sec_radar, seconds shown, sweep on): deg = its angle, one turn per
 *  minute, in step with the wall clock (0 = north). False = the radar keeps its own sweep timing. */
bool flights_analog_sweep_deg(float *deg);

bool flights_analog_on(void);

/** Part of the static-layer key: 0 off, otherwise style and brightness. A change rebuilds the layer (dial appears, disappears, changes look or brightness). */
uint32_t flights_analog_key(void);

/** Dial into the static layer; rpx = radius of the radar edge ring, the indices stay just inside it. */
void flights_analog_dial(lv_layer_t *layer, int cx, int cy, int rpx, bool compass_shown);

/** Hands and hub into a canvas layer; returns the number of boxes written (the caller must erase them next frame). */
int flights_analog_hands(lv_layer_t *layer, int cx, int cy, int rpx, lv_area_t *boxes, int max_boxes);

/** Radar opened or closed: forget the drawn state. */
void flights_analog_reset(void);
