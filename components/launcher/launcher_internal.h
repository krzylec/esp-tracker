#pragma once
// Internal interface of the launcher component:
//   launcher.c  app registry, opening/closing apps, gesture navigation, brightness, screen fit, screensaver
//   menu.c      the home screen content: app tiles, clock and date, battery indicator
#include <stdbool.h>
#include "launcher.h"

// ---------- launcher.c ----------
/** Registered app `index` (0 .. launcher_app_count() - 1), or NULL. */
const app_t *launcher_app_get(int index);
/** LVGL thread: opens app `index` from its tile (ignored while another app is open). */
void launcher_tile_open(int index);

// ---------- menu.c ----------
/** LVGL thread: builds the home screen content on `home` (labels, timers, tiles). Call once. */
void menu_create(lv_obj_t *home);
/** LVGL thread: rebuilds the tiles from the stored layout. */
void menu_rebuild(void);
/** True when the tiles must be rebuilt: an auto-hide app appeared or disappeared, or the screen-fit margin changed. */
bool menu_layout_stale(void);
