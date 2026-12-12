// Home screen content: every app tile on one screen (a ring of round tiles around the clock hub), clock and date,
// battery indicator. Phosphor radar-scope look (ui_theme.h).
#include <math.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include "launcher_internal.h"
#include "ui_theme.h"
#include "i18n.h"
#include "ui_geom.h"
#include "settings.h"
#include "power.h"
#include "timesync.h"
#include "esp_log.h"
#include "esp_timer.h"

static const char *TAG = "menu";

// ring layout: tiles are discs that must stay inside the glass circle minus the screen-fit margin
#define EDGE_MARGIN 6          // px between a tile edge and the usable circle
#define TILE_MAX 120
#define TILE_MIN 64
#define TILE_GAP 0.12f         // free space between neighbouring tiles, as a share of the tile diameter
#define ICON_SHARE 0.44f       // icon square / tile diameter
#define ICON_DY (-0.11f)       // icon center below the tile center, share of the tile diameter
#define NAME_DY 0.26f          // name label center, share of the tile diameter
#define NAME_W 0.80f           // name label width: about the chord of the disc at the label row
#define NAME_SPACE 1           // letter spacing of the tile names
#define NAME_W_MAX 0.86f       // widest a long name may get: the full chord of the disc at the label row
#define HUB_BIG_TIME 64        // hub radius from which the time uses the large font
#define BATT_DY_BIG 54         // battery label below the date in the hub (large / small time font)
#define BATT_DY_SMALL 38
#define CLOCK_TICK_MS 1000
#define CLOCK_TAP_PAD 30  // extra touch area around the time and the date, px (the time label alone is about 60 px tall)
#define BATT_TICK_MS 3000

typedef struct {
    int tile;    // tile diameter
    int ring_r;  // distance of the tile centers from the screen center
    int hub_r;   // free radius in the middle (for the clock)
} menu_geom_t;

static lv_obj_t *s_home, *s_root;  // s_root holds the ring and the tiles, rebuilt as one
static lv_obj_t *s_batt;
static lv_obj_t *s_title, *s_time, *s_date;
static uint32_t s_vis_mask;  // visibility of the auto_hide apps the current tiles were built for
static int s_inset = -1;     // screen-fit margin the current tiles were built for
static uint8_t s_clock_tap;  // ui_cfg_t.clock_tap the current tiles were built for (1 = no Clock tile, the time opens it)
static lang_t s_lang;        // UI language of the current tile names

static int fit_inset(void)
{
    ui_cfg_t u;
    uicfg_get(&u);
    return u.fit_inset;
}

static uint8_t clock_tap_cfg(void)
{
    ui_cfg_t u;
    uicfg_get(&u);
    // The tile is only dropped while the time it is replaced by can actually be tapped; otherwise the Clock would be unreachable.
    return u.clock_tap && u.home_clock && !u.night_hide_home;
}

static bool is_clock_app(const app_t *a) { return menu_app_id(a->name) == menu_app_id("Clock"); }

// Tap on the time / date in the middle of the home screen (only clickable while clock_tap = 1 and the labels are shown).
static void time_cb(lv_event_t *e)
{
    const int n = launcher_app_count();
    for (int i = 0; i < n; i++)
        if (is_clock_app(launcher_app_get(i))) { launcher_tile_open(i); return; }
}

// Largest tile diameter for `n` tiles on one ring: neighbours must not touch (chord between centers >= tile * (1 + gap)) and
// the discs must stay inside the usable radius ra (ring_r + tile / 2 <= ra).
static menu_geom_t layout(int n, int inset)
{
    const float ra = (float)(UI_RADIUS - inset - EDGE_MARGIN);
    const float chord = n > 1 ? 2.0f * sinf((float)M_PI / n) : 2.0f;  // chord per unit of ring radius
    float t = chord * ra / ((1.0f + TILE_GAP) + chord * 0.5f);
    if (t > TILE_MAX) t = TILE_MAX;
    if (t < TILE_MIN) t = TILE_MIN;
    menu_geom_t g = {.tile = (int)t};
    g.ring_r = (int)(ra - g.tile / 2);
    g.hub_r = g.ring_r - g.tile / 2;
    if (g.hub_r < 0) g.hub_r = 0;
    return g;
}

// ---------- hub: title or clock, battery ----------

static void clock_tick(lv_timer_t *t)
{
    ui_cfg_t u;
    uicfg_get(&u);
    struct tm tm;
    // night mode can blank the whole header (the static title burns in like the clock does)
    const bool blank = u.night_hide_home && timesync_is_night_cfg(&u);
    const bool show = !blank && u.home_clock && timesync_get(&tm);
    const bool want_title = !blank && !show;
    if (lv_obj_is_hidden(s_title) == want_title || lv_obj_is_hidden(s_time) == show) {  // only on a change: the same flag every second would redraw the hub
        lv_obj_set_hidden(s_title, !want_title);
        lv_obj_set_hidden(s_time, !show);
        lv_obj_set_hidden(s_date, !show);
    }
    if (!show) return;
    char b[24];
    strftime(b, sizeof(b), u.clock_24h ? "%H:%M" : "%I:%M", &tm);
    const char *tp = (!u.clock_24h && b[0] == '0') ? b + 1 : b;
    if (strcmp(lv_label_get_text(s_time), tp)) lv_label_set_text(s_time, tp);
    // digital clock style: 0 = default (white), 1 = neon (cyan/magenta), 2 = amber (orange VFD)
    uint32_t time_col = 0xffffff, date_col = 0xa8f5c8;
    if (u.digital_style == 1) { time_col = 0x00ffff; date_col = 0x00cccc; }
    else if (u.digital_style == 2) { time_col = 0xff9f43; date_col = 0xcc7700; }
    lv_obj_set_style_text_color(s_time, lv_color_hex(time_col), 0);
    lv_obj_set_style_text_color(s_date, lv_color_hex(date_col), 0);
    char d[32];
    // 12 h mode: AM/PM goes in front of the date
    snprintf(d, sizeof(d), "%s%s%s %d %s", u.clock_24h ? "" : i18n_ampm(tm.tm_hour), u.clock_24h ? "" : "  ",
             i18n_weekday(tm.tm_wday, true), tm.tm_mday, i18n_month(tm.tm_mon, true));
    char du[sizeof(d)];
    ui_theme_upper(d, du, sizeof(du));
    if (strcmp(lv_label_get_text(s_date), du)) lv_label_set_text(s_date, du);
}

static void batt_tick(lv_timer_t *t)
{
    power_status_t p;
    power_get(&p);
    char b[40] = "";
    uint32_t col = UI_COL_MUTED;
    if (p.available && p.battery && p.percent >= 0) {
        const char *sym = p.percent >= 88 ? LV_SYMBOL_BATTERY_FULL : p.percent >= 63 ? LV_SYMBOL_BATTERY_3
                          : p.percent >= 38 ? LV_SYMBOL_BATTERY_2 : p.percent >= 13 ? LV_SYMBOL_BATTERY_1 : LV_SYMBOL_BATTERY_EMPTY;
        snprintf(b, sizeof(b), "%s%s %d%%", p.state == POWER_CHARGING ? LV_SYMBOL_CHARGE " " : "", sym, p.percent);
        col = p.state == POWER_CHARGING ? UI_COL_TEXT : p.percent > 30 ? UI_COL_PHOSPHOR : p.percent > 15 ? UI_COL_AMBER : UI_COL_BAD;
    } else if (p.available && p.vbus) {
        snprintf(b, sizeof(b), LV_SYMBOL_USB " %s", TR("USB POWER", "ZASILANIE USB"));
    }
    if (strcmp(lv_label_get_text(s_batt), b)) lv_label_set_text(s_batt, b);
    lv_obj_set_style_text_color(s_batt, lv_color_hex(col), 0);
}

static lv_obj_t *hub_label(const lv_font_t *font, uint32_t col, int letter_space)
{
    lv_obj_t *l = lv_label_create(s_home);
    lv_obj_set_style_text_font(l, font, 0);
    lv_obj_set_style_text_color(l, lv_color_hex(col), 0);
    lv_obj_set_style_text_letter_space(l, letter_space, 0);
    lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_text(l, "");
    return l;
}

static void hub_create(void)
{
    s_title = hub_label(UI_FONT_M, UI_COL_PHOSPHOR, UI_HEAD_SPACE);
    ui_theme_heading(s_title, "ESP\nTracker", UI_FONT_M);
    s_time = hub_label(UI_FONT_XL, UI_COL_PHOSPHOR, 0);
    s_date = hub_label(UI_FONT_S, UI_COL_MUTED, UI_HEAD_SPACE);
    lv_obj_set_hidden(s_time, true);
    lv_obj_set_hidden(s_date, true);
    lv_obj_t *const tap[] = {s_time, s_date};
    for (size_t k = 0; k < sizeof(tap) / sizeof(tap[0]); k++) {
        lv_obj_set_ext_click_area(tap[k], CLOCK_TAP_PAD);
        lv_obj_add_event_cb(tap[k], time_cb, LV_EVENT_CLICKED, NULL);  // a swipe is a gesture, not a click: navigation is unaffected
    }
    s_batt =hub_label(UI_FONT_S, UI_COL_MUTED, 0);
    lv_timer_create(clock_tick, CLOCK_TICK_MS, NULL);
    lv_timer_create(batt_tick, BATT_TICK_MS, NULL);
}

// Places the hub labels for the current geometry: a small hub (many tiles or a big margin) gets the smaller time font.
static void hub_place(const menu_geom_t *g)
{
    const bool big = g->hub_r >= HUB_BIG_TIME;
    lv_obj_set_style_text_font(s_time, big ? UI_FONT_XL : UI_FONT_L, 0);
    lv_obj_align(s_title, LV_ALIGN_CENTER, 0, 0);
    lv_obj_align(s_time, LV_ALIGN_CENTER, 0, big ? -10 : -8);
    lv_obj_align(s_date, LV_ALIGN_CENTER, 0, big ? 26 : 16);
    lv_obj_align(s_batt, LV_ALIGN_CENTER, 0, big ? BATT_DY_BIG : BATT_DY_SMALL);  // in the hub: the round tiles reach the top edge
}

// ---------- tiles ----------
static bool tile_wanted(int i, uint32_t vm)
{
    const app_t *a = launcher_app_get(i);
    if (!a || a->hidden) return false;  // the Wi-Fi setup screen and other launcher-opened screens never get a tile
    if (s_clock_tap && is_clock_app(a)) return false;  // opened by a tap on the time instead
    if (a->auto_hide && a->visible && !(vm & (1u << i))) return false;
    return true;
}

static uint32_t vis_mask(void)
{
    uint32_t m = 0;
    const int n = launcher_app_count();
    for (int i = 0; i < n; i++) {
        const app_t *a = launcher_app_get(i);
        if (a->auto_hide && a->visible && a->visible()) m |= 1u << i;
    }
    return m;
}

bool menu_layout_stale(void) { return vis_mask() != s_vis_mask || fit_inset() != s_inset || clock_tap_cfg() != s_clock_tap ||
                                  i18n_lang() != s_lang; }

// App indexes in display order: the stored layout first (apps found by name hash), then the rest in registration order.
static int menu_order(int *out, int max, uint32_t vm)
{
    menu_cfg_t m;
    menucfg_get(&m);
    const int napps = launcher_app_count();
    bool used[LAUNCHER_MAX_APPS] = {0};
    int n = 0;
    for (int k = 0; k < m.count; k++)
        for (int i = 0; i < napps; i++) {
            if (used[i] || menu_app_id(launcher_app_get(i)->name) != m.e[k].id) continue;
            used[i] = true;
            if (!m.e[k].hidden && tile_wanted(i, vm) && n < max) out[n++] = i;
        }
    for (int i = 0; i < napps; i++)
        if (!used[i] && tile_wanted(i, vm) && n < max) out[n++] = i;
    return n;
}

static void tile_cb(lv_event_t *e)
{
    launcher_tile_open((int)(intptr_t)lv_event_get_user_data(e));
}

static void icon_draw_cb(lv_event_t *e)
{
    const app_t *a = launcher_app_get((int)(intptr_t)lv_event_get_user_data(e));
    if (!a || !a->draw_icon) return;
    lv_area_t area;
    lv_obj_get_coords(lv_event_get_target_obj(e), &area);
    a->draw_icon(lv_event_get_layer(e), &area, UI_COL_PHOSPHOR);  // one phosphor color for every icon, like the radar scope
}

static lv_obj_t *plain_obj(lv_obj_t *parent)
{
    lv_obj_t *o = lv_obj_create(parent);
    lv_obj_remove_style_all(o);
    lv_obj_set_clickable(o, false);
    lv_obj_set_scrollable(o, false);
    return o;
}

static void make_icon(lv_obj_t *tile, const app_t *a, int i, int size, int dy)
{
    lv_obj_t *ic;
    if (a->draw_icon) {
        ic = plain_obj(tile);
        lv_obj_set_size(ic, size, size);
        lv_obj_add_event_cb(ic, icon_draw_cb, LV_EVENT_DRAW_MAIN, (void *)(intptr_t)i);
    } else {
        ic = lv_label_create(tile);
        lv_label_set_text(ic, a->icon);
        lv_obj_set_style_text_font(ic, UI_FONT_L, 0);
        lv_obj_set_style_text_color(ic, lv_color_hex(UI_COL_PHOSPHOR), 0);
    }
    lv_obj_align(ic, LV_ALIGN_CENTER, 0, dy);
}

// Long names (Polish "USTAWIENIA") must not wrap under the icon: drop the letter spacing, use the full chord, then cut with
// dots on one line.
static void fit_name(lv_obj_t *nm, int w, int w_max)
{
    lv_point_t sz;
    lv_text_get_size(&sz, lv_label_get_text(nm), UI_FONT_S, NAME_SPACE, 0, LV_COORD_MAX, LV_TEXT_FLAG_NONE);
    if (sz.x <= w) return;
    lv_obj_set_style_text_letter_space(nm, 0, 0);
    lv_text_get_size(&sz, lv_label_get_text(nm), UI_FONT_S, 0, 0, LV_COORD_MAX, LV_TEXT_FLAG_NONE);
    if (sz.x <= w) return;
    lv_obj_set_width(nm, w_max);
    if (sz.x > w_max) lv_obj_set_height(nm, lv_font_get_line_height(UI_FONT_S));
}

static void make_tile(int i, int x, int y, const menu_geom_t *g)
{
    const app_t *a = launcher_app_get(i);
    const int t = g->tile;
    lv_obj_t *b = lv_obj_create(s_root);
    lv_obj_set_scrollable(b, false);
    lv_obj_set_size(b, t, t);
    ui_theme_disc(b);
    lv_obj_align(b, LV_ALIGN_CENTER, x, y);
    lv_obj_set_ext_click_area(b, (int)(t * TILE_GAP / 2));  // forgiving touch target, up to half the gap to the neighbour
    lv_obj_add_event_cb(b, tile_cb, LV_EVENT_CLICKED, (void *)(intptr_t)i);
    make_icon(b, a, i, (int)(t * ICON_SHARE), (int)(t * ICON_DY));
    lv_obj_t *nm = lv_label_create(b);
    lv_obj_set_style_text_font(nm, UI_FONT_S, 0);
    lv_obj_set_style_text_color(nm, lv_color_hex(UI_COL_TEXT), 0);
    lv_obj_set_style_text_letter_space(nm, NAME_SPACE, 0);
    lv_obj_set_style_text_align(nm, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_long_mode(nm, LV_LABEL_LONG_DOT);
    lv_obj_set_width(nm, (int)(t * NAME_W));
    ui_theme_set_upper(nm, a->name_pl ? TR(a->name, a->name_pl) : a->name);
    fit_name(nm, (int)(t * NAME_W), (int)(t * NAME_W_MAX));
    lv_obj_align(nm, LV_ALIGN_CENTER, 0, (int)(t * NAME_DY));
}

// faint scope ring through the tile centers: the tiles sit on it like blips on a range ring
static void make_orbit(int r)
{
    lv_obj_t *o = plain_obj(s_root);
    lv_obj_set_size(o, 2 * r, 2 * r);
    lv_obj_set_style_radius(o, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_border_width(o, 1, 0);
    lv_obj_set_style_border_color(o, lv_color_hex(UI_COL_BORDER), 0);
    lv_obj_set_style_border_opa(o, LV_OPA_COVER, 0);
    lv_obj_align(o, LV_ALIGN_CENTER, 0, 0);
}

void menu_rebuild(void)
{
    const int64_t t0 = esp_timer_get_time();
    if (s_root) { lv_obj_delete(s_root); s_root = NULL; }
    const uint32_t vm = vis_mask();
    s_clock_tap = clock_tap_cfg();  // before menu_order(): tile_wanted() reads it
    lv_obj_set_clickable(s_time, s_clock_tap);  // hidden labels (night blank) are not clickable either
    lv_obj_set_clickable(s_date, s_clock_tap);
    int order[LAUNCHER_MAX_APPS];
    const int n = menu_order(order, LAUNCHER_MAX_APPS, vm);
    s_vis_mask = vm;
    s_inset = fit_inset();
    s_lang = i18n_lang();
    const menu_geom_t g = layout(n, s_inset);

    s_root = plain_obj(s_home);
    lv_obj_set_size(s_root, 2 * UI_CENTER, 2 * UI_CENTER);
    lv_obj_set_pos(s_root, 0, 0);
    lv_obj_move_background(s_root);  // the hub labels stay on top
    if (n > 1) make_orbit(g.ring_r);
    // the first tile sits half a step right of the top: the ring is symmetric left / right
    const float step = 2.0f * (float)M_PI / (n > 0 ? n : 1);
    const float start = -(float)M_PI / 2 + step / 2;
    for (int k = 0; k < n; k++) {
        const float ang = start + step * k;
        make_tile(order[k], (int)lroundf(g.ring_r * cosf(ang)), (int)lroundf(g.ring_r * sinf(ang)), &g);
    }
    hub_place(&g);
    ESP_LOGI(TAG, "menu built: %d tiles of %d px on r %d, %d ms", n, g.tile, g.ring_r, (int)((esp_timer_get_time() - t0) / 1000));
}

void menu_create(lv_obj_t *home)
{
    ui_theme_init();
    s_home = home;
    hub_create();
    menu_rebuild();
}
