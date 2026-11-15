#pragma once
// Geometry of the round 466x466 glass: helpers so every screen keeps its content inside the circle.
#include <math.h>

#define UI_CENTER 233   // center x and y in screen pixels
#define UI_RADIUS 233   // glass radius

// Clock position (ui_cfg_t.clock_pos / radar_clock_pos). Values are stored in NVS: append only.
enum { UI_CLOCK_TOP = 0, UI_CLOCK_CENTER = 1, UI_CLOCK_BOTTOM = 2, UI_CLOCK_POS_N = 3 };

/**
 * Vertical offset from the screen center (LV_ALIGN_CENTER y) of a clock block for position `pos`.
 * `top_dy` is the (negative) offset used at the top; the bottom mirrors it, which keeps the block inside the chord of the glass and
 * above the 24 px launcher exit strip as long as the block is no larger than the top one. `center_dy` is the middle: 0 for a
 * plain clock, a small offset where something sits in the very center (the radar's own-position mark).
 */
static inline int ui_clock_dy(int pos, int top_dy, int center_dy)
{
    return pos == UI_CLOCK_TOP ? top_dy : pos == UI_CLOCK_BOTTOM ? -top_dy : center_dy;
}

/** Width of the usable chord at screen row `y` (pixels from the top), keeping `margin` px from the glass edge. 0 if outside. */
static inline int ui_chord_w(int y, int margin)
{
    int dy = y - UI_CENTER, r = UI_RADIUS - margin;
    if (dy < 0) dy = -dy;
    if (dy >= r) return 0;
    return 2 * (int)sqrtf((float)(r * r - dy * dy));
}

/** True when a box (x1,y1)-(x2,y2) lies fully inside the circle of radius UI_RADIUS - margin. */
static inline int ui_box_inside(int x1, int y1, int x2, int y2, int margin)
{
    int r = UI_RADIUS - margin;
    int xs[2] = {x1 - UI_CENTER, x2 - UI_CENTER}, ys[2] = {y1 - UI_CENTER, y2 - UI_CENTER};
    for (int i = 0; i < 2; i++)
        for (int j = 0; j < 2; j++)
            if (xs[i] * xs[i] + ys[j] * ys[j] > r * r) return 0;
    return 1;
}
