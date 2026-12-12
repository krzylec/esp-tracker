#include <string.h>
#include <stddef.h>
#include <stdlib.h>
#include <math.h>
#include <time.h>
#include "settings.h"
#include "i18n.h"
#include "nvs_flash.h"
#include "nvs.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#define SETTINGS_VERSION 3

// v3 added saver_s inside the former tail padding: the blob size must stay the same so v2 settings migrate
_Static_assert(sizeof(settings_t) == 136, "settings_t size changed: add a real migration");
_Static_assert(sizeof(ui_cfg_t) == 44, "ui_cfg_t size changed: append fields only and extend the length migration in settings_init");
#define NS "tracker"
#define KEY "cfg"
#define UI_KEY "uicfg"

#ifndef DEFAULT_WIFI_SSID
#define DEFAULT_WIFI_SSID ""
#endif
#ifndef DEFAULT_WIFI_PASS
#define DEFAULT_WIFI_PASS ""
#endif

static const char *TAG = "settings";
static SemaphoreHandle_t s_mx;
static settings_t s_cur;
static ui_cfg_t s_ui;
static menu_cfg_t s_menu;
static settings_listener_t s_cb;
static char s_panel_pw[33];

// ---------- deferred NVS writes ----------
// settings_update()/uicfg_update() change the RAM copy at once; the flash write is done by one worker task (internal-RAM stack,
// flash writes need it) ~500 ms after the last change, so a slider drag or a burst of changes costs one write and the
// LVGL thread never waits for a sector erase.
#define WRITE_DELAY_MS 500
#define DIRTY_CFG 1
#define DIRTY_UI 2
#define DIRTY_MENU 4
#define DIRTY_EXTRA 8  // pending settings_defer_* values (other modules' small keys)
#define BACKOFF_MIN_MS WRITE_DELAY_MS
#define BACKOFF_MAX_MS 30000
#define DEFER_SLOTS 4
typedef struct {
    char key[16];
    bool is_i32;
    bool pending;
    uint8_t len;
    uint8_t data[SETTINGS_DEFER_MAX];
} defer_slot_t;
static SemaphoreHandle_t s_wmx;       // serializes flushes (worker vs settings_flush)
static TaskHandle_t s_wt;             // the single worker, created on first use
static uint8_t s_dirty;               // DIRTY_* bits, protected by s_mx
static TickType_t s_due;              // when the pending write may happen, protected by s_mx
static defer_slot_t s_slots[DEFER_SLOTS];  // protected by s_mx
static uint32_t s_backoff_ms = BACKOFF_MIN_MS;  // retry delay after a failed write, only touched under s_wmx
static esp_err_t s_flush_err = ESP_OK;          // last flush result
static uint32_t s_flush_fails;                  // failed flushes since boot
static void write_task(void *arg);

esp_err_t settings_flush_error(void) { return s_flush_err; }
uint32_t settings_flush_fail_count(void) { return s_flush_fails; }

static esp_err_t mark_dirty_locked(uint8_t bit, TickType_t delay)  // call with s_mx held
{
    s_dirty |= bit;
    s_due = xTaskGetTickCount() + delay;
    if (!s_wt && xTaskCreate(write_task, "nvs_write", 4096, NULL, 2, &s_wt) != pdPASS) {
        s_wt = NULL;
        ESP_LOGE(TAG, "cannot create the NVS writer task: settings stay in RAM until settings_flush()");
        return ESP_ERR_NO_MEM;
    }
    xTaskNotifyGive(s_wt);
    return ESP_OK;
}

static esp_err_t write_slots(nvs_handle_t h, const defer_slot_t *sl)
{
    esp_err_t e = ESP_OK;
    for (int i = 0; i < DEFER_SLOTS && e == ESP_OK; i++) {
        if (!sl[i].pending) continue;
        if (sl[i].is_i32) {
            int32_t v;
            memcpy(&v, sl[i].data, sizeof(v));
            e = nvs_set_i32(h, sl[i].key, v);
        } else {
            e = nvs_set_blob(h, sl[i].key, sl[i].data, sl[i].len);
        }
        if (e != ESP_OK) ESP_LOGE(TAG, "NVS write of key %s failed: %s", sl[i].key, esp_err_to_name(e));
    }
    return e;
}

static void flush_now(void)
{
    xSemaphoreTake(s_wmx, portMAX_DELAY);
    xSemaphoreTake(s_mx, portMAX_DELAY);
    uint8_t d = s_dirty;
    s_dirty = 0;
    settings_t cfg = s_cur;
    ui_cfg_t ui = s_ui;
    menu_cfg_t menu = s_menu;
    defer_slot_t slots[DEFER_SLOTS];
    memcpy(slots, s_slots, sizeof(slots));
    for (int i = 0; i < DEFER_SLOTS; i++) s_slots[i].pending = false;
    xSemaphoreGive(s_mx);
    if (d) {
        nvs_handle_t h;
        esp_err_t e = nvs_open(NS, NVS_READWRITE, &h);
        if (e == ESP_OK) {
            if (d & DIRTY_CFG) e = nvs_set_blob(h, KEY, &cfg, sizeof(cfg));
            if (e == ESP_OK && (d & DIRTY_UI)) e = nvs_set_blob(h, UI_KEY, &ui, sizeof(ui));
            if (e == ESP_OK && (d & DIRTY_MENU)) e = nvs_set_blob(h, "menu", &menu, sizeof(menu));
            if (e == ESP_OK && (d & DIRTY_EXTRA)) e = write_slots(h, slots);
            if (e == ESP_OK) e = nvs_commit(h);
            nvs_close(h);
        }
        s_flush_err = e;
        if (e != ESP_OK) {
            // Keep the data: put the dirty bits back (a newer change simply overwrites the RAM copy) and retry with a growing delay.
            s_flush_fails++;
            ESP_LOGW(TAG, "NVS write failed (%s), dirty=0x%x, retry in %u ms, failures=%u", esp_err_to_name(e), d,
                     (unsigned)s_backoff_ms, (unsigned)s_flush_fails);
            xSemaphoreTake(s_mx, portMAX_DELAY);
            for (int i = 0; i < DEFER_SLOTS; i++)
                if (slots[i].pending && !s_slots[i].pending) s_slots[i] = slots[i];  // not replaced by a newer value meanwhile
            mark_dirty_locked(d, pdMS_TO_TICKS(s_backoff_ms));
            xSemaphoreGive(s_mx);
            if (s_backoff_ms < BACKOFF_MAX_MS) s_backoff_ms *= 2;
        } else {
            s_backoff_ms = BACKOFF_MIN_MS;
        }
    }
    xSemaphoreGive(s_wmx);
}

static void write_task(void *arg)
{
    for (;;) {
        xSemaphoreTake(s_mx, portMAX_DELAY);
        uint8_t d = s_dirty;
        TickType_t due = s_due;
        xSemaphoreGive(s_mx);
        if (!d) { ulTaskNotifyTake(pdTRUE, portMAX_DELAY); continue; }
        int32_t left = (int32_t)(due - xTaskGetTickCount());
        if (left > 0) { ulTaskNotifyTake(pdTRUE, (TickType_t)left); continue; }  // a newer change re-arms the delay
        flush_now();
    }
}

void settings_flush(void)
{
    flush_now();
}

static void set_defaults(settings_t *s)
{
    memset(s, 0, sizeof(*s));
    s->version = SETTINGS_VERSION;
    strlcpy(s->wifi_ssid, DEFAULT_WIFI_SSID, sizeof(s->wifi_ssid));
    strlcpy(s->wifi_pass, DEFAULT_WIFI_PASS, sizeof(s->wifi_pass));
    s->lat = 52.2297;  // Warsaw, change it in the panel
    s->lon = 21.0122;
    s->radius_nm = 70;  // the second zoom preset
    s->refresh_s = 10;
    s->brightness = 70;
    s->loc_source = LOC_MANUAL;
    s->start_app = 0;
    s->rotation = 0;
    s->flights_demo = 0;
    s->saver_s = 120;
}

static void sanitize(settings_t *s)
{
    s->version = SETTINGS_VERSION;
    s->wifi_ssid[sizeof(s->wifi_ssid) - 1] = 0;
    s->wifi_pass[sizeof(s->wifi_pass) - 1] = 0;
    // NaN fails every comparison, so test it explicitly; a stored NaN falls back to the default position
    if (!isfinite(s->lat)) s->lat = 52.2297;
    if (!isfinite(s->lon)) s->lon = 21.0122;
    if (s->lat < -SETTINGS_LAT_MAX) s->lat = -SETTINGS_LAT_MAX;
    if (s->lat > SETTINGS_LAT_MAX) s->lat = SETTINGS_LAT_MAX;
    if (s->lon < -SETTINGS_LON_MAX) s->lon = -SETTINGS_LON_MAX;
    if (s->lon > SETTINGS_LON_MAX) s->lon = SETTINGS_LON_MAX;
    if (s->radius_nm < SETTINGS_RADIUS_MIN) s->radius_nm = SETTINGS_RADIUS_MIN;
    if (s->radius_nm > SETTINGS_RADIUS_MAX) s->radius_nm = SETTINGS_RADIUS_MAX;
    if (s->refresh_s < SETTINGS_REFRESH_MIN) s->refresh_s = SETTINGS_REFRESH_MIN;
    if (s->refresh_s > SETTINGS_REFRESH_MAX) s->refresh_s = SETTINGS_REFRESH_MAX;
    if (s->brightness < 1) s->brightness = 1;
    if (s->brightness > 100) s->brightness = 100;
    if (s->loc_source > LOC_GPS) s->loc_source = LOC_MANUAL;
    if (s->flights_demo > 1) s->flights_demo = 0;
    if (s->rotation > 4) s->rotation = 0;  // 0..3 = 0/90/180/270 degrees, 4 = auto
    if (s->saver_s > SETTINGS_SAVER_MAX) s->saver_s = SETTINGS_SAVER_MAX;
}

// Strict check run by settings_update before sanitize() clamps: the HTTP API must see a bad value as an error, not a silent fix.
static bool in_range(const settings_t *s)
{
    return isfinite(s->lat) && fabs(s->lat) <= SETTINGS_LAT_MAX && isfinite(s->lon) && fabs(s->lon) <= SETTINGS_LON_MAX &&
           s->radius_nm >= SETTINGS_RADIUS_MIN && s->radius_nm <= SETTINGS_RADIUS_MAX &&
           s->refresh_s >= SETTINGS_REFRESH_MIN && s->refresh_s <= SETTINGS_REFRESH_MAX &&
           s->brightness >= 1 && s->brightness <= 100 && s->loc_source <= LOC_GPS && s->flights_demo <= 1 &&
           s->rotation <= 4 && s->saver_s <= SETTINGS_SAVER_MAX;
}

// ---------- display / clock preferences ----------
static const struct { const char *name, *posix; } TZ[] = {
    {"UTC", "UTC0"},
    {"London", "GMT0BST,M3.5.0/1,M10.5.0"},
    {"Central Europe (Warsaw, Berlin)", "CET-1CEST,M3.5.0,M10.5.0/3"},
    {"Eastern Europe (Kyiv, Athens)", "EET-2EEST,M3.5.0/3,M10.5.0/4"},
    {"Moscow, Istanbul", "<+03>-3"},
    {"Dubai", "<+04>-4"},
    {"India", "IST-5:30"},
    {"China, Singapore", "CST-8"},
    {"Japan, Korea", "JST-9"},
    {"Sydney", "AEST-10AEDT,M10.1.0,M4.1.0/3"},
    {"Auckland", "NZST-12NZDT,M9.5.0,M4.1.0/3"},
    {"Sao Paulo", "<-03>3"},
    {"New York", "EST5EDT,M3.2.0,M11.1.0"},
    {"Chicago", "CST6CDT,M3.2.0,M11.1.0"},
    {"Denver", "MST7MDT,M3.2.0,M11.1.0"},
    {"Los Angeles", "PST8PDT,M3.2.0,M11.1.0"},
};
#define TZ_N ((int)(sizeof(TZ) / sizeof(TZ[0])))
int settings_tz_count(void) { return TZ_N; }
const char *settings_tz_name(int i) { return TZ[i >= 0 && i < TZ_N ? i : 0].name; }
const char *settings_tz_posix(int i) { return TZ[i >= 0 && i < TZ_N ? i : 0].posix; }


static void ui_defaults(ui_cfg_t *u)
{
    *u = (ui_cfg_t){.version = 1, .tz = 2, .clock_24h = 1, .clock_style = 1, .saver_mode = 0, .saver_dim = 70, .night_on = 0,
                    .night_start_h = 22, .night_end_h = 7, .night_bright = 5, .home_clock = 1, .show_seconds = 0,
                    .saver_clock_size = 2, .volume = 60, .fit_inset = 7, .fit_dx = 0, .fit_dy = 0,
                    .saver_items = RADAR_I_AIRCRAFT | RADAR_I_LABELS | RADAR_I_TRAILS | RADAR_I_SWEEP, .saver_detail = SAVER_DETAIL_DEF,
                    .night_hide_home = 0, .night_hide_saver_clock = 0, .night_hide_radar_text = 0,
                    .pclean_on = 0, .pclean_h = PCLEAN_H_DEF, .pclean_min = PCLEAN_MIN_DEF,
                    .night_sim = 0, .clock_tap = 0, .clock_pos = CLOCK_POS_BOUNCE, .radar_clock_pos = 0,
                    .bg_on = 0, .bg_dim = {BG_DIM_DEF, BG_DIM_DEF, BG_DIM_DEF, BG_DIM_DEF},
                    .awake_clock_size = 2, .bounce_speed = UICFG_BOUNCE_SPEED_MAX,
                    .aircraft_over_clock = 1, .cal_chip = 1,
                    .analog_style = ANALOG_STYLE_DEF, .radar_clock_kind = RADAR_CLOCK_DIGITAL, .analog_hide = 0,
                    .lang = LANG_EN, .analog_sec_radar = 0, .digital_style = 0};
}

void uicfg_defaults(ui_cfg_t *out) { ui_defaults(out); }

static const char *const RADAR_ITEM_NAMES[RADAR_I_COUNT] = {"Aircraft", "Aircraft labels", "Trails", "Sweep",
                                                           "Range rings", "Compass and distances", "Own position"};

const char *radar_item_name(int i) { return i >= 0 && i < RADAR_I_COUNT ? RADAR_ITEM_NAMES[i] : NULL; }

void settings_defaults(settings_t *out)
{
    set_defaults(out);
    memset(out->wifi_pass, 0, sizeof(out->wifi_pass));  // the copy is for the non-secret fields only: never hand out the seed password
}

static void ui_sanitize(ui_cfg_t *u)
{
    u->version = 1;
    if (u->tz >= TZ_N) u->tz = 2;
    u->clock_24h = !!u->clock_24h;
    if (u->clock_style > 1) u->clock_style = 0;
    if (u->saver_mode > SAVER_MODE_MAX) u->saver_mode = 0;
    if (u->saver_dim < 5) u->saver_dim = 5;
    if (u->saver_dim > 100) u->saver_dim = 100;
    u->night_on = !!u->night_on;
    if (u->night_start_h > 23) u->night_start_h = 22;
    if (u->night_end_h > 23) u->night_end_h = 7;
    if (u->night_bright < 1) u->night_bright = 1;
    if (u->night_bright > 100) u->night_bright = 100;
    u->home_clock = !!u->home_clock;
    u->show_seconds = !!u->show_seconds;
    if (u->saver_clock_size > 3) u->saver_clock_size = 1;
    if (u->volume > 100) u->volume = 60;
    if (u->fit_inset > 45) u->fit_inset = 7;
    if (u->fit_dx < -20) u->fit_dx = -20;
    if (u->fit_dx > 20) u->fit_dx = 20;
    if (u->fit_dy < -20) u->fit_dy = -20;
    if (u->fit_dy > 20) u->fit_dy = 20;
    u->saver_items &= RADAR_I_ALL;
    if (u->saver_detail < SAVER_DETAIL_MIN || u->saver_detail > SAVER_DETAIL_MAX) u->saver_detail = SAVER_DETAIL_DEF;
    u->night_hide_home = !!u->night_hide_home;
    u->night_hide_saver_clock = !!u->night_hide_saver_clock;
    u->night_hide_radar_text = !!u->night_hide_radar_text;
    u->pclean_on = !!u->pclean_on;
    if (u->pclean_h > 23) u->pclean_h = PCLEAN_H_DEF;
    if (u->pclean_min < PCLEAN_MIN_MIN || u->pclean_min > PCLEAN_MIN_MAX) u->pclean_min = PCLEAN_MIN_DEF;
    u->night_sim = !!u->night_sim;
    u->clock_tap = !!u->clock_tap;
    if (u->clock_pos >= CLOCK_POS_COUNT) u->clock_pos = 0;
    if (u->radar_clock_pos >= CLOCK_POS_COUNT) u->radar_clock_pos = 0;
    u->bg_on &= (uint8_t)((1u << BG_SLOTS) - 1u);
    for (int i = 0; i < BG_SLOTS; i++)
        if (u->bg_dim[i] > 100) u->bg_dim[i] = BG_DIM_DEF;
    if (u->awake_clock_size > 3) u->awake_clock_size = 0;
    if (u->bounce_speed < UICFG_BOUNCE_SPEED_MIN) u->bounce_speed = UICFG_BOUNCE_SPEED_MIN;
    if (u->bounce_speed > UICFG_BOUNCE_SPEED_MAX) u->bounce_speed = UICFG_BOUNCE_SPEED_MAX;
    u->aircraft_over_clock = !!u->aircraft_over_clock;
    u->cal_chip = !!u->cal_chip;
    if (u->analog_style >= ANALOG_STYLE_COUNT) u->analog_style = ANALOG_STYLE_DEF;
    if (u->radar_clock_kind >= RADAR_CLOCK_KIND_COUNT) u->radar_clock_kind = RADAR_CLOCK_DIGITAL;
    u->analog_hide &= ANALOG_HIDE_MASK;
    if (u->lang >= LANG_COUNT) u->lang = LANG_EN;
    u->analog_sec_radar = !!u->analog_sec_radar;
    if (u->digital_style > 2) u->digital_style = 0;
}

// setenv() and tzset() are not thread-safe against localtime() and each other, and uicfg_update runs on the HTTP and LVGL
// threads. One mutex serializes the appliers, and the zone is read back under it, so the last stored value always wins.
static SemaphoreHandle_t s_tzmx;
static void ui_apply_tz(void)
{
    xSemaphoreTake(s_tzmx, portMAX_DELAY);
    xSemaphoreTake(s_mx, portMAX_DELAY);
    uint8_t tz = s_ui.tz;
    xSemaphoreGive(s_mx);
    setenv("TZ", settings_tz_posix(tz), 1);
    tzset();
    xSemaphoreGive(s_tzmx);
}

void uicfg_get(ui_cfg_t *out)
{
    xSemaphoreTake(s_mx, portMAX_DELAY);
    *out = s_ui;
    xSemaphoreGive(s_mx);
}

esp_err_t uicfg_update(const ui_cfg_t *in)
{
    ui_cfg_t tmp = *in;
    ui_sanitize(&tmp);
    xSemaphoreTake(s_mx, portMAX_DELAY);
    s_ui = tmp;
    esp_err_t err = mark_dirty_locked(DIRTY_UI, pdMS_TO_TICKS(WRITE_DELAY_MS));
    xSemaphoreGive(s_mx);
    ui_apply_tz();
    i18n_set_lang((lang_t)tmp.lang);
    return err;
}

// ---------- home menu layout ----------
uint16_t menu_app_id(const char *name)
{
    uint32_t h = 2166136261u;  // FNV-1a, folded to 16 bits
    for (const char *p = name; p && *p; p++) h = (h ^ (uint8_t)*p) * 16777619u;
    uint16_t id = (uint16_t)(h ^ (h >> 16));
    return id ? id : 1;
}

_Static_assert(sizeof(menu_cfg_t) == 4 + MENU_MAX * sizeof(menu_entry_t), "menu_cfg_t size changed: append fields only and extend the length migration");
#define MENU_HDR offsetof(menu_cfg_t, e)

// Keeps the valid entries in order: id 0 and repeated ids are dropped (they would show or hide the wrong tile).
static void menu_sanitize(menu_cfg_t *m)
{
    m->version = 1;
    if (m->count > MENU_MAX) m->count = MENU_MAX;
    uint8_t n = 0;
    for (int i = 0; i < m->count; i++) {
        bool dup = m->e[i].id == 0;
        for (int j = 0; j < n && !dup; j++) dup = m->e[j].id == m->e[i].id;
        if (dup) continue;
        m->e[n].id = m->e[i].id;
        m->e[n].hidden = !!m->e[i].hidden;
        m->e[n].pad = 0;
        n++;
    }
    if (n != m->count) ESP_LOGW(TAG, "menu: dropped %d invalid or duplicate entries", m->count - n);
    m->count = n;
    for (int i = n; i < MENU_MAX; i++) m->e[i] = (menu_entry_t){0};
}

void menucfg_get(menu_cfg_t *out)
{
    xSemaphoreTake(s_mx, portMAX_DELAY);
    *out = s_menu;
    xSemaphoreGive(s_mx);
}

esp_err_t menucfg_update(const menu_cfg_t *in)
{
    menu_cfg_t tmp = *in;
    menu_sanitize(&tmp);
    xSemaphoreTake(s_mx, portMAX_DELAY);
    s_menu = tmp;
    esp_err_t err = mark_dirty_locked(DIRTY_MENU, pdMS_TO_TICKS(WRITE_DELAY_MS));
    xSemaphoreGive(s_mx);
    return err;
}

static esp_err_t defer_value(const char *key, const void *data, size_t len, bool is_i32)
{
    if (!key || !data || strlen(key) >= sizeof(s_slots[0].key) || len == 0 || len > SETTINGS_DEFER_MAX) return ESP_ERR_INVALID_ARG;
    xSemaphoreTake(s_mx, portMAX_DELAY);
    defer_slot_t *slot = NULL;
    for (int i = 0; i < DEFER_SLOTS && !slot; i++)  // same key first, so the latest value replaces the queued one
        if (s_slots[i].key[0] && strcmp(s_slots[i].key, key) == 0) slot = &s_slots[i];
    for (int i = 0; i < DEFER_SLOTS && !slot; i++)
        if (!s_slots[i].key[0]) slot = &s_slots[i];
    esp_err_t err = ESP_ERR_NO_MEM;
    if (slot) {
        strlcpy(slot->key, key, sizeof(slot->key));
        memcpy(slot->data, data, len);
        slot->len = (uint8_t)len;
        slot->is_i32 = is_i32;
        slot->pending = true;
        err = mark_dirty_locked(DIRTY_EXTRA, pdMS_TO_TICKS(WRITE_DELAY_MS));
    } else {
        ESP_LOGE(TAG, "deferred write of %s dropped: all %d slots are used by other keys", key, DEFER_SLOTS);
    }
    xSemaphoreGive(s_mx);
    return err;
}

esp_err_t settings_defer_blob(const char *key, const void *data, size_t len)
{
    return defer_value(key, data, len, false);
}

esp_err_t settings_defer_i32(const char *key, int32_t value)
{
    return defer_value(key, &value, sizeof(value), true);
}

// Keys of removed features (the Pet app, the old Spotify settings): drop them once so they do not linger in NVS.
static void legacy_nvs_cleanup(void)
{
    static const char *const KEYS[] = {"pet", "sp_cid", "sp_rt", "sp_hm"};
    nvs_handle_t h;
    esp_err_t err = nvs_open(NS, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "legacy cleanup: nvs_open failed: %s", esp_err_to_name(err));
        return;
    }
    int erased = 0;
    for (size_t i = 0; i < sizeof(KEYS) / sizeof(KEYS[0]); i++) {
        err = nvs_erase_key(h, KEYS[i]);
        if (err == ESP_OK) erased++;
        else if (err != ESP_ERR_NVS_NOT_FOUND) ESP_LOGW(TAG, "legacy cleanup: erase %s failed: %s", KEYS[i], esp_err_to_name(err));
    }
    if (erased > 0) {
        err = nvs_commit(h);
        if (err == ESP_OK) ESP_LOGI(TAG, "legacy cleanup: removed %d obsolete NVS key(s)", erased);
        else ESP_LOGW(TAG, "legacy cleanup: commit failed: %s", esp_err_to_name(err));
    }
    nvs_close(h);
}

esp_err_t settings_init(void)
{
    s_mx = xSemaphoreCreateMutex();
    s_wmx = xSemaphoreCreateMutex();
    s_tzmx = xSemaphoreCreateMutex();
    if (!s_mx || !s_wmx || !s_tzmx) {
        ESP_LOGE(TAG, "cannot create the settings mutexes");
        return ESP_ERR_NO_MEM;
    }
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        // The partition cannot be opened, so nothing can be copied out first: this wipes ALL keys (settings, Wi-Fi, panel
        // password, alarms, Home Assistant). It is the only way to get NVS working again.
        ESP_LOGE(TAG, "NVS unusable (%s): erasing the whole partition, all stored settings are lost", esp_err_to_name(err));
        err = nvs_flash_erase();
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "nvs_flash_erase failed: %s", esp_err_to_name(err));
            return err;
        }
        err = nvs_flash_init();
    }
    if (err != ESP_OK) return err;

    legacy_nvs_cleanup();

    set_defaults(&s_cur);
    nvs_handle_t h;
    if (nvs_open(NS, NVS_READONLY, &h) == ESP_OK) {
        size_t pl = sizeof(s_panel_pw);
        if (nvs_get_str(h, "panelpw", s_panel_pw, &pl) != ESP_OK) s_panel_pw[0] = 0;
        nvs_close(h);
    }
    if (nvs_open(NS, NVS_READONLY, &h) == ESP_OK) {
        settings_t tmp = s_cur;  // starts from the defaults: a shorter (older) blob only overwrites its own part
        size_t len = 0;
        esp_err_t e = nvs_get_blob(h, KEY, NULL, &len);  // length first: nvs_get_blob refuses a blob larger than the buffer
        if (e == ESP_OK && len <= sizeof(tmp) && len >= offsetof(settings_t, saver_s)) {
            size_t got = len;
            e = nvs_get_blob(h, KEY, &tmp, &got);
            // Best effort: versions 2 and 3 share the layout (v3 only filled former padding); a blob that is shorter or has an
            // unknown version is still read as far as it goes, the sanitizer then clamps what it finds.
            if (e == ESP_OK && (tmp.version == SETTINGS_VERSION || tmp.version == 2) && got == sizeof(tmp)) {
                if (tmp.version == 2) tmp.saver_s = 120;  // v2 -> v3: new field lives in former padding, keep the rest
                ESP_LOGI(TAG, "settings loaded from NVS (version %u)", (unsigned)tmp.version);
            } else if (e == ESP_OK) {
                ESP_LOGW(TAG, "settings blob: version %u, length %u (expected version %d, length %u): partial load, rest default",
                         (unsigned)tmp.version, (unsigned)got, SETTINGS_VERSION, (unsigned)sizeof(tmp));
            }
            if (e == ESP_OK) {
                sanitize(&tmp);
                s_cur = tmp;
            } else {
                ESP_LOGW(TAG, "settings blob read failed: %s, using defaults", esp_err_to_name(e));
            }
        } else if (e == ESP_ERR_NVS_NOT_FOUND) {
            ESP_LOGI(TAG, "no settings in NVS yet, using defaults");
        } else {
            ESP_LOGW(TAG, "settings blob unusable: %s, length %u (expected %u), using defaults", esp_err_to_name(e),
                     (unsigned)len, (unsigned)sizeof(tmp));
        }
        nvs_close(h);
    }
    ui_defaults(&s_ui);
    if (nvs_open(NS, NVS_READONLY, &h) == ESP_OK) {
        ui_cfg_t u;
        size_t len = sizeof(u);
        // blob growth: older blobs (12 bytes, up to show_seconds) keep their values, the appended fields get defaults
        const size_t L0 = offsetof(ui_cfg_t, saver_clock_size), L1 = offsetof(ui_cfg_t, fit_inset), L2 = offsetof(ui_cfg_t, fit_dx),
                     L3 = offsetof(ui_cfg_t, saver_items), L4 = offsetof(ui_cfg_t, night_hide_home),
                     L5 = offsetof(ui_cfg_t, night_sim), L6 = offsetof(ui_cfg_t, clock_tap),
                     L7 = offsetof(ui_cfg_t, clock_pos), L8 = offsetof(ui_cfg_t, bg_on),
                     L9 = offsetof(ui_cfg_t, awake_clock_size), L10 = offsetof(ui_cfg_t, aircraft_over_clock),
                     L11 = offsetof(ui_cfg_t, analog_style), L12 = offsetof(ui_cfg_t, analog_hide),
                     L13 = offsetof(ui_cfg_t, lang), L14 = offsetof(ui_cfg_t, analog_sec_radar),
                     L15 = offsetof(ui_cfg_t, digital_style);
        if (nvs_get_blob(h, UI_KEY, &u, &len) == ESP_OK &&
            (len == sizeof(u) || len == L0 || len == L1 || len == L2 || len == L3 || len == L4 || len == L5 || len == L6 || len == L7 || len == L8 ||
             len == L9 || len == L10 || len == L11 || len == L12 || len == L13 || len == L14 || len == L15)) {
            if (len == L0) { u.saver_clock_size = s_ui.saver_clock_size; u.volume = s_ui.volume; }  // fields appended later get defaults
            if (len <= L1) u.fit_inset = s_ui.fit_inset;
            if (len <= L2) { u.fit_dx = 0; u.fit_dy = 0; }
            if (len <= L3) { u.saver_items = s_ui.saver_items; u.saver_detail = s_ui.saver_detail; }
            if (len <= L4) {
                u.night_hide_home = s_ui.night_hide_home; u.night_hide_saver_clock = s_ui.night_hide_saver_clock;
                u.night_hide_radar_text = s_ui.night_hide_radar_text; u.pclean_on = s_ui.pclean_on;
                u.pclean_h = s_ui.pclean_h; u.pclean_min = s_ui.pclean_min;
            }
            if (len <= L5) u.night_sim = s_ui.night_sim;
            if (len <= L6) u.clock_tap = s_ui.clock_tap;
            if (len <= L7) { u.clock_pos = s_ui.clock_pos; u.radar_clock_pos = s_ui.radar_clock_pos; }
            if (len <= L8) { u.bg_on = s_ui.bg_on; memcpy(u.bg_dim, s_ui.bg_dim, sizeof(u.bg_dim)); }
            if (len <= L9) {  // the bouncing clock was visible on the awake radar before: keep it with the screensaver size
                u.awake_clock_size = u.radar_clock_pos == CLOCK_POS_BOUNCE ? u.saver_clock_size : 0;
                u.bounce_speed = s_ui.bounce_speed;
            }
            if (len <= L10) { u.aircraft_over_clock = s_ui.aircraft_over_clock; u.cal_chip = s_ui.cal_chip; }
            if (len <= L11) { u.analog_style = s_ui.analog_style; u.radar_clock_kind = s_ui.radar_clock_kind; }
            if (len <= L12) u.analog_hide = s_ui.analog_hide;
            if (len <= L13) u.lang = s_ui.lang;
            if (len <= L14) u.analog_sec_radar = s_ui.analog_sec_radar;
            if (len <= L15) u.digital_style = s_ui.digital_style;
            ui_sanitize(&u);
            s_ui = u;
        }
        nvs_close(h);
    }
    ui_apply_tz();
    i18n_set_lang((lang_t)s_ui.lang);
    memset(&s_menu, 0, sizeof(s_menu));
    s_menu.version = 1;
    if (nvs_open(NS, NVS_READONLY, &h) == ESP_OK) {
        menu_cfg_t m;
        memset(&m, 0, sizeof(m));  // a shorter (older) blob leaves the rest zero = unused entries
        size_t len = sizeof(m);
        esp_err_t e = nvs_get_blob(h, "menu", &m, &len);
        if (e == ESP_OK && len >= MENU_HDR && len <= sizeof(m) && (len - MENU_HDR) % sizeof(menu_entry_t) == 0 && m.version == 1) {
            if (m.count > (len - MENU_HDR) / sizeof(menu_entry_t)) m.count = (uint8_t)((len - MENU_HDR) / sizeof(menu_entry_t));
            menu_sanitize(&m);
            s_menu = m;
        } else if (e == ESP_ERR_NVS_NOT_FOUND) {
            ESP_LOGI(TAG, "no menu layout in NVS, using defaults");
        } else {
            ESP_LOGW(TAG, "menu blob rejected (%s): length %u (expected %u), version %u; using the default layout",
                     esp_err_to_name(e), (unsigned)len, (unsigned)sizeof(m), (unsigned)m.version);
        }
        nvs_close(h);
    }
    return ESP_OK;
}

void settings_get(settings_t *out)
{
    xSemaphoreTake(s_mx, portMAX_DELAY);
    *out = s_cur;
    xSemaphoreGive(s_mx);
}

esp_err_t settings_update(const settings_t *in)
{
    if (!in || !in_range(in)) {
        ESP_LOGW(TAG, "settings_update rejected: value out of range");
        return ESP_ERR_INVALID_ARG;
    }
    settings_t tmp = *in;
    sanitize(&tmp);  // still needed for the strings and the version
    xSemaphoreTake(s_mx, portMAX_DELAY);
    s_cur = tmp;
    esp_err_t err = mark_dirty_locked(DIRTY_CFG, pdMS_TO_TICKS(WRITE_DELAY_MS));
    settings_listener_t cb = s_cb;
    xSemaphoreGive(s_mx);
    if (cb) cb(&tmp);
    return err;
}

void settings_set_listener(settings_listener_t cb)
{
    xSemaphoreTake(s_mx, portMAX_DELAY);
    s_cb = cb;
    xSemaphoreGive(s_mx);
}

bool panel_password_get(char out[33])
{
    xSemaphoreTake(s_mx, portMAX_DELAY);
    strlcpy(out, s_panel_pw, 33);
    xSemaphoreGive(s_mx);
    return out[0] != 0;
}

esp_err_t panel_password_set(const char *pw)
{
    if (!pw || strlen(pw) > 32) return ESP_ERR_INVALID_ARG;
    nvs_handle_t h;
    esp_err_t err = nvs_open(NS, NVS_READWRITE, &h);
    if (err != ESP_OK) return err;
    err = pw[0] ? nvs_set_str(h, "panelpw", pw) : nvs_erase_key(h, "panelpw");
    if (err == ESP_ERR_NVS_NOT_FOUND) err = ESP_OK;
    if (err == ESP_OK) err = nvs_commit(h);
    nvs_close(h);
    if (err != ESP_OK) return err;
    xSemaphoreTake(s_mx, portMAX_DELAY);
    strlcpy(s_panel_pw, pw, sizeof(s_panel_pw));
    xSemaphoreGive(s_mx);
    return ESP_OK;
}
