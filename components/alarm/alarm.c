#include "alarm.h"
#include "i18n.h"
#include <stdio.h>
#include <string.h>
#include <time.h>
#include "bsp/esp-bsp.h"
#include "lvgl.h"
#include "ui_theme.h"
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
#define MIN_PER_DAY 1440
#define MAX_REPLAY_MIN 120       // a forward clock jump up to this long (DST is 60 min) still rings the alarms it skipped

static SemaphoreHandle_t s_mx;   // protects s_cfg
static SemaphoreHandle_t s_wmx;  // serialises NVS writes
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
static uint8_t s_pend;             // bit i: alarm i is due and waits for the ringing screen
static int s_last_key = -1;        // minute key of the previous scan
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

// The ringing screen fonts have no glyphs outside ASCII: keep printable ASCII only (UTF-8 letters are dropped, not shown as boxes).
static void ascii_label(char *label, size_t cap)
{
    label[cap - 1] = 0;
    size_t k = 0;
    bool dropped = false;
    for (size_t i = 0; label[i]; i++) {
        const uint8_t ch = (uint8_t)label[i];
        if (ch >= ' ' && ch < 0x7f) label[k++] = (char)ch;
        else dropped = true;
    }
    memset(label + k, 0, cap - k);
    if (dropped) ESP_LOGI(TAG, "alarm label: non-ASCII characters dropped (the font has no glyphs for them)");
}

static void sanitize(alarm_cfg_t *c)
{
    for (int i = 0; i < ALARM_COUNT; i++) {
        if (c->a[i].hour > 23) c->a[i].hour = 7;
        if (c->a[i].min > 59) c->a[i].min = 0;
        c->a[i].days &= 0x7f;
        c->a[i].on = !!c->a[i].on;
        ascii_label(c->a[i].label, sizeof(c->a[i].label));
    }
    for (int i = 0; i < 3; i++)
        if (c->world_tz[i] >= settings_tz_count()) c->world_tz[i] = 0;
    if (c->snooze_min < 1 || c->snooze_min > 30) c->snooze_min = 5;
}

// The NVS blob is the raw struct: it may only grow at the end (a shorter stored blob keeps the defaults of the appended fields).
_Static_assert(sizeof(alarm_cfg_t) == ALARM_COUNT * sizeof(alarm_entry_t) + 4, "alarm_cfg_t is stored as an NVS blob: append fields at the end only");

static void write_now(void)
{
    alarm_cfg_t c;
    xSemaphoreTake(s_wmx, portMAX_DELAY);   // snapshot taken inside it: concurrent writers cannot land an older copy last
    xSemaphoreTake(s_mx, portMAX_DELAY);
    c = s_cfg;
    xSemaphoreGive(s_mx);
    nvs_handle_t h;
    if (nvs_open(NS, NVS_READWRITE, &h) != ESP_OK) {
        ESP_LOGE(TAG, "NVS open for write failed");
        xSemaphoreGive(s_wmx);
        return;
    }
    esp_err_t e = nvs_set_blob(h, KEY, &c, sizeof(c));
    if (e == ESP_OK) e = nvs_commit(h);
    if (e != ESP_OK) ESP_LOGE(TAG, "NVS write failed: %s", esp_err_to_name(e));
    nvs_close(h);
    xSemaphoreGive(s_wmx);
}

static void write_cb(void *arg) { write_now(); }

void alarm_get(alarm_cfg_t *out)
{
    if (!s_mx) { defaults(out); return; }
    xSemaphoreTake(s_mx, portMAX_DELAY);
    *out = s_cfg;
    xSemaphoreGive(s_mx);
}

esp_err_t alarm_set(const alarm_cfg_t *in)
{
    if (!s_mx || !s_wtimer || !in) return ESP_ERR_INVALID_STATE;   // not started: nothing could save the change
    alarm_cfg_t tmp = *in;
    sanitize(&tmp);
    xSemaphoreTake(s_mx, portMAX_DELAY);
    s_cfg = tmp;
    xSemaphoreGive(s_mx);
    esp_timer_stop(s_wtimer);  // a newer change re-arms the delay: a burst of taps costs one write
    const esp_err_t e = esp_timer_start_once(s_wtimer, WRITE_DELAY_US);
    if (e != ESP_OK) ESP_LOGW(TAG, "deferred save not armed: %s", esp_err_to_name(e));
    return e;
}

void alarm_flush(void)
{
    if (!s_wtimer) return;
    esp_timer_stop(s_wtimer);
    write_now();   // unconditional: a write_cb already running is serialised by s_wmx, the latest snapshot lands last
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
    s_ov_title = ov_label(UI_FONT_XL, 0xffffff, -50);
    s_ov_text = ov_label(UI_FONT_L, 0xffe9c7, 20);
    s_ov_hint = ov_label(UI_FONT_S, 0xf2d5a8, 110);
    lv_label_set_text(s_ov_hint, TR("Tap: stop    Hold: snooze", "Dotknij: wyłącz    Przytrzymaj: drzemka"));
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
    ESP_LOGI(TAG, "ringing: %s %s", title, text);
}

// Marks every alarm whose time was reached since the previous scan as due (s_pend). It runs while something rings too, so a
// second alarm of the same minute is not lost. Minutes skipped by a clock jump (DST: 02:30 does not exist on the spring day,
// or a stalled UI thread) are scanned as well; larger jumps (the first SNTP sync) are not replayed.
static void scan_alarms(void)
{
    struct tm tm;
    if (!timesync_get(&tm)) return;
    alarm_cfg_t c;
    alarm_get(&c);
    const int key = (tm.tm_year * 366 + tm.tm_yday) * MIN_PER_DAY + tm.tm_hour * 60 + tm.tm_min;  // one ring per alarm per minute
    const int wd = (tm.tm_wday + 6) % 7;                                                          // tm: Sunday = 0 -> Monday = 0
    const bool replay = s_last_key >= 0 && key > s_last_key && key - s_last_key <= MAX_REPLAY_MIN;
    for (int k = replay ? s_last_key + 1 : key; k <= key; k++) {
        const int mm = k % MIN_PER_DAY, wd_k = (wd + (k / MIN_PER_DAY - key / MIN_PER_DAY) + 7) % 7;
        for (int i = 0; i < ALARM_COUNT; i++) {
            const alarm_entry_t *a = &c.a[i];
            if (!a->on || a->hour != mm / 60 || a->min != mm % 60 || s_fired_key[i] == k) continue;
            if (a->days && !(a->days & (1 << wd_k))) continue;
            s_fired_key[i] = k;
            s_pend |= (uint8_t)(1u << i);
            if (k < key) ESP_LOGI(TAG, "alarm %d is late: its minute was skipped by a clock jump", i + 1);
        }
    }
    s_last_key = key;
}

// ---------- the 500 ms check (LVGL thread) ----------
static void tick_cb(lv_timer_t *t)
{
    const int64_t now_ms = esp_timer_get_time() / 1000;
    if (!s_ring && s_ov && s_ov_close) { lv_obj_delete(s_ov); s_ov = NULL; s_ov_close = false; }
    scan_alarms();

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
        ring_start(TR("Timer", "Minutnik"), TR("Time is up", "Czas minął"));
        return;
    }
    if (s_snooze_until_ms && now_ms >= s_snooze_until_ms) {
        s_snooze_until_ms = 0;
        char txt[24];
        strlcpy(txt, s_snooze_text, sizeof(txt));
        ring_start(TR("Alarm", "Budzik"), txt);
        return;
    }

    for (int i = 0; i < ALARM_COUNT; i++) {   // the next due alarm rings once the previous one was stopped
        if (!(s_pend & (1u << i))) continue;
        s_pend &= (uint8_t)~(1u << i);
        alarm_cfg_t c;
        alarm_get(&c);
        const alarm_entry_t *a = &c.a[i];
        char txt[24];
        if (a->label[0]) strlcpy(txt, a->label, sizeof(txt));
        else snprintf(txt, sizeof(txt), "%02d:%02d", a->hour, a->min);
        ring_start(TR("Alarm", "Budzik"), txt);
        return;
    }
}

// A stored blob shorter than the struct (older firmware) keeps the defaults for the fields appended later.
static void load_config(void)
{
    defaults(&s_cfg);
    nvs_handle_t h;
    if (nvs_open(NS, NVS_READONLY, &h) != ESP_OK) return;
    alarm_cfg_t tmp;
    defaults(&tmp);
    size_t len = sizeof(tmp);
    const esp_err_t e = nvs_get_blob(h, KEY, &tmp, &len);
    if (e == ESP_OK && len >= ALARM_COUNT * sizeof(alarm_entry_t) && len <= sizeof(tmp)) {
        sanitize(&tmp);
        s_cfg = tmp;
    } else if (e != ESP_ERR_NVS_NOT_FOUND) {
        ESP_LOGW(TAG, "stored alarms rejected (%s, %u bytes, expected up to %u): defaults used", esp_err_to_name(e), (unsigned)len,
                 (unsigned)sizeof(tmp));
    }
    nvs_close(h);
}

esp_err_t alarm_start(void)
{
    if (s_mx) return ESP_OK;
    SemaphoreHandle_t mx = xSemaphoreCreateMutex();
    SemaphoreHandle_t wmx = xSemaphoreCreateMutex();
    const esp_timer_create_args_t wa = {.callback = write_cb, .name = "alarm_save"};
    esp_timer_handle_t wt = NULL;
    esp_err_t e = (mx && wmx) ? esp_timer_create(&wa, &wt) : ESP_ERR_NO_MEM;
    if (e != ESP_OK) {
        ESP_LOGE(TAG, "init failed: %s", esp_err_to_name(e));
        if (mx) vSemaphoreDelete(mx);
        if (wmx) vSemaphoreDelete(wmx);
        return e;
    }
    for (int i = 0; i < ALARM_COUNT; i++) s_fired_key[i] = -1;
    s_pend = 0;
    s_last_key = -1;
    s_wmx = wmx;
    s_mx = mx;   // before the tick timer exists: tick_cb reads the config through it
    s_wtimer = wt;
    load_config();
    lv_timer_t *tick = NULL;
    if (bsp_display_lock(-1) == ESP_OK) {
        tick = lv_timer_create(tick_cb, TICK_MS, NULL);
        bsp_display_unlock();
    }
    if (!tick) {
        ESP_LOGE(TAG, "tick timer not created: alarms disabled");
        s_wtimer = NULL;
        s_mx = NULL;
        s_wmx = NULL;
        esp_timer_delete(wt);
        vSemaphoreDelete(mx);
        vSemaphoreDelete(wmx);
        return ESP_ERR_NO_MEM;
    }
    s_tick = tick;
    ESP_LOGI(TAG, "alarms ready");
    return ESP_OK;
}
