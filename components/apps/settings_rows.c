// Settings row widgets: every row is a child of the page list; widgets outside the list are tracked as page extras.
// Look: square bracketed panels of the phosphor theme (ui_theme.h).
#include <stdio.h>
#include "settings_internal.h"

#define ROW_H 54
#define SLIDER_ROW_H 78
#define ROW_PAD_X 16
#define LABEL_W_VALUE 170   // label width when the row also shows a value
#define VALUE_W 100
#define SWITCH_LABEL_W 190
#define SLIDER_H 18
#define SLIDER_HIT 14       // extra touch margin around sliders and switches
#define SWITCH_W 52
#define SWITCH_H 28
#define BUTTON_W 124
#define BUTTON_H 44
#define FIT_RING_W 2

static void row_click(lv_event_t *e)
{
    set_do_action((int)(intptr_t)lv_event_get_user_data(e));
}

lv_obj_t *set_label(lv_obj_t *parent, const char *t, uint32_t col, const lv_font_t *f)
{
    lv_obj_t *l = lv_label_create(parent);
    lv_label_set_text(l, t);
    lv_obj_set_style_text_color(l, lv_color_hex(col), 0);
    lv_obj_set_style_text_font(l, f, 0);
    return l;
}

static lv_obj_t *row_panel(int h, bool pressable)
{
    lv_obj_t *r = lv_obj_create(g_set.list);
    lv_obj_set_size(r, SET_ROW_W, h);
    lv_obj_set_scrollable(r, false);
    ui_theme_panel(r, pressable);
    return r;
}

lv_obj_t *row_base(int h) { return row_panel(h, false); }

// clickable row: label on the left, value (phosphor) on the right
lv_obj_t *row_text(const char *label, const char *value, int id)
{
    lv_obj_t *r = row_panel(ROW_H, true);
    lv_obj_add_event_cb(r, row_click, LV_EVENT_CLICKED, (void *)(intptr_t)id);
    bool has_v = value && value[0];
    lv_obj_t *l = set_label(r, label, UI_COL_TEXT, UI_FONT_S);
    lv_label_set_long_mode(l, LV_LABEL_LONG_DOT);
    lv_obj_set_width(l, has_v ? LABEL_W_VALUE : SET_ROW_W - 2 * ROW_PAD_X);
    lv_obj_align(l, LV_ALIGN_LEFT_MID, ROW_PAD_X, 0);
    if (has_v) {
        lv_obj_t *v = set_label(r, value, UI_COL_PHOSPHOR, UI_FONT_S);
        lv_label_set_long_mode(v, LV_LABEL_LONG_DOT);
        lv_obj_set_width(v, VALUE_W);
        lv_obj_set_style_text_align(v, LV_TEXT_ALIGN_RIGHT, 0);
        lv_obj_align(v, LV_ALIGN_RIGHT_MID, -ROW_PAD_X, 0);
    }
    return r;
}

lv_obj_t *row_info(const char *text, uint32_t col)
{
    lv_obj_t *l = set_label(g_set.list, text, col, UI_FONT_S);
    lv_label_set_long_mode(l, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(l, SET_ROW_W - 10);
    lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, 0);
    return l;
}

void row_heading(const char *text)
{
    char b[UI_TEXT_MAX + 1];
    snprintf(b, sizeof(b), "> %s", text);  // the "> " prompt of the web panel's section headings
    lv_obj_t *l = lv_label_create(g_set.list);
    ui_theme_heading(l, b, UI_FONT_S);
    lv_obj_set_width(l, SET_ROW_W);
    lv_obj_set_style_pad_top(l, 8, 0);
}

void row_back(void)
{
    char b[32];
    snprintf(b, sizeof(b), LV_SYMBOL_LEFT "  %s", TR("Back", "Wstecz"));
    row_text(b, "", A_BACK);
}

void row_slider(const char *label, int id, int mn, int mx, int val)
{
    lv_obj_t *r = row_base(SLIDER_ROW_H);
    lv_obj_t *l = set_label(r, label, UI_COL_TEXT, UI_FONT_S);
    lv_obj_align(l, LV_ALIGN_TOP_LEFT, ROW_PAD_X, 10);
    lv_obj_t *vl = set_label(r, "", UI_COL_PHOSPHOR, UI_FONT_S);
    lv_obj_align(vl, LV_ALIGN_TOP_RIGHT, -ROW_PAD_X, 10);
    lv_obj_t *sl = lv_slider_create(r);
    lv_obj_set_size(sl, SET_ROW_W - 44, SLIDER_H);
    lv_obj_align(sl, LV_ALIGN_BOTTOM_MID, 0, -14);
    lv_slider_set_range(sl, mn, mx);
    lv_slider_set_value(sl, val, LV_ANIM_OFF);
    ui_theme_slider(sl);
    lv_obj_set_ext_click_area(sl, SLIDER_HIT);
    lv_obj_set_user_data(sl, vl);
    lv_obj_add_event_cb(sl, set_slider_cb, LV_EVENT_VALUE_CHANGED, (void *)(intptr_t)id);
    lv_obj_add_event_cb(sl, set_slider_cb, LV_EVENT_RELEASED, (void *)(intptr_t)id);
    lv_obj_send_event(sl, LV_EVENT_VALUE_CHANGED, NULL);  // fills the value label (the preview is harmless: same value)
}

void row_switch(const char *label, int id, bool on)
{
    lv_obj_t *r = row_base(ROW_H);
    lv_obj_t *l = set_label(r, label, UI_COL_TEXT, UI_FONT_S);
    lv_label_set_long_mode(l, LV_LABEL_LONG_DOT);
    lv_obj_set_width(l, SWITCH_LABEL_W);
    lv_obj_align(l, LV_ALIGN_LEFT_MID, ROW_PAD_X, 0);
    lv_obj_t *sw = lv_switch_create(r);
    lv_obj_set_size(sw, SWITCH_W, SWITCH_H);
    lv_obj_align(sw, LV_ALIGN_RIGHT_MID, -ROW_PAD_X, 0);
    ui_theme_switch(sw);
    lv_obj_set_ext_click_area(sw, SLIDER_HIT);
    if (on) lv_obj_add_state(sw, LV_STATE_CHECKED);
    lv_obj_add_event_cb(sw, set_switch_cb, LV_EVENT_VALUE_CHANGED, (void *)(intptr_t)id);
}

// ---------- widgets outside the list ----------
void set_extra_add(lv_obj_t *o)
{
    if (g_set.n_extra < SET_EXTRA_MAX) g_set.extra[g_set.n_extra++] = o;
}

void set_extra_clear(void)
{
    for (int i = 0; i < g_set.n_extra; i++) if (g_set.extra[i]) lv_obj_delete(g_set.extra[i]);
    g_set.n_extra = 0;
    g_set.ta = NULL;
}

lv_obj_t *set_button(const char *t, int x, int y, lv_event_cb_t cb, bool primary)
{
    lv_obj_t *b = lv_button_create(g_set.scr);
    lv_obj_set_size(b, BUTTON_W, BUTTON_H);
    lv_obj_align(b, LV_ALIGN_CENTER, x, y);
    ui_theme_button(b, t, primary);
    lv_obj_add_event_cb(b, cb, LV_EVENT_CLICKED, NULL);
    set_extra_add(b);
    return b;
}

// ---------- screen-fit preview ring ----------
// radar edge ring preview: radius 233 - inset, so the user can raise the margin until the whole ring is visible on the glass
static lv_obj_t *s_fit_ring;
static int s_fit_inset, s_fit_dx, s_fit_dy;  // values being edited on the screen-fit page

static void fit_preview_apply(void)
{
    const int r = UI_RADIUS - s_fit_inset;
    if (!s_fit_ring) {
        s_fit_ring = lv_obj_create(lv_layer_top());
        lv_obj_set_clickable(s_fit_ring, false);
        lv_obj_set_scrollable(s_fit_ring, false);
        lv_obj_set_style_bg_opa(s_fit_ring, LV_OPA_TRANSP, 0);
        lv_obj_set_style_radius(s_fit_ring, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_border_width(s_fit_ring, FIT_RING_W, 0);
        lv_obj_set_style_border_color(s_fit_ring, lv_color_hex(UI_COL_AMBER), 0);
        lv_obj_set_style_pad_all(s_fit_ring, 0, 0);
    }
    lv_obj_set_size(s_fit_ring, 2 * r, 2 * r);
    lv_obj_align(s_fit_ring, LV_ALIGN_CENTER, s_fit_dx, s_fit_dy);
}

void fit_preview_begin(int inset, int dx, int dy)
{
    s_fit_inset = inset;
    s_fit_dx = dx;
    s_fit_dy = dy;
    fit_preview_apply();
}

void fit_preview_inset(int inset)
{
    s_fit_inset = inset;
    fit_preview_apply();
}

void fit_preview_dx(int dx)
{
    s_fit_dx = dx;
    fit_preview_apply();
}

void fit_preview_dy(int dy)
{
    s_fit_dy = dy;
    fit_preview_apply();
}

void fit_preview_end(void)
{
    if (s_fit_ring) { lv_obj_delete(s_fit_ring); s_fit_ring = NULL; }
}
