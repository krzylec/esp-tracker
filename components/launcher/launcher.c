#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include "launcher_internal.h"
#include "bg_image.h"
#include "ui_theme.h"
#include "touch_inject.h"
#include "settings.h"
#include "wifi_mgr.h"
#include "timesync.h"
#include "bsp/esp-bsp.h"
#include "driver/gpio.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "launcher";
#define BOOT_BTN GPIO_NUM_0
#define OPEN_ANIM_MS 60      // short fades: the screen is shown almost at once
#define HOME_ANIM_MS 60
#define WAKE_MS 600          // touch newer than this wakes the screensaver
#define DRIFT_STEP_MS 30000  // OLED burn-in protection: the whole picture moves by one pixel this often (too slow to notice)
#define BRIGHTNESS_LOCK_MS 500  // longest wait for the display lock when another task changes the brightness

static const app_t *s_apps[LAUNCHER_MAX_APPS];
static int s_n;
static lv_obj_t *s_home;
static lv_obj_t *s_app_scr;  // screen of the open app (the last one switch_to built)
static int s_open = -1;  // index of the open app or -1

// screensaver state
static int s_saver_app = -1;
static int s_setup_app = -1;      // hidden Wi-Fi setup screen
static bool s_setup_shown;         // already opened for the current "needs setup" episode
static bool s_saver;
static int s_clock_app = -1;      // clock screensaver
static int s_applied_bright = -1;  // last brightness sent to the panel
static bool s_preview_on;
static uint32_t s_preview_t0;
static uint32_t s_saver_t0;
static int s_drift_i;

int launcher_app_count(void) { return s_n; }
const char *launcher_app_name(int index) { return index >= 0 && index < s_n ? s_apps[index]->name : ""; }
bool launcher_app_listed(int index) { return index >= 0 && index < s_n && !s_apps[index]->hidden; }
const app_t *launcher_app_get(int index) { return index >= 0 && index < s_n ? s_apps[index] : NULL; }

void launcher_register(const app_t *app)
{
    if (s_n < LAUNCHER_MAX_APPS) {
        if (app->screensaver && s_saver_app < 0) s_saver_app = s_n;
        if (app->saver_clock && s_clock_app < 0) s_clock_app = s_n;
        if (app->setup_screen && s_setup_app < 0) s_setup_app = s_n;
        s_apps[s_n++] = app;
    }
}

// Android-style exit: a swipe up from the bottom strip shows a small bar, a second swipe up from it opens the app menu.
static lv_obj_t *s_strip, *s_pill;
static lv_timer_t *s_pill_timer;
#define PILL_MS 3000

static void pill_hide(void)
{
    if (s_pill) lv_obj_add_flag(s_pill, LV_OBJ_FLAG_HIDDEN);
    if (s_pill_timer) lv_timer_pause(s_pill_timer);
}

static void pill_hide_cb(lv_timer_t *t) { pill_hide(); }

static void strip_set_active(bool on)
{
    if (!s_strip) return;
    if (on) lv_obj_remove_flag(s_strip, LV_OBJ_FLAG_HIDDEN); else lv_obj_add_flag(s_strip, LV_OBJ_FLAG_HIDDEN);
    pill_hide();
}

static void home_now(void);
static int s_cur_x, s_cur_y;  // tentative: the full definition is with the drift code
static void shift_children(lv_obj_t *scr, int dx, int dy);
static void fit_refresh(void);
static lv_point_t s_press;
static void strip_cb(lv_event_t *e)
{
    lv_indev_t *in = lv_indev_active();
    if (lv_event_get_code(e) == LV_EVENT_PRESSED) { lv_indev_get_point(in, &s_press); return; }
    // own swipe detection (the stock gesture needs a fast flick): finger moved up by 30+ px, mostly vertical
    lv_point_t p;
    lv_indev_get_point(in, &p);
    int dx = p.x - s_press.x, dy = p.y - s_press.y;
    if (s_saver || s_open < 0 || dy > -30 || -dy < abs(dx)) return;
    if (lv_obj_has_flag(s_pill, LV_OBJ_FLAG_HIDDEN)) {  // first swipe: show the bar
        lv_obj_remove_flag(s_pill, LV_OBJ_FLAG_HIDDEN);
        lv_timer_reset(s_pill_timer);
        lv_timer_resume(s_pill_timer);
    } else {                                              // second swipe: leave the app
        home_now();
    }
}

static void gesture_nav_create(void)
{
    s_pill = lv_obj_create(lv_layer_top());
    lv_obj_set_size(s_pill, 110, 6);
    lv_obj_set_style_radius(s_pill, 3, 0);
    lv_obj_set_style_bg_color(s_pill, lv_color_hex(0xe8eaed), 0);
    lv_obj_set_style_bg_opa(s_pill, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(s_pill, 0, 0);
    lv_obj_remove_flag(s_pill, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_align(s_pill, LV_ALIGN_BOTTOM_MID, 0, -18);
    lv_obj_add_flag(s_pill, LV_OBJ_FLAG_HIDDEN);

    s_strip = lv_obj_create(lv_layer_top());
    lv_obj_set_size(s_strip, 200, 24);  // thin edge strip: must not cover the bottom buttons of the apps
    lv_obj_set_style_bg_opa(s_strip, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(s_strip, 0, 0);
    lv_obj_set_style_pad_all(s_strip, 0, 0);
    lv_obj_remove_flag(s_strip, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(s_strip, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_align(s_strip, LV_ALIGN_BOTTOM_MID, 0, 0);
    lv_obj_add_event_cb(s_strip, strip_cb, LV_EVENT_PRESSED, NULL);
    lv_obj_add_event_cb(s_strip, strip_cb, LV_EVENT_RELEASED, NULL);
    lv_obj_add_flag(s_strip, LV_OBJ_FLAG_HIDDEN);  // only while an app is open

    s_pill_timer = lv_timer_create(pill_hide_cb, PILL_MS, NULL);
    lv_timer_pause(s_pill_timer);
}

// Opens app `i`, replacing the currently open app if there is one.
static void switch_to(int i, uint32_t anim_ms)
{
    if (i < 0 || i >= s_n) return;
    const int64_t t0 = esp_timer_get_time();
    bool del_old = s_open >= 0;
    if (del_old && s_apps[s_open]->destroy) s_apps[s_open]->destroy();
    s_open = i;
    lv_obj_t *scr = lv_obj_create(NULL);
    ui_theme_root(scr);
    lv_obj_set_style_bg_color(scr, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(scr, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(scr, 0, 0);
    lv_obj_set_style_pad_all(scr, 0, 0);
    lv_obj_remove_flag(scr, LV_OBJ_FLAG_SCROLLABLE);
    s_app_scr = scr;
    bg_image_release();  // an app that wants a background (the radar) builds it in create(); the home picture goes away
    s_apps[i]->create(scr);
    const int64_t t1 = esp_timer_get_time();
    strip_set_active(true);
    fit_refresh();
    shift_children(scr, s_saver ? s_cur_x : 0, s_saver ? s_cur_y : 0);
    lv_screen_load_anim(scr, anim_ms ? LV_SCR_LOAD_ANIM_FADE_IN : LV_SCR_LOAD_ANIM_NONE, anim_ms, 0, del_old);  // deletes the previous app screen
    ESP_LOGI(TAG, "open %s: create %d ms, total %d ms", s_apps[i]->name, (int)((t1 - t0) / 1000), (int)((esp_timer_get_time() - t0) / 1000));
}

static void home_now(void)
{
    if (s_open < 0) return;
    const app_t *a = s_apps[s_open];
    s_open = -1;
    if (s_saver) s_cur_x = s_cur_y = 0;  // leaving during the screensaver (BOOT button): the drift must not move the home screen
    strip_set_active(false);
    if (a->destroy) a->destroy();
    bg_image_show(s_home, BG_SCENE_HOME);
    fit_refresh();
    shift_children(s_home, 0, 0);
    lv_screen_load_anim(s_home, LV_SCR_LOAD_ANIM_FADE_IN, HOME_ANIM_MS, 0, true);  // deletes the app screen
}

static void open_now(int i)
{
    if (s_open < 0) switch_to(i, OPEN_ANIM_MS);
}

void launcher_tile_open(int index) { open_now(index); }

static void async_home(void *arg) { home_now(); }
static void async_open(void *arg) { open_now((int)(intptr_t)arg); }

void launcher_show_setup(void)
{
    s_setup_shown = false;  // idle_tick opens the setup screen on its next run (only the LVGL thread calls this)
    ESP_LOGI(TAG, "Wi-Fi setup screen requested by the user");
}

void launcher_home(void)
{
    bsp_display_lock(-1);
    lv_display_trigger_activity(NULL);  // BOOT press counts as activity (wakes the screensaver)
    const lv_result_t res = lv_async_call(async_home, NULL);
    bsp_display_unlock();
    if (res != LV_RESULT_OK) ESP_LOGW(TAG, "go-home request dropped (lv_async_call failed)");
}

void launcher_open(int index)
{
    bsp_display_lock(-1);
    const lv_result_t res = lv_async_call(async_open, (void *)(intptr_t)index);
    bsp_display_unlock();
    if (res != LV_RESULT_OK) ESP_LOGW(TAG, "open-app %d request dropped (lv_async_call failed)", index);
}

void launcher_wake(void) { lv_display_trigger_activity(NULL); }

bool launcher_saver_active(void) { return s_saver; }

bool launcher_pixel_clean_now(void)
{
    wifi_status_t w;
    wifi_mgr_get_status(&w);
    if (w.setup_mode) return false;
    pixel_clean_start_now();
    return true;
}

void launcher_pixel_clean_status(bool *running, uint32_t *last_start, const char **last_reason)
{
    pixel_clean_status(running, last_start, last_reason);
}

// ---------- brightness: setting, night mode, screensaver dimming ----------
static int target_brightness(void)
{
    settings_t s;
    settings_get(&s);
    ui_cfg_t u;
    uicfg_get(&u);
    int b = s.brightness;
    if (timesync_is_night() && u.night_bright < b) b = u.night_bright;
    if (s_saver) b = b * u.saver_dim / 100;
    if (pixel_clean_active()) b = PIXEL_CLEAN_BRIGHT;  // bright enough to exercise the pixels, not full power
    return b < 1 ? 1 : b;
}

static void apply_brightness(void)
{
    if (s_preview_on) {
        if (lv_tick_elaps(s_preview_t0) < 2000) return;  // a slider is being dragged: keep its live value
        s_preview_on = false;
    }
    int t = target_brightness();
    if (t != s_applied_bright && bsp_display_brightness_set(t) == ESP_OK) s_applied_bright = t;  // a failed set is retried by idle_tick
}

// Called from the LVGL thread and from other tasks (web server, settings listener). The display lock keeps the brightness state and
// the panel command consistent with the LVGL thread; it is bounded so a busy or stuck LVGL thread cannot hang a web request, and if
// it times out idle_tick applies the new value on its next run (s_applied_bright = -1 forces that).
void launcher_refresh_brightness(void)
{
    const bool locked = bsp_display_lock(BRIGHTNESS_LOCK_MS) == ESP_OK;
    if (!locked) {
        s_applied_bright = -1;  // forces the idle tick to re-apply; the preview state is left to the LVGL thread
        ESP_LOGW(TAG, "brightness refresh: display lock timeout after %d ms, left to the idle tick", BRIGHTNESS_LOCK_MS);
        return;
    }
    s_preview_on = false;
    s_applied_bright = -1;
    apply_brightness();
    bsp_display_unlock();
}

void launcher_fit_changed(void)
{
    bsp_display_lock(-1);
    fit_refresh();
    shift_children(lv_screen_active(), s_saver ? s_cur_x : 0, s_saver ? s_cur_y : 0);
    if (lv_screen_active() != s_home) shift_children(s_home, 0, 0);
    bsp_display_unlock();
}

// LVGL thread only (no display lock): re-applies the screen-fit shift (and the drift while the saver runs) to the children of the
// active screen, so widgets created after the screen was shown are shifted too. Idempotent: the offsets are absolute.
void launcher_fit_apply_active(void)
{
    fit_refresh();
    shift_children(lv_screen_active(), s_saver ? s_cur_x : 0, s_saver ? s_cur_y : 0);
}

void launcher_brightness_preview(int percent)
{
    s_preview_on = true;
    s_preview_t0 = lv_tick_get();
    s_applied_bright = -1;
    bsp_display_brightness_set(percent < 1 ? 1 : percent > 100 ? 100 : percent);
}

// ---------- screensaver ----------
static int s_bx, s_by;  // screen-fit shift of the whole picture (settings), added to the burn-in drift

static void fit_refresh(void)
{
    ui_cfg_t u;
    uicfg_get(&u);
    s_bx = u.fit_dx;
    s_by = u.fit_dy;
}

void launcher_fit_offset(int *x, int *y)
{
    if (x) *x = s_bx;
    if (y) *y = s_by;
}

static void shift_children(lv_obj_t *scr, int dx, int dy)
{
    dx += s_bx;
    dy += s_by;
    uint32_t n = lv_obj_get_child_count(scr);
    for (uint32_t i = 0; i < n; i++) {
        lv_obj_t *c = lv_obj_get_child(scr, i);
        lv_obj_set_style_translate_x(c, dx, 0);
        lv_obj_set_style_translate_y(c, dy, 0);
    }
}

// Burn-in drift: one-pixel steps along a spiral over a 5 x 5 px square (at most 2 px off), one step per DRIFT_STEP_MS, so the
// clock and the rings never visibly slide and the whole cycle (12.5 min) spreads the wear. Consecutive entries differ by at most
// 1 px per axis, the last one included (back to the start).
static const int8_t DRIFT[][2] = {
    {0, 0},   {1, 0},  {2, 0},  {2, 1},   {2, 2},   {1, 2},  {0, 2},   {-1, 2}, {-2, 2}, {-2, 1}, {-2, 0}, {-2, -1}, {-2, -2},
    {-1, -2}, {0, -2}, {1, -2}, {2, -2},  {2, -1},  {1, -1}, {0, -1},  {-1, -1}, {-1, 0}, {-1, 1}, {0, 1},  {1, 1},
};
#define DRIFT_N ((int)(sizeof(DRIFT) / sizeof(DRIFT[0])))
static int s_cur_x, s_cur_y;

static void enter_saver(void)
{
    ui_cfg_t u;
    uicfg_get(&u);
    bool clock = s_clock_app >= 0 && (u.saver_mode == 1 || (u.saver_mode == 2 && timesync_is_night()));
    int target = clock ? s_clock_app : s_saver_app;
    const bool switching = s_open != target;
    if (switching) bg_image_release();  // the new screen builds its own picture, already for the saver state
    bg_image_set_saver(true);
    if (switching) switch_to(target, 400);
    if (clock) {  // the clock screensaver wears the home screen's saver picture
        bg_image_show(s_app_scr, BG_SCENE_HOME);
        shift_children(s_app_scr, 0, 0);
    }
    s_saver = true;
    pill_hide();
    apply_brightness();
    if (s_open >= 0 && s_apps[s_open]->on_saver) s_apps[s_open]->on_saver(true);
    s_saver_t0 = lv_tick_get();
    s_drift_i = 0;
    s_cur_x = s_cur_y = 0;
    ESP_LOGI(TAG, "screensaver on");
}

static void exit_saver(void)
{
    s_saver = false;
    pill_hide();
    apply_brightness();
    if (s_open >= 0 && s_apps[s_open]->saver_clock) bg_image_release();  // the clock app stays open without the saver picture
    bg_image_set_saver(false);
    // a touch wakes the screensaver app and leaves it open (with its controls, e.g. the radar zoom slider);
    // the app menu is reached from there with a swipe up
    shift_children(lv_screen_active(), 0, 0);  // undo the drift on whatever screen is showing
    shift_children(s_home, 0, 0);
    if (s_open >= 0 && s_apps[s_open]->on_saver) s_apps[s_open]->on_saver(false);
    s_cur_x = s_cur_y = 0;
    ESP_LOGI(TAG, "screensaver off");
}

static void idle_tick(lv_timer_t *t)
{
    const uint32_t idle = lv_display_get_inactive_time(NULL);
    wifi_status_t w;
    wifi_mgr_get_status(&w);
    // pixel cleaning never starts over the Wi-Fi setup screen or an app that keeps the screen awake
    pixel_clean_tick(idle, w.setup_mode || (s_open >= 0 && s_apps[s_open]->keep_awake));
    apply_brightness();  // follows night mode, settings changes made anywhere and the start / end of a cleaning run
    if (pixel_clean_active()) return;  // the overlay owns the screen: no screensaver, no drift, no setup screen meanwhile
    static uint8_t vis_div;
    if (s_open < 0 && !s_saver && ++vis_div >= 8) {  // about every 2 s: tiles of auto-hide apps appear / disappear
        vis_div = 0;
        if (menu_layout_stale()) {
            menu_rebuild();
            fit_refresh();
            shift_children(s_home, 0, 0);
        }
    }
    // no network (or setup requested): show the connect screen once per episode, never over the screensaver
    if (!w.setup_mode) {
        s_setup_shown = false;
    } else if (!s_setup_shown && s_setup_app >= 0 && !s_saver && s_open != s_setup_app &&
               (s_open < 0 || !s_apps[s_open]->keep_awake)) {
        s_setup_shown = true;
        switch_to(s_setup_app, OPEN_ANIM_MS);
        return;
    }
    if (s_saver_app < 0) return;
    if (!s_saver) {
        if (w.setup_mode) return;  // the screensaver is pointless without a network, and must not cover the QR code
        settings_t s;
        settings_get(&s);
        if (s.saver_s == 0) return;
        if (s_open >= 0 && s_apps[s_open]->keep_awake) return;
        if (idle >= (uint32_t)s.saver_s * 1000) enter_saver();
        return;
    }
    if (idle < WAKE_MS) { exit_saver(); return; }
    // burn-in protection: one pixel further along the drift spiral every DRIFT_STEP_MS (one repaint per step)
    const int step = (int)((lv_tick_get() - s_saver_t0) / DRIFT_STEP_MS) % DRIFT_N;
    if (step != s_drift_i) {
        s_drift_i = step;
        s_cur_x = DRIFT[step][0];
        s_cur_y = DRIFT[step][1];
        shift_children(lv_screen_active(), s_cur_x, s_cur_y);
    }
}

#define BOOT_TASK_STACK 4096  // PSRAM; launcher_home() runs LVGL object code on this task
#define STACK_FREE_WARN_PCT 25

static void boot_task(void *arg)
{
    bool stack_logged = false;
    gpio_config_t io = {.pin_bit_mask = 1ULL << BOOT_BTN, .mode = GPIO_MODE_INPUT, .pull_up_en = GPIO_PULLUP_ENABLE};
    gpio_config(&io);
    bool prev = true;
    for (;;) {
        bool lvl = gpio_get_level(BOOT_BTN);
        if (prev && !lvl) {
            launcher_home();
            if (!stack_logged) {  // measured once, after the deepest path this task runs
                stack_logged = true;
                const uint32_t free_b = uxTaskGetStackHighWaterMark(NULL);
                if (free_b * 100 < BOOT_TASK_STACK * STACK_FREE_WARN_PCT)
                    ESP_LOGW(TAG, "boot_btn stack: only %u of %d bytes were never used", (unsigned)free_b, BOOT_TASK_STACK);
                else
                    ESP_LOGI(TAG, "boot_btn stack: %u of %d bytes never used", (unsigned)free_b, BOOT_TASK_STACK);
            }
        }
        prev = lvl;
        vTaskDelay(pdMS_TO_TICKS(30));
    }
}

static void menu_changed_async(void *arg)
{
    menu_rebuild();
    fit_refresh();
    shift_children(s_home, 0, 0);
}

void launcher_menu_changed(void)
{
    bsp_display_lock(-1);
    const lv_result_t res = lv_async_call(menu_changed_async, NULL);
    bsp_display_unlock();
    if (res != LV_RESULT_OK) ESP_LOGW(TAG, "menu refresh could not be queued (lv_async_call failed): the menu updates on the next rebuild");
}

// Runs the apps' prepare() hooks once, a few seconds after boot, from a short-lived low-priority task (PSRAM stack).
static void prepare_task(void *arg)
{
    vTaskDelay(pdMS_TO_TICKS(3000));
    for (int i = 0; i < s_n; i++)
        if (s_apps[i]->prepare) s_apps[i]->prepare();
    vTaskDeleteWithCaps(NULL);
}

void launcher_start(void)
{
    bsp_display_lock(-1);
    s_home = lv_obj_create(NULL);
    ui_theme_root(s_home);
    ui_theme_root(lv_layer_top());
    lv_obj_set_style_bg_color(s_home, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(s_home, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(s_home, 0, 0);
    lv_obj_set_style_pad_all(s_home, 0, 0);
    lv_obj_set_scrollable(s_home, false);
    menu_create(s_home);
    bg_image_show(s_home, BG_SCENE_HOME);
    gesture_nav_create();
    fit_refresh();
    shift_children(s_home, 0, 0);
    lv_screen_load(s_home);
    lv_timer_create(idle_tick, 250, NULL);
    if (touch_inject_init() != ESP_OK) ESP_LOGW(TAG, "touch injection (debug aid) not available");
    bsp_display_unlock();

    bool any_prepare = false;
    for (int i = 0; i < s_n; i++) any_prepare |= s_apps[i]->prepare != NULL;
    if (any_prepare &&
        xTaskCreatePinnedToCoreWithCaps(prepare_task, "prepare", 4096, NULL, 1, NULL, 0, MALLOC_CAP_SPIRAM) != pdPASS)
        ESP_LOGE(TAG, "prepare task not started (no memory): the apps' prepare() hooks do not run");

    if (xTaskCreatePinnedToCoreWithCaps(boot_task, "boot_btn", BOOT_TASK_STACK, NULL, 3, NULL, tskNO_AFFINITY, MALLOC_CAP_SPIRAM) != pdPASS)
        ESP_LOGE(TAG, "boot_btn task not started (no memory): the BOOT button does not go home");
    ESP_LOGI(TAG, "launcher: %d apps", s_n);
}

// The start app is opened only when app_main has started every service the apps use (the Flights app reads the flights config, which
// does not exist before flights_start). Opening it from launcher_start crashed the boot (NULL mutex, boot loop) whenever the LVGL
// thread ran the open before app_main got that far.
void launcher_open_start_app(void)
{
    menu_cfg_t mc;  // unless the menu itself is the start screen
    menucfg_get(&mc);
    if (!mc.start_id) return;
    for (int i = 0; i < s_n; i++)
        if (!s_apps[i]->hidden && menu_app_id(s_apps[i]->name) == mc.start_id) { launcher_open(i); return; }
}
