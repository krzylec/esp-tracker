// Pet background composer: flattens the back layers (scaled x3, shifted by parallax / drift) into ONE opaque RGB565 image of the screen size.
// Why: with the display's two small strip buffers every strip is rendered and flushed at once, so blending up to 7 scaled layers under a
// moving sprite showed as a "printer line". A strip over the composite costs one unscaled opaque blit. The work is time-sliced by rows.
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "lvgl.h"
#include "pet_bgs.h"

#define PET_COMP_SIDE 466                       // screen width = height
#define PET_COMP_ZOOM 3                         // art px -> screen px of the background layers (nearest neighbour)
#define PET_COMP_PROP_ENTRIES 5                 // room props baked on top of the layers (rug, glow, window, plant, lamp)
#define PET_COMP_MAX_ENTRIES (PET_BG_MAX_LAYERS * 2 + PET_COMP_PROP_ENTRIES)  // a drifting layer is drawn twice (tiles the wrap-around)

typedef struct {
    const lv_image_dsc_t *img;                  // RGB565 (opaque) or ARGB8888
    int ox, oy;                                 // screen position of the scaled image's top-left corner
    int zoom;                                   // art px -> screen px of this entry (1 = unscaled prop); must be >= 1
} pet_comp_entry_t;

typedef struct { int x0, y0, x1, y1; } pet_comp_rect_t;  // screen pixels, end exclusive; empty when x1 <= x0 or y1 <= y0

typedef struct {
    lv_image_dsc_t dsc;                         // describes `pix`, shown by one lv_image
    uint16_t *pix;                              // PSRAM, 64-byte aligned, NULL until pet_comp_init() succeeded
    pet_comp_entry_t entry[PET_COMP_MAX_ENTRIES];  // bottom to top
    int n;
    pet_comp_rect_t area;                       // part of the picture this pass recomposes
    int row;                                    // next screen row to compose
    bool running;
} pet_comp_t;

/** The whole picture. */
static inline pet_comp_rect_t pet_comp_full_rect(void) { return (pet_comp_rect_t){0, 0, PET_COMP_SIDE, PET_COMP_SIDE}; }

/** Allocates the buffer and fills the image descriptor. False = no PSRAM (the caller keeps the per-layer path). */
bool pet_comp_init(pet_comp_t *c);
/** Starts a pass over the entries the caller filled (c->n set), recomposing only `area` (clipped to the picture; the pixels outside keep
 *  their content). Cancels a pass that was still running. */
void pet_comp_begin(pet_comp_t *c, pet_comp_rect_t area);
/** Composes rows until `budget_us` is used (checked every few rows). True when the pass is finished. */
bool pet_comp_run(pet_comp_t *c, uint32_t budget_us);
