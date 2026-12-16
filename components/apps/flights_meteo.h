#pragma once
// Weather on the radar: a small temperature / wind widget (one transparent object, child of the screen so it follows the burn-in
// drift like the meeting chip) and a wind arrow on the edge ring (baked into the cached static layer). Internal to the apps component.
// The state is decided once a second by the clock tick; the draw callbacks only paint what the tick prepared.
#include <stdbool.h>
#include <stdint.h>
#include "lvgl.h"

/** Creates the widget object on the radar screen (hidden until the tick shows it). */
void flights_meteo_create(lv_obj_t *scr);

/** Radar closed: forget the object (it dies with the screen) and free the snapshot buffer. */
void flights_meteo_destroy(void);

/** Once a second. hidden = the radar list view is open, or night mode hides the screensaver text.
 *  clock_bottom = the digital radar clock is visible at the bottom position (the widgets move to the upper corners then).
 *  Returns true when the static layer must be rebuilt (the wind arrow on the ring appeared, vanished or turned). */
bool flights_meteo_tick(bool in_saver, int pct, bool hidden, bool clock_bottom);

/** Once a second, before the tick: whether a fixed-position digital clock block is on screen and where its bottom edge is
 *  (px below the screen center, meeting chip included). The widget position "under the date" hangs below it. Not visible (analog,
 *  bouncing or no clock), or the clock at the bottom position (flights_meteo_tick's clock_bottom): it behaves like AUTO. */
void flights_meteo_set_clock_block(bool visible, int bottom_dy);

/** Part of the static-layer key: 0 = no wind arrow, otherwise the wind direction in 10 degree steps (+1). */
uint32_t flights_meteo_key(void);

/** Wind arrow into the static layer; rpx = radius of the radar edge ring, pct = brightness of the radar face. */
void flights_meteo_draw_ring(lv_layer_t *layer, int cx, int cy, int rpx, int pct);
