#pragma once
// Internal interface of the Settings app, shared by settings_*.c only.
//   settings_app.c    app lifecycle, page navigation, actions and value commits
//   settings_rows.c   row widgets (text, info, slider, switch), buttons, screen-fit preview ring
//   settings_pages.c  menu, screen, clock, system pages, page table, live text
//   settings_radar.c  radar pages (feed, zoom, map, weather, look), weather colour presets
//   settings_weather.c  Weather page (Open-Meteo options)
//   settings_wifi.c   Wi-Fi pages, scan, connect and forget jobs, password page
#include <stdbool.h>
#include <stddef.h>
#include "apps_internal.h"
#include "settings.h"
#include "flights.h"
#include "vectormap.h"
#include "ui_theme.h"
#include "ui_geom.h"

#define SET_ROW_W 300
#define SET_EXTRA_MAX 6  // widgets outside the list (keyboard, buttons) of one page

typedef enum {
    P_MAIN, P_DISPLAY, P_CLOCK, P_WIFI, P_SCAN, P_PASS, P_NET, P_CONNECT, P_FLIGHTS, P_MAPDL, P_LOCATION, P_SYSTEM, P_CONFIRM, P_FIT, P_MAPLOOK,
    P_SAVER, P_CALENDAR, P_CAL_CONFIRM, P_GPS, P_RADAR, P_PCLEAN_CONFIRM, P_BG, P_ZOOM,
    // appended: sub-pages of the regrouped menu (P_FLIGHTS is the Radar hub, P_DISPLAY the Screen page, P_SYSTEM the System page)
    P_INFO, P_NETMENU, P_FEED, P_UNITS, P_ZOOMSET, P_RADAR_MAP, P_WEATHER, P_RADAR_ITEMS, P_RADAR_LABELS, P_RADAR_MOTION, P_MAPLAYERS,
    P_NIGHT, P_NIGHT_HIDE, P_PCLEAN, P_BG_SLOT, P_CLOCK_POS, P_LAYERB, P_METEO, P_METEO_WIDGET, P_COUNT
} page_t;
_Static_assert(P_COUNT <= 256, "NAV() keeps the page id in the low byte");

/** Which radar look a P_RADAR / P_MAPLOOK page edits; passed as the NAV() context and flipped by the "Editing" row. */
enum { LOOK_AWAKE = 0, LOOK_SAVER = 1 };

enum {  // actions (< NAV_BASE, low byte = action, rest = list index); ids >= NAV_BASE are navigation: base + page + (ctx << 8)
    A_BACK = 1, A_SAVER_T, A_SAVER_MODE, A_NIGHT_START, A_NIGHT_END, A_ROT, A_TZ, A_STYLE, A_LOCSRC,
    A_UNIT_ALT, A_UNIT_SPD, A_UNIT_DIST, A_SMOOTH, A_SWEEP_STYLE, A_LABELS, A_LABELRANK, A_RINGS, A_TRAILS, A_MAPMODE, A_MAPKIND, A_MAPDL, A_WXMODE, A_WXCOLOR, A_THEME, A_LINEWIDTH,
    A_SCAN, A_PHONE, A_PICK, A_CONNECT_SAVED, A_FORGET, A_RESTART, A_SAVER_CLK, A_SOUND, A_PCLEAN_H, A_FEED,
    SL_BRIGHT, SL_SAVER_DIM, SL_NIGHT_BRIGHT, SL_SWEEP_S, SL_RADIUS, SL_REFRESH, SL_VOLUME, SL_FIT, SL_FITX, SL_FITY,
    SW_NIGHT, SW_24H, SW_SECONDS, SW_HOMECLK, SW_MAPSAVER, SW_SAVAPT, SW_SAVCITY, SW_DEMO, SL_MAXAC, SW_WXANIM, SL_WXOP, SL_MAPBRIGHT, SL_LINEBRIGHT,
    SL_DETAIL, SL_PCLEAN_MIN, SL_DEMOCNT,
    SW_NIGHT_HOME, SW_NIGHT_SAVCLK, SW_NIGHT_RTEXT, SW_PCLEAN, SW_NIGHT_SIM, SW_FEED_STRICT,
    SW_GPS_SIM, SW_CLOCK_TAP,
    A_CAL_WIPE, SW_CAL_ENABLE, SW_CAL_WAKE, SL_CAL_LEAD, SL_CAL_REFRESH,
    A_RADAR_MODE, A_ICON_SIZE, A_CLOCK_POS, A_RADAR_CLOCK_POS, A_PCLEAN_NOW,
    A_ZOOM_DEL, A_ZOOM_NEXT, A_ZOOM_ADD, SL_AUTO_COUNT, SW_AUTO_ZOOM,   // A_ZOOM_DEL carries the preset index in the upper bits
    A_AWAKE_CLK, SL_BOUNCE, SL_CAL_LEAD2, SW_CAL_QUIET, SL_CAL_QFROM, SL_CAL_QTO,
    SW_AIRCRAFT_OVER_CLOCK, SW_CAL_CHIP, A_ANALOG_STYLE, A_RADAR_CLOCK_KIND,
    A_LABEL_MAX_NM, A_NAMES_MAX_NM, A_DETAIL_OPEN,
    A_SAVER_MAPKIND, A_MAPPRESET,   // screensaver map type; map brightness preset of the look selected by g_set.ctx
    A_METEO_CYCLE, A_METEO_NOW, SW_METEO, SL_METEO_RAIN, SL_METEO_SIZE, SL_METEO_BRIGHT,  // Weather page: A_METEO_CYCLE and SW_METEO carry the field index in the upper bits
    A_LANG,  // UI language (cycles through lang_t)
    SW_SEC_RADAR,  // analog second hand: radar sweep instead of the hand
    A_DIGITAL_STYLE,  // digital clock style (cycles 0..2)
    // the two ranges below act on the look selected by g_set.ctx (LOOK_AWAKE / LOOK_SAVER)
    SW_LAYER0, SW_LAYER_LAST = SW_LAYER0 + VM_L_COUNT - 1,     // one switch per VM_L_* layer bit
    SW_ITEM0, SW_ITEM_LAST = SW_ITEM0 + RADAR_I_COUNT - 1,     // one switch per RADAR_I_* bit
    SW_BG0, SW_BG_LAST = SW_BG0 + BG_SLOTS - 1,                // background picture on / off, one per BG_SLOT_*
    SW_AH0, SW_AH_LAST = SW_AH0 + ANALOG_HIDE_COUNT - 1,       // analog dial part shown, one per ANALOG_HIDE_* bit (inverted)
    SL_BG0, SL_BG_LAST = SL_BG0 + BG_SLOTS - 1,                // background picture dim
    SL_LAYERB0, SL_LAYERB_LAST = SL_LAYERB0 + VM_L_COUNT - 1,  // brightness of one map layer in the look being edited
    A_LAYERB_RESET,                                            // all layer brightnesses back to the default (must stay below 256)
};
_Static_assert(A_LAYERB_RESET < 256, "actions travel in the low byte of a row id");
#define NAV_BASE 100000
#define NAV(p, ctx) (NAV_BASE + (p) + ((ctx) << 8))

/** Presets of the "hide beyond N nm" radar options (0 = off); the same list as the web panel. */
extern const uint16_t NM_LIMIT_PRESETS[];
extern const int NM_LIMIT_PRESET_N;
/** Index of the largest preset not above `nm` (0 = Off for 0 or anything below the first real preset). */
int nm_limit_preset_index(uint16_t nm);

/** Map type (MAPK_*) and map brightness preset (MAP_PRESET_*) of a radar look: row text and the next value of the cycle. */
const char *set_map_kind_name(uint8_t kind);
uint8_t set_map_kind_next(uint8_t kind);
const char *set_map_preset_name(uint8_t preset);

/** Weather overlay colour presets cycled by the A_WXCOLOR row (touch colour picking is too heavy; the panel has a free picker). */
typedef struct {
    const char *name[LANG_COUNT];  // I18N_PAIR
    uint8_t mode;     // WX_COLOR_*
    uint8_t rgb[3];   // tint for WX_COLOR_CUSTOM, unused otherwise
} wx_color_preset_t;
extern const wx_color_preset_t WX_COLOR_PRESETS[];
extern const int WX_COLOR_PRESET_N;
/** Index of the preset matching the config, or -1 (a colour picked in the panel). */
int wx_color_preset_find(const flight_cfg_t *f);

/** Widgets of the open Settings screen (NULL while the app is closed). */
typedef struct {
    lv_obj_t *scr, *title, *list;
    lv_obj_t *live;                    // label refreshed by the timer, or NULL
    lv_obj_t *ta;                      // password text area, or NULL
    lv_obj_t *extra[SET_EXTRA_MAX];    // deleted when the page changes
    int n_extra;
    page_t page;
    int ctx;                           // list index handed to the page by NAV()
} set_ui_t;

extern set_ui_t g_set;

// ---------- settings access (copies; writes go through the deferred NVS workers) ----------
static inline settings_t set_cs(void) { settings_t s; settings_get(&s); return s; }
static inline ui_cfg_t set_cu(void) { ui_cfg_t u; uicfg_get(&u); return u; }
static inline flight_cfg_t set_cf(void) { flight_cfg_t f; flights_cfg_get(&f); return f; }

// ---------- settings_app.c ----------
void set_push(page_t p);
void set_pop(void);
/** Drops the top of the page stack without showing it (the next push replaces the current page). */
void set_nav_drop(void);
void set_rebuild_async(void);
extern const char *const SET_CLK_SIZE[4][LANG_COUNT];  // clock size names (0 = Off .. 3 = Large), indexed by ui_cfg_t clock sizes
/** Page title "[ TEXT ]" in uppercase; `col` is UI_COL_PHOSPHOR, or UI_COL_AMBER for a warning. */
void set_title(const char *text, uint32_t col);
void set_do_action(int id);
void set_slider_cb(lv_event_t *e);
/** Radius (nm) the "Add preset" row would add: the current candidate or the next table value not yet a preset; -1 if none. */
int set_zoom_candidate(const flight_cfg_t *f);
void set_switch_cb(lv_event_t *e);

// ---------- settings_rows.c ----------
lv_obj_t *set_label(lv_obj_t *parent, const char *t, uint32_t col, const lv_font_t *f);
lv_obj_t *row_base(int h);
lv_obj_t *row_text(const char *label, const char *value, int id);
lv_obj_t *row_info(const char *text, uint32_t col);
/** Section heading inside a page: "> TEXT" in the heading style. */
void row_heading(const char *text);
void row_back(void);
void row_slider(const char *label, int id, int mn, int mx, int val);
void row_switch(const char *label, int id, bool on);
/** Button on the screen (outside the list), deleted with the page. */
lv_obj_t *set_button(const char *t, int x, int y, lv_event_cb_t cb, bool primary);
/** Remembers a widget created outside the list so the next page change deletes it. */
void set_extra_add(lv_obj_t *o);
void set_extra_clear(void);
/** Screen-fit preview ring on the top layer: radius 233 - inset, moved by the shift being edited. */
void fit_preview_begin(int inset, int dx, int dy);
void fit_preview_inset(int inset);
void fit_preview_dx(int dx);
void fit_preview_dy(int dy);
void fit_preview_end(void);

// ---------- settings_pages.c ----------
void set_build(page_t p);
/** Adds the live label of the current page (its text comes from set_live_text). */
lv_obj_t *set_add_live(uint32_t col);
/** True when the Wi-Fi state shown on the Info page (status line, QR code) is out of date and the page must be rebuilt. */
bool set_info_changed(void);
void set_live_text(char *b, size_t n);

// ---------- settings_radar.c: radar pages (builders are listed in the page table of settings_pages.c) ----------
void set_page_radar_hub(void);
void set_page_feed(void);
void set_page_units(void);
void set_page_zoomset(void);
void set_page_zoom(void);
void set_page_radar_map(void);
void set_page_mapdl(void);
void set_page_weather(void);
void set_page_radar_look(void);   // ctx = LOOK_AWAKE / LOOK_SAVER, also for the four pages below
void set_page_radar_items(void);
void set_page_radar_labels(void);
void set_page_radar_motion(void);
void set_page_maplook(void);
void set_page_maplayers(void);
void set_page_layerbright(void);

// ---------- settings_weather.c: Open-Meteo weather page (builder listed in the page table of settings_pages.c) ----------
void set_page_meteo(void);
void set_page_meteo_widget(void);
/** Taps on the Weather page: cycles field `field` of meteo_cfg_t; switch and slider commits. */
void set_meteo_cycle(int field);
void set_meteo_switch(int field, bool on);
void set_meteo_rain(int mm10);
void set_meteo_size(int pct);
void set_meteo_bright(int pct);
/** Live status row of the Weather page. */
void set_meteo_live_text(char *b, size_t n);

// ---------- settings_wifi.c ----------
void set_wifi_reset(void);
void set_page_wifi(void);
void set_page_scan(void);
void set_page_net(void);
void set_page_connect(void);
void set_page_pass(void);
/** Live text of the Wi-Fi pages; false when `page` is not one of them. */
bool set_wifi_live_text(page_t page, char *b, size_t n);
/** Handles the Wi-Fi actions; false when `id` is not one of them. */
bool set_wifi_action(int id, int arg);
/** Timer hook: rebuilds the Wi-Fi pages when a scan or a job has finished. */
void set_wifi_tick(void);
