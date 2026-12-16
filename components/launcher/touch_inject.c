#include "touch_inject.h"
#include <stdatomic.h>
#include "lvgl.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"

static const char *TAG = "touch_inj";

#define QUEUE_LEN 16               // 16 x 6 B: tiny, internal RAM is scarce
#define MIN_GAP_US 10000           // rate limit: a human-speed tester never needs more than 100 events/s
#define TAP_HOLD_US 60000          // press length of a TAP, long enough for LVGL's press/release detection
#define STUCK_PRESS_TIMEOUT_US 5000000 // DOWN/MOVE without any later event for this long: release the finger
#define DROP_LOG_PERIOD_US 5000000 // at most one warning per 5 s, never per event

typedef struct {
    int16_t x, y;
    uint8_t act;
} inj_evt_t;

static QueueHandle_t s_q;
static atomic_uint s_ok, s_drop;
static _Atomic int64_t s_last_us;
static _Atomic int64_t s_last_log_us;

// LVGL-thread state of the virtual finger
static int16_t s_x, s_y;
static bool s_pressed;
static int64_t s_release_at_us;  // > 0 while a TAP is being held
static int64_t s_last_evt_us;    // when the last event was applied, for the stuck-press timeout

static void note_drop(const char *why, int x, int y, int act)
{
    atomic_fetch_add(&s_drop, 1);
    int64_t now = esp_timer_get_time();
    int64_t last = atomic_load(&s_last_log_us);
    if (now - last >= DROP_LOG_PERIOD_US && atomic_compare_exchange_strong(&s_last_log_us, &last, now))
        ESP_LOGW(TAG, "touch event dropped (%s): x=%d y=%d act=%d, %u dropped so far", why, x, y, act, (unsigned)atomic_load(&s_drop));
}

esp_err_t touch_inject(int x, int y, touch_act_t act)
{
    if (!s_q) { note_drop("not initialised", x, y, act); return ESP_ERR_INVALID_STATE; }
    if (x < 0 || x > TOUCH_INJECT_MAX || y < 0 || y > TOUCH_INJECT_MAX || act < TOUCH_ACT_TAP || act > TOUCH_ACT_UP) {
        note_drop("bad range", x, y, act);
        return ESP_ERR_INVALID_ARG;
    }
    // Claim the slot atomically so concurrent callers cannot both pass, but give it back if the queue refuses the
    // event: a rejected event must not eat the slot of the next one (a lost UP would leave the finger pressed).
    int64_t now = esp_timer_get_time();
    int64_t prev = atomic_load(&s_last_us);
    do {
        if (now - prev < MIN_GAP_US) { note_drop("rate limit", x, y, act); return ESP_ERR_NOT_FINISHED; }
    } while (!atomic_compare_exchange_weak(&s_last_us, &prev, now));
    // A TAP keeps the pointer busy for ~TAP_HOLD_US and later events wait in the queue, so back-to-back taps are
    // accepted; only a really full queue refuses (ESP_ERR_NO_MEM).
    inj_evt_t e = {.x = (int16_t)x, .y = (int16_t)y, .act = (uint8_t)act};
    if (xQueueSend(s_q, &e, 0) != pdTRUE) {
        atomic_compare_exchange_strong(&s_last_us, &now, prev);  // no-op if another caller already claimed a newer slot
        note_drop("queue full", x, y, act);
        return ESP_ERR_NO_MEM;
    }
    atomic_fetch_add(&s_ok, 1);
    return ESP_OK;
}

void touch_inject_stats(uint32_t *ok, uint32_t *drop)
{
    if (ok) *ok = atomic_load(&s_ok);
    if (drop) *drop = atomic_load(&s_drop);
}

// The API speaks logical coordinates (the picture as shown, like /api/screenshot). LVGL maps every indev point with
// lv_display_rotate_point() before use, so the point handed to it must be the pre-rotation one: the inverse of that mapping
// (lv_display.c, non-ccw indev, which this one is).
static void to_indev_point(lv_display_t *disp, lv_point_t *p)
{
    const int32_t x = p->x, y = p->y;
    const int32_t w = lv_display_get_horizontal_resolution(disp), h = lv_display_get_vertical_resolution(disp);
    switch (lv_display_get_rotation(disp)) {
    case LV_DISPLAY_ROTATION_90: p->x = y; p->y = h - x - 1; break;
    case LV_DISPLAY_ROTATION_180: p->x = w - x - 1; p->y = h - y - 1; break;
    case LV_DISPLAY_ROTATION_270: p->x = w - y - 1; p->y = x; break;
    default: break;
    }
}

// Runs on the LVGL thread: one queued event per read, and none while a TAP is still held, so taps never overlap.
static void read_cb(lv_indev_t *indev, lv_indev_data_t *data)
{
    int64_t now = esp_timer_get_time();
    if (s_release_at_us) {
        if (now >= s_release_at_us) { s_pressed = false; s_release_at_us = 0; }
    } else {
        if (s_pressed && now - s_last_evt_us >= STUCK_PRESS_TIMEOUT_US) {
            s_pressed = false;  // the client vanished between DOWN and UP
            ESP_LOGW(TAG, "touch_inject: auto-release after timeout");
        }
        inj_evt_t e;
        if (xQueueReceive(s_q, &e, 0) == pdTRUE) {
            s_x = e.x;
            s_y = e.y;
            switch ((touch_act_t)e.act) {
            case TOUCH_ACT_TAP: s_pressed = true; s_release_at_us = now + TAP_HOLD_US; break;
            case TOUCH_ACT_DOWN:
            case TOUCH_ACT_MOVE: s_pressed = true; break;
            case TOUCH_ACT_UP: s_pressed = false; break;
            }
            s_last_evt_us = now;
            lv_display_trigger_activity(NULL);  // same wake-up as a real touch: screensaver off, idle timer reset
        }
    }
    data->point.x = s_x;
    data->point.y = s_y;
    lv_display_t *disp = lv_indev_get_display(indev);
    if (disp) to_indev_point(disp, &data->point);
    data->state = s_pressed ? LV_INDEV_STATE_PRESSED : LV_INDEV_STATE_RELEASED;
    data->continue_reading = !s_release_at_us && uxQueueMessagesWaiting(s_q) > 0;
}

esp_err_t touch_inject_init(void)
{
    if (s_q) return ESP_OK;
    s_q = xQueueCreate(QUEUE_LEN, sizeof(inj_evt_t));
    if (!s_q) { ESP_LOGE(TAG, "queue not created (no memory): touch injection unavailable"); return ESP_ERR_NO_MEM; }
    lv_indev_t *in = lv_indev_create();
    if (!in) {
        ESP_LOGE(TAG, "virtual indev not created (no memory): touch injection unavailable");
        vQueueDelete(s_q);
        s_q = NULL;
        return ESP_ERR_NO_MEM;
    }
    lv_indev_set_type(in, LV_INDEV_TYPE_POINTER);
    lv_indev_set_read_cb(in, read_cb);
    lv_display_t *disp = lv_display_get_default();
    lv_indev_set_display(in, disp);
    if (disp) ESP_LOGD(TAG, "touch injection: logical points are un-rotated for display rotation %d", (int)lv_display_get_rotation(disp));
    return ESP_OK;
}
