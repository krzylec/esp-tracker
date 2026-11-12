// Pixel cleaning: once a day, at the configured hour and only while nobody touches the screen, the whole panel shows solid
// red, green, blue and white in turn for a few minutes. Every sub-pixel gets the same load, which evens out the uneven wear that
// static UI leaves behind. It does not repair burn-in that already exists. A touch ends the run at once.
#include "launcher_internal.h"
#include "settings.h"
#include "timesync.h"
#include "esp_log.h"

static const char *TAG = "pclean";

#define IDLE_BEFORE_MS 60000   // the screen must have been left alone this long before a run starts
#define START_WINDOW_MIN 30    // a run may start in the first 30 minutes of the configured hour
#define PHASE_MS 15000         // one colour
#define TOUCH_ABORT_MS 600     // a touch newer than this ends the run

static const uint32_t COLORS[] = {0xFF0000, 0x00FF00, 0x0000FF, 0xFFFFFF};
#define COLOR_N ((int)(sizeof(COLORS) / sizeof(COLORS[0])))

static lv_obj_t *s_overlay;
static uint32_t s_t0;
static uint32_t s_len_ms;
static int s_phase = -1;
static int s_done_key = -1;  // year * 366 + yday of the last started run: one run per day

bool pixel_clean_active(void) { return s_overlay != NULL; }

static void stop(void)
{
    if (!s_overlay) return;
    lv_obj_delete(s_overlay);
    s_overlay = NULL;
    ESP_LOGI(TAG, "pixel cleaning finished");
}

static bool start(uint32_t minutes)
{
    s_overlay = lv_obj_create(lv_layer_top());
    if (!s_overlay) {
        ESP_LOGW(TAG, "overlay allocation failed");
        return false;
    }
    lv_obj_remove_style_all(s_overlay);
    lv_obj_set_size(s_overlay, LV_PCT(100), LV_PCT(100));
    lv_obj_set_style_bg_opa(s_overlay, LV_OPA_COVER, 0);
    lv_obj_remove_flag(s_overlay, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_move_background(s_overlay);  // below the other top-layer overlays: a ringing alarm stays visible and tappable
    s_t0 = lv_tick_get();
    s_len_ms = minutes * 60000u;
    s_phase = -1;
    ESP_LOGI(TAG, "pixel cleaning started (%u min)", (unsigned)minutes);
    return true;
}

void pixel_clean_tick(uint32_t idle_ms, bool busy)
{
    if (s_overlay) {
        const uint32_t el = lv_tick_elaps(s_t0);
        if (idle_ms < TOUCH_ABORT_MS || el >= s_len_ms) {
            stop();
            return;
        }
        const int ph = (int)(el / PHASE_MS) % COLOR_N;
        if (ph != s_phase) {
            s_phase = ph;
            lv_obj_set_style_bg_color(s_overlay, lv_color_hex(COLORS[ph]), 0);
        }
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
    start(u.pclean_min);
}
