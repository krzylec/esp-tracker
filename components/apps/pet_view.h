// The pet's sprite layers: two stacked images crossfade between poses, a squash hides the mirror switch, and the body bobs with a slow
// breathing sine (quantised to a few pixel steps). The layers are screen-size ARGB8888 buffers in PSRAM that are refilled only when the
// frame or direction changes, so drawing is an unscaled blit. Needs a loaded skin.
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "lvgl.h"
#include "pet_actor.h"

/** Creates the two sprite layers inside `parent` (back first, so the new frame fades in on top). cy = rest line of the sprite centre. */
void pet_view_create(lv_obj_t *parent, int cy);
/** Forgets the widgets (the launcher deletes them with the screen) and clears the transient state. */
void pet_view_destroy(void);
/** Draws the pose; dt_ms advances the tweens. Returns the tick period the view still needs (0 = nothing animating). */
uint32_t pet_view_update(const pet_pose_t *p, uint32_t dt_ms);
/** Crossfades + turns started since the last call (diagnostics). */
uint32_t pet_view_take_fades(void);
/** Sprite buffer expansions (frame or direction changed) since the last call (diagnostics). */
uint32_t pet_view_take_fills(void);

#define PET_TICK_FAST_MS 62   // ~16 fps: chewing, hopping and quick crossfades
#define PET_TICK_WALK_MS 83   // ~12 fps: one display refresh per tick is the budget, so walking takes fewer, larger steps
#define PET_TICK_MID_MS 100   // slow crossfades (sleep breathing)
