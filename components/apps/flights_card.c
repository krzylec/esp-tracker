// Detail card of the selected aircraft. An opaque dark panel with a thin border (readable over any map), inside the round glass.
// Geometry (screen 466 px, radius 233): the card hangs from CARD_TOP px below the center; its height follows the visible rows, at most
// CARD_H_MAX. Worst case the bottom edge is at 32 + 136 = 168 px below the center, where the chord is 323 px wide; the card is 300 px
// and its corners are rounded, so it stays inside the circle. Rows without data are hidden and the rest moves up.
#include <stdio.h>
#include <string.h>
#include "flights_card.h"
#include "i18n.h"
#include "ui_theme.h"

#define CARD_W 300
#define CARD_H_MAX 136
#define CARD_TOP 32    // top edge, px below the screen center
#define CARD_PAD 6
#define CARD_BORDER 1
#define CARD_RADIUS 14
#define ROW_GAP 1
#define COL_CALLSIGN 0xffffff
#define COL_EMERGENCY "ff4040"  // recolor tag of the squawk of an emergency
#define COL_MILITARY "ffb000"
#define ROUTE_BIG_CHARS 20   // both cities together up to this many characters: the 20 pt font fits the row
#define ROUTE_SMALL_CLIP 17  // else the 14 pt font, each city clipped to this many characters
#define VS_SHOW_MIN_FPM 100  // a smaller vertical speed is level flight: no arrow
#define TXT_N 96

enum { ROW_CALL, ROW_TYPE, ROW_ROUTE, ROW_INFO, ROW_DATA, ROW_POS, ROW_N };

typedef struct {
    const aircraft_t *a;
    const flight_cfg_t *cfg;
    flight_route_t route;
    flight_detail_t detail;
    bool has_detail;
} ctx_t;

typedef struct {
    const lv_font_t *font;
    uint32_t color;
    bool recolor;                                // the text carries #rrggbb ...# tags
    void (*fill)(const ctx_t *, char *, size_t);  // writes the text; "" hides the row
} row_t;

static void fill_call(const ctx_t *c, char *b, size_t n);
static void fill_type(const ctx_t *c, char *b, size_t n);
static void fill_route(const ctx_t *c, char *b, size_t n);
static void fill_info(const ctx_t *c, char *b, size_t n);
static void fill_data(const ctx_t *c, char *b, size_t n);
static void fill_pos(const ctx_t *c, char *b, size_t n);

static const row_t ROWS[ROW_N] = {
    [ROW_CALL] = {UI_FONT_M, COL_CALLSIGN, false, fill_call},
    [ROW_TYPE] = {UI_FONT_S, UI_COL_MUTED, false, fill_type},
    [ROW_ROUTE] = {UI_FONT_M, UI_COL_PHOSPHOR, false, fill_route},
    [ROW_INFO] = {UI_FONT_S, UI_COL_TEXT, false, fill_info},
    [ROW_DATA] = {UI_FONT_S, UI_COL_TEXT, false, fill_data},
    [ROW_POS] = {UI_FONT_S, UI_COL_MUTED, true, fill_pos},
};

static lv_obj_t *s_card;
static lv_obj_t *s_row[ROW_N];
static int s_row_y[ROW_N];            // y the rows have now (-1 = hidden)
static int s_card_h;                  // height the card has now
static uint8_t s_route_state = 0xFF;  // state the route row is colored for (0xFF = not set yet)
static const lv_font_t *s_route_font; // font the route row has now

void flights_card_create(lv_obj_t *scr)
{
    s_route_state = 0xFF;
    s_route_font = ROWS[ROW_ROUTE].font;
    s_card_h = 0;
    s_card = lv_obj_create(scr);
    lv_obj_set_size(s_card, CARD_W, CARD_H_MAX);
    lv_obj_set_style_bg_color(s_card, lv_color_hex(UI_COL_PANEL), 0);
    lv_obj_set_style_bg_opa(s_card, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(s_card, lv_color_hex(UI_COL_DIM), 0);
    lv_obj_set_style_border_width(s_card, CARD_BORDER, 0);
    lv_obj_set_style_radius(s_card, CARD_RADIUS, 0);
    lv_obj_set_style_pad_all(s_card, CARD_PAD, 0);
    lv_obj_remove_flag(s_card, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_remove_flag(s_card, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(s_card, LV_OBJ_FLAG_HIDDEN);
    const int w = CARD_W - 2 * CARD_PAD - 2 * CARD_BORDER;  // content width: the long names are clipped with "..." instead of wrapping
    for (int i = 0; i < ROW_N; i++) {
        s_row_y[i] = -1;
        s_row[i] = lv_label_create(s_card);
        lv_obj_set_style_text_font(s_row[i], ROWS[i].font, 0);
        lv_obj_set_style_text_color(s_row[i], lv_color_hex(ROWS[i].color), 0);
        lv_obj_set_style_text_align(s_row[i], LV_TEXT_ALIGN_CENTER, 0);
        lv_label_set_long_mode(s_row[i], LV_LABEL_LONG_DOT);
        lv_label_set_recolor(s_row[i], ROWS[i].recolor);
        lv_obj_set_width(s_row[i], w);
        lv_obj_add_flag(s_row[i], LV_OBJ_FLAG_HIDDEN);
    }
    flights_set_selected_hex("");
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

// Feed text inside a recolor row: '#' would start a tag
static void append_plain(char *b, size_t n, const char *s)
{
    size_t k = strlen(b);
    for (; *s && k + 1 < n; s++)
        if (*s != '#') b[k++] = *s;
    b[k] = 0;
}

// ---------- row texts ----------
static void fill_call(const ctx_t *c, char *b, size_t n)
{
    snprintf(b, n, "%s  %s", c->a->callsign, c->a->type[0] ? c->a->type : "?");
}

// full type name (from the database fields of the feed) and the year of manufacture
static void fill_type(const ctx_t *c, char *b, size_t n)
{
    b[0] = 0;
    if (!c->has_detail || !c->detail.desc[0]) return;
    if (c->detail.year > 0) snprintf(b, n, "%s  (%d)", c->detail.desc, c->detail.year);
    else strlcpy(b, c->detail.desc, n);
}

// Cities large when short, else small and clipped so the destination is never cut off; "ROUTE ..." while loading, "route n/a" otherwise.
// Also picks the font and color of the row.
static void fill_route(const ctx_t *c, char *b, size_t n)
{
    const flight_route_t *r = &c->route;
    const lv_font_t *font = UI_FONT_M;
    if (r->state == FLIGHT_ROUTE_OK) {
        const size_t fl = strlen(r->from_name[0] ? r->from_name : r->from_code), tl = strlen(r->to_name[0] ? r->to_name : r->to_code);
        const bool big = fl + tl <= ROUTE_BIG_CHARS;
        font = big ? UI_FONT_M : UI_FONT_S;
        const size_t max = big ? ROUTE_BIG_CHARS : ROUTE_SMALL_CLIP;
        char from[sizeof(r->from_name)], to[sizeof(r->to_name)];
        city_label(from, sizeof(from), r->from_name, r->from_code, max);
        city_label(to, sizeof(to), r->to_name, r->to_code, max);
        snprintf(b, n, "%s  " LV_SYMBOL_RIGHT "  %s", from, to);
    } else {
        strlcpy(b, r->state == FLIGHT_ROUTE_LOADING ? TR("ROUTE ...", "TRASA ...") : TR("route n/a", "brak trasy"), n);
    }
    if (font != s_route_font) {
        s_route_font = font;
        lv_obj_set_style_text_font(s_row[ROW_ROUTE], font, 0);
    }
    if (r->state != s_route_state) {
        s_route_state = r->state;
        lv_obj_set_style_text_color(s_row[ROW_ROUTE], lv_color_hex(r->state == FLIGHT_ROUTE_OK ? UI_COL_PHOSPHOR : UI_COL_MUTED), 0);
    }
}

// airport codes and the airline (the route reply's name, else the operator from the feed)
static void fill_info(const ctx_t *c, char *b, size_t n)
{
    b[0] = 0;
    if (c->route.state == FLIGHT_ROUTE_OK) snprintf(b, n, "%s " LV_SYMBOL_RIGHT " %s", c->route.from_code, c->route.to_code);
    const char *who = c->route.state == FLIGHT_ROUTE_OK && c->route.airline[0] ? c->route.airline
                      : c->has_detail ? c->detail.operator_name : "";
    if (!who[0]) return;
    const size_t len = strlen(b);
    snprintf(b + len, n - len, "%s%s", len ? "   " : "", who);
}

// altitude, climb / descent arrow with the exact rate (feet per minute), speed, track
static void fill_data(const ctx_t *c, char *b, size_t n)
{
    const aircraft_t *a = c->a;
    char alt[16], spd[16], vs[24] = "";
    flights_fmt_alt(c->cfg, a, alt, sizeof(alt));
    flights_fmt_speed(c->cfg, a->gs_kn, spd, sizeof(spd));
    if (!a->on_ground && (a->vs_fpm >= VS_SHOW_MIN_FPM || a->vs_fpm <= -VS_SHOW_MIN_FPM))
        snprintf(vs, sizeof(vs), " %s%d", a->vs_fpm > 0 ? LV_SYMBOL_UP : LV_SYMBOL_DOWN, a->vs_fpm > 0 ? a->vs_fpm : -a->vs_fpm);
    snprintf(b, n, TR("%s%s  %s  trk %03.0f", "%s%s  %s  kurs %03.0f"), alt, vs, spd, a->track);
}

static void append_tag(char *b, size_t n, const char *color, const char *text)
{
    const size_t len = strlen(b);
    snprintf(b + len, n - len, "%s#%s %s#", len ? "  " : "", color, text);
}

// distance / bearing, registration, squawk (an emergency in red), military and ground tags
static void fill_pos(const ctx_t *c, char *b, size_t n)
{
    const aircraft_t *a = c->a;
    char dist[16];
    flights_fmt_dist(c->cfg, a->dist_nm, dist, sizeof(dist));
    snprintf(b, n, TR("%s  brg %03.0f", "%s  kier. %03.0f"), dist, a->brg);
    if (a->reg[0]) {
        strlcat(b, "  ", n);
        append_plain(b, n, a->reg);
    }
    if (a->squawk[0]) {
        const bool emg = a->flags & FLIGHT_F_EMERGENCY;
        strlcat(b, emg ? "  #" COL_EMERGENCY " sq " : "  sq ", n);
        append_plain(b, n, a->squawk);  // never lets a '#' of the data open or close a recolor span
        if (emg) strlcat(b, "#", n);
    }
    if (a->flags & FLIGHT_F_MILITARY) append_tag(b, n, COL_MILITARY, "MIL");
    if (a->on_ground) strlcat(b, TR("  GND", "  na ziemi"), n);
}

// ---------- layout ----------
// Texts into the labels, then the visible rows stacked from the top; returns the content height.
static int layout_rows(const ctx_t *ctx)
{
    char b[TXT_N];
    int y = 0;
    for (int i = 0; i < ROW_N; i++) {
        b[0] = 0;
        ROWS[i].fill(ctx, b, sizeof(b));
        const bool show = b[0] != 0;
        if (show) set_text(i, b);
        if (!show) {
            if (s_row_y[i] >= 0) lv_obj_add_flag(s_row[i], LV_OBJ_FLAG_HIDDEN);
            s_row_y[i] = -1;
            continue;
        }
        if (s_row_y[i] < 0) lv_obj_remove_flag(s_row[i], LV_OBJ_FLAG_HIDDEN);
        if (s_row_y[i] != y) lv_obj_align(s_row[i], LV_ALIGN_TOP_MID, 0, y);
        s_row_y[i] = y;
        y += lv_font_get_line_height(i == ROW_ROUTE ? s_route_font : ROWS[i].font) + ROW_GAP;
    }
    return y;
}

static void place_card(int content_h)
{
    int h = content_h + 2 * (CARD_PAD + CARD_BORDER) - ROW_GAP;
    if (h > CARD_H_MAX) h = CARD_H_MAX;
    if (h == s_card_h) return;
    s_card_h = h;
    lv_obj_set_height(s_card, h);
    lv_obj_align(s_card, LV_ALIGN_TOP_MID, 0, lv_obj_get_height(lv_obj_get_parent(s_card)) / 2 + CARD_TOP);
}

void flights_card_update(const aircraft_t *a, const flight_cfg_t *cfg)
{
    if (!s_card) return;
    flights_set_selected_hex(a ? a->hex : "");
    if (!a) { lv_obj_add_flag(s_card, LV_OBJ_FLAG_HIDDEN); return; }
    ctx_t ctx = {.a = a, .cfg = cfg};
    // a callsign equal to the hex id is a placeholder: no flight, no route
    if (strcmp(a->callsign, a->hex)) flights_route_get(a->callsign, &ctx.route);
    ctx.has_detail = flights_get_selected_detail(a->hex, &ctx.detail);
    place_card(layout_rows(&ctx));
    lv_obj_remove_flag(s_card, LV_OBJ_FLAG_HIDDEN);
}
