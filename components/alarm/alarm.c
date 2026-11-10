#include "alarm.h"
#include <stdio.h>
#include <string.h>
#include <time.h>
#include "bsp/esp-bsp.h"
#include "lvgl.h"
#include "nvs.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "settings.h"
#include "sound.h"
#include "timesync.h"

static const char *TAG = "alarm";
#define NS "tracker"
#define KEY "alarms"
#define TICK_MS 500
#define BEEP_EVERY_TICKS 3       // one beep every 1.5 s (every 3 s at night)
#define RING_MAX_MS 60000        // an unanswered alarm stops by itself after one minute
#define WRITE_DELAY_US 500000

static SemaphoreHandle_t s_mx;   // protects s_cfg
static alarm_cfg_t s_cfg;
static esp_timer_handle_t s_wtimer;  // deferred NVS write (runs in the esp_timer task: internal stack, flash writes are fine there)
static lv_timer_t *s_tick;

// countdown timer (LVGL thread only)
static alarm_timer_state_t s_ts = ALARM_TIMER_IDLE;
static uint32_t s_ttotal;
static int64_t s_tend_us, s_trem_us;

// ringing (LVGL thread only)
static bool s_ring;
static char s_ring_title[12], s_ring_text[24];
static int64_t s_ring_t0_ms;
static int s_ring_ticks;
static int64_t s_snooze_until_ms;  // 0 = none
static char s_snooze_text[24];
static int s_fired_key[ALARM_COUNT];
static lv_obj_t *s_ov, *s_ov_title, *s_ov_text, *s_ov_hint;
static bool s_ov_close;

// ---------- config ----------
static void defaults(alarm_cfg_t *c)
{
    memset(c, 0, sizeof(*c));
    for (int i = 0; i < ALARM_COUNT; i++) { c->a[i].hour = 7 + i; c->a[i].min = 0; }
    c->world_tz[0] = 1;   // London
    c->world_tz[1] = 12;  // New York
    c->world_tz[2] = 8;   // Japan, Korea
    c->snooze_min = 5;
}

static void sanitize(alarm_cfg_t *c)
{
    for (int i = 0; i < ALARM_COUNT; i++) {
        if (c->a[i].hour > 23) c->a[i].hour = 7;
        if (c->a[i].min > 59) c->a[i].min = 0;
        c->a[i].days &= 0x7f;
        c->a[i].on = !!c->a[i].on;
        c->a[i].label[sizeof(c->a[i].label) - 1] = 0;
    }
    for (int i = 0; i < 3; i++)
        if (c->world_tz[i] >= settings_tz_count()) c->world_tz[i] = 0;
    if (c->snooze_min < 1 || c->snooze_min > 30) c->snooze_min = 5;
}

static void write_now(void)
{
    alarm_cfg_t c;
    xSemaphoreTake(s_mx, portMAX_DELAY);
    c = s_cfg;
    xSemaphoreGive(s_mx);
    nvs_handle_t h;
    if (nvs_open(NS, NVS_READWRITE, &h) != ESP_OK) { ESP_LOGE(TAG, "NVS open for write failed"); return; }
    esp_err_t e = nvs_set_blob(h, KEY, &c, sizeof(c));
    if (e == ESP_OK) e = nvs_commit(h);
    if (e != ESP_OK) ESP_LOGE(TAG, "NVS write failed: %s", esp_err_to_name(e));
    nvs_close(h);
}

static void write_cb(void *arg) { write_now(); }

void alarm_get(alarm_cfg_t *out)
{
    xSemaphoreTake(s_mx, portMAX_DELAY);
    *out = s_cfg;
    xSemaphoreGive(s_mx);
}

esp_err_t alarm_set(const alarm_cfg_t *in)
{
    alarm_cfg_t tmp = *in;
    sanitize(&tmp);
    xSemaphoreTake(s_mx, portMAX_DELAY);
    s_cfg = tmp;
    xSemaphoreGive(s_mx);
    if (s_wtimer) {
        esp_timer_stop(s_wtimer);  // a newer change re-arms the delay: a burst of taps costs one write
        esp_timer_start_once(s_wtimer, WRITE_DELAY_US);
    }
    return ESP_OK;
}

void alarm_flush(void)
{
    if (s_wtimer && esp_timer_is_active(s_wtimer)) {
        esp_timer_stop(s_wtimer);
        write_now();
    }
}

// ---------- countdown timer ----------
void alarm_timer_start(uint32_t seconds)
{
    if (seconds == 0) return;
    s_ttotal = seconds;
    s_tend_us = esp_timer_get_time() + (int64_t)seconds * 1000000;
    s_ts = ALARM_TIMER_RUNNING;
}

void alarm_timer_pause(void)
{
    if (s_ts != ALARM_TIMER_RUNNING) return;
    s_trem_us = s_tend_us - esp_timer_get_time();
    if (s_trem_us < 0) s_trem_us = 0;
    s_ts = ALARM_TIMER_PAUSED;
}

void alarm_timer_resume(void)
{
    if (s_ts != ALARM_TIMER_PAUSED) return;
    s_tend_us = esp_timer_get_time() + s_trem_us;
    s_ts = ALARM_TIMER_RUNNING;
}

void alarm_timer_reset(void)
{
    s_ts = ALARM_TIMER_IDLE;
    s_ttotal = 0;
}

void alarm_timer_add(uint32_t seconds)
{
    if (s_ts == ALARM_TIMER_RUNNING) { s_tend_us += (int64_t)seconds * 1000000; s_ttotal += seconds; }
    else if (s_ts == ALARM_TIMER_PAUSED) { s_trem_us += (int64_t)seconds * 1000000; s_ttotal += seconds; }
    else alarm_timer_start(seconds);
}

void alarm_timer_state(alarm_timer_t *out)
{
    out->state = s_ts;
    out->total_s = s_ttotal;
    int64_t rem = 0;
    if (s_ts == ALARM_TIMER_RUNNING) rem = s_tend_us - esp_timer_get_time();
    else if (s_ts == ALARM_TIMER_PAUSED) rem = s_trem_us;
    out->remaining_s = rem > 0 ? (uint32_t)((rem + 999999) / 1000000) : 0;
}

// ---------- ringing overlay ----------
static void ov_hide(void)
{
    if (!s_ov) return;
    lv_obj_add_flag(s_ov, LV_OBJ_FLAG_HIDDEN);
    lv_obj_remove_flag(s_ov, LV_OBJ_FLAG_CLICKABLE);  // deleted by the next tick (not inside its own event)
    s_ov_close = true;
}

void alarm_dismiss(void)
{
    if (!s_ring) return;
    s_ring = false;
    if (s_ts == ALARM_TIMER_DONE) s_ts = ALARM_TIMER_IDLE;
    ov_hide();
}

void alarm_snooze(void)
{
    if (!s_ring) return;
    alarm_cfg_t c;
    alarm_get(&c);
    s_snooze_until_ms = esp_timer_get_time() / 1000 + (int64_t)c.snooze_min * 60000;
    strlcpy(s_snooze_text, s_ring_text, sizeof(s_snooze_text));
    alarm_dismiss();
}

bool alarm_ringing(void) { return s_ring; }

static void ov_click_cb(lv_event_t *e) { alarm_dismiss(); }
static void ov_long_cb(lv_event_t *e) { alarm_snooze(); }

static lv_obj_t *ov_label(const lv_font_t *f, uint32_t col, int y)
{
    lv_obj_t *l = lv_label_create(s_ov);
    lv_obj_set_style_text_font(l, f, 0);
    lv_obj_set_style_text_color(l, lv_color_hex(col), 0);
    lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_width(l, 300);
    lv_label_set_long_mode(l, LV_LABEL_LONG_DOT);
    lv_label_set_text(l, "");
    lv_obj_align(l, LV_ALIGN_CENTER, 0, y);
    return l;
}

static void ov_create(void)
{
    if (s_ov && s_ov_close) { lv_obj_delete(s_ov); s_ov = NULL; s_ov_close = false; }
    if (s_ov) return;
    s_ov = lv_obj_create(lv_layer_top());
    lv_obj_set_size(s_ov, 466, 466);
    lv_obj_set_pos(s_ov, 0, 0);
    lv_obj_set_style_radius(s_ov, 0, 0);
    lv_obj_set_style_border_width(s_ov, 0, 0);
    lv_obj_set_style_pad_all(s_ov, 0, 0);
    lv_obj_set_style_bg_opa(s_ov, LV_OPA_COVER, 0);
    lv_obj_remove_flag(s_ov, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(s_ov, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(s_ov, ov_click_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_add_event_cb(s_ov, ov_long_cb, LV_EVENT_LONG_PRESSED, NULL);
    s_ov_title = ov_label(&lv_font_montserrat_48, 0xffffff, -50);
    s_ov_text = ov_label(&lv_font_montserrat_28, 0xffe9c7, 20);
    s_ov_hint = ov_label(&lv_font_montserrat_14, 0xf2d5a8, 110);
    lv_label_set_text(s_ov_hint, "Tap: stop    Hold: snooze");
}

static void ring_start(const char *title, const char *text)
{
    lv_display_trigger_activity(NULL);  // wakes the screensaver (the launcher leaves it on the next idle tick)
    ov_create();
    lv_obj_remove_flag(s_ov, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(s_ov, LV_OBJ_FLAG_CLICKABLE);
    s_ov_close = false;
    lv_obj_move_foreground(s_ov);
    strlcpy(s_ring_title, title, sizeof(s_ring_title));
    strlcpy(s_ring_text, text, sizeof(s_ring_text));
    lv_label_set_text(s_ov_title, s_ring_title);
    lv_label_set_text(s_ov_text, s_ring_text);
    s_ring = true;
    s_ring_t0_ms = esp_timer_get_time() / 1000;
    s_ring_ticks = 0;
    s_snooze_until_ms = 0;
    ESP_LOGI(TAG, "ringing: %s %s", title, text);
}

// ---------- the 500 ms check (LVGL thread) ----------
static void tick_cb(lv_timer_t *t)
{
    const int64_t now_ms = esp_timer_get_time() / 1000;
    if (!s_ring && s_ov && s_ov_close) { lv_obj_delete(s_ov); s_ov = NULL; s_ov_close = false; }

    if (s_ring) {
        s_ring_ticks++;
        lv_obj_set_style_bg_color(s_ov, lv_color_hex((s_ring_ticks & 1) ? 0xb36200 : 0x1a0d00), 0);
        const int every = timesync_is_night() ? 2 * BEEP_EVERY_TICKS : BEEP_EVERY_TICKS;  // quieter at night: fewer beeps
        if (s_ring_ticks % every == 1) sound_beep();
        if (now_ms - s_ring_t0_ms > RING_MAX_MS) alarm_dismiss();  // nobody answered
        return;
    }

    if (s_ts == ALARM_TIMER_RUNNING && esp_timer_get_time() >= s_tend_us) {
        s_ts = ALARM_TIMER_DONE;
        ring_start("Timer", "Time is up");
        return;
    }
    if (s_snooze_until_ms && now_ms >= s_snooze_until_ms) {
        char txt[24];
        strlcpy(txt, s_snooze_text, sizeof(txt));
        ring_start("Alarm", txt);
        return;
    }

    struct tm tm;
    if (!timesync_get(&tm)) return;
    alarm_cfg_t c;
    alarm_get(&c);
    const int key = (tm.tm_year * 366 + tm.tm_yday) * 1440 + tm.tm_hour * 60 + tm.tm_min;  // one ring per alarm per minute
    const int wd = (tm.tm_wday + 6) % 7;                                                     // tm: Sunday = 0 -> Monday = 0
    for (int i = 0; i < ALARM_COUNT; i++) {
        const alarm_entry_t *a = &c.a[i];
        if (!a->on || a->hour != tm.tm_hour || a->min != tm.tm_min || s_fired_key[i] == key) continue;
        if (a->days && !(a->days & (1 << wd))) continue;
        s_fired_key[i] = key;
        char txt[24];
        if (a->label[0]) strlcpy(txt, a->label, sizeof(txt));
        else snprintf(txt, sizeof(txt), "%02d:%02d", a->hour, a->min);
        ring_start("Alarm", txt);
        return;
    }
}

esp_err_t alarm_start(void)
{
    if (s_mx) return ESP_OK;
    s_mx = xSemaphoreCreateMutex();
    for (int i = 0; i < ALARM_COUNT; i++) s_fired_key[i] = -1;
    defaults(&s_cfg);
    nvs_handle_t h;
    if (nvs_open(NS, NVS_READONLY, &h) == ESP_OK) {
        alarm_cfg_t tmp;
        size_t len = sizeof(tmp);
        if (nvs_get_blob(h, KEY, &tmp, &len) == ESP_OK && len == sizeof(tmp)) {
            sanitize(&tmp);
            s_cfg = tmp;
        }
        nvs_close(h);
    }
    const esp_timer_create_args_t wa = {.callback = write_cb, .name = "alarm_save"};
    esp_timer_create(&wa, &s_wtimer);
    bsp_display_lock(-1);
    s_tick = lv_timer_create(tick_cb, TICK_MS, NULL);
    bsp_display_unlock();
    ESP_LOGI(TAG, "alarms ready");
    return ESP_OK;
}
