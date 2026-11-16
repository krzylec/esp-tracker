#include "pet_state.h"
#include <stdio.h>
#include <string.h>
#include <time.h>
#include "nvs.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "pet_bg.h"
#include "pet_bgs.h"
#include "pet_skins.h"
#include "timesync.h"

static const char *TAG = "pet";
#define NS "tracker"
#define KEY "pet"
#define PET_VERSION 3
#define PET_V1_SIZE 12          // version 1 blob: everything before lamp_on
#define PET_V2_SIZE 16          // version 2 blob: everything before bg
#define SCHED_UNKNOWN 2         // sched_last: no scheduled value seen yet
#define WRITE_DELAY_US 500000

#define FULLNESS_MIN 10
#define MOOD_MIN 15
#define LEVEL_MAX 100
#define DEFAULT_FULLNESS 80
#define DEFAULT_MOOD 70

// Decay runs in whole steps so frequent reads never lose fractions of a step:
// 3 fullness per 20 min (full -> hungry in ~8 h), 1 mood per 20 min (slower drift).
#define DECAY_STEP_S 1200
#define DECAY_FULLNESS_PER_STEP 3
#define DECAY_MOOD_PER_STEP 1
#define ELAPSED_MAX_S (3 * 24 * 3600)   // a long absence is capped; the floors do the rest

#define PET_MOOD_PET 8

static const struct { uint8_t fullness, mood; } FOOD[PET_FOOD_COUNT] = {
    [PET_FOOD_ONIGIRI] = {35, 5},
    [PET_FOOD_FISH]    = {25, 15},
    [PET_FOOD_MOCHI]   = {10, 25},
};

_Static_assert(sizeof(pet_state_t) == 20, "pet_state_t layout is stored in NVS; append fields only and migrate by length");

static SemaphoreHandle_t s_mx;            // protects everything below
static StaticSemaphore_t s_mx_buf;
static pet_state_t s_st;
static esp_timer_handle_t s_wtimer;
static uint32_t s_saves, s_lamp_manual, s_lamp_sched;
static esp_err_t s_last_err;

static uint8_t clamp_level(int v, int lo)
{
    return (uint8_t)(v < lo ? lo : (v > LEVEL_MAX ? LEVEL_MAX : v));
}

static void defaults(pet_state_t *s)
{
    memset(s, 0, sizeof(*s));
    s->version = PET_VERSION;
    s->fullness = DEFAULT_FULLNESS;
    s->mood = DEFAULT_MOOD;
    s->lamp_on = 1;
    s->sched_last = SCHED_UNKNOWN;
}

static void sanitize(pet_state_t *s)
{
    s->version = PET_VERSION;
    s->fullness = clamp_level(s->fullness, FULLNESS_MIN);
    s->mood = clamp_level(s->mood, MOOD_MIN);
    s->reserved = 0;
    s->lamp_on = s->lamp_on ? 1 : 0;
    if (s->sched_last > SCHED_UNKNOWN) s->sched_last = SCHED_UNKNOWN;
    const int skins = pet_skin_count();
    if (s->skin >= skins) s->skin = skins > 0 ? (uint8_t)(skins - 1) : 0;  // a skin removed from the build falls back
    s->reserved2 = 0;
    const int bgs = pet_bg_count();
    if (s->bg >= bgs) s->bg = 0;  // a background removed from the build falls back to the first
    s->motion_off = s->motion_off ? 1 : 0;
    s->reserved3 = s->reserved4 = 0;
}

// Accepts the current blob and the 12- / 16-byte version 1 / 2 blobs (new fields take their defaults). Result is sanitized.
static bool from_blob(pet_state_t *out, const void *buf, size_t len)
{
    defaults(out);
    if (len == sizeof(*out)) {
        memcpy(out, buf, len);
        if (out->version != PET_VERSION) return false;
    } else if (len == PET_V2_SIZE) {
        memcpy(out, buf, len);
        if (out->version != 2) return false;
    } else if (len == PET_V1_SIZE) {
        memcpy(out, buf, len);
        if (out->version != 1) return false;
    } else {
        return false;
    }
    sanitize(out);
    return true;
}

// Real unix time, or 0 while SNTP has not set the clock (decay must not run on 1970).
static uint32_t now_ts(void)
{
    struct tm tm;
    if (!timesync_get(&tm)) return 0;
    time_t t = time(NULL);
    return t > 0 ? (uint32_t)t : 0;
}

// Caller holds s_mx.
static void apply_decay(uint32_t now)
{
    if (now == 0) return;
    if (s_st.last_ts == 0 || now < s_st.last_ts) { s_st.last_ts = now; return; }
    uint32_t el = now - s_st.last_ts;
    if (el > ELAPSED_MAX_S) {
        el = ELAPSED_MAX_S;
        s_st.last_ts = now - ELAPSED_MAX_S;
    }
    uint32_t steps = el / DECAY_STEP_S;
    if (steps == 0) return;
    s_st.fullness = clamp_level((int)s_st.fullness - (int)(steps * DECAY_FULLNESS_PER_STEP), FULLNESS_MIN);
    s_st.mood = clamp_level((int)s_st.mood - (int)(steps * DECAY_MOOD_PER_STEP), MOOD_MIN);
    s_st.last_ts += steps * DECAY_STEP_S;
}

static void write_now(void)
{
    pet_state_t c;
    xSemaphoreTake(s_mx, portMAX_DELAY);
    c = s_st;
    xSemaphoreGive(s_mx);
    nvs_handle_t h;
    esp_err_t e = nvs_open(NS, NVS_READWRITE, &h);
    if (e != ESP_OK) {
        ESP_LOGW(TAG, "NVS open for write failed: %s", esp_err_to_name(e));
    } else {
        e = nvs_set_blob(h, KEY, &c, sizeof(c));
        if (e == ESP_OK) e = nvs_commit(h);
        if (e != ESP_OK) ESP_LOGW(TAG, "NVS write failed: %s", esp_err_to_name(e));
        nvs_close(h);
    }
    xSemaphoreTake(s_mx, portMAX_DELAY);
    s_last_err = e;
    if (e == ESP_OK) s_saves++;
    xSemaphoreGive(s_mx);
}

static void write_cb(void *arg) { (void)arg; write_now(); }

static void schedule_write(void)
{
    if (!s_wtimer) return;
    esp_timer_stop(s_wtimer);  // a burst of taps costs one write
    esp_timer_start_once(s_wtimer, WRITE_DELAY_US);
}

static void load(void)
{
    defaults(&s_st);
    nvs_handle_t h;
    esp_err_t e = nvs_open(NS, NVS_READONLY, &h);
    if (e != ESP_OK) {
        if (e != ESP_ERR_NVS_NOT_FOUND) ESP_LOGW(TAG, "NVS open failed: %s", esp_err_to_name(e));
        return;
    }
    pet_state_t tmp;
    size_t len = sizeof(tmp);
    memset(&tmp, 0, sizeof(tmp));
    e = nvs_get_blob(h, KEY, &tmp, &len);
    nvs_close(h);
    if (e == ESP_OK && from_blob(&s_st, &tmp, len)) {
        if (len != sizeof(tmp)) ESP_LOGI(TAG, "migrated pet state from %u bytes", (unsigned)len);
    } else if (e != ESP_ERR_NVS_NOT_FOUND) {
        defaults(&s_st);
        ESP_LOGW(TAG, "stored pet state ignored (err %s, len %u), using defaults", esp_err_to_name(e), (unsigned)len);
    }
}

void pet_state_init(void)
{
    bool creator = false;
    static portMUX_TYPE mux = portMUX_INITIALIZER_UNLOCKED;
    portENTER_CRITICAL(&mux);
    if (!s_mx) {
        s_mx = xSemaphoreCreateMutexStatic(&s_mx_buf);
        xSemaphoreTake(s_mx, 0);   // other callers block until the load below finishes
        creator = true;
    }
    portEXIT_CRITICAL(&mux);
    if (!creator) return;

    load();
    const esp_timer_create_args_t a = { .callback = write_cb, .name = "pet_wr" };
    esp_err_t e = esp_timer_create(&a, &s_wtimer);
    if (e != ESP_OK) {
        s_wtimer = NULL;
        s_last_err = e;
        ESP_LOGW(TAG, "write timer create failed: %s (state will not be saved)", esp_err_to_name(e));
    }
    xSemaphoreGive(s_mx);
}

void pet_state_get(pet_state_t *out)
{
    if (!out) return;
    pet_state_init();
    uint32_t now = now_ts();
    xSemaphoreTake(s_mx, portMAX_DELAY);
    uint32_t before = s_st.last_ts;
    apply_decay(now);
    bool changed = s_st.last_ts != before;
    *out = s_st;
    xSemaphoreGive(s_mx);
    if (changed) schedule_write();
}

void pet_state_feed(uint8_t food)
{
    if (food >= PET_FOOD_COUNT) return;
    pet_state_init();
    uint32_t now = now_ts();
    xSemaphoreTake(s_mx, portMAX_DELAY);
    apply_decay(now);
    s_st.fullness = clamp_level(s_st.fullness + FOOD[food].fullness, FULLNESS_MIN);
    s_st.mood = clamp_level(s_st.mood + FOOD[food].mood, MOOD_MIN);
    if (s_st.fed_count < UINT32_MAX) s_st.fed_count++;
    xSemaphoreGive(s_mx);
    schedule_write();
}

void pet_state_pet(void)
{
    pet_state_init();
    uint32_t now = now_ts();
    xSemaphoreTake(s_mx, portMAX_DELAY);
    apply_decay(now);
    s_st.mood = clamp_level(s_st.mood + PET_MOOD_PET, MOOD_MIN);
    xSemaphoreGive(s_mx);
    schedule_write();
}

void pet_state_flush(void)
{
    if (!s_mx) return;
    if (s_wtimer && esp_timer_is_active(s_wtimer)) {
        esp_timer_stop(s_wtimer);
        write_now();
    }
}

size_t pet_state_backup_get(void *buf, size_t cap)
{
    if (!buf || cap < sizeof(pet_state_t)) return 0;
    pet_state_t c;
    pet_state_get(&c);
    memcpy(buf, &c, sizeof(c));
    return sizeof(c);
}

bool pet_state_backup_restore(const void *buf, size_t len)
{
    pet_state_t tmp;
    if (!buf || !from_blob(&tmp, buf, len)) return false;
    pet_state_init();
    xSemaphoreTake(s_mx, portMAX_DELAY);
    s_st = tmp;
    xSemaphoreGive(s_mx);
    schedule_write();
    return true;
}

void pet_state_set_lamp(bool on, bool manual)
{
    pet_state_init();
    xSemaphoreTake(s_mx, portMAX_DELAY);
    const bool changed = s_st.lamp_on != (on ? 1 : 0);
    s_st.lamp_on = on ? 1 : 0;
    if (changed) {
        if (manual) s_lamp_manual++;
        else s_lamp_sched++;
    }
    xSemaphoreGive(s_mx);
    if (changed) {
        ESP_LOGI(TAG, "lamp %s (%s)", on ? "on" : "off", manual ? "manual" : "schedule");
        schedule_write();
    }
}

bool pet_state_lamp(void)
{
    pet_state_init();
    xSemaphoreTake(s_mx, portMAX_DELAY);
    const bool on = s_st.lamp_on != 0;
    xSemaphoreGive(s_mx);
    return on;
}

uint8_t pet_state_sched_exchange(uint8_t scheduled)
{
    if (scheduled >= SCHED_UNKNOWN) return scheduled;  // no clock: nothing to remember
    pet_state_init();
    xSemaphoreTake(s_mx, portMAX_DELAY);
    const uint8_t prev = s_st.sched_last;
    s_st.sched_last = scheduled;
    xSemaphoreGive(s_mx);
    if (prev != scheduled) schedule_write();
    return prev;
}

uint8_t pet_state_get_skin(void)
{
    pet_state_init();
    xSemaphoreTake(s_mx, portMAX_DELAY);
    const uint8_t skin = s_st.skin;
    xSemaphoreGive(s_mx);
    return skin;
}

void pet_state_set_skin(uint8_t skin)
{
    if (skin >= pet_skin_count()) return;  // an out-of-range request from the API is ignored
    pet_state_init();
    xSemaphoreTake(s_mx, portMAX_DELAY);
    const bool changed = s_st.skin != skin;
    s_st.skin = skin;
    xSemaphoreGive(s_mx);
    if (changed) schedule_write();
}

uint8_t pet_state_get_bg(void)
{
    pet_state_init();
    xSemaphoreTake(s_mx, portMAX_DELAY);
    const uint8_t bg = s_st.bg;
    xSemaphoreGive(s_mx);
    return bg;
}

void pet_state_set_bg(uint8_t bg)
{
    if (bg >= pet_bg_count()) return;  // an out-of-range request from the API is ignored
    pet_state_init();
    xSemaphoreTake(s_mx, portMAX_DELAY);
    const bool changed = s_st.bg != bg;
    s_st.bg = bg;
    xSemaphoreGive(s_mx);
    if (changed) schedule_write();
}

bool pet_state_get_motion(void)
{
    pet_state_init();
    xSemaphoreTake(s_mx, portMAX_DELAY);
    const bool on = s_st.motion_off == 0;
    xSemaphoreGive(s_mx);
    return on;
}

void pet_state_set_motion(bool on)
{
    pet_state_init();
    xSemaphoreTake(s_mx, portMAX_DELAY);
    const bool changed = (s_st.motion_off == 0) != on;
    s_st.motion_off = on ? 0 : 1;
    xSemaphoreGive(s_mx);
    if (changed) schedule_write();
}

void pet_state_reset(void)
{
    pet_state_init();
    pet_state_t d;
    defaults(&d);
    d.last_ts = now_ts();
    xSemaphoreTake(s_mx, portMAX_DELAY);
    d.skin = s_st.skin;  // the chosen look is not a stat: a stat reset keeps it
    d.bg = s_st.bg;
    d.motion_off = s_st.motion_off;
    s_st = d;
    xSemaphoreGive(s_mx);
    schedule_write();
}

int pet_state_diag(char *buf, size_t n)
{
    if (!buf || n == 0) return 0;
    pet_state_init();
    xSemaphoreTake(s_mx, portMAX_DELAY);
    const pet_state_t st = s_st;
    const uint32_t saves = s_saves, lamp_manual = s_lamp_manual, lamp_sched = s_lamp_sched;
    const esp_err_t last_err = s_last_err;
    xSemaphoreGive(s_mx);
    int len = snprintf(buf, n,
                       "\"pet\":{\"fullness\":%u,\"mood\":%u,\"fed\":%lu,\"saves\":%lu,\"last_err\":%d,"
                       "\"lamp\":%u,\"sched_last\":%u,\"lamp_manual\":%lu,\"lamp_sched\":%lu,\"skin\":%u,\"skin_name\":\"%s\","
                       "\"bg\":%u,\"bg_name\":\"%s\",\"motion\":%u",
                       (unsigned)st.fullness, (unsigned)st.mood, (unsigned long)st.fed_count,
                       (unsigned long)saves, (int)last_err, (unsigned)st.lamp_on, (unsigned)st.sched_last,
                       (unsigned long)lamp_manual, (unsigned long)lamp_sched, (unsigned)st.skin, pet_skin_name(st.skin),
                       (unsigned)st.bg, pet_bg_name(st.bg), st.motion_off ? 0u : 1u);
    if (len < 0 || len + 2 >= (int)n) { buf[0] = 0; return 0; }  // truncated: better nothing than broken JSON
    // The engine snapshot is optional: when the caller's buffer is too small the fragment stays valid without it.
    char rt[160];
    const int rl = pet_bg_diag(rt, sizeof(rt));
    if (rl > 0 && len + 1 + rl + 2 <= (int)n) len += snprintf(buf + len, n - len, ",%s", rt);
    buf[len++] = '}';
    buf[len] = 0;
    return len;
}
