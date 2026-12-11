// Calculator: four basic operations, button grid fitted inside the round screen.
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <math.h>
#include "apps_internal.h"

static lv_obj_t *s_disp;
static char s_in[24] = "0";   // number being typed
static double s_acc;
static char s_op;            // pending operation or 0
static bool s_fresh = true;  // next digit starts a new number
static bool s_err;

static const char *MAP[] = {"C", "+/-", "%", "/", "\n",
                            "7", "8", "9", "*", "\n",
                            "4", "5", "6", "-", "\n",
                            "1", "2", "3", "+", "\n",
                            "0", ".", "<", "=", ""};

static void show(void)
{
    lv_label_set_text(s_disp, s_err ? TR("Error", "Błąd") : s_in);
}

static void set_num(double v)
{
    if (!isfinite(v)) { s_err = true; return; }
    snprintf(s_in, sizeof(s_in), "%.10g", v);
}

static bool apply(void)
{
    double b = atof(s_in);
    switch (s_op) {
    case '+': s_acc += b; break;
    case '-': s_acc -= b; break;
    case '*': s_acc *= b; break;
    case '/': if (b == 0) { s_err = true; return false; } s_acc /= b; break;
    default: s_acc = b; break;
    }
    return true;
}

static void press(const char *k)
{
    if (s_err && strcmp(k, "C")) return;
    if (!strcmp(k, "C")) {
        strcpy(s_in, "0"); s_acc = 0; s_op = 0; s_fresh = true; s_err = false;
    } else if ((k[0] >= '0' && k[0] <= '9') || k[0] == '.') {
        if (s_fresh) { strcpy(s_in, k[0] == '.' ? "0" : ""); s_fresh = false; }
        if (k[0] == '.' && strchr(s_in, '.')) return;
        size_t n = strlen(s_in);
        if (n < 12) {
            if (!strcmp(s_in, "0") && k[0] != '.') n = 0;
            s_in[n] = k[0];
            s_in[n + 1] = 0;
        }
    } else if (!strcmp(k, "<")) {
        size_t n = strlen(s_in);
        if (s_fresh || n <= 1 || (n == 2 && s_in[0] == '-')) strcpy(s_in, "0");
        else s_in[n - 1] = 0;
    } else if (!strcmp(k, "+/-")) {
        if (s_in[0] == '-') memmove(s_in, s_in + 1, strlen(s_in));
        else if (strcmp(s_in, "0")) { memmove(s_in + 1, s_in, strlen(s_in) + 1); s_in[0] = '-'; }
    } else if (!strcmp(k, "%")) {
        set_num(atof(s_in) / 100.0);
        s_fresh = true;
    } else if (!strcmp(k, "=")) {
        if (s_op && apply()) { set_num(s_acc); }
        s_op = 0; s_fresh = true;
    } else {  // + - * /
        if (s_op && !s_fresh) { if (apply()) set_num(s_acc); }
        else s_acc = atof(s_in);
        if (!s_err) { s_op = k[0]; s_fresh = true; }
    }
    show();
}

static void btn_cb(lv_event_t *e)
{
    lv_obj_t *m = lv_event_get_target_obj(e);
    uint32_t id = lv_buttonmatrix_get_selected_button(m);
    if (id == LV_BUTTONMATRIX_BUTTON_NONE) return;
    press(lv_buttonmatrix_get_button_text(m, id));
}

static void calc_create(lv_obj_t *scr)
{
    strcpy(s_in, "0"); s_acc = 0; s_op = 0; s_fresh = true; s_err = false;

    s_disp = lv_label_create(scr);
    lv_obj_set_width(s_disp, 240);
    lv_obj_set_style_text_align(s_disp, LV_TEXT_ALIGN_RIGHT, 0);
    lv_obj_set_style_text_color(s_disp, lv_color_white(), 0);
    lv_obj_set_style_text_font(s_disp, UI_FONT_L, 0);
    lv_label_set_long_mode(s_disp, LV_LABEL_LONG_CLIP);
    lv_obj_align(s_disp, LV_ALIGN_CENTER, 0, -172);
    show();

    lv_obj_t *m = lv_buttonmatrix_create(scr);
    lv_buttonmatrix_set_map(m, MAP);
    lv_obj_set_size(m, 300, 260);
    lv_obj_align(m, LV_ALIGN_CENTER, 0, -8);
    lv_obj_set_style_bg_opa(m, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(m, 0, 0);
    lv_obj_set_style_pad_all(m, 0, 0);
    lv_obj_set_style_pad_gap(m, 6, 0);
    lv_obj_set_style_bg_color(m, lv_color_hex(0x1c2128), LV_PART_ITEMS);
    lv_obj_set_style_text_color(m, lv_color_white(), LV_PART_ITEMS);
    lv_obj_set_style_text_font(m, UI_FONT_M, LV_PART_ITEMS);
    lv_obj_set_style_radius(m, 14, LV_PART_ITEMS);
    lv_obj_set_style_shadow_width(m, 0, LV_PART_ITEMS);
    lv_obj_set_style_bg_color(m, lv_color_hex(0x0a5fb4), LV_PART_ITEMS | LV_STATE_PRESSED);
    lv_obj_add_event_cb(m, btn_cb, LV_EVENT_VALUE_CHANGED, NULL);
}

const app_t APP_CALC = {.name = "Calc", .name_pl = "Kalkulator", .icon = LV_SYMBOL_KEYBOARD, .color = 0xc2410c, .create = calc_create,
                      .draw_icon = launcher_icon_calc};
