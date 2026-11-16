// Pixel cleaning: once a day, at the configured hour and only while nobody touches the screen, the whole panel shows solid
// red, green, blue and white in turn for a few minutes. Every sub-pixel gets the same load, which evens out the uneven wear that
// static UI leaves behind. It does not repair burn-in that already exists. A touch ends the run at once.
#include "launcher_internal.h"
#include "settings.h"
#include "timesync.h"
#include "esp_log.h"
#include <time.h>

static const char *TAG = "pclean";

#define IDLE_BEFORE_MS 60000   // the screen must have been left alone this long before a run starts
#define START_WINDOW_MIN 30    // a run may start in the first 30 minutes of the configured hour
#define PHASE_MS 15000         // one colour
#define TOUCH_ABORT_MS 600     // a touch newer than this ends the run

static const uint32_t COLORS[] = {0xFF0000, 0x00FF00, 0x0000FF, 0xFFFFFF};
#define COLOR_N ((int)(sizeof(COLORS) / sizeof(COLORS[0])))
#define CYCLE_MS (COLOR_N * PHASE_MS)  // one pass through all colours: the length of an on-demand run (a multiple of 60 s)
#define MANUAL_GRACE_MS 800            // touches this close to the start of an on-demand run are the tap that started it

static lv_obj_t *s_overlay;
static uint32_t s_t0;
static uint32_t s_len_ms;
static int s_phase = -1;
static int s_done_key = -1;  // year * 366 + yday of the last started run: one run per day

bool pixel_clean_active(void) { return s_overlay != NULL; }

static volatile bool s_request;  // set from any thread by pixel_clean_start_now(), consumed by the LVGL tick
static bool s_manual;            // the current run was requested on demand: it ignores the touch that pressed the Start button
static uint32_t s_last_start;    // unix time of the last run start (0 = never or time unknown)
static const char *s_last_reason = "none";

static void stop(const char *reason)
{
    if (!s_overlay) return;
    lv_obj_delete(s_overlay);
    s_overlay = NULL;
    s_last_reason = reason;
    ESP_LOGI(TAG, "pixel cleaning ended: %s after %u s", reason, (unsigned)(lv_tick_elaps(s_t0) / 1000));
}

static bool start(uint32_t minutes, bool manual)
{
    s_last_start = (uint32_t)(time(NULL) > 1000000000 ? time(NULL) : 0);
    s_overlay = lv_obj_create(lv_layer_top());
    if (!s_overlay) {
        ESP_LOGW(TAG, "overlay allocation failed");
        s_last_reason = "aborted";
        return false;
    }
    s_manual = manual;
    lv_obj_remove_style_all(s_overlay);
    lv_obj_set_size(s_overlay, LV_PCT(100), LV_PCT(100));
    lv_obj_set_style_bg_opa(s_overlay, LV_OPA_COVER, 0);
    lv_obj_remove_flag(s_overlay, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_move_background(s_overlay);  // below the other top-layer overlays: a ringing alarm stays visible and tappable
    s_t0 = lv_tick_get();
    s_len_ms = minutes * 60000u;
    s_phase = -1;
    s_last_reason = "running";
    ESP_LOGI(TAG, "pixel cleaning started: %s, %u s", manual ? "manual" : "daily", (unsigned)(s_len_ms / 1000));
    return true;
}

void pixel_clean_start_now(void) { s_request = true; }

void pixel_clean_status(bool *running, uint32_t *last_start, const char **last_reason)
{
    *running = s_overlay != NULL;
    *last_start = s_last_start;
    *last_reason = s_last_reason;
}

void pixel_clean_tick(uint32_t idle_ms, bool busy)
{
    if (s_overlay) {
        const uint32_t el = lv_tick_elaps(s_t0);
        // a manual run starts right after the tap on Start: only a touch newer than the start (plus grace) ends it
        const bool touched = s_manual ? (el > MANUAL_GRACE_MS && idle_ms + MANUAL_GRACE_MS < el) : idle_ms < TOUCH_ABORT_MS;
        if (touched || el >= s_len_ms) {
            stop(touched ? "touch" : "done");
            return;
        }
        const int ph = (int)(el / PHASE_MS) % COLOR_N;
        if (ph != s_phase) {
            s_phase = ph;
            lv_obj_set_style_bg_color(s_overlay, lv_color_hex(COLORS[ph]), 0);
        }
        return;
    }
    if (s_request) {  // on demand: no hour, idle or daily-key checks (the daily key stays untouched)
        s_request = false;
        start(CYCLE_MS / 60000u, true);
        return;
    }
    if (busy || idle_ms < IDLE_BEFORE_MS) return;  // the cheap checks first: this runs four times a second
    ui_cfg_t u;
    uicfg_get(&u);
    struct tm t;
    if (!u.pclean_on || !timesync_get(&t)) return;
    if (t.tm_hour != u.pclean_h || t.tm_min >= START_WINDOW_MIN) return;
    const int key = t.tm_year * 366 + t.tm_yday;
    if (key == s_done_key) return;
    s_done_key = key;  // set before the attempt: a failed start is not retried every 250 ms
    start(u.pclean_min, false);
}
