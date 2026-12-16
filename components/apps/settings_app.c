// Settings: on-device configuration (display, clock, Wi-Fi, flights & map, location, system).
// One scrollable list of rows; tap cycles a choice, sliders commit on release, sub-pages are kept on a small stack.
// This file: app lifecycle, navigation, actions and value commits (see settings_internal.h for the other parts).
#include <stdio.h>
#include <string.h>
#include "settings_internal.h"
#include "alarm.h"
#include "bg_image.h"
#include "calfeed.h"
#include "gps.h"
#include "launcher.h"
#include "maptiles.h"
#include "meteo.h"
#include "radio.h"
#include "sound.h"
#include "esp_system.h"

#define STACK_MAX 8
#define TICK_MS 500
#define FIT_SHIFT_MID 20  // shift sliders run 0..40, the middle is no shift
#define TITLE_W 236       // fits the chord of the round glass at the title row
#define TITLE_Y 24

set_ui_t g_set;
static lv_timer_t *s_timer;
static page_t s_stack[STACK_MAX];
static int s_sp;

static void put_s(const settings_t *s) { settings_update(s); }
static void put_u(const ui_cfg_t *u) { uicfg_update(u); }
static void put_f(const flight_cfg_t *f) { flights_cfg_set(f); }

static const uint16_t SAVER_OPT[] = {0, 60, 120, 300, 600, 1800};
#define SAVER_N ((int)(sizeof(SAVER_OPT) / sizeof(SAVER_OPT[0])))
static const uint8_t TRAIL_OPT[] = {3, FLIGHT_TRAIL_DEF, FLIGHT_TRAIL_MAX};  // length; on / off is the "Trails" switch
#define TRAIL_N ((int)(sizeof(TRAIL_OPT) / sizeof(TRAIL_OPT[0])))

// ---------- navigation ----------
static void show_page(page_t p, bool keep_scroll)
{
    int32_t sy = keep_scroll ? lv_obj_get_scroll_y(g_set.list) : 0;
    set_extra_clear();
    fit_preview_end();
    lv_obj_clean(g_set.list);
    lv_obj_set_hidden(g_set.list, false);
    g_set.live = NULL;
    g_set.page = p;
    set_build(p);
    lv_obj_update_layout(g_set.list);
    lv_obj_scroll_to_y(g_set.list, sy, LV_ANIM_OFF);
    launcher_fit_apply_active();  // widgets created by the page (keyboard, buttons) get the screen-fit shift too
}

void set_push(page_t p)
{
    if (s_sp < STACK_MAX) s_stack[s_sp++] = g_set.page;
    show_page(p, false);
}

void set_pop(void)
{
    if (s_sp == 0) { launcher_home(); return; }
    show_page(s_stack[--s_sp], false);
}

void set_nav_drop(void)
{
    if (s_sp > 0) g_set.page = s_stack[--s_sp];
}

static void rebuild_cb(void *arg)
{
    if (g_set.list) show_page(g_set.page, true);
}

void set_rebuild_async(void) { lv_async_call(rebuild_cb, NULL); }

void set_title(const char *text, uint32_t col)
{
    char b[UI_TEXT_MAX + 1];
    snprintf(b, sizeof(b), "[ %s ]", text);
    ui_theme_set_upper(g_set.title, b);
    lv_obj_set_style_text_color(g_set.title, lv_color_hex(col), 0);
}

// ---------- sliders ----------
static void slider_text(int id, int v, char *b, size_t n)
{
    switch (id) {
    case SL_SWEEP_S: case SL_REFRESH: snprintf(b, n, "%d s", v); break;
    case SL_RADIUS: snprintf(b, n, "%d nm", v); break;
    case SL_MAXAC: case SL_DEMOCNT: case SL_AUTO_COUNT: snprintf(b, n, "%d", v); break;
    case SL_PCLEAN_MIN: case SL_CAL_LEAD: case SL_CAL_REFRESH: snprintf(b, n, "%d min", v); break;
    case SL_CAL_LEAD2:
        if (v == 0) snprintf(b, n, "%s", TR("Off", "Wył.")); else snprintf(b, n, "%d min", v);
        break;
    case SL_CAL_QFROM: case SL_CAL_QTO: snprintf(b, n, "%02d:00", v); break;
    case SL_METEO_RAIN: snprintf(b, n, "%d.%d mm", v / 10, v % 10); break;
    case SL_FIT: snprintf(b, n, "%d px", v); break;
    case SL_FITX: case SL_FITY: snprintf(b, n, "%+d px", v - FIT_SHIFT_MID); break;
    default: snprintf(b, n, "%d%%", v); break;
    }
}

// live feedback while dragging: brightness preview and the screen-fit ring
static void slider_preview(lv_obj_t *sl, int id, int v)
{
    if ((id == SL_BRIGHT || id == SL_NIGHT_BRIGHT) && lv_obj_has_state(sl, LV_STATE_PRESSED)) launcher_brightness_preview(v);
    if (id == SL_FIT) fit_preview_inset(v);
    if (id == SL_FITX) fit_preview_dx(v - FIT_SHIFT_MID);
    if (id == SL_FITY) fit_preview_dy(v - FIT_SHIFT_MID);
}

static void slider_commit(int id, int v)
{
    if (id == SL_BRIGHT) { settings_t s = set_cs(); s.brightness = v; put_s(&s); launcher_refresh_brightness(); }
    else if (id == SL_SAVER_DIM) { ui_cfg_t u = set_cu(); u.saver_dim = v; put_u(&u); launcher_refresh_brightness(); }
    else if (id == SL_DETAIL) {  // brightness of the radar face of the look being edited
        const uint8_t pct = (uint8_t)(v / 10 * 10);
        if (g_set.ctx == LOOK_SAVER) { ui_cfg_t u = set_cu(); u.saver_detail = pct; put_u(&u); }
        else { flight_cfg_t f = set_cf(); f.radar_detail = pct; put_f(&f); }
    }
    else if (id >= SL_BG0 && id <= SL_BG_LAST) { ui_cfg_t u = set_cu(); u.bg_dim[id - SL_BG0] = (uint8_t)v; put_u(&u); bg_image_changed(false); }
    else if (id == SL_VOLUME) { ui_cfg_t u = set_cu(); u.volume = v; put_u(&u); }
    else if (id == SL_NIGHT_BRIGHT) { ui_cfg_t u = set_cu(); u.night_bright = v; put_u(&u); launcher_refresh_brightness(); }
    else if (id == SL_PCLEAN_MIN) { ui_cfg_t u = set_cu(); u.pclean_min = v; put_u(&u); }
    else if (id == SL_BOUNCE) { ui_cfg_t u = set_cu(); u.bounce_speed = (uint8_t)((v + 2) / 5 * 5); put_u(&u); }
    else if (id == SL_CAL_LEAD || id == SL_CAL_REFRESH || id == SL_CAL_LEAD2 || id == SL_CAL_QFROM || id == SL_CAL_QTO) {
        cal_cfg_t c;
        calfeed_get(&c);
        if (id == SL_CAL_LEAD) {
            c.lead_min = (uint8_t)v;
            if (c.lead2_min >= c.lead_min) c.lead2_min = c.lead_min > 1 ? (uint8_t)(c.lead_min - 1) : 0;  // must stay below the first
        }
        else if (id == SL_CAL_LEAD2) c.lead2_min = (uint8_t)v;
        else if (id == SL_CAL_QFROM) c.quiet_from = (uint8_t)v;
        else if (id == SL_CAL_QTO) c.quiet_to = (uint8_t)v;
        else c.refresh_min = (uint8_t)v;
        calfeed_set(&c);  // sanitizes and saves through its deferred worker
        if (id == SL_CAL_LEAD) set_rebuild_async();  // the second reminder's range follows this value
    }
    else if (id == SL_METEO_RAIN) set_meteo_rain(v);
    else if (id == SL_METEO_SIZE) set_meteo_size(v);
    else if (id == SL_METEO_BRIGHT) set_meteo_bright(v);
    else if (id == SL_SWEEP_S) { flight_cfg_t f = set_cf(); *flights_look(&f, g_set.ctx == LOOK_SAVER).sweep_s = (uint8_t)v; put_f(&f); }
    else if (id == SL_RADIUS) { settings_t s = set_cs(); s.radius_nm = v; put_s(&s); }
    else if (id == SL_REFRESH) { settings_t s = set_cs(); s.refresh_s = v; put_s(&s); }
    else if (id == SL_MAXAC) { flight_cfg_t f = set_cf(); f.max_aircraft = v; put_f(&f); }
    else if (id == SL_AUTO_COUNT) { flight_cfg_t f = set_cf(); f.auto_zoom_count = (uint8_t)v; put_f(&f); }
    else if (id == SL_DEMOCNT) { flight_cfg_t f = set_cf(); f.demo_count = v; put_f(&f); }
    else if (id == SL_WXOP) { flight_cfg_t f = set_cf(); *flights_look(&f, g_set.ctx == LOOK_SAVER).wx_opacity = (uint8_t)v; put_f(&f); }
    else if (id == SL_MAPBRIGHT || id == SL_LINEBRIGHT || (id >= SL_LAYERB0 && id <= SL_LAYERB_LAST)) {
        flight_cfg_t f = set_cf();  // a brightness slider only exists in the Custom preset; it also keeps the look on it
        const radar_look_t lk = flights_look(&f, g_set.ctx == LOOK_SAVER);
        if (id == SL_MAPBRIGHT) *lk.map_bright = (uint8_t)(v / 10 * 10);
        else if (id == SL_LINEBRIGHT) *lk.line_bright = (uint8_t)(v / 10 * 10);
        else lk.layer_bright[id - SL_LAYERB0] = (uint8_t)v;
        *lk.map_preset = MAP_PRESET_CUSTOM;
        put_f(&f);
    }
    else if (id == SL_FIT) { ui_cfg_t u = set_cu(); u.fit_inset = v; put_u(&u); }
    else if (id == SL_FITX) { ui_cfg_t u = set_cu(); u.fit_dx = v - FIT_SHIFT_MID; put_u(&u); launcher_fit_changed(); }
    else if (id == SL_FITY) { ui_cfg_t u = set_cu(); u.fit_dy = v - FIT_SHIFT_MID; put_u(&u); launcher_fit_changed(); }
}

void set_slider_cb(lv_event_t *e)
{
    lv_obj_t *sl = lv_event_get_target_obj(e);
    int id = (int)(intptr_t)lv_event_get_user_data(e);
    int v = lv_slider_get_value(sl);
    if (id == SL_RADIUS || id == SL_REFRESH) { v = (v + 2) / 5 * 5; if (v < 5) v = 5; }
    if ((id >= SL_LAYERB0 && id <= SL_LAYERB_LAST) || id == SL_BOUNCE) v = (v + 2) / 5 * 5;  // 5 % steps
    lv_obj_t *vl = lv_obj_get_user_data(sl);
    char b[24];
    slider_text(id, v, b, sizeof(b));
    if (vl) lv_label_set_text(vl, b);
    if (lv_event_get_code(e) == LV_EVENT_VALUE_CHANGED) slider_preview(sl, id, v);
    else slider_commit(id, v);  // released
}

// ---------- switches ----------
void set_switch_cb(lv_event_t *e)
{
    lv_obj_t *sw = lv_event_get_target_obj(e);
    int id = (int)(intptr_t)lv_event_get_user_data(e);
    int on = lv_obj_has_state(sw, LV_STATE_CHECKED) ? 1 : 0;
    if (id == SW_GPS_SIM) { gps_set_sim(on != 0); return; }
    if ((id & 0xff) == SW_METEO) { set_meteo_switch(id >> 8, on != 0); return; }
    if (id == SW_DEMO) { settings_t s = set_cs(); s.flights_demo = on; put_s(&s); flights_refresh_now(); return; }
    if (id == SW_CAL_ENABLE || id == SW_CAL_WAKE || id == SW_CAL_QUIET) {
        cal_cfg_t c;
        calfeed_get(&c);
        if (id == SW_CAL_ENABLE) c.enabled = (uint8_t)on;
        else if (id == SW_CAL_QUIET) c.quiet_on = (uint8_t)on;
        else c.wake_screen = (uint8_t)on;
        calfeed_set(&c);
        if (id == SW_CAL_QUIET) set_rebuild_async();  // shows or hides the hour rows
        return;
    }
    if (id == SW_AUTO_ZOOM) { flight_cfg_t f = set_cf(); f.auto_zoom = on; put_f(&f); set_rebuild_async(); return; }  // shows or hides the count row
    if (id == SW_FEED_STRICT) { flight_cfg_t f = set_cf(); f.source_strict = on; put_f(&f); return; }
    if (id == SW_WXANIM) { flight_cfg_t f = set_cf(); f.wx_anim = on; put_f(&f); return; }
    if (id == SW_MAPSAVER) { flight_cfg_t f = set_cf(); f.map_saver = on; put_f(&f); return; }
    if (id == SW_SAVAPT) { flight_cfg_t f = set_cf(); f.saver_airports = on; put_f(&f); return; }
    if (id == SW_SAVCITY) { flight_cfg_t f = set_cf(); f.saver_cities = on; put_f(&f); return; }
    if (id == SW_SEC_RADAR) { ui_cfg_t u = set_cu(); u.analog_sec_radar = on; put_u(&u); return; }
    if (id >= SW_AH0 && id <= SW_AH_LAST) {  // analog dial part: the switch shows the part, the setting stores it hidden
        ui_cfg_t u = set_cu();
        const uint8_t bit = (uint8_t)(1u << (id - SW_AH0));
        u.analog_hide = on ? (u.analog_hide & ~bit) : (u.analog_hide | bit);
        put_u(&u);
        return;
    }
    if (id >= SW_BG0 && id <= SW_BG_LAST) {  // background picture of one slot
        ui_cfg_t u = set_cu();
        const uint8_t bit = (uint8_t)(1u << (id - SW_BG0));
        u.bg_on = on ? (u.bg_on | bit) : (u.bg_on & ~bit);
        put_u(&u);
        bg_image_changed(false);
        return;
    }
    const bool saver_look = g_set.ctx == LOOK_SAVER;
    if (id >= SW_ITEM0 && id <= SW_ITEM_LAST) {  // radar parts of the look being edited
        const uint8_t bit = (uint8_t)(1u << (id - SW_ITEM0));
        if (bit == RADAR_I_RINGS) set_rebuild_async();  // the ring count row is shown only while there are rings
        if (saver_look) {
            ui_cfg_t u = set_cu();
            u.saver_items = on ? (u.saver_items | bit) : (u.saver_items & ~bit);
            put_u(&u);
        } else {
            flight_cfg_t f = set_cf();
            f.radar_items = on ? (f.radar_items | bit) : (f.radar_items & ~bit);
            put_f(&f);
        }
        return;
    }
    if (id >= SW_LAYER0 && id <= SW_LAYER_LAST) {  // map layers of the look being edited
        flight_cfg_t f = set_cf();
        const uint16_t bit = (uint16_t)(1u << (id - SW_LAYER0));
        uint16_t *mask = saver_look ? &f.saver_map_layers : &f.map_layers;
        *mask = on ? (*mask | bit) : (*mask & ~bit);
        put_f(&f);
        return;
    }
    ui_cfg_t u = set_cu();
    if (id == SW_NIGHT) u.night_on = on;
    else if (id == SW_24H) u.clock_24h = on;
    else if (id == SW_SECONDS) u.show_seconds = on;
    else if (id == SW_HOMECLK) u.home_clock = on;
    else if (id == SW_NIGHT_HOME) u.night_hide_home = on;
    else if (id == SW_NIGHT_SAVCLK) u.night_hide_saver_clock = on;
    else if (id == SW_NIGHT_RTEXT) u.night_hide_radar_text = on;
    else if (id == SW_PCLEAN) u.pclean_on = on;
    else if (id == SW_NIGHT_SIM) u.night_sim = on;
    else if (id == SW_CLOCK_TAP) u.clock_tap = on;
    else if (id == SW_AIRCRAFT_OVER_CLOCK) u.aircraft_over_clock = on;
    else if (id == SW_CAL_CHIP) u.cal_chip = on;
    put_u(&u);
    if (id == SW_CLOCK_TAP) set_rebuild_async();  // shows or hides the hint row
    if (id == SW_NIGHT) launcher_refresh_brightness();
}

// ---------- tap actions ----------
static int next_saver(int cur)
{
    int best = 0;
    for (int i = 0; i < SAVER_N; i++) if (SAVER_OPT[i] == cur) best = i;
    return SAVER_OPT[(best + 1) % SAVER_N];
}

// Cycles one of the settings_t / ui_cfg_t choices. False when `id` is not one of them.
static bool act_device(int id)
{
    settings_t s = set_cs();
    ui_cfg_t u = set_cu();
    switch (id) {
    case A_SAVER_T: s.saver_s = next_saver(s.saver_s); put_s(&s); return true;
    case A_ROT: s.rotation = (s.rotation + 1) % 5; put_s(&s); return true;
    case A_LOCSRC: s.loc_source = s.loc_source == LOC_GPS ? LOC_MANUAL : LOC_GPS; put_s(&s); flights_refresh_now(); return true;
    case A_SAVER_MODE: u.saver_mode = (u.saver_mode + 1) % (SAVER_MODE_MAX + 1); put_u(&u); return true;
    case A_SAVER_CLK: u.saver_clock_size = (u.saver_clock_size + 1) % 4; put_u(&u); return true;
    case A_AWAKE_CLK: u.awake_clock_size = (u.awake_clock_size + 1) % 4; put_u(&u); return true;
    case A_NIGHT_START: u.night_start_h = (u.night_start_h + 1) % 24; put_u(&u); launcher_refresh_brightness(); return true;
    case A_NIGHT_END: u.night_end_h = (u.night_end_h + 1) % 24; put_u(&u); launcher_refresh_brightness(); return true;
    case A_PCLEAN_H: u.pclean_h = (u.pclean_h + 1) % 24; put_u(&u); return true;
    case A_TZ: u.tz = (u.tz + 1) % settings_tz_count(); put_u(&u); return true;
    case A_STYLE: u.clock_style = !u.clock_style; put_u(&u); return true;
    case A_ANALOG_STYLE: u.analog_style = (u.analog_style + 1) % ANALOG_STYLE_COUNT; put_u(&u); return true;
    case A_LANG:  // every row of the page changes language: rebuild it (put_u applies the language at once)
        u.lang = (u.lang + 1) % LANG_COUNT; put_u(&u); set_rebuild_async(); return true;
    case A_RADAR_CLOCK_KIND: u.radar_clock_kind = (u.radar_clock_kind + 1) % RADAR_CLOCK_KIND_COUNT; put_u(&u); return true;
    case A_CLOCK_POS: u.clock_pos = (u.clock_pos + 1) % CLOCK_POS_COUNT; put_u(&u); return true;
    case A_RADAR_CLOCK_POS: u.radar_clock_pos = (u.radar_clock_pos + 1) % CLOCK_POS_COUNT; put_u(&u); return true;
    case A_DIGITAL_STYLE: u.digital_style = (u.digital_style + 1) % 3; put_u(&u); return true;
    default: return false;
    }
}

static int next_trail(int cur)
{
    int i = 0;
    for (int k = 0; k < TRAIL_N; k++) if (TRAIL_OPT[k] == cur) i = k;
    return TRAIL_OPT[(i + 1) % TRAIL_N];
}

// Cycles one of the flight_cfg_t choices. False when `id` is not one of them.
static bool act_flights(int id)
{
    flight_cfg_t f = set_cf();
    const radar_look_t lk = flights_look(&f, g_set.ctx == LOOK_SAVER);  // the look the Radar look pages are editing
    switch (id) {
    case A_UNIT_ALT: f.unit_alt = (f.unit_alt + 1) % 3; break;
    case A_FEED:  // the custom feed needs a URL, which only the web panel can enter: skipped without one
        do f.source = (uint8_t)((f.source + 1) % SRC_COUNT); while (f.source == SRC_CUSTOM && !f.custom_url[0]);
        break;
    case A_SMOOTH: f.smooth = (uint8_t)((f.smooth + 1) % FLIGHT_SMOOTH_COUNT); break;  // one setting for both looks
    case A_UNIT_SPD: f.unit_spd = (f.unit_spd + 1) % 3; break;
    case A_UNIT_DIST: f.unit_dist = (f.unit_dist + 1) % 3; break;
    case A_SWEEP_STYLE: *lk.sweep_style = (*lk.sweep_style + 1) % (SWEEP_LONG + 1); break;
    case A_THEME: *lk.theme = (uint8_t)((*lk.theme + 1) % vm_theme_count()); break;
    case A_LINEWIDTH: *lk.line_width = *lk.line_width >= 3 || *lk.line_width < 1 ? 1 : *lk.line_width + 1; break;
    case A_LABELS: *lk.labels = (*lk.labels + 1) % 5; break;
    case A_LABELRANK: f.label_rank = (f.label_rank + 1) % 4; break;  // one setting for both looks (which aircraft get a label)
    case A_LABEL_MAX_NM:  // one setting for both looks; a stored off-list value moves to the next preset above its nearest one below
        f.label_max_nm = NM_LIMIT_PRESETS[(nm_limit_preset_index(f.label_max_nm) + 1) % NM_LIMIT_PRESET_N];
        break;
    case A_NAMES_MAX_NM:
        f.names_max_nm = NM_LIMIT_PRESETS[(nm_limit_preset_index(f.names_max_nm) + 1) % NM_LIMIT_PRESET_N];
        break;
    case A_DETAIL_OPEN: f.detail_open = f.detail_open == DETAIL_OPEN_TAP ? DETAIL_OPEN_LONG : DETAIL_OPEN_TAP; break;  // one setting for both looks
    case A_RINGS: *lk.rings = *lk.rings >= 4 ? 1 : *lk.rings + 1; break;
    case A_TRAILS: *lk.trails = next_trail(*lk.trails); break;
    case A_ICON_SIZE: *lk.icon_size = *lk.icon_size >= 3 || *lk.icon_size < 1 ? 1 : *lk.icon_size + 1; break;
    case A_MAPKIND:  // vector -> satellite photo -> photo + lines; a photo is downloaded at once
    case A_SAVER_MAPKIND: {
        uint8_t *kind = id == A_MAPKIND ? &f.map_kind : &f.saver_map_kind;
        *kind = set_map_kind_next(*kind);
        if (*kind == MAPK_VECTOR || f.map_mode == MAP_OFF) break;
        put_f(&f);
        int total = 0;
        maptiles_prefetch_here(&total);
        return true;
    }
    case A_MAPPRESET: *lk.map_preset = (uint8_t)((*lk.map_preset + 1) % MAP_PRESET_COUNT); break;
    case A_LAYERB_RESET: for (int i = 0; i < VM_L_COUNT; i++) lk.layer_bright[i] = FLIGHT_LAYER_BRIGHT_DEFAULT; break;
    case A_MAPMODE: f.map_mode = (f.map_mode + 1) % 3; break;
    case A_WXMODE: f.wx_mode = (f.wx_mode + 1) % (WX_AWAKE_SAVER + 1); break;
    case A_WXCOLOR: {
        const wx_color_preset_t *p = &WX_COLOR_PRESETS[(wx_color_preset_find(&f) + 1) % WX_COLOR_PRESET_N];  // a panel colour (-1) restarts at the first
        f.wx_color_mode = p->mode;
        if (p->mode == WX_COLOR_CUSTOM) memcpy(f.wx_color_rgb, p->rgb, sizeof(f.wx_color_rgb));
        break;
    }
    default: return false;
    }
    put_f(&f);
    return true;
}

// ---------- zoom presets ----------
static const uint16_t ZOOM_CHOICES_NM[] = {5, 10, 25, 50, 100, 150, 250, 500, 1000, 2500};
#define ZOOM_CHOICES_N (sizeof(ZOOM_CHOICES_NM) / sizeof(ZOOM_CHOICES_NM[0]))
static size_t s_zoom_cand;  // index into ZOOM_CHOICES_NM of the value the Add row offers

static bool zoom_has(const flight_cfg_t *f, uint16_t nm)
{
    for (int i = 0; i < f->zoom_n && i < FLIGHT_ZOOM_MAX_N; i++) if (f->zoom_nm[i] == nm) return true;
    return false;
}

// First table index at or after `from` (wrapping) whose radius is not a preset yet; ZOOM_CHOICES_N when all are used.
static size_t zoom_free_from(const flight_cfg_t *f, size_t from)
{
    for (size_t k = 0; k < ZOOM_CHOICES_N; k++) {
        const size_t i = (from + k) % ZOOM_CHOICES_N;
        if (!zoom_has(f, ZOOM_CHOICES_NM[i])) return i;
    }
    return ZOOM_CHOICES_N;
}

int set_zoom_candidate(const flight_cfg_t *f)
{
    const size_t i = zoom_free_from(f, s_zoom_cand);
    return i < ZOOM_CHOICES_N ? ZOOM_CHOICES_NM[i] : -1;
}

static void zoom_add(void)
{
    flight_cfg_t f = set_cf();
    const size_t i = zoom_free_from(&f, s_zoom_cand);
    if (f.zoom_n >= FLIGHT_ZOOM_MAX_N || i >= ZOOM_CHOICES_N) return;
    int pos = f.zoom_n;  // insertion keeps the list ascending
    while (pos > 0 && f.zoom_nm[pos - 1] > ZOOM_CHOICES_NM[i]) { f.zoom_nm[pos] = f.zoom_nm[pos - 1]; pos--; }
    f.zoom_nm[pos] = ZOOM_CHOICES_NM[i];
    f.zoom_n++;
    s_zoom_cand = (i + 1) % ZOOM_CHOICES_N;
    put_f(&f);
}

static void zoom_remove(int idx)
{
    flight_cfg_t f = set_cf();
    if (f.zoom_n <= FLIGHT_ZOOM_MIN_N || idx < 0 || idx >= f.zoom_n) return;
    for (int i = idx; i < f.zoom_n - 1; i++) f.zoom_nm[i] = f.zoom_nm[i + 1];
    f.zoom_n--;
    f.zoom_nm[f.zoom_n] = 0;
    put_f(&f);
}

// Zoom preset actions. False when `id` is not one of them.
static bool act_zoom(int id, int arg)
{
    switch (id) {
    case A_ZOOM_DEL: zoom_remove(arg); return true;
    case A_ZOOM_ADD: zoom_add(); return true;
    case A_ZOOM_NEXT: {
        flight_cfg_t f = set_cf();
        s_zoom_cand = (zoom_free_from(&f, s_zoom_cand) + 1) % ZOOM_CHOICES_N;
        return true;
    }
    default: return false;
    }
}

void set_do_action(int id)
{
    if (id >= NAV_BASE) {
        int v = id - NAV_BASE;
        g_set.ctx = v >> 8;
        set_push((page_t)(v & 0xff));
        return;
    }
    const int arg = id >> 8;  // list index for A_PICK
    id &= 0xff;
    if (set_wifi_action(id, arg)) return;
    switch (id) {
    case A_BACK: set_pop(); return;
    case A_RADAR_MODE: g_set.ctx = g_set.ctx == LOOK_SAVER ? LOOK_AWAKE : LOOK_SAVER; set_rebuild_async(); return;
    case A_MAPDL: { int total = 0; maptiles_prefetch_here(&total); set_push(P_MAPDL); return; }
    case A_RESTART: settings_flush(); alarm_flush(); calfeed_flush(); meteo_flush(); radio_flush(); esp_restart(); return;
    case A_METEO_CYCLE: set_meteo_cycle(arg); set_rebuild_async(); return;
    case A_METEO_NOW: meteo_refresh_now(); return;
    case A_SOUND: sound_play_test(); return;
    case A_PCLEAN_NOW:
        (void)launcher_pixel_clean_now();  // refused only over the Wi-Fi setup screen, which Settings never is
        set_pop();  // the overlay starts on the next idle tick; back to the Pixel cleaning page meanwhile
        return;
    case A_CAL_WIPE: calfeed_wipe(); set_pop(); return;  // back to the Calendar page, rebuilt with the cleared state
    default: break;
    }
    if (act_device(id) || act_flights(id) || act_zoom(id, arg)) set_rebuild_async();
}

// ---------- app ----------
static void tick(lv_timer_t *t)
{
    if (!g_set.list) return;
    if (g_set.live) {
        char b[256];
        set_live_text(b, sizeof(b));
        if (strcmp(lv_label_get_text(g_set.live), b)) lv_label_set_text(g_set.live, b);
    }
    if (g_set.page == P_INFO && set_info_changed()) set_rebuild_async();
    set_wifi_tick();
}

static void settings_create(lv_obj_t *scr)
{
    memset(&g_set, 0, sizeof(g_set));
    g_set.scr = scr;
    s_sp = 0;
    set_wifi_reset();
    g_set.title = lv_label_create(scr);
    ui_theme_heading(g_set.title, "", UI_FONT_M);
    lv_label_set_long_mode(g_set.title, LV_LABEL_LONG_DOT);
    lv_obj_set_width(g_set.title, TITLE_W);
    lv_obj_set_style_text_align(g_set.title, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(g_set.title, LV_ALIGN_TOP_MID, 0, TITLE_Y);

    lv_obj_t *list = g_set.list = lv_obj_create(scr);
    lv_obj_set_size(list, 340, 408);
    lv_obj_align(list, LV_ALIGN_TOP_MID, 0, 58);
    lv_obj_set_style_bg_opa(list, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(list, 0, 0);
    lv_obj_set_style_pad_top(list, 4, 0);
    lv_obj_set_style_pad_bottom(list, 130, 0);
    lv_obj_set_style_pad_left(list, 0, 0);
    lv_obj_set_style_pad_right(list, 0, 0);
    lv_obj_set_style_pad_row(list, 8, 0);
    lv_obj_set_scrollbar_mode(list, LV_SCROLLBAR_MODE_OFF);
    lv_obj_set_scroll_dir(list, LV_DIR_VER);
    lv_obj_set_flex_flow(list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(list, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

    g_set.page = P_MAIN;
    show_page(P_MAIN, false);
    s_timer = lv_timer_create(tick, TICK_MS, NULL);
}

static void settings_destroy(void)
{
    if (s_timer) { lv_timer_delete(s_timer); s_timer = NULL; }
    fit_preview_end();
    memset(&g_set, 0, sizeof(g_set));  // the launcher deletes the screen and its children
}

const app_t APP_SETTINGS = {.name = "Settings", .name_pl = "Ustawienia", .icon = LV_SYMBOL_SETTINGS, .color = 0x6b7280, .create = settings_create,
                            .destroy = settings_destroy, .draw_icon = launcher_icon_bars};
