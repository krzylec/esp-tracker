// Pet app background engine: layered scenery with tilt parallax and slow ambient drift (see tools/pet_bgs/README.md).
// Everything runs on the LVGL thread. With motion off (or in the screensaver) there is no timer and no per-frame work.
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "lvgl.h"

typedef struct {
    uint32_t wakeups;       // timer callbacks since the last pet_bg_perf_take()
    uint32_t updates;       // layer moves (set_pos calls) since then
    uint32_t us_sum, us_max;// time spent in the timer callback
    uint32_t comps;         // finished background composite passes since then (0 in per-layer fallback)
    uint32_t comp_rects;                // of those: dirty-rectangle passes (the rest recomposed the whole picture)
    uint32_t comp_rect_px_sum;          // summed area of the dirty rectangles in screen px (divide by comp_rects for the average)
    uint32_t comp_us_sum, comp_us_max;  // CPU time of whole passes
    uint32_t comp_slice_max;            // longest single slice = the longest the LVGL thread was held by composing
} pet_bg_perf_t;

/** Expands background `bg` (clamped to a valid index) in the day or night variant into PSRAM. The old data is freed only after the
 *  new data is complete. Call on the LVGL thread before creating the widgets. False = no PSRAM or no backgrounds (run without one). */
bool pet_bg_load(uint8_t bg, bool night);
/** Creates the widgets of the back layers (front = false: ONE pre-composed opaque image, or one image per layer if there was no PSRAM
 *  for the composite) or of the front layers (front = true: one image per layer, cropped to its visible box), non-clickable, in `parent`.
 *  Call it at the right place of the z-order. Does nothing when no background is loaded. The back call composes the scene once (blocking,
 *  tens of ms) so the first frame is complete. */
void pet_bg_build(lv_obj_t *parent, bool front);
/** Swaps day/night images of the existing widgets (no-op if already shown). On failure the current variant stays. */
void pet_bg_set_night(bool night);
/** true = parallax and drift run (one timer); false = offsets reset to 0, timer deleted. */
void pet_bg_set_active(bool active);
/** Whether the window prop is part of the baked room (the background wants it and the composite exists). The caller places its live
 *  window decorations (stars) only then. Valid after pet_bg_build(parent, false). */
bool pet_bg_window_shown(void);
/** Lamp state of the baked room: lamp icon variant and glow. Only the glow's rectangle is recomposed (synchronously, a few ms). Before the
 *  composite is built it just stores the state, so call it before pet_bg_build() with the initial lamp. */
void pet_bg_set_lamp(bool on);
/** Stops the timer and forgets the widgets (the launcher deletes them). The expanded data stays until the next load. */
void pet_bg_close(void);
/** Returns and clears the counters since the last call. */
void pet_bg_perf_take(pet_bg_perf_t *out);
/** Writes `"bg_rt":{...}` (no outer braces) for /api/diag. Returns its length. May be called from another task: values are a snapshot. */
int pet_bg_diag(char *buf, size_t n);
