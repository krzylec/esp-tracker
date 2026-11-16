// Static room props of the Pet app (rug, lamp glow, window, plant, lamp), drawn by code or from icons into small PSRAM images that
// pet_bg.c bakes into the pre-composed background. Why: as live widgets they were re-blended under the walking cat on every strip
// (the glow alone is a 170 px alpha disc); baked, the cat area costs one opaque blit plus the cat.
#pragma once
#include <stdbool.h>
#include "pet_bg_comp.h"

// Room layout (screen px).
#define PET_ROOM_LAMP_X 372
#define PET_ROOM_LAMP_Y 290
#define PET_ROOM_WIN_X 183          // window frame, top-left
#define PET_ROOM_WIN_Y 52
#define PET_ROOM_WIN_BORDER 4       // the sky starts this far inside the frame

/** Allocates the prop images in PSRAM and renders the rug and the glow, once (kept until reboot, like the background layers).
 *  Idempotent. False = no PSRAM: the room is shown without props. */
bool pet_props_init(void);
/** Redraws the window image for the day or night sky (sun or moon). Needs a successful pet_props_init(). */
void pet_props_render_window(bool night);
/** Writes the prop entries, bottom to top, into `out` (room for PET_COMP_PROP_ENTRIES). The glow only with the lamp on, the window only
 *  when `window` is set. Returns how many were written. */
int pet_props_fill(pet_comp_entry_t *out, bool lamp, bool window);
/** Screen rectangle that changes when the lamp is toggled (the glow's box, which contains the lamp icon). */
pet_comp_rect_t pet_props_lamp_rect(void);
