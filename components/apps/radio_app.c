// Internet radio: station name, play/stop, previous/next station, and the volume as a ring around the screen.
// The stream runs in components/radio and keeps playing after this screen is closed; the stop button (or an alarm) ends it.
#include <stdio.h>
#include <string.h>
#include "apps_internal.h"
#include "radio.h"
#include "settings.h"
#include "ui_geom.h"

#define REFRESH_MS 500
#define VOL_RING_R 205
#define VOL_RING_W 14
#define BTN_BIG 104
#define BTN_SMALL 66
#define BTN_SIDE_DX 118
#define BTN_Y 52
#define COL_ACCENT 0xe85d75
#define COL_DIM 0x8b929c
#define COL_PANEL 0x20252c

static lv_timer_t *s_timer;
static lv_obj_t *s_name, *s_status, *s_idx, *s_play_lbl, *s_vol;
static radio_station_t s_st[RADIO_MAX_STATIONS];
static int s_n, s_sel;

static void set_text(lv_obj_t *l, const char *t)
{
    if (strcmp(lv_label_get_text(l), t)) lv_label_set_text(l, t);
}

static bool is_active(const radio_status_t *rs)
{
    return rs->state == RADIO_CONNECTING || rs->state == RADIO_BUFFERING || rs->state == RADIO_PLAYING;
}

static void status_text(const radio_status_t *rs, char *b, size_t n)
{
    switch (rs->state) {
    case RADIO_CONNECTING: snprintf(b, n, "%s", TR("Connecting...", "Łączenie...")); break;
    case RADIO_BUFFERING: snprintf(b, n, "%s %d%%", TR("Buffering", "Buforowanie"), rs->buffer_pct); break;
    case RADIO_PLAYING: snprintf(b, n, "%d kbps  %.1f kHz", rs->bitrate_kbps, rs->sample_rate / 1000.0f); break;
    case RADIO_ERROR: snprintf(b, n, "%s", rs->error[0] ? rs->error : TR("Error", "Błąd")); break;
    default: snprintf(b, n, "%s", TR("Stopped", "Zatrzymane")); break;
    }
}

static void refresh(lv_timer_t *t)
{
    (void)t;
    radio_status_t rs;
    radio_get_status(&rs);
    char b[64];
    s_n = radio_stations_get(s_st);  // the panel may have changed the list while this screen is open
    if (s_sel >= s_n) s_sel = 0;
    set_text(s_name, s_n ? s_st[s_sel].name : "-");
    status_text(&rs, b, sizeof(b));
    set_text(s_status, b);
    lv_obj_set_style_text_color(s_status, lv_color_hex(rs.state == RADIO_ERROR ? 0xff5252 : rs.state == RADIO_PLAYING ? 0x3ddc84 : COL_DIM), 0);
    snprintf(b, sizeof(b), "%d / %d", s_sel + 1, s_n);
    set_text(s_idx, b);
    set_text(s_play_lbl, is_active(&rs) ? LV_SYMBOL_STOP : LV_SYMBOL_PLAY);
}

static void play_selected(void)
{
    if (s_n) radio_play(s_sel);
}

static void toggle_cb(lv_event_t *e)
{
    (void)e;
    radio_status_t rs;
    radio_get_status(&rs);
    if (is_active(&rs)) radio_stop(); else play_selected();
    refresh(NULL);
}

static void step_cb(lv_event_t *e)
{
    if (!s_n) return;
    const int dir = (int)(intptr_t)lv_event_get_user_data(e);
    s_sel = (s_sel + dir + s_n) % s_n;
    radio_status_t rs;
    radio_get_status(&rs);
    if (is_active(&rs)) play_selected();  // switching while playing tunes the new station in
    refresh(NULL);
}

static void vol_cb(lv_event_t *e)
{
    const lv_event_code_t code = lv_event_get_code(e);
    const int v = lv_arc_get_value(s_vol);
    radio_set_volume(v);
    if (code != LV_EVENT_RELEASED) return;
    ui_cfg_t u;  // the same volume the Settings app and the alarm use; the flash write is deferred by the settings module
    uicfg_get(&u);
    u.volume = (uint8_t)v;
    uicfg_update(&u);
}

static lv_obj_t *mk_label(lv_obj_t *scr, const lv_font_t *f, uint32_t col, int y, int w)
{
    lv_obj_t *l = lv_label_create(scr);
    lv_obj_set_style_text_font(l, f, 0);
    lv_obj_set_style_text_color(l, lv_color_hex(col), 0);
    lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_width(l, w);
    lv_label_set_long_mode(l, LV_LABEL_LONG_MODE_DOTS);
    lv_label_set_text(l, "");
    lv_obj_align(l, LV_ALIGN_CENTER, 0, y);
    return l;
}

static lv_obj_t *mk_button(lv_obj_t *scr, int size, int dx, const char *symbol, uint32_t bg, lv_event_cb_t cb, intptr_t arg)
{
    lv_obj_t *b = lv_button_create(scr);
    lv_obj_set_size(b, size, size);
    lv_obj_align(b, LV_ALIGN_CENTER, dx, BTN_Y);
    lv_obj_set_style_radius(b, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(b, lv_color_hex(bg), 0);
    lv_obj_set_style_shadow_width(b, 0, 0);
    lv_obj_add_event_cb(b, cb, LV_EVENT_CLICKED, (void *)arg);
    lv_obj_t *l = lv_label_create(b);
    lv_obj_set_style_text_font(l, size == BTN_BIG ? UI_FONT_XL : UI_FONT_L, 0);
    lv_obj_set_style_text_color(l, lv_color_white(), 0);
    lv_label_set_text(l, symbol);
    lv_obj_center(l);
    return b;
}

static void mk_volume_ring(lv_obj_t *scr)
{
    s_vol = lv_arc_create(scr);
    lv_obj_set_size(s_vol, 2 * VOL_RING_R, 2 * VOL_RING_R);
    lv_obj_center(s_vol);
    lv_arc_set_rotation(s_vol, 135);
    lv_arc_set_bg_angles(s_vol, 0, 270);
    lv_arc_set_range(s_vol, 0, 100);
    ui_cfg_t u;
    uicfg_get(&u);
    lv_arc_set_value(s_vol, u.volume);
    lv_obj_set_style_arc_width(s_vol, VOL_RING_W, LV_PART_MAIN);
    lv_obj_set_style_arc_width(s_vol, VOL_RING_W, LV_PART_INDICATOR);
    lv_obj_set_style_arc_color(s_vol, lv_color_hex(COL_PANEL), LV_PART_MAIN);
    lv_obj_set_style_arc_color(s_vol, lv_color_hex(COL_ACCENT), LV_PART_INDICATOR);
    lv_obj_set_style_arc_rounded(s_vol, true, LV_PART_MAIN);
    lv_obj_set_style_arc_rounded(s_vol, true, LV_PART_INDICATOR);
    lv_obj_set_style_bg_color(s_vol, lv_color_white(), LV_PART_KNOB);
    lv_obj_set_style_pad_all(s_vol, 4, LV_PART_KNOB);
    lv_obj_set_style_bg_opa(s_vol, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(s_vol, 0, 0);
    lv_obj_add_event_cb(s_vol, vol_cb, LV_EVENT_VALUE_CHANGED, NULL);
    lv_obj_add_event_cb(s_vol, vol_cb, LV_EVENT_RELEASED, NULL);
}

static void radio_create(lv_obj_t *scr)
{
    s_n = radio_stations_get(s_st);
    radio_status_t rs;
    radio_get_status(&rs);
    if (rs.station >= 0 && rs.station < s_n) s_sel = rs.station;  // reopening while it plays shows the live station
    if (s_sel >= s_n) s_sel = 0;

    mk_volume_ring(scr);
    s_name = mk_label(scr, UI_FONT_L, 0xffffff, -92, ui_chord_w(110, 40));
    s_status = mk_label(scr, UI_FONT_S, COL_DIM, -44, 240);
    mk_button(scr, BTN_SMALL, -BTN_SIDE_DX, LV_SYMBOL_PREV, COL_PANEL, step_cb, -1);
    lv_obj_t *big = mk_button(scr, BTN_BIG, 0, LV_SYMBOL_PLAY, COL_ACCENT, toggle_cb, 0);
    s_play_lbl = lv_obj_get_child(big, 0);
    mk_button(scr, BTN_SMALL, BTN_SIDE_DX, LV_SYMBOL_NEXT, COL_PANEL, step_cb, 1);
    s_idx = mk_label(scr, UI_FONT_S, COL_DIM, 140, 120);
    s_timer = lv_timer_create(refresh, REFRESH_MS, NULL);
    refresh(s_timer);
}

static void radio_destroy(void)
{
    if (s_timer) { lv_timer_delete(s_timer); s_timer = NULL; }
}

// radio set: a body with a dial and a speaker grille, antenna on top
static void icon_radio(lv_layer_t *layer, const lv_area_t *area, uint32_t color)
{
    const int cx = (area->x1 + area->x2) / 2, cy = (area->y1 + area->y2) / 2;
    lv_draw_rect_dsc_t r;
    lv_draw_rect_dsc_init(&r);
    r.bg_opa = LV_OPA_TRANSP;
    r.border_color = lv_color_hex(color);
    r.border_width = 3;
    r.radius = 6;
    lv_area_t body = {cx - 24, cy - 10, cx + 24, cy + 18};
    lv_draw_rect(layer, &r, &body);
    lv_draw_line_dsc_t l;
    lv_draw_line_dsc_init(&l);
    l.color = lv_color_hex(color);
    l.width = 3;
    l.round_start = l.round_end = 1;
    l.p1.x = cx - 8; l.p1.y = cy - 10; l.p2.x = cx + 14; l.p2.y = cy - 22;  // antenna
    lv_draw_line(layer, &l);
    r.border_width = 2;
    r.radius = LV_RADIUS_CIRCLE;
    lv_area_t dial = {cx + 5, cy - 1, cx + 17, cy + 11};
    lv_draw_rect(layer, &r, &dial);
    l.width = 2;
    for (int i = 0; i < 3; i++) {  // grille
        l.p1.x = cx - 16; l.p1.y = cy + i * 6; l.p2.x = cx - 4; l.p2.y = cy + i * 6;
        lv_draw_line(layer, &l);
    }
}

const app_t APP_RADIO = {.name = "Radio", .name_pl = "Radio", .icon = LV_SYMBOL_AUDIO, .color = COL_ACCENT, .create = radio_create,
                         .destroy = radio_destroy, .draw_icon = icon_radio};
