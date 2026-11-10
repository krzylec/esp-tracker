// Wi-Fi setup screen. The launcher opens it by itself when the board has no usable network (or setup was requested).
//   1. scan the QR code: the phone joins the board's WPA2 setup network (the QR carries the random password)
//   2. the phone opens the panel (captive portal, or the second QR code) and picks the real Wi-Fi
//   3. the board connects, shows where to find the panel, and returns to the menu by itself
#include <stdio.h>
#include <string.h>
#include "apps_internal.h"
#include "wifi_mgr.h"

#define QR_SIZE 190
#define AUTO_HOME_TICKS 40  // 500 ms ticks after connecting (20 s)

static lv_timer_t *s_timer;
static lv_obj_t *s_title, *s_qr, *s_hint, *s_creds, *s_foot;
static char s_qr_data[128];
static int s_ok_ticks;

static void set_qr(const char *data)
{
    if (strcmp(data, s_qr_data)) {  // re-encode only when the content changes
        strlcpy(s_qr_data, data, sizeof(s_qr_data));
        lv_qrcode_update(s_qr, s_qr_data, strlen(s_qr_data));
    }
}

static void set_text(lv_obj_t *l, const char *t)
{
    if (strcmp(lv_label_get_text(l), t)) lv_label_set_text(l, t);
}

static void refresh(lv_timer_t *t)
{
    wifi_status_t w;
    wifi_mgr_get_status(&w);
    char pw[16] = "", qr[128], hint[160], creds[96] = "", foot[96] = "";
    wifi_mgr_ap_password(pw);

    if (w.sta_connected) {
        snprintf(qr, sizeof(qr), "http://%s", w.ip);
        snprintf(hint, sizeof(hint), "Connected to %s\nPut your phone on that Wi-Fi,\nthen scan to open the panel", w.ssid);
        snprintf(foot, sizeof(foot), "http://%s  or  tracker.local", w.ip);
        set_text(s_title, "Connected");
        if (++s_ok_ticks > AUTO_HOME_TICKS) launcher_home();
    } else {
        s_ok_ticks = 0;
        set_text(s_title, "Wi-Fi setup");
        if (w.ap_clients > 0) snprintf(qr, sizeof(qr), "http://192.168.4.1/?setup=1");
        else snprintf(qr, sizeof(qr), "WIFI:T:WPA;S:%s;P:%s;;", WIFI_MGR_AP_SSID, pw);

        if (w.failed && w.target[0]) {
            snprintf(hint, sizeof(hint), "Could not join %s\nWrong password or out of range.\nTry again in the setup page", w.target);
        } else if (w.target[0]) {
            snprintf(hint, sizeof(hint), "Connecting to %s...", w.target);
        } else if (w.ap_clients > 0) {
            snprintf(hint, sizeof(hint), "2. Phone joined. The setup page opens\nby itself, or scan this code");
        } else {
            snprintf(hint, sizeof(hint), "1. Scan to join the setup network\nwith your phone camera");
        }
        if (w.ap_clients == 0) {
            snprintf(creds, sizeof(creds), "Network  %s\nPassword  %s", WIFI_MGR_AP_SSID, pw);
            snprintf(foot, sizeof(foot), "Swipe up twice to skip");
        } else {
            snprintf(foot, sizeof(foot), "Pick your Wi-Fi on the phone");
        }
    }
    set_qr(qr);
    set_text(s_hint, hint);
    set_text(s_creds, creds);
    set_text(s_foot, foot);
}

static lv_obj_t *mk_label(lv_obj_t *scr, const lv_font_t *f, uint32_t col, int y, int w)
{
    lv_obj_t *l = lv_label_create(scr);
    lv_obj_set_style_text_font(l, f, 0);
    lv_obj_set_style_text_color(l, lv_color_hex(col), 0);
    lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_width(l, w);
    lv_obj_align(l, LV_ALIGN_CENTER, 0, y);
    lv_label_set_text(l, "");
    return l;
}

static void setup_create(lv_obj_t *scr)
{
    s_qr_data[0] = 0;
    s_ok_ticks = 0;
    s_title = mk_label(scr, &lv_font_montserrat_20, 0xffffff, -208, 300);
    s_qr = app_make_qr(scr, QR_SIZE);
    lv_obj_align(s_qr, LV_ALIGN_CENTER, 0, -92);
    s_hint = mk_label(scr, &lv_font_montserrat_14, 0xe8eaed, 28, 330);
    s_creds = mk_label(scr, &lv_font_montserrat_20, 0x3ddc84, 100, 340);
    s_foot = mk_label(scr, &lv_font_montserrat_14, 0x8b929c, 178, 300);
    s_timer = lv_timer_create(refresh, 500, NULL);
    refresh(s_timer);
}

static void setup_destroy(void)
{
    if (s_timer) { lv_timer_delete(s_timer); s_timer = NULL; }
}

const app_t APP_SETUP = {.name = "Wi-Fi", .icon = LV_SYMBOL_WIFI, .color = 0x0a7cff, .create = setup_create,
                         .destroy = setup_destroy, .keep_awake = true, .hidden = true, .setup_screen = true};
