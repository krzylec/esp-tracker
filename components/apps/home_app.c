// Home: control the favorite Home Assistant entities (lights, fans / air purifiers, switches, humidifiers, vacuums,
// scenes, scripts, buttons), picked in the web panel.
// The network work lives in components/homeassistant (worker task); this screen only reads the cached states.
#include <stdio.h>
#include <string.h>
#include "apps_internal.h"
#include "ha.h"
#include "wifi_mgr.h"
#include "ui_geom.h"

#define ROW_W 300
#define ROW_H 54
#define ROW_H_DIM 92
#define ACCENT 0x3ddc84
#define MUTED 0x8b929c
#define OFFLINE_COL 0xa05a5a
#define HOLD_MS 2500   // after a tap or a slider release the row ignores older cached states for this long
#define FLASH_MS 400   // accent flash of rows that have no state of their own (scene / script / button / vacuum)

typedef enum { D_LIGHT, D_FAN, D_SWITCH, D_HUMIDIFIER, D_VACUUM, D_SCENE, D_BUTTON, D_OTHER } dom_t;

typedef struct {
    char id[64];
    dom_t dom;
    lv_obj_t *row, *name, *state, *slider, *slider_lbl;
    int shown_on;      // -1 unknown, 0 off, 1 on (what the labels currently show)
    int shown_unav;    // 1 = shown as offline
    int shown_bright;  // -1 no level / unknown
    uint32_t hold_t0;  // lv tick of the last local change, 0 = none
    uint32_t flash_t0; // lv tick of the last accent flash, 0 = none
} row_t;

static lv_timer_t *s_timer;
static lv_obj_t *s_status, *s_list, *s_msg, *s_qr;
static row_t s_rows[HA_MAX_LIGHTS];
static int s_n;
static char s_status_txt[40];
static char s_qr_data[64];

static dom_t dom_of(const char *id)
{
    if (!strncmp(id, "light.", 6)) return D_LIGHT;
    if (!strncmp(id, "fan.", 4)) return D_FAN;
    if (!strncmp(id, "switch.", 7)) return D_SWITCH;
    if (!strncmp(id, "humidifier.", 11)) return D_HUMIDIFIER;
    if (!strncmp(id, "vacuum.", 7)) return D_VACUUM;
    if (!strncmp(id, "scene.", 6) || !strncmp(id, "script.", 7)) return D_SCENE;
    if (!strncmp(id, "button.", 7)) return D_BUTTON;
    return D_OTHER;
}

static bool has_state_toggle(dom_t d) { return d == D_LIGHT || d == D_FAN || d == D_SWITCH || d == D_HUMIDIFIER; }  // optimistic update
static bool has_level(dom_t d) { return d == D_LIGHT || d == D_FAN || d == D_HUMIDIFIER; }                       // slider
static bool is_action(dom_t d) { return d == D_SCENE || d == D_BUTTON; }                                         // no state of their own

static const char *level_name(dom_t d)
{
    return d == D_FAN ? TR("Speed", "Prędkość") : d == D_HUMIDIFIER ? TR("Humidity", "Wilgotność") : TR("Brightness", "Jasność");
}

static lv_obj_t *mk_lbl(lv_obj_t *parent, const char *t, uint32_t col, const lv_font_t *f)
{
    lv_obj_t *l = lv_label_create(parent);
    lv_label_set_text(l, t);
    lv_obj_set_style_text_color(l, lv_color_hex(col), 0);
    lv_obj_set_style_text_font(l, f, 0);
    return l;
}

// state text, color, font and row look for the current domain / state
static void set_state_label(row_t *r, int on, int unav)
{
    const char *t;
    uint32_t col;
    const lv_font_t *f = UI_FONT_M;
    if (unav) {
        t = TR("OFFLINE", "OFFLINE"); col = OFFLINE_COL; f = UI_FONT_S;
    } else if (r->dom == D_SCENE) {
        t = TR("RUN", "URUCHOM"); col = ACCENT; f = UI_FONT_S;
    } else if (r->dom == D_BUTTON) {
        t = TR("PRESS", "NACIŚNIJ"); col = ACCENT; f = UI_FONT_S;
    } else if (r->dom == D_VACUUM) {
        t = on < 0 ? "?" : on ? TR("RUNNING", "SPRZĄTA") : TR("DOCKED/IDLE", "W BAZIE");
        col = on < 0 ? 0x6b7280 : on ? ACCENT : MUTED;
        f = UI_FONT_S;
    } else {
        t = on < 0 ? "?" : on ? TR("ON", "WŁ.") : TR("OFF", "WYŁ.");
        col = on < 0 ? 0x6b7280 : on ? ACCENT : MUTED;
    }
    lv_label_set_text(r->state, t);
    lv_obj_set_style_text_color(r->state, lv_color_hex(col), 0);
    lv_obj_set_style_text_font(r->state, f, 0);
    lv_obj_set_style_bg_color(r->row, lv_color_hex(!unav && on > 0 ? 0x16241c : 0x14171c), 0);
    lv_obj_set_style_opa(r->row, unav ? LV_OPA_50 : LV_OPA_COVER, 0);  // offline rows are dimmed
}

static void set_level(row_t *r, int level)
{
    if (has_level(r->dom) && level >= 0) {
        lv_obj_remove_flag(r->slider, LV_OBJ_FLAG_HIDDEN);
        lv_obj_remove_flag(r->slider_lbl, LV_OBJ_FLAG_HIDDEN);
        lv_obj_set_height(r->row, ROW_H_DIM);
        if (!lv_obj_has_state(r->slider, LV_STATE_PRESSED)) lv_slider_set_value(r->slider, level < 1 ? 1 : level, LV_ANIM_OFF);
    } else {
        lv_obj_add_flag(r->slider, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(r->slider_lbl, LV_OBJ_FLAG_HIDDEN);
        lv_obj_set_height(r->row, ROW_H);
    }
}

static void flash_row(row_t *r)
{
    lv_obj_set_style_bg_color(r->row, lv_color_hex(0x2a4a35), 0);
    r->flash_t0 = lv_tick_get() | 1;
}

static void row_click(lv_event_t *e)
{
    row_t *r = lv_event_get_user_data(e);
    if (r->shown_unav) return;  // offline: nothing to do
    ha_toggle(r->id);
    if (has_state_toggle(r->dom)) {
        int on = r->shown_on == 1 ? 0 : 1;  // unknown counts as off: the first tap turns it on
        r->shown_on = on;
        r->hold_t0 = lv_tick_get() | 1;
        set_state_label(r, on, 0);
    } else {
        flash_row(r);  // scene / script / button / vacuum: no optimistic state, just feedback
    }
}

static void slider_cb(lv_event_t *e)
{
    row_t *r = lv_event_get_user_data(e);
    if (lv_event_get_code(e) != LV_EVENT_RELEASED) return;  // commit only when the finger is lifted
    int v = lv_slider_get_value(r->slider);
    ha_set_brightness(r->id, v);
    r->shown_bright = v;
    r->shown_on = 1;
    r->hold_t0 = lv_tick_get() | 1;
    set_state_label(r, 1, 0);
}

// ha_status() returns English (it is compared and shown by the web API too); the device label shows the translation
static const char *status_label(const char *st)
{
    static const char *const STATUS[][LANG_COUNT] = {
        I18N_PAIR("Not set up", "Nie skonfigurowano"), I18N_PAIR("Connecting...", "Łączenie..."), I18N_PAIR("Connected", "Połączono"),
        I18N_PAIR("Unreachable", "Brak połączenia"), I18N_PAIR("Bad token", "Zły token"),
        I18N_PAIR("Redirect not followed", "Nieobsłużone przekierowanie")};
    for (size_t i = 0; i < sizeof(STATUS) / sizeof(STATUS[0]); i++)
        if (!strcmp(st, STATUS[i][LANG_EN])) return i18n_pick(STATUS[i]);
    return st;  // "HTTP <code>"
}

static void tick(lv_timer_t *t)
{
    const char *st = ha_status();
    if (s_status && strcmp(s_status_txt, st)) {
        strlcpy(s_status_txt, st, sizeof(s_status_txt));
        lv_label_set_text(s_status, status_label(s_status_txt));
        lv_obj_set_style_text_color(s_status, lv_color_hex(!strcmp(st, "Connected") ? ACCENT : 0xffc247), 0);
    }
    for (int i = 0; i < s_n; i++) {
        row_t *r = &s_rows[i];
        if (r->flash_t0 && lv_tick_elaps(r->flash_t0) >= FLASH_MS) {  // end of the accent flash: restore the normal look
            r->flash_t0 = 0;
            set_state_label(r, r->shown_on, r->shown_unav);
        }
        if (is_action(r->dom)) continue;  // scenes / scripts / buttons keep their static label
        if (r->hold_t0 && lv_tick_elaps(r->hold_t0) < HOLD_MS) continue;  // our own change is still on its way to HA
        r->hold_t0 = 0;
        ha_state_t s;
        bool known = ha_get_state(r->id, &s) && s.known;
        int unav = known && s.unavailable ? 1 : 0;
        int on = known && !unav ? (s.on ? 1 : 0) : -1;
        int br = known && !unav ? s.brightness : -1;
        if (on != r->shown_on || unav != r->shown_unav) {
            r->shown_on = on;
            r->shown_unav = unav;
            if (!r->flash_t0) set_state_label(r, on, unav);
        }
        if (br != r->shown_bright) { r->shown_bright = br; set_level(r, br); }
        else if (br >= 0 && has_level(r->dom) && !lv_obj_has_state(r->slider, LV_STATE_PRESSED) &&
                 lv_slider_get_value(r->slider) != (br < 1 ? 1 : br))
            lv_slider_set_value(r->slider, br < 1 ? 1 : br, LV_ANIM_OFF);
    }
    if (s_qr) {  // the panel QR follows the Wi-Fi connection
        wifi_status_t w;
        wifi_mgr_get_status(&w);
        char d[64] = "";
        if (w.sta_connected) snprintf(d, sizeof(d), "http://%s", w.ip);
        if (strcmp(d, s_qr_data)) {
            strlcpy(s_qr_data, d, sizeof(s_qr_data));
            if (d[0]) { lv_obj_remove_flag(s_qr, LV_OBJ_FLAG_HIDDEN); lv_qrcode_update(s_qr, d, strlen(d)); }
            else lv_obj_add_flag(s_qr, LV_OBJ_FLAG_HIDDEN);
        }
    }
}

static void build_rows(lv_obj_t *scr, const ha_cfg_view_t *cfg)
{
    s_list = lv_obj_create(scr);
    lv_obj_set_size(s_list, 340, 330);  // ends 40 px above the bottom edge: that strip belongs to the exit gesture
    lv_obj_align(s_list, LV_ALIGN_TOP_MID, 0, 96);
    lv_obj_set_style_bg_opa(s_list, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(s_list, 0, 0);
    lv_obj_set_style_pad_all(s_list, 0, 0);
    lv_obj_set_style_pad_bottom(s_list, 60, 0);
    lv_obj_set_style_pad_row(s_list, 8, 0);
    lv_obj_set_scrollbar_mode(s_list, LV_SCROLLBAR_MODE_OFF);
    lv_obj_set_scroll_dir(s_list, LV_DIR_VER);
    lv_obj_set_flex_flow(s_list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(s_list, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

    for (int i = 0; i < cfg->nfav && i < HA_MAX_LIGHTS; i++) {
        row_t *r = &s_rows[s_n++];
        memset(r, 0, sizeof(*r));
        strlcpy(r->id, cfg->fav[i].id, sizeof(r->id));
        r->dom = dom_of(r->id);
        r->shown_on = -1;
        r->shown_bright = -1;
        r->row = lv_obj_create(s_list);
        lv_obj_set_size(r->row, ROW_W, ROW_H);
        lv_obj_set_style_bg_color(r->row, lv_color_hex(0x14171c), 0);
        lv_obj_set_style_bg_opa(r->row, LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(r->row, 0, 0);
        lv_obj_set_style_radius(r->row, 14, 0);
        lv_obj_set_style_pad_all(r->row, 0, 0);
        lv_obj_remove_flag(r->row, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_add_flag(r->row, LV_OBJ_FLAG_SCROLL_CHAIN_VER);  // dragging on a row still scrolls the list
        lv_obj_set_style_bg_color(r->row, lv_color_hex(0x2a2f38), LV_STATE_PRESSED);
        lv_obj_add_event_cb(r->row, row_click, LV_EVENT_CLICKED, r);

        const char *nm = cfg->fav[i].name[0] ? cfg->fav[i].name : cfg->fav[i].id;
        r->name = mk_lbl(r->row, nm, 0xe8eaed, UI_FONT_S);
        lv_label_set_long_mode(r->name, LV_LABEL_LONG_DOT);
        lv_obj_set_width(r->name, 180);
        lv_obj_align(r->name, LV_ALIGN_TOP_LEFT, 16, 19);
        r->state = mk_lbl(r->row, "?", 0x6b7280, UI_FONT_M);
        lv_obj_set_style_text_align(r->state, LV_TEXT_ALIGN_RIGHT, 0);
        lv_obj_set_width(r->state, 90);
        lv_obj_align(r->state, LV_ALIGN_TOP_RIGHT, -14, 16);

        r->slider_lbl = mk_lbl(r->row, level_name(r->dom), MUTED, UI_FONT_S);
        lv_obj_align(r->slider_lbl, LV_ALIGN_TOP_LEFT, 16, 38);
        lv_obj_add_flag(r->slider_lbl, LV_OBJ_FLAG_HIDDEN);
        r->slider = lv_slider_create(r->row);
        lv_obj_set_size(r->slider, ROW_W - 44, 18);
        lv_obj_align(r->slider, LV_ALIGN_BOTTOM_MID, 0, -10);
        lv_slider_set_range(r->slider, 1, 100);
        lv_obj_set_style_bg_color(r->slider, lv_color_hex(0x2a2f38), LV_PART_MAIN);
        lv_obj_set_style_bg_color(r->slider, lv_color_hex(0xf5b83d), LV_PART_INDICATOR);
        lv_obj_set_style_bg_color(r->slider, lv_color_white(), LV_PART_KNOB);
        lv_obj_set_style_pad_all(r->slider, 7, LV_PART_KNOB);
        lv_obj_set_ext_click_area(r->slider, 10);
        lv_obj_add_event_cb(r->slider, slider_cb, LV_EVENT_RELEASED, r);
        lv_obj_add_flag(r->slider, LV_OBJ_FLAG_HIDDEN);  // shown once HA reports a level (light / fan / humidifier only)

        if (is_action(r->dom)) set_state_label(r, -1, 0);  // static 'RUN' / 'PRESS'
    }
}

static void home_create(lv_obj_t *scr)
{
    s_n = 0;
    s_list = s_msg = s_qr = NULL;
    s_status_txt[0] = 0;
    s_qr_data[0] = 0;

    lv_obj_t *t = mk_lbl(scr, TR("Home", "Dom"), 0xffffff, UI_FONT_M);
    lv_obj_align(t, LV_ALIGN_TOP_MID, 0, 22);
    s_status = mk_lbl(scr, "", MUTED, UI_FONT_S);
    lv_label_set_long_mode(s_status, LV_LABEL_LONG_DOT);
    lv_obj_set_width(s_status, 220);
    lv_obj_set_style_text_align(s_status, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(s_status, LV_ALIGN_TOP_MID, 0, 56);

    ha_cfg_view_t cfg;
    ha_cfg_get(&cfg);
    if (!ha_configured()) {
        int w = ui_chord_w(150, 10);
        s_msg = mk_lbl(scr, TR("Set up Home Assistant in the web panel (Home tab)", "Skonfiguruj Home Assistant w panelu WWW (zakładka Home)"), 0xe8eaed, UI_FONT_S);
        lv_label_set_long_mode(s_msg, LV_LABEL_LONG_WRAP);
        lv_obj_set_width(s_msg, w > 300 ? 300 : w);
        lv_obj_set_style_text_align(s_msg, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_align(s_msg, LV_ALIGN_TOP_MID, 0, 100);
        s_qr = app_make_qr(scr, 130);
        lv_obj_align(s_qr, LV_ALIGN_TOP_MID, 0, 170);
        lv_obj_add_flag(s_qr, LV_OBJ_FLAG_HIDDEN);
    } else if (cfg.nfav == 0) {
        s_msg = mk_lbl(scr, TR("Pick devices in the web panel (Home tab)", "Wybierz urządzenia w panelu WWW (zakładka Home)"), 0xe8eaed, UI_FONT_S);
        lv_label_set_long_mode(s_msg, LV_LABEL_LONG_WRAP);
        lv_obj_set_width(s_msg, 260);
        lv_obj_set_style_text_align(s_msg, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_align(s_msg, LV_ALIGN_CENTER, 0, 0);
    } else {
        build_rows(scr, &cfg);
        ha_poll(true);
    }
    s_timer = lv_timer_create(tick, 500, NULL);
    tick(s_timer);
}

static void home_destroy(void)
{
    if (s_timer) { lv_timer_delete(s_timer); s_timer = NULL; }
    ha_poll(false);
    s_status = s_list = s_msg = s_qr = NULL;  // the launcher deletes the screen and its children
    s_n = 0;
}

// light bulb icon: round glass, two lines for the screw base
static void icon_bulb(lv_layer_t *layer, const lv_area_t *area, uint32_t color)
{
    int cx = (area->x1 + area->x2) / 2, cy = (area->y1 + area->y2) / 2;
    lv_draw_arc_dsc_t a;
    lv_draw_arc_dsc_init(&a);
    a.color = lv_color_hex(color);
    a.width = 3;
    a.center.x = cx; a.center.y = cy - 6; a.radius = 15;
    a.start_angle = 0; a.end_angle = 360;
    lv_draw_arc(layer, &a);
    lv_draw_line_dsc_t l;
    lv_draw_line_dsc_init(&l);
    l.color = lv_color_hex(color);
    l.width = 3;
    l.round_start = l.round_end = 1;
    l.p1.x = cx - 7; l.p1.y = cy + 14; l.p2.x = cx + 7; l.p2.y = cy + 14;
    lv_draw_line(layer, &l);
    l.p1.x = cx - 5; l.p1.y = cy + 20; l.p2.x = cx + 5; l.p2.y = cy + 20;
    lv_draw_line(layer, &l);
}

const app_t APP_HOME = {.name = "Home", .name_pl = "Dom", .icon = LV_SYMBOL_HOME, .color = 0xf5b83d, .create = home_create, .destroy = home_destroy,
                        .draw_icon = icon_bulb};
