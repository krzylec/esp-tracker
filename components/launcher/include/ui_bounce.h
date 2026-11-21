#pragma once
// DVD-style drift of one box around the round screen. The box stays centered on (x, y) relative to the screen center and its
// four corners stay inside a circle of UI_BOUNCE_R_SAFE (the display radius is 233). Same rule as the clock app's bounce_step:
// a move that would leave the circle is undone and that axis reflects; a move toward the center is always allowed.
#include <stdint.h>
#include <stdlib.h>
#include "esp_random.h"
#include "lvgl.h"

#define UI_BOUNCE_SUB 16         // position and velocity are kept in 1/16 px
#define UI_BOUNCE_SPEED_MIN 20   // px/s per axis
#define UI_BOUNCE_SPEED_RANGE 11 // 20..30
#define UI_BOUNCE_R_SAFE 225
#define UI_BOUNCE_MAX_DT_MS 200  // clamp after a stall so the box does not jump
#define UI_BOUNCE_START_SPREAD 41

typedef struct {
    int x, y;        // [1/16 px] offset of the box center from the screen center
    int vx, vy;      // [1/16 px/s]
    int hw, hh;      // box half width and half height [px], after scaling
    uint32_t t0;     // tick of the previous step
} ui_bounce_t;

static inline int64_t ui_bounce_far2(const ui_bounce_t *b, int ox, int oy)
{
    int64_t x = (int64_t)b->hw + abs(ox) / UI_BOUNCE_SUB;
    int64_t y = (int64_t)b->hh + abs(oy) / UI_BOUNCE_SUB;
    return x * x + y * y;
}

// the box size changes with the text or the scale: update the extent, pull the box back in if it no longer fits
static inline void ui_bounce_set_size(ui_bounce_t *b, int w, int h)
{
    b->hw = w / 2;
    b->hh = h / 2;
    if (ui_bounce_far2(b, b->x, b->y) > (int64_t)UI_BOUNCE_R_SAFE * UI_BOUNCE_R_SAFE) b->x = b->y = 0;
}

// new session: random start near the center and a random diagonal direction
static inline void ui_bounce_start(ui_bounce_t *b, int w, int h)
{
    b->x = ((int)(esp_random() % UI_BOUNCE_START_SPREAD) - UI_BOUNCE_START_SPREAD / 2) * UI_BOUNCE_SUB;
    b->y = ((int)(esp_random() % UI_BOUNCE_START_SPREAD) - UI_BOUNCE_START_SPREAD / 2) * UI_BOUNCE_SUB;
    b->vx = (UI_BOUNCE_SPEED_MIN + (int)(esp_random() % UI_BOUNCE_SPEED_RANGE)) * UI_BOUNCE_SUB * ((esp_random() & 1) ? 1 : -1);
    b->vy = (UI_BOUNCE_SPEED_MIN + (int)(esp_random() % UI_BOUNCE_SPEED_RANGE)) * UI_BOUNCE_SUB * ((esp_random() & 1) ? 1 : -1);
    b->t0 = lv_tick_get();
    ui_bounce_set_size(b, w, h);
}

static inline void ui_bounce_step(ui_bounce_t *b)
{
    uint32_t now = lv_tick_get();
    uint32_t dt = now - b->t0;
    b->t0 = now;
    if (dt > UI_BOUNCE_MAX_DT_MS) dt = UI_BOUNCE_MAX_DT_MS;
    const int64_t lim = (int64_t)UI_BOUNCE_R_SAFE * UI_BOUNCE_R_SAFE;

    int nx = b->x + (int)((int64_t)b->vx * dt / 1000);
    int64_t f = ui_bounce_far2(b, nx, b->y);
    if (f > lim && f > ui_bounce_far2(b, b->x, b->y)) b->vx = -b->vx;
    else b->x = nx;

    int ny = b->y + (int)((int64_t)b->vy * dt / 1000);
    f = ui_bounce_far2(b, b->x, ny);
    if (f > lim && f > ui_bounce_far2(b, b->x, b->y)) b->vy = -b->vy;
    else b->y = ny;
}

// integer pixel offsets from the screen center
static inline int ui_bounce_x(const ui_bounce_t *b) { return b->x / UI_BOUNCE_SUB; }
static inline int ui_bounce_y(const ui_bounce_t *b) { return b->y / UI_BOUNCE_SUB; }
