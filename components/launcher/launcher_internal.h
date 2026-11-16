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

// ---------- pixel_clean.c ----------
/** Brightness (% of the panel) during a pixel cleaning run. */
#define PIXEL_CLEAN_BRIGHT 50
/** True while the cleaning overlay is on the screen. */
bool pixel_clean_active(void);
/** LVGL thread, every idle tick: starts the daily run when due, advances it, ends it on a touch. `idle_ms` = time since the last
 *  touch; `busy` = the screen is needed now (setup screen, keep-awake app), so no run starts. */
void pixel_clean_tick(uint32_t idle_ms, bool busy);
/** Any thread: requests one full colour cycle (about 1 min); the next tick starts it, whatever the hour, idle time or daily key. */
void pixel_clean_start_now(void);
/** Any thread: state for diagnostics. `last_reason` is a string literal: none, running, done, touch or aborted. */
void pixel_clean_status(bool *running, uint32_t *last_start, const char **last_reason);

// ---------- menu.c ----------
/** LVGL thread: builds the home screen content on `home` (labels, timers, tiles). Call once. */
void menu_create(lv_obj_t *home);
/** LVGL thread: rebuilds the tiles from the stored layout. */
void menu_rebuild(void);
/** True when the tiles must be rebuilt: an auto-hide app appeared or disappeared, or the screen-fit margin changed. */
bool menu_layout_stale(void);
