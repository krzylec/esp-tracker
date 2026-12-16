#include "notify.h"
#include <string.h>
#include "bsp/esp-bsp.h"
#include "lvgl.h"
#include "ui_theme.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "launcher.h"
#include "sound.h"

static const char *TAG = "notify";
#define QUEUE_LEN 8
#define TICK_MS 250
#define SHOW_MS 6000
#define FADE_IN_MS 300
#define FADE_OUT_MS 900   // slow, soft fade: the toast should dissolve rather than vanish
#define LOCK_WAIT_MS 50
#define CARD_W 280
#define CARD_H 88
#define CARD_Y 64   // inside the round display's safe area: the chord at this height is wider than the card

typedef struct {
    char title[NOTIFY_TITLE_MAX + 1];
    char text[NOTIFY_TEXT_MAX + 1];
    bool wake;
} item_t;

static SemaphoreHandle_t s_mx;   // protects s_q, s_n, s_clear
static item_t s_q[QUEUE_LEN];
static int s_n;
static bool s_clear;

// LVGL thread only
static lv_obj_t *s_card, *s_title, *s_text;
static int64_t s_shown_ms;
static bool s_close;

static bool s_fading, s_fade_done;

static void card_click_cb(lv_event_t *e) { s_close = true; }

static void card_delete(void)
{
    if (s_card) {
        lv_anim_delete(s_card, NULL);
        lv_obj_delete(s_card);
    }
    s_card = s_title = s_text = NULL;
    s_close = s_fading = s_fade_done = false;
}

static void fade_exec_cb(void *obj, int32_t v) { lv_obj_set_style_opa(obj, (lv_opa_t)v, 0); }
static void fade_out_ready_cb(lv_anim_t *a) { s_fade_done = true; }  // the tick deletes the card: no deleting inside an animation callback

// Opacity animation of the whole card (children inherit it): fade in on show, fade out on timeout or tap.
static void card_fade(lv_opa_t from, lv_opa_t to, uint32_t ms, lv_anim_completed_cb_t done)
{
    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, s_card);
    lv_anim_set_exec_cb(&a, fade_exec_cb);
    lv_anim_set_values(&a, from, to);
    lv_anim_set_duration(&a, ms);
    lv_anim_set_path_cb(&a, lv_anim_path_ease_in_out);
    if (done) lv_anim_set_completed_cb(&a, done);
    lv_anim_start(&a);
}

static lv_obj_t *card_label(const lv_font_t *f, uint32_t col, int y)
{
    lv_obj_t *l = lv_label_create(s_card);
    lv_obj_set_style_text_font(l, f, 0);
    lv_obj_set_style_text_color(l, lv_color_hex(col), 0);
    lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_width(l, CARD_W - 24);
    lv_label_set_long_mode(l, LV_LABEL_LONG_DOT);
    lv_obj_align(l, LV_ALIGN_TOP_MID, 0, y);
    return l;
}

static void card_show(const item_t *it)
{
    card_delete();
    s_card = lv_obj_create(lv_layer_top());
    if (!s_card) { ESP_LOGE(TAG, "toast object allocation failed"); return; }
    lv_obj_set_size(s_card, CARD_W, CARD_H);
    lv_obj_align(s_card, LV_ALIGN_TOP_MID, 0, CARD_Y);
    lv_obj_set_style_radius(s_card, 24, 0);
    lv_obj_set_style_bg_color(s_card, lv_color_hex(0x15171c), 0);
    lv_obj_set_style_bg_opa(s_card, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(s_card, lv_color_hex(0x3a3f4a), 0);
    lv_obj_set_style_border_width(s_card, 1, 0);
    lv_obj_set_style_pad_all(s_card, 0, 0);
    lv_obj_remove_flag(s_card, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(s_card, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(s_card, card_click_cb, LV_EVENT_CLICKED, NULL);
    s_title = card_label(UI_FONT_M, 0xffffff, 12);
    s_text = card_label(UI_FONT_S, 0xb8bcc6, 46);
    lv_label_set_text(s_title, it->title);
    lv_label_set_text(s_text, it->text);
    lv_obj_move_foreground(s_card);
    lv_obj_set_style_opa(s_card, LV_OPA_TRANSP, 0);
    card_fade(LV_OPA_TRANSP, LV_OPA_COVER, FADE_IN_MS, NULL);
    s_shown_ms = esp_timer_get_time() / 1000;
    ESP_LOGI(TAG, "toast shown (saver=%d)", launcher_saver_active());  // once per notification, not per frame
}

// Takes the head of the queue unless it has to wait for the screen to wake up.
static bool queue_take(item_t *out)
{
    bool got = false;
    if (xSemaphoreTake(s_mx, pdMS_TO_TICKS(LOCK_WAIT_MS)) != pdTRUE) return false;
    if (s_n > 0 && (s_q[0].wake || !launcher_saver_active())) {
        *out = s_q[0];
        memmove(&s_q[0], &s_q[1], (size_t)(s_n - 1) * sizeof(item_t));
        s_n--;
        got = true;
    }
    xSemaphoreGive(s_mx);
    return got;
}

static bool take_clear_request(void)
{
    bool c = false;
    if (xSemaphoreTake(s_mx, pdMS_TO_TICKS(LOCK_WAIT_MS)) == pdTRUE) {
        c = s_clear;
        s_clear = false;
        xSemaphoreGive(s_mx);
    }
    return c;
}

// LVGL thread
static void tick_cb(lv_timer_t *t)
{
    if (take_clear_request()) card_delete();
    if (s_card) {
        if (s_fade_done) {
            card_delete();
        } else if (!s_fading && (s_close || esp_timer_get_time() / 1000 - s_shown_ms >= SHOW_MS)) {
            s_fading = true;
            lv_anim_delete(s_card, NULL);  // a tap during the fade-in: fade out from the current opacity
            card_fade(lv_obj_get_style_opa(s_card, 0), LV_OPA_TRANSP, FADE_OUT_MS, fade_out_ready_cb);
        }
        return;
    }
    item_t it;
    if (!queue_take(&it)) return;
    if (it.wake) launcher_wake();
    card_show(&it);
    if (sound_available() && !sound_codec_claimed()) sound_beep();  // a toast must not cut the radio off; alarms still do
}

void notify_push(const char *title, const char *text, bool wake)
{
    if (!s_mx) return;
    if (xSemaphoreTake(s_mx, pdMS_TO_TICKS(LOCK_WAIT_MS)) != pdTRUE) { ESP_LOGW(TAG, "queue busy, notification dropped"); return; }
    if (s_n == QUEUE_LEN) {  // full: the oldest goes
        memmove(&s_q[0], &s_q[1], (QUEUE_LEN - 1) * sizeof(item_t));
        s_n--;
    }
    item_t *it = &s_q[s_n++];
    strlcpy(it->title, title ? title : "", sizeof(it->title));
    strlcpy(it->text, text ? text : "", sizeof(it->text));
    it->wake = wake;
    xSemaphoreGive(s_mx);
}

void notify_clear(void)
{
    if (!s_mx) return;
    if (xSemaphoreTake(s_mx, pdMS_TO_TICKS(LOCK_WAIT_MS)) != pdTRUE) { ESP_LOGW(TAG, "queue busy, clear skipped"); return; }
    s_n = 0;
    s_clear = true;
    xSemaphoreGive(s_mx);
}

esp_err_t notify_start(void)
{
    if (s_mx) return ESP_OK;
    SemaphoreHandle_t mx = xSemaphoreCreateMutex();
    if (!mx) return ESP_ERR_NO_MEM;
    s_mx = mx;   // before the timer exists: tick_cb takes it
    if (bsp_display_lock(-1) != ESP_OK) { s_mx = NULL; vSemaphoreDelete(mx); return ESP_FAIL; }
    lv_timer_t *tm = lv_timer_create(tick_cb, TICK_MS, NULL);
    bsp_display_unlock();
    if (!tm) { s_mx = NULL; vSemaphoreDelete(mx); return ESP_ERR_NO_MEM; }
    return ESP_OK;
}
