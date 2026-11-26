#include <string.h>
#include <stddef.h>
#include <stdlib.h>
#include <time.h>
#include "settings.h"
#include "nvs_flash.h"
#include "nvs.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#define SETTINGS_VERSION 3

// v3 added saver_s inside the former tail padding: the blob size must stay the same so v2 settings migrate
_Static_assert(sizeof(settings_t) == 136, "settings_t size changed: add a real migration");
_Static_assert(sizeof(ui_cfg_t) == 34, "ui_cfg_t size changed: append fields only and extend the length migration in settings_init");
#define NS "tracker"
#define KEY "cfg"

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
static SemaphoreHandle_t s_wmx;       // serializes flushes (worker vs settings_flush)
static TaskHandle_t s_wt;             // the single worker, created on first use
static uint8_t s_dirty;               // DIRTY_* bits, protected by s_mx
static TickType_t s_due;              // when the pending write may happen, protected by s_mx
static void write_task(void *arg);

static void mark_dirty_locked(uint8_t bit)  // call with s_mx held
{
    s_dirty |= bit;
    s_due = xTaskGetTickCount() + pdMS_TO_TICKS(WRITE_DELAY_MS);
    if (!s_wt && xTaskCreate(write_task, "nvs_write", 4096, NULL, 2, &s_wt) != pdPASS) s_wt = NULL;
    if (s_wt) xTaskNotifyGive(s_wt);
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
    xSemaphoreGive(s_mx);
    if (d) {
        nvs_handle_t h;
        if (nvs_open(NS, NVS_READWRITE, &h) == ESP_OK) {
            esp_err_t e = ESP_OK;
            if (d & DIRTY_CFG) e = nvs_set_blob(h, KEY, &cfg, sizeof(cfg));
            if (e == ESP_OK && (d & DIRTY_UI)) e = nvs_set_blob(h, "uicfg", &ui, sizeof(ui));
            if (e == ESP_OK && (d & DIRTY_MENU)) e = nvs_set_blob(h, "menu", &menu, sizeof(menu));
            if (e == ESP_OK) e = nvs_commit(h);
            if (e != ESP_OK) ESP_LOGE(TAG, "NVS write failed: %s", esp_err_to_name(e));
            nvs_close(h);
        } else {
            ESP_LOGE(TAG, "NVS open for write failed");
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
    s->radius_nm = 25;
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
    if (s->lat < -90 || s->lat > 90) s->lat = 0;
    if (s->lon < -180 || s->lon > 180) s->lon = 0;
    if (s->radius_nm < 1) s->radius_nm = 1;
    if (s->radius_nm > 250) s->radius_nm = 250;
    if (s->refresh_s < 5) s->refresh_s = 5;
    if (s->refresh_s > 300) s->refresh_s = 300;
    if (s->brightness < 1) s->brightness = 1;
    if (s->brightness > 100) s->brightness = 100;
    if (s->loc_source > LOC_GPS) s->loc_source = LOC_MANUAL;
    if (s->flights_demo > 1) s->flights_demo = 0;
    if (s->rotation > 4) s->rotation = 0;  // 0..3 = 0/90/180/270 degrees, 4 = auto
    if (s->saver_s > 3600) s->saver_s = 3600;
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

#define UI_KEY "uicfg"

static void ui_defaults(ui_cfg_t *u)
{
    *u = (ui_cfg_t){.version = 1, .tz = 2, .clock_24h = 1, .clock_style = 0, .saver_mode = 0, .saver_dim = 25, .night_on = 0,
                    .night_start_h = 22, .night_end_h = 7, .night_bright = 5, .home_clock = 1, .show_seconds = 0,
                    .saver_clock_size = 1, .volume = 60, .fit_inset = 7, .fit_dx = 0, .fit_dy = 0,
                    .saver_items = RADAR_I_ALL & ~RADAR_I_TRAILS, .saver_detail = SAVER_DETAIL_DEF,
                    .night_hide_home = 0, .night_hide_saver_clock = 0, .night_hide_radar_text = 0,
                    .pclean_on = 0, .pclean_h = PCLEAN_H_DEF, .pclean_min = PCLEAN_MIN_DEF,
                    .night_sim = 0, .clock_tap = 0, .clock_pos = 0, .radar_clock_pos = 0,
                    .bg_on = 0, .bg_dim = {BG_DIM_DEF, BG_DIM_DEF, BG_DIM_DEF, BG_DIM_DEF}};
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
}

static void ui_apply_tz(const ui_cfg_t *u)
{
    setenv("TZ", settings_tz_posix(u->tz), 1);
    tzset();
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
    mark_dirty_locked(DIRTY_UI);
    xSemaphoreGive(s_mx);
    ui_apply_tz(&tmp);
    return ESP_OK;
}

// ---------- home menu layout ----------
uint16_t menu_app_id(const char *name)
{
    uint32_t h = 2166136261u;  // FNV-1a, folded to 16 bits
    for (const char *p = name; p && *p; p++) h = (h ^ (uint8_t)*p) * 16777619u;
    uint16_t id = (uint16_t)(h ^ (h >> 16));
    return id ? id : 1;
}

static void menu_sanitize(menu_cfg_t *m)
{
    m->version = 1;
    if (m->count > MENU_MAX) m->count = MENU_MAX;
    for (int i = 0; i < MENU_MAX; i++) {
        if (i >= m->count) { m->e[i] = (menu_entry_t){0}; continue; }
        m->e[i].hidden = !!m->e[i].hidden;
        m->e[i].pad = 0;
    }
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
    mark_dirty_locked(DIRTY_MENU);
    xSemaphoreGive(s_mx);
    return ESP_OK;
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
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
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
        settings_t tmp;
        size_t len = sizeof(tmp);
        if (nvs_get_blob(h, KEY, &tmp, &len) == ESP_OK && len == sizeof(tmp) &&
            (tmp.version == SETTINGS_VERSION || tmp.version == 2)) {
            if (tmp.version == 2) tmp.saver_s = 120;  // v2 -> v3: new field lives in former padding, keep the rest
            sanitize(&tmp);
            s_cur = tmp;
            ESP_LOGI(TAG, "settings loaded from NVS");
        } else {
            ESP_LOGW(TAG, "no/incompatible settings in NVS, using defaults");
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
                     L7 = offsetof(ui_cfg_t, clock_pos), L8 = offsetof(ui_cfg_t, bg_on);
        if (nvs_get_blob(h, UI_KEY, &u, &len) == ESP_OK &&
            (len == sizeof(u) || len == L0 || len == L1 || len == L2 || len == L3 || len == L4 || len == L5 || len == L6 || len == L7 || len == L8)) {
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
            ui_sanitize(&u);
            s_ui = u;
        }
        nvs_close(h);
    }
    ui_apply_tz(&s_ui);
    memset(&s_menu, 0, sizeof(s_menu));
    s_menu.version = 1;
    if (nvs_open(NS, NVS_READONLY, &h) == ESP_OK) {
        menu_cfg_t m;
        size_t len = sizeof(m);
        if (nvs_get_blob(h, "menu", &m, &len) == ESP_OK && len == sizeof(m) && m.version == 1) {
            menu_sanitize(&m);
            s_menu = m;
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
    settings_t tmp = *in;
    sanitize(&tmp);
    xSemaphoreTake(s_mx, portMAX_DELAY);
    s_cur = tmp;
    mark_dirty_locked(DIRTY_CFG);
    settings_listener_t cb = s_cb;
    xSemaphoreGive(s_mx);
    if (cb) cb(&tmp);
    return ESP_OK;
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
