// Detail card of the selected aircraft. An opaque dark panel with a thin border (readable over any map), inside the round glass:
// its bottom edge is at 152 px below the center, where the chord is 353 px wide, the card 290 px.
#include <stdio.h>
#include <string.h>
#include "flights_card.h"
#include "ui_theme.h"

#define CARD_W 290
#define CARD_H 116
#define CARD_Y 94      // center offset from the screen center
#define CARD_PAD 6
#define CARD_RADIUS 14
#define ROW_CALL_Y 0
#define ROW_ROUTE_Y 24
#define ROW_NAMES_Y 48
#define ROW_DATA_Y 68
#define ROW_POS_Y 86
#define COL_CALLSIGN 0xffffff
#define ROUTE_BIG_CHARS 18   // both cities together up to this many characters: the 20 pt font fits the 276 px row
#define ROUTE_SMALL_CLIP 16  // else the 14 pt font, each city clipped to this many characters

enum { ROW_CALL, ROW_ROUTE, ROW_NAMES, ROW_DATA, ROW_POS, ROW_N };

typedef struct {
    const lv_font_t *font;
    uint32_t color;
    int y;
} row_t;

static const row_t ROWS[ROW_N] = {
    [ROW_CALL] = {UI_FONT_M, COL_CALLSIGN, ROW_CALL_Y},
    [ROW_ROUTE] = {UI_FONT_M, UI_COL_PHOSPHOR, ROW_ROUTE_Y},
    [ROW_NAMES] = {UI_FONT_S, UI_COL_TEXT, ROW_NAMES_Y},
    [ROW_DATA] = {UI_FONT_S, UI_COL_TEXT, ROW_DATA_Y},
    [ROW_POS] = {UI_FONT_S, UI_COL_MUTED, ROW_POS_Y},
};

static lv_obj_t *s_card;
static lv_obj_t *s_row[ROW_N];
static uint8_t s_route_state = 0xFF;  // state the route row is colored for (0xFF = not set yet)
static const lv_font_t *s_route_font; // font the route row has now

void flights_card_create(lv_obj_t *scr)
{
    s_route_state = 0xFF;
    s_route_font = ROWS[ROW_ROUTE].font;
    s_card = lv_obj_create(scr);
    lv_obj_set_size(s_card, CARD_W, CARD_H);
    lv_obj_align(s_card, LV_ALIGN_CENTER, 0, CARD_Y);
    lv_obj_set_style_bg_color(s_card, lv_color_hex(UI_COL_PANEL), 0);
    lv_obj_set_style_bg_opa(s_card, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(s_card, lv_color_hex(UI_COL_DIM), 0);
    lv_obj_set_style_border_width(s_card, 1, 0);
    lv_obj_set_style_radius(s_card, CARD_RADIUS, 0);
    lv_obj_set_style_pad_all(s_card, CARD_PAD, 0);
    lv_obj_remove_flag(s_card, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_remove_flag(s_card, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(s_card, LV_OBJ_FLAG_HIDDEN);
    const int w = CARD_W - 2 * CARD_PAD - 2;  // content width: the long names are clipped with "..." instead of wrapping
    for (int i = 0; i < ROW_N; i++) {
        s_row[i] = lv_label_create(s_card);
        lv_obj_set_style_text_font(s_row[i], ROWS[i].font, 0);
        lv_obj_set_style_text_color(s_row[i], lv_color_hex(ROWS[i].color), 0);
        lv_obj_set_style_text_align(s_row[i], LV_TEXT_ALIGN_CENTER, 0);
        lv_label_set_long_mode(s_row[i], LV_LABEL_LONG_DOT);
        lv_obj_set_width(s_row[i], w);
        lv_obj_align(s_row[i], LV_ALIGN_TOP_MID, 0, ROWS[i].y);
    }
}

bool flights_card_visible(void) { return s_card && !lv_obj_has_flag(s_card, LV_OBJ_FLAG_HIDDEN); }

static void set_text(int row, const char *t)  // only touch the label when the text changed (spares allocations)
{
    if (strcmp(lv_label_get_text(s_row[row]), t)) lv_label_set_text(s_row[row], t);
}

// A city (the code when there is none) clipped to max characters, a cut name ends with '.'
static void city_label(char *dst, size_t n, const char *city, const char *code, size_t max)
{
    const char *s = city[0] ? city : code;
    const size_t len = strlen(s);
    if (len <= max) { strlcpy(dst, s, n); return; }
    snprintf(dst, n, "%.*s.", (int)max - 1, s);
}

// Route rows: cities (large when short, else small and clipped so the destination is never cut off) and the codes below,
// "ROUTE ..." while loading, "route n/a" otherwise.
static void update_route(const aircraft_t *a)
{
    flight_route_t r;
    if (strcmp(a->callsign, a->hex)) flights_route_get(a->callsign, &r);  // a callsign equal to the hex id is a placeholder: no flight
    else memset(&r, 0, sizeof(r));
    char b[64];
    const lv_font_t *font = UI_FONT_M;
    if (r.state == FLIGHT_ROUTE_OK) {
        const size_t fl = strlen(r.from_name[0] ? r.from_name : r.from_code), tl = strlen(r.to_name[0] ? r.to_name : r.to_code);
        const bool big = fl + tl <= ROUTE_BIG_CHARS;
        font = big ? UI_FONT_M : UI_FONT_S;
        const size_t max = big ? ROUTE_BIG_CHARS : ROUTE_SMALL_CLIP;
        char from[sizeof(r.from_name)], to[sizeof(r.to_name)];
        city_label(from, sizeof(from), r.from_name, r.from_code, max);
        city_label(to, sizeof(to), r.to_name, r.to_code, max);
        snprintf(b, sizeof(b), "%s  " LV_SYMBOL_RIGHT "  %s", from, to);
        set_text(ROW_ROUTE, b);
        snprintf(b, sizeof(b), "%s  %s", r.from_code, r.to_code);
        set_text(ROW_NAMES, b);
    } else {
        set_text(ROW_ROUTE, r.state == FLIGHT_ROUTE_LOADING ? "ROUTE ..." : "route n/a");
        set_text(ROW_NAMES, "");
    }
    if (font != s_route_font) {
        s_route_font = font;
        lv_obj_set_style_text_font(s_row[ROW_ROUTE], font, 0);
    }
    if (r.state != s_route_state) {
        s_route_state = r.state;
        lv_obj_set_style_text_color(s_row[ROW_ROUTE], lv_color_hex(r.state == FLIGHT_ROUTE_OK ? UI_COL_PHOSPHOR : UI_COL_MUTED), 0);
    }
}

void flights_card_update(const aircraft_t *a, const flight_cfg_t *cfg)
{
    if (!s_card) return;
    if (!a) { lv_obj_add_flag(s_card, LV_OBJ_FLAG_HIDDEN); return; }
    char alt[16], spd[16], dist[16], b[80];
    flights_fmt_alt(cfg, a, alt, sizeof(alt));
    flights_fmt_speed(cfg, a->gs_kn, spd, sizeof(spd));
    flights_fmt_dist(cfg, a->dist_nm, dist, sizeof(dist));
    snprintf(b, sizeof(b), "%s  %s", a->callsign, a->type[0] ? a->type : "?");
    set_text(ROW_CALL, b);
    update_route(a);
    const char *vs = a->vs_fpm > 300 ? " " LV_SYMBOL_UP : a->vs_fpm < -300 ? " " LV_SYMBOL_DOWN : "";
    snprintf(b, sizeof(b), "%s%s  %s  trk %03.0f", alt, vs, spd, a->track);
    set_text(ROW_DATA, b);
    snprintf(b, sizeof(b), "%s  brg %03.0f  %s", dist, a->brg, a->reg);
    set_text(ROW_POS, b);
    lv_obj_remove_flag(s_card, LV_OBJ_FLAG_HIDDEN);
}
