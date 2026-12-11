// Phosphor radar-scope theme: shared static styles and small helpers (see ui_theme.h).
#include "ui_theme.h"

#define BRACKET_W 2      // stroke of the corner brackets
#define BRACKET_MIN 6    // bracket arm length limits
#define BRACKET_MAX 14
#define KNOB_PAD 7       // slider knob grows this much beyond the track
#define BTN_BORDER 2
#define KEY_GAP 3
#define DISC_BORDER 2

static bool s_ready;
static lv_style_t s_panel, s_pressed, s_heading, s_disc, s_disc_pr;
static lv_style_t s_track, s_ind, s_knob;
static lv_style_t s_sw_main, s_sw_ind, s_sw_knob, s_sw_knob_on;
static lv_style_t s_btn, s_btn_pr, s_btn_primary, s_btn_primary_pr;
static lv_style_t s_ta, s_cursor;
static lv_style_t s_kb, s_key, s_key_pr, s_key_on;

static void style_square(lv_style_t *s)
{
    lv_style_set_radius(s, 0);
    lv_style_set_shadow_width(s, 0);
    lv_style_set_outline_width(s, 0);
}

static void init_panel_styles(void)
{
    lv_style_init(&s_panel);
    style_square(&s_panel);
    lv_style_set_bg_color(&s_panel, lv_color_hex(UI_COL_PANEL));
    lv_style_set_bg_opa(&s_panel, LV_OPA_COVER);
    lv_style_set_border_color(&s_panel, lv_color_hex(UI_COL_BORDER));
    lv_style_set_border_width(&s_panel, 1);
    lv_style_set_pad_all(&s_panel, 0);
    lv_style_init(&s_pressed);
    lv_style_set_bg_color(&s_pressed, lv_color_hex(UI_COL_BORDER));
    lv_style_init(&s_heading);
    lv_style_set_text_color(&s_heading, lv_color_hex(UI_COL_PHOSPHOR));
    lv_style_set_text_letter_space(&s_heading, UI_HEAD_SPACE);
    // round variant (launcher tiles): a scope ring instead of corner brackets, brighter while pressed
    lv_style_init(&s_disc);
    lv_style_set_radius(&s_disc, LV_RADIUS_CIRCLE);
    lv_style_set_border_color(&s_disc, lv_color_hex(UI_COL_DIM));
    lv_style_set_border_width(&s_disc, DISC_BORDER);
    lv_style_init(&s_disc_pr);
    lv_style_set_bg_color(&s_disc_pr, lv_color_hex(UI_COL_BORDER));
    lv_style_set_border_color(&s_disc_pr, lv_color_hex(UI_COL_PHOSPHOR));
}

static void init_slider_styles(void)
{
    lv_style_init(&s_track);
    style_square(&s_track);
    lv_style_set_bg_color(&s_track, lv_color_hex(UI_COL_BORDER));
    lv_style_set_bg_opa(&s_track, LV_OPA_COVER);
    lv_style_init(&s_ind);
    style_square(&s_ind);
    lv_style_set_bg_color(&s_ind, lv_color_hex(UI_COL_DIM));
    lv_style_set_bg_opa(&s_ind, LV_OPA_COVER);
    lv_style_init(&s_knob);
    style_square(&s_knob);
    lv_style_set_bg_color(&s_knob, lv_color_hex(UI_COL_PHOSPHOR));
    lv_style_set_bg_opa(&s_knob, LV_OPA_COVER);
    lv_style_set_pad_all(&s_knob, KNOB_PAD);

    lv_style_init(&s_sw_main);
    style_square(&s_sw_main);
    lv_style_set_bg_color(&s_sw_main, lv_color_hex(UI_COL_BG));
    lv_style_set_bg_opa(&s_sw_main, LV_OPA_COVER);
    lv_style_set_border_color(&s_sw_main, lv_color_hex(UI_COL_BORDER));
    lv_style_set_border_width(&s_sw_main, BTN_BORDER);
    lv_style_init(&s_sw_ind);
    style_square(&s_sw_ind);
    lv_style_set_bg_color(&s_sw_ind, lv_color_hex(UI_COL_BORDER));
    lv_style_set_bg_opa(&s_sw_ind, LV_OPA_COVER);
    lv_style_init(&s_sw_knob);
    style_square(&s_sw_knob);
    lv_style_set_bg_color(&s_sw_knob, lv_color_hex(UI_COL_MUTED));
    lv_style_init(&s_sw_knob_on);
    lv_style_set_bg_color(&s_sw_knob_on, lv_color_hex(UI_COL_PHOSPHOR));
}

static void init_button_styles(void)
{
    lv_style_init(&s_btn);
    style_square(&s_btn);
    lv_style_set_bg_color(&s_btn, lv_color_hex(UI_COL_BG));
    lv_style_set_bg_opa(&s_btn, LV_OPA_COVER);
    lv_style_set_border_color(&s_btn, lv_color_hex(UI_COL_DIM));
    lv_style_set_border_width(&s_btn, BTN_BORDER);
    lv_style_set_text_color(&s_btn, lv_color_hex(UI_COL_TEXT));
    lv_style_set_text_letter_space(&s_btn, UI_HEAD_SPACE);
    lv_style_init(&s_btn_pr);
    lv_style_set_bg_color(&s_btn_pr, lv_color_hex(UI_COL_BORDER));
    lv_style_init(&s_btn_primary);
    lv_style_set_bg_color(&s_btn_primary, lv_color_hex(UI_COL_PHOSPHOR));
    lv_style_set_border_color(&s_btn_primary, lv_color_hex(UI_COL_PHOSPHOR));
    lv_style_set_text_color(&s_btn_primary, lv_color_hex(UI_COL_BG));
    lv_style_init(&s_btn_primary_pr);
    lv_style_set_bg_color(&s_btn_primary_pr, lv_color_hex(UI_COL_DIM));
}

static void init_input_styles(void)
{
    lv_style_init(&s_ta);
    style_square(&s_ta);
    lv_style_set_bg_color(&s_ta, lv_color_hex(UI_COL_PANEL));
    lv_style_set_bg_opa(&s_ta, LV_OPA_COVER);
    lv_style_set_border_color(&s_ta, lv_color_hex(UI_COL_DIM));
    lv_style_set_border_width(&s_ta, BTN_BORDER);
    lv_style_set_text_color(&s_ta, lv_color_hex(UI_COL_TEXT));
    lv_style_init(&s_cursor);
    lv_style_set_border_color(&s_cursor, lv_color_hex(UI_COL_PHOSPHOR));

    lv_style_init(&s_kb);
    style_square(&s_kb);
    lv_style_set_bg_color(&s_kb, lv_color_hex(UI_COL_BG));
    lv_style_set_bg_opa(&s_kb, LV_OPA_COVER);
    lv_style_set_border_width(&s_kb, 0);
    lv_style_set_pad_all(&s_kb, 2);
    lv_style_set_pad_gap(&s_kb, KEY_GAP);
    lv_style_init(&s_key);
    style_square(&s_key);
    lv_style_set_bg_color(&s_key, lv_color_hex(UI_COL_PANEL));
    lv_style_set_bg_opa(&s_key, LV_OPA_COVER);
    lv_style_set_border_color(&s_key, lv_color_hex(UI_COL_BORDER));
    lv_style_set_border_width(&s_key, 1);
    lv_style_set_text_color(&s_key, lv_color_hex(UI_COL_TEXT));
    lv_style_init(&s_key_pr);
    lv_style_set_bg_color(&s_key_pr, lv_color_hex(UI_COL_BORDER));
    lv_style_init(&s_key_on);
    lv_style_set_bg_color(&s_key_on, lv_color_hex(UI_COL_BORDER));
    lv_style_set_text_color(&s_key_on, lv_color_hex(UI_COL_PHOSPHOR));
}

void ui_theme_init(void)
{
    if (s_ready) return;
    s_ready = true;
    init_panel_styles();
    init_slider_styles();
    init_button_styles();
    init_input_styles();
}

// ---------- helpers ----------
void ui_theme_root(lv_obj_t *o)
{
    lv_obj_set_style_text_font(o, UI_FONT_S, 0);
}

// Polish lowercase letters as UTF-8 byte pairs and their uppercase forms (same length, so the copy stays in place).
static const struct { uint8_t lo[2], up[2]; } k_pl_case[] = {
    { {0xC4, 0x85}, {0xC4, 0x84} },  // ą Ą
    { {0xC4, 0x87}, {0xC4, 0x86} },  // ć Ć
    { {0xC4, 0x99}, {0xC4, 0x98} },  // ę Ę
    { {0xC5, 0x82}, {0xC5, 0x81} },  // ł Ł
    { {0xC5, 0x84}, {0xC5, 0x83} },  // ń Ń
    { {0xC3, 0xB3}, {0xC3, 0x93} },  // ó Ó
    { {0xC5, 0x9B}, {0xC5, 0x9A} },  // ś Ś
    { {0xC5, 0xBA}, {0xC5, 0xB9} },  // ź Ź
    { {0xC5, 0xBC}, {0xC5, 0xBB} },  // ż Ż
};

// Uppercase form of the two-byte sequence at `s`, or NULL when it is not a Polish lowercase letter.
static const uint8_t *pl_upper(const uint8_t *s)
{
    for (size_t k = 0; k < sizeof(k_pl_case) / sizeof(k_pl_case[0]); k++)
        if (s[0] == k_pl_case[k].lo[0] && s[1] == k_pl_case[k].lo[1]) return k_pl_case[k].up;
    return NULL;
}

void ui_theme_upper(const char *src, char *dst, size_t n)
{
    size_t i = 0;
    while (src && src[i] && i + 1 < n) {
        const uint8_t *s = (const uint8_t *)src + i;
        const uint8_t *up = (s[0] >= 0xC3 && s[0] <= 0xC5 && s[1]) ? pl_upper(s) : NULL;
        if (up && i + 2 < n) {
            dst[i] = (char)up[0];
            dst[i + 1] = (char)up[1];
            i += 2;
            continue;
        }
        if (up) break;  // no room for the whole letter: do not leave half of it
        const char c = src[i];
        dst[i] = (c >= 'a' && c <= 'z') ? (char)(c - 'a' + 'A') : c;  // other UTF-8 bytes (symbols) stay untouched
        i++;
    }
    dst[i] = 0;
}

void ui_theme_set_upper(lv_obj_t *label, const char *text)
{
    char b[UI_TEXT_MAX + 1];
    ui_theme_upper(text, b, sizeof(b));
    lv_label_set_text(label, b);
}

void ui_theme_heading(lv_obj_t *label, const char *text, const lv_font_t *font)
{
    ui_theme_init();
    lv_obj_add_style(label, &s_heading, 0);
    lv_obj_set_style_text_font(label, font, 0);
    ui_theme_set_upper(label, text);
}

static void fill(lv_layer_t *layer, lv_color_t col, int32_t x1, int32_t y1, int32_t x2, int32_t y2)
{
    lv_draw_rect_dsc_t d;
    lv_draw_rect_dsc_init(&d);
    d.bg_color = col;
    d.bg_opa = LV_OPA_COVER;
    const lv_area_t a = {x1, y1, x2, y2};
    lv_draw_rect(layer, &d, &a);
}

static void brackets_draw_cb(lv_event_t *e)
{
    lv_obj_t *o = lv_event_get_current_target_obj(e);
    lv_layer_t *layer = lv_event_get_layer(e);
    lv_area_t a;
    lv_obj_get_coords(o, &a);
    const int32_t w = lv_area_get_width(&a), h = lv_area_get_height(&a);
    int32_t len = (w < h ? w : h) / 5;
    if (len < BRACKET_MIN) len = BRACKET_MIN;
    if (len > BRACKET_MAX) len = BRACKET_MAX;
    const lv_color_t col = lv_color_hex(lv_obj_has_state(o, LV_STATE_PRESSED) ? UI_COL_PHOSPHOR : UI_COL_DIM);
    const int32_t t = BRACKET_W - 1;
    fill(layer, col, a.x1, a.y1, a.x1 + len, a.y1 + t);        // top left
    fill(layer, col, a.x1, a.y1, a.x1 + t, a.y1 + len);
    fill(layer, col, a.x2 - len, a.y1, a.x2, a.y1 + t);        // top right
    fill(layer, col, a.x2 - t, a.y1, a.x2, a.y1 + len);
    fill(layer, col, a.x1, a.y2 - t, a.x1 + len, a.y2);        // bottom left
    fill(layer, col, a.x1, a.y2 - len, a.x1 + t, a.y2);
    fill(layer, col, a.x2 - len, a.y2 - t, a.x2, a.y2);        // bottom right
    fill(layer, col, a.x2 - t, a.y2 - len, a.x2, a.y2);
}

void ui_theme_brackets(lv_obj_t *o)
{
    lv_obj_add_event_cb(o, brackets_draw_cb, LV_EVENT_DRAW_MAIN_END, NULL);
}

void ui_theme_panel(lv_obj_t *o, bool pressable)
{
    ui_theme_init();
    lv_obj_add_style(o, &s_panel, 0);
    if (pressable) lv_obj_add_style(o, &s_pressed, LV_STATE_PRESSED);
    ui_theme_brackets(o);
}

void ui_theme_disc(lv_obj_t *o)
{
    ui_theme_init();
    lv_obj_add_style(o, &s_panel, 0);
    lv_obj_add_style(o, &s_disc, 0);
    lv_obj_add_style(o, &s_disc_pr, LV_STATE_PRESSED);
}

void ui_theme_slider(lv_obj_t *sl)
{
    ui_theme_init();
    lv_obj_add_style(sl, &s_track, LV_PART_MAIN);
    lv_obj_add_style(sl, &s_ind, LV_PART_INDICATOR);
    lv_obj_add_style(sl, &s_knob, LV_PART_KNOB);
}

void ui_theme_switch(lv_obj_t *sw)
{
    ui_theme_init();
    lv_obj_add_style(sw, &s_sw_main, LV_PART_MAIN);
    lv_obj_add_style(sw, &s_sw_ind, LV_PART_INDICATOR | LV_STATE_CHECKED);
    lv_obj_add_style(sw, &s_sw_knob, LV_PART_KNOB);
    lv_obj_add_style(sw, &s_sw_knob_on, LV_PART_KNOB | LV_STATE_CHECKED);
}

lv_obj_t *ui_theme_button(lv_obj_t *b, const char *caption, bool primary)
{
    ui_theme_init();
    lv_obj_add_style(b, &s_btn, 0);
    lv_obj_add_style(b, &s_btn_pr, LV_STATE_PRESSED);
    if (primary) {
        lv_obj_add_style(b, &s_btn_primary, 0);
        lv_obj_add_style(b, &s_btn_primary_pr, LV_STATE_PRESSED);
    }
    lv_obj_t *l = lv_label_create(b);
    lv_obj_set_style_text_font(l, UI_FONT_S, 0);
    ui_theme_set_upper(l, caption);
    lv_obj_center(l);
    return l;
}

void ui_theme_textarea(lv_obj_t *ta)
{
    ui_theme_init();
    lv_obj_add_style(ta, &s_ta, 0);
    lv_obj_add_style(ta, &s_cursor, LV_PART_CURSOR);
}

void ui_theme_keyboard(lv_obj_t *kb)
{
    ui_theme_init();
    lv_obj_add_style(kb, &s_kb, 0);
    lv_obj_add_style(kb, &s_key, LV_PART_ITEMS);
    lv_obj_add_style(kb, &s_key_pr, LV_PART_ITEMS | LV_STATE_PRESSED);
    lv_obj_add_style(kb, &s_key_on, LV_PART_ITEMS | LV_STATE_CHECKED);
}
