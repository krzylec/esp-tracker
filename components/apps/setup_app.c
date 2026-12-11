// Wi-Fi setup screen. The launcher opens it by itself when the board has no usable network (or setup was requested).
//   1. join: QR code with the WPA2 setup network and its random password
//   2. page: once a phone has joined (AP station count > 0) the QR switches to the setup page and a bar pulses;
//      a failed connection (wrong password) lands here again
//   3. connecting -> connected: shows where to find the panel, then returns to the menu by itself
#include <stdio.h>
#include <string.h>
#include "apps_internal.h"
#include "wifi_mgr.h"

#define QR_SIZE 190
#define AUTO_HOME_TICKS 40  // 500 ms ticks after connecting (20 s)
#define PULSE_MS 1400
#define PULSE_MIN_OPA 70

typedef enum { PH_JOIN_AP, PH_OPEN_PAGE, PH_CONNECTING, PH_DONE } phase_t;

static lv_timer_t *s_timer;
static lv_obj_t *s_title, *s_qr, *s_hint, *s_creds, *s_foot, *s_pulse;
static char s_qr_data[128];
static int s_ok_ticks;
static bool s_pulsing;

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

static void pulse_exec(void *obj, int32_t v) { lv_obj_set_style_bg_opa(obj, (lv_opa_t)v, 0); }

// One slow opacity animation of a small bar: nothing else is redrawn.
static void set_pulse(bool on)
{
    if (on == s_pulsing) return;
    s_pulsing = on;
    if (on) {
        lv_anim_t a;
        lv_anim_init(&a);
        lv_anim_set_var(&a, s_pulse);
        lv_anim_set_exec_cb(&a, pulse_exec);
        lv_anim_set_values(&a, PULSE_MIN_OPA, LV_OPA_COVER);
        lv_anim_set_duration(&a, PULSE_MS);
        lv_anim_set_reverse_duration(&a, PULSE_MS);
        lv_anim_set_repeat_count(&a, LV_ANIM_REPEAT_INFINITE);
        lv_anim_set_path_cb(&a, lv_anim_path_ease_in_out);
        lv_anim_start(&a);
    } else {
        lv_anim_delete(s_pulse, pulse_exec);
        lv_obj_set_style_bg_opa(s_pulse, LV_OPA_TRANSP, 0);
    }
}

static phase_t phase_of(const wifi_status_t *w)
{
    if (w->sta_connected) return PH_DONE;
    if (w->target[0] && !w->failed) return PH_CONNECTING;  // a failed attempt falls back to the page step
    return w->ap_clients > 0 ? PH_OPEN_PAGE : PH_JOIN_AP;
}

static void refresh(lv_timer_t *t)
{
    wifi_status_t w;
    wifi_mgr_get_status(&w);
    phase_t ph = phase_of(&w);
    char pw[16] = "", qr[128] = "", hint[160] = "", creds[96] = "", foot[96] = "";
    const char *title = "";

    s_ok_ticks = (ph == PH_DONE) ? s_ok_ticks + 1 : 0;
    switch (ph) {
    case PH_JOIN_AP:
        wifi_mgr_ap_password(pw);
        title = TR("Step 1: join the setup Wi-Fi", "Krok 1: połącz z Wi-Fi urządzenia");
        snprintf(qr, sizeof(qr), "WIFI:T:WPA;S:%s;P:%s;;", WIFI_MGR_AP_SSID, pw);
        snprintf(hint, sizeof(hint), TR("Scan with your phone camera\nto connect to %s", "Zeskanuj aparatem telefonu,\naby połączyć z %s"), WIFI_MGR_AP_SSID);
        snprintf(creds, sizeof(creds), TR("Network  %s\nPassword  %s", "Sieć  %s\nHasło  %s"), WIFI_MGR_AP_SSID, pw);
        snprintf(foot, sizeof(foot), "%s", TR("Swipe up twice to skip", "Pomiń: przesuń w górę 2 razy"));
        break;
    case PH_OPEN_PAGE:
        title = TR("Step 2: open the setup page", "Krok 2: otwórz stronę konfiguracji");
        snprintf(qr, sizeof(qr), "http://192.168.4.1/?setup=1");
        if (w.failed && w.target[0])
            snprintf(hint, sizeof(hint), TR("Could not join %s\nWrong password or out of range.\nScan again and retry", "Nie udało się połączyć z %s\nZłe hasło lub brak zasięgu.\nZeskanuj i spróbuj ponownie"), w.target);
        else
            snprintf(hint, sizeof(hint), "%s", TR("Scan to open the page, then\npick your Wi-Fi and its password", "Zeskanuj, by otworzyć stronę,\npotem wybierz swoją sieć Wi-Fi i wpisz hasło"));
        snprintf(foot, sizeof(foot), "http://192.168.4.1  %s  tracker.local", TR("or", "lub"));
        break;
    case PH_CONNECTING:
        title = TR("Connecting...", "Łączenie...");
        snprintf(qr, sizeof(qr), "http://192.168.4.1/?setup=1");
        snprintf(hint, sizeof(hint), TR("Joining %s...", "Łączenie z %s..."), w.target);
        break;
    case PH_DONE:
        title = TR("Connected", "Połączono");
        snprintf(qr, sizeof(qr), "http://%s", w.ip);
        snprintf(hint, sizeof(hint), TR("Connected to %s\nPut your phone on that Wi-Fi,\nthen scan to open the panel", "Połączono z %s\nPołącz telefon z tą siecią Wi-Fi,\npotem zeskanuj, by otworzyć panel"), w.ssid);
        snprintf(foot, sizeof(foot), "http://%s  %s  tracker.local", w.ip, TR("or", "lub"));
        if (s_ok_ticks > AUTO_HOME_TICKS) launcher_home();
        break;
    }
    set_pulse(ph == PH_OPEN_PAGE);
    set_text(s_title, title);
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
    s_pulsing = false;
    s_title = mk_label(scr, UI_FONT_M, 0xffffff, -208, 340);
    s_pulse = lv_obj_create(scr);  // accent bar under the title, pulsed during step 2
    lv_obj_remove_style_all(s_pulse);
    lv_obj_set_size(s_pulse, 120, 5);
    lv_obj_set_style_radius(s_pulse, 3, 0);
    lv_obj_set_style_bg_color(s_pulse, lv_color_hex(0x3ddc84), 0);
    lv_obj_set_style_bg_opa(s_pulse, LV_OPA_TRANSP, 0);
    lv_obj_align(s_pulse, LV_ALIGN_CENTER, 0, -186);
    s_qr = app_make_qr(scr, QR_SIZE);
    lv_obj_align(s_qr, LV_ALIGN_CENTER, 0, -92);
    s_hint = mk_label(scr, UI_FONT_S, 0xe8eaed, 28, 330);
    s_creds = mk_label(scr, UI_FONT_M, 0x3ddc84, 100, 340);
    s_foot = mk_label(scr, UI_FONT_S, 0x8b929c, 178, 300);
    s_timer = lv_timer_create(refresh, 500, NULL);
    refresh(s_timer);
}

static void setup_destroy(void)
{
    if (s_timer) { lv_timer_delete(s_timer); s_timer = NULL; }
    if (s_pulse) lv_anim_delete(s_pulse, pulse_exec);
    s_pulse = NULL;
    s_pulsing = false;
}

const app_t APP_SETUP = {.name = "Wi-Fi", .name_pl = "Wi-Fi", .icon = LV_SYMBOL_WIFI, .color = 0x0a7cff, .create = setup_create,
                         .destroy = setup_destroy, .keep_awake = true, .hidden = true, .setup_screen = true};
