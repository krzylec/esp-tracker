#pragma once
#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

#define LAUNCHER_MAX_APPS 12

typedef struct {
    const char *name;        // English, ASCII: also the app's id in the stored menu layout (menu_app_id), the API and the logs
    const char *icon;        // LV_SYMBOL_*
    uint32_t color;          // tile color 0xRRGGBB
    /** Builds the app UI on `scr` (dark screen). Called from the LVGL thread. */
    void (*create)(lv_obj_t *scr);
    /** Optional cleanup (timers etc.). The launcher deletes the screen. */
    void (*destroy)(void);
    /** True for apps that do not use touch (e.g. tilt game): the screensaver never starts while they are open. */
    bool keep_awake;
    /** True for the app shown as the screensaver (only the first one registered with this flag is used). */
    bool screensaver;
    /** True for the app used as the clock screensaver (settings_t ui_cfg_t.saver_mode 1 / 2). */
    bool saver_clock;
    /** Optional: the tile is only shown while visible() returns true (checked about every 2 s while the menu is shown). */
    bool auto_hide;
    bool (*visible)(void);
    /** Optional: called once from a short-lived low-priority task shortly after boot, to pre-build heavy data (not on the LVGL thread). */
    void (*prepare)(void);
    /** True for apps that are not shown as a tile (opened by the launcher itself). */
    bool hidden;
    /** True for the Wi-Fi setup screen: the launcher opens it by itself when the board needs a network (once per episode). */
    bool setup_screen;
    /** Optional Polish tile name (UTF-8); NULL shows `name` in every language. */
    const char *name_pl;
    /** Optional vector icon drawn inside `area` (square, ~52 px) in `color` (0xRRGGBB) from an LVGL draw event.
     *  When NULL the launcher falls back to the `icon` string. */
    void (*draw_icon)(lv_layer_t *layer, const lv_area_t *area, uint32_t color);
    /** Optional: called on the app that is open when the screensaver starts (active = true) and when a touch wakes it
     *  (active = false). The screensaver app stays open after the wake-up, so it can show its controls then. */
    void (*on_saver)(bool active);
} app_t;

/** Built-in vector icons, usable as app_t.draw_icon. */
void launcher_icon_radar(lv_layer_t *layer, const lv_area_t *area, uint32_t color);
void launcher_icon_calc(lv_layer_t *layer, const lv_area_t *area, uint32_t color);
void launcher_icon_ball(lv_layer_t *layer, const lv_area_t *area, uint32_t color);
void launcher_icon_bars(lv_layer_t *layer, const lv_area_t *area, uint32_t color);

/** Registers an app (order = tile order). Call before launcher_start(). */
void launcher_register(const app_t *app);
/** Builds the home screen, starts BOOT button handling and the idle/screensaver logic. Requires a running display. */
void launcher_start(void);
/** Re-evaluates the screen brightness (settings, night mode, screensaver dimming). Call after changing them. */
void launcher_refresh_brightness(void);
/** Shows `percent` right away while a slider is dragged (the launcher keeps it for ~2 s, then goes back to the setting). */
void launcher_brightness_preview(int percent);
/** Screen fit: re-reads the picture shift from the settings and applies it to the screen that is showing. */
void launcher_fit_changed(void);
/** LVGL thread only, no display lock: re-applies the screen-fit shift to widgets created after the screen was shown. */
void launcher_fit_apply_active(void);
/** Current screen-fit shift in pixels (for apps that position objects themselves). */
void launcher_fit_offset(int *x, int *y);
/** Menu layout support (the web panel lists apps with these). launcher_app_listed() is false for apps that never get a tile. */
int launcher_app_count(void);
const char *launcher_app_name(int index);
bool launcher_app_listed(int index);
/** Call after menucfg_update(): rebuilds the home screen pages from the stored layout (safe from any thread). */
void launcher_menu_changed(void);
/** Returns to the home screen (safe from any thread). */
void launcher_home(void);
/** Opens the Wi-Fi setup screen again, even if it was already shown (and left) during this no-network episode. */
void launcher_show_setup(void);
/** Opens the app with the given index (safe from any thread). */
void launcher_open(int index);
/** Opens the configured start app, if any. Call once at the end of app_main, after every service the apps use has started. */
void launcher_open_start_app(void);
/** LVGL thread only: counts as user activity, so a running screensaver ends on the next idle tick. */
void launcher_wake(void);
/** LVGL thread only: true while the screensaver (dimmed screen) is active. */
bool launcher_saver_active(void);
/** Any thread: starts one pixel-cleaning colour cycle (about 1 min) on the next idle tick. False while the Wi-Fi setup screen is shown. */
bool launcher_pixel_clean_now(void);
/** Any thread: pixel cleaning state for diagnostics; `last_reason` is none, running, done, touch or aborted. */
void launcher_pixel_clean_status(bool *running, uint32_t *last_start, const char **last_reason);

#ifdef __cplusplus
}
#endif
