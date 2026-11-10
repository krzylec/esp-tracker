// GPS test: module status, fix, satellites, position, last NMEA sentence. Simulation switch.
#include <stdio.h>
#include <string.h>
#include "apps_internal.h"
#include "gps.h"

static lv_timer_t *s_timer;
static lv_obj_t *s_status, *s_info, *s_nmea, *s_sw;

static void refresh(lv_timer_t *t)
{
    gps_status_t g;
    gps_get_status(&g);
    const char *txt;
    uint32_t col;
    if (!g.module_present) { txt = "No GPS module"; col = 0xff6b6b; }
    else if (!g.frames_recent) { txt = "Module found, no data"; col = 0xffc247; }
    else if (g.fix == 0) { txt = "Searching satellites"; col = 0xffc247; }
    else { txt = g.fix == 3 ? "Fix 3D" : "Fix 2D"; col = 0x3ddc84; }
    lv_label_set_text(s_status, g.sim ? "SIMULATION" : txt);
    lv_obj_set_style_text_color(s_status, lv_color_hex(g.sim ? 0xffc247 : col), 0);

    char b[200];
    if (g.module_present) {
        snprintf(b, sizeof(b), "Sat: %d  HDOP: %.1f\n%.5f  %.5f\nalt %.0f m  UTC %s\nframes ok/bad: %u/%u\n%s%s",
                 g.sats, g.hdop, g.lat, g.lon, g.alt_m, g.utc, (unsigned)g.frames_ok, (unsigned)g.frames_bad,
                 g.link, g.frames_recent ? "" : "\nConnect antenna, go outside");
    } else {
        snprintf(b, sizeof(b), "Module not responding\n%s\nor enable simulation", g.link);
    }
    lv_label_set_text(s_info, b);

    char lines[GPS_RECENT_LINES][GPS_LINE_MAX];
    int n = gps_get_recent(lines, GPS_RECENT_LINES);
    char nm[48] = "";
    if (n) {
        strlcpy(nm, lines[n - 1], sizeof(nm));
        char *c = strchr(nm, ',');
        if (c) *c = 0;  // keep only the sentence type, e.g. $GPGGA
    }
    lv_label_set_text(s_nmea, nm[0] ? nm : "NMEA: none");
}

static void sw_cb(lv_event_t *e)
{
    gps_set_sim(lv_obj_has_state(s_sw, LV_STATE_CHECKED));
}

static lv_obj_t *mk_label(lv_obj_t *p, const lv_font_t *f, uint32_t col, int y)
{
    lv_obj_t *l = lv_label_create(p);
    lv_obj_set_style_text_font(l, f, 0);
    lv_obj_set_style_text_color(l, lv_color_hex(col), 0);
    lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(l, LV_ALIGN_CENTER, 0, y);
    return l;
}

static void gps_create(lv_obj_t *scr)
{
    lv_obj_t *t = mk_label(scr, &lv_font_montserrat_20, 0x8b929c, -170);
    lv_label_set_text(t, "GPS test");
    s_status = mk_label(scr, &lv_font_montserrat_28, 0xffffff, -125);
    s_info = mk_label(scr, &lv_font_montserrat_14, 0xe8eaed, -35);
    s_nmea = mk_label(scr, &lv_font_montserrat_14, 0x8b929c, 45);

    lv_obj_t *row = lv_obj_create(scr);
    lv_obj_set_size(row, 220, 50);
    lv_obj_set_style_bg_opa(row, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(row, 0, 0);
    lv_obj_set_style_pad_all(row, 0, 0);
    lv_obj_remove_flag(row, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_align(row, LV_ALIGN_CENTER, 0, 110);
    lv_obj_t *l = lv_label_create(row);
    lv_label_set_text(l, "Simulation");
    lv_obj_set_style_text_color(l, lv_color_white(), 0);
    lv_obj_set_style_text_font(l, &lv_font_montserrat_20, 0);
    lv_obj_align(l, LV_ALIGN_LEFT_MID, 0, 0);
    s_sw = lv_switch_create(row);
    lv_obj_align(s_sw, LV_ALIGN_RIGHT_MID, 0, 0);
    gps_status_t g;
    gps_get_status(&g);
    if (g.sim) lv_obj_add_state(s_sw, LV_STATE_CHECKED);
    lv_obj_add_event_cb(s_sw, sw_cb, LV_EVENT_VALUE_CHANGED, NULL);

    s_timer = lv_timer_create(refresh, 500, NULL);
    refresh(s_timer);
}

static void gps_destroy(void)
{
    if (s_timer) { lv_timer_delete(s_timer); s_timer = NULL; }
}

const app_t APP_GPS = {.name = "GPS", .icon = LV_SYMBOL_GPS, .color = 0x0f766e, .create = gps_create, .destroy = gps_destroy,
                     .draw_icon = launcher_icon_pin};
