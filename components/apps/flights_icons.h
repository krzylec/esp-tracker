// Aircraft icons of the flight radar: silhouettes rasterized once into small coverage masks and cached.
#pragma once
#include <stdint.h>
#include "flights.h"

#define FI_SPR 48       // mask edge, pixels (the largest silhouette: 11.5 icon units at FI_SCALE_MAX)
#define FI_SPR_C 24     // mask center
#define FI_HEADINGS 72  // heading steps of one full turn (5 degrees); the plain look uses every second one (10 degrees)
#define FI_SIZES 3      // user icon sizes (ui: Small / Medium / Large)

// Icon size grows when few aircraft are in view: BOOST_MAX at FI_COUNT_FEW or fewer, 1.0 at FI_COUNT_MANY or more, linear between.
#define FI_BOOST_MAX 1.6f
#define FI_COUNT_FEW 4
#define FI_COUNT_MANY 30

typedef enum { K_AIRLINER, K_LIGHT, K_HELI, K_VEHICLE, K_UNKNOWN, K_JET, K_FIGHTER, K_GLIDER, K_KINDS } fi_kind_t;

fi_kind_t fi_kind_of(const aircraft_t *a);

// Size multiplier for the number of aircraft in the current view.
float fi_boost_for_count(int visible);

// Starts a frame: `budget` new masks may be rasterized in it (the others are drawn as dots until ready), `size_idx` is the user icon
// size (0..FI_SIZES-1) and `boost` comes from fi_boost_for_count(). A changed size or (quantized) boost drops the cached masks.
void fi_frame_begin(int budget, int size_idx, float boost);

// Mask (FI_SPR x FI_SPR bytes, 0..255 coverage) of a kind at a heading step; NULL while it is not rasterized yet or memory is short.
const uint8_t *fi_sprite_get(fi_kind_t kind, bool heavy, int hb);
