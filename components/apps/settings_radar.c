// Settings pages of the radar: hub, feed, units, zoom, map, weather, look (parts, labels, motion) and the vector map look.
#include <stdio.h>
#include <string.h>
#include "settings_internal.h"

// indexed by ui_cfg_t.radar_clock_kind (RADAR_CLOCK_*)
static const char *const RADAR_CLOCK_KIND_NAMES[RADAR_CLOCK_KIND_COUNT] = {"Digital", "Analog", "Both"};

static const char *ALT_NAME[] = {"feet", "FL / ft", "meters"};
static const char *SPD_NAME[] = {"knots", "km/h", "mph"};
static const char *DIST_NAME[] = {"nm", "km", "miles"};
static const char *LABEL_NAME[] = {"None", "Callsign", "Type", "Altitude", "Call + alt"};
static const char *LABELRANK_NAME[] = {"Nearest", "Lowest", "Fastest", "Highest"};
static const char *MAP_NAME[] = {"Off", "After wake", "Always"};
static const char *WX_NAME[] = {"Off", "Awake", "Awake+saver"};  // indexed by WX_*
static const char *SWEEP_NAME[] = {"Smooth trail", "Beam only", "Dual beam", "Long tail"};
static const char *SMOOTH_NAME[FLIGHT_SMOOTH_COUNT] = {"Off", "Normal", "High", "Max"};

const wx_color_preset_t WX_COLOR_PRESETS[] = {
    {"Radar colours", WX_COLOR_RAINVIEWER, {0, 0, 0}},
    {"Gray", WX_COLOR_GRAY, {0, 0, 0}},
    {"White", WX_COLOR_CUSTOM, {0xF0, 0xF0, 0xF0}},
    {"Cyan", WX_COLOR_CUSTOM, {0x30, 0xD0, 0xE8}},
    {"Blue", WX_COLOR_CUSTOM, {0x40, 0x70, 0xFF}},
    {"Orange", WX_COLOR_CUSTOM, {0xFF, 0x98, 0x20}},
    {"Green", WX_COLOR_CUSTOM, {0x40, 0xE0, 0x60}},
    {"Pink", WX_COLOR_CUSTOM, {0xFF, 0x70, 0xB8}},
};
const int WX_COLOR_PRESET_N = (int)(sizeof(WX_COLOR_PRESETS) / sizeof(WX_COLOR_PRESETS[0]));

int wx_color_preset_find(const flight_cfg_t *f)
{
    for (int i = 0; i < WX_COLOR_PRESET_N; i++) {
        const wx_color_preset_t *p = &WX_COLOR_PRESETS[i];
        if (p->mode != f->wx_color_mode) continue;
        if (p->mode != WX_COLOR_CUSTOM || memcmp(p->rgb, f->wx_color_rgb, sizeof(p->rgb)) == 0) return i;
    }
    return -1;
}

static const struct { uint8_t kind; const char *name; } MAP_KINDS[] = {  // cycle order of the Map type rows
    {MAPK_VECTOR, "Vector"}, {MAPK_TILES, "Satellite"}, {MAPK_BOTH, "Satellite + lines"},
};
#define MAP_KIND_N ((int)(sizeof(MAP_KINDS) / sizeof(MAP_KINDS[0])))
static const char *const MAP_PRESET_NAMES[MAP_PRESET_COUNT] = {  // indexed by MAP_PRESET_*
    [MAP_PRESET_VDARK] = "Very dark", [MAP_PRESET_DARK] = "Dark", [MAP_PRESET_NORMAL] = "Normal",
    [MAP_PRESET_LIGHT] = "Light", [MAP_PRESET_VLIGHT] = "Very light", [MAP_PRESET_CUSTOM] = "Custom",
};

const char *set_map_kind_name(uint8_t kind)
{
    for (int i = 0; i < MAP_KIND_N; i++) if (MAP_KINDS[i].kind == kind) return MAP_KINDS[i].name;
    return MAP_KINDS[0].name;  // a removed or unknown value is shown (and treated by the core) as Vector
}

uint8_t set_map_kind_next(uint8_t kind)
{
    int cur = 0;
    for (int i = 0; i < MAP_KIND_N; i++) if (MAP_KINDS[i].kind == kind) cur = i;
    return MAP_KINDS[(cur + 1) % MAP_KIND_N].kind;
}

const char *set_map_preset_name(uint8_t preset)
{
    return MAP_PRESET_NAMES[preset < MAP_PRESET_COUNT ? preset : MAP_PRESET_NORMAL];
}

const uint16_t NM_LIMIT_PRESETS[] ={0, 100, 150, 250, 400, 500, 750, 1000, 1500, 2000};
const int NM_LIMIT_PRESET_N = (int)(sizeof(NM_LIMIT_PRESETS) / sizeof(NM_LIMIT_PRESETS[0]));

int nm_limit_preset_index(uint16_t nm)
{
    int idx = 0;
    for (int i = 0; i < NM_LIMIT_PRESET_N; i++) if (NM_LIMIT_PRESETS[i] <= nm) idx = i;
    return idx;
}

static void row_nm_limit(const char *label, uint16_t nm, int action)
{
    char b[16];
    const uint16_t shown = NM_LIMIT_PRESETS[nm_limit_preset_index(nm)];
    if (shown) snprintf(b, sizeof(b), "%u nm", (unsigned)shown);
    else snprintf(b, sizeof(b), "Off");
    row_text(label, b, action);
}

// ---------- hub and data pages ----------
void set_page_radar_hub(void)
{
    row_back();
    row_text("Feed & units", ">", NAV(P_FEED, 0));
    row_text("Map", ">", NAV(P_RADAR_MAP, 0));
    row_text("Radar look", ">", NAV(P_RADAR, LOOK_AWAKE));
    row_text("Weather", ">", NAV(P_WEATHER, 0));
    row_text("Zoom", ">", NAV(P_ZOOMSET, 0));
}

void set_page_feed(void)
{
    const settings_t s = set_cs();
    flight_cfg_t f = set_cf();
    row_back();
    row_slider("Update every", SL_REFRESH, 5, 120, s.refresh_s);
    row_slider("Max aircraft", SL_MAXAC, 5, FLIGHTS_MAX, f.max_aircraft);
    row_text("Data source", flights_source_name(f.source), A_FEED);
    row_switch("Only this source", SW_FEED_STRICT, f.source_strict);
    row_text("Units", ">", NAV(P_UNITS, 0));
    row_switch("Demo data", SW_DEMO, s.flights_demo);
    row_slider("Demo aircraft", SL_DEMOCNT, FLIGHT_DEMO_MIN, FLIGHT_DEMO_MAX, f.demo_count);
}

void set_page_units(void)
{
    flight_cfg_t f = set_cf();
    row_back();
    row_text("Altitude", ALT_NAME[f.unit_alt > 2 ? 0 : f.unit_alt], A_UNIT_ALT);
    row_text("Speed", SPD_NAME[f.unit_spd > 2 ? 0 : f.unit_spd], A_UNIT_SPD);
    row_text("Distance", DIST_NAME[f.unit_dist > 2 ? 0 : f.unit_dist], A_UNIT_DIST);
}

void set_page_zoomset(void)
{
    const settings_t s = set_cs();
    flight_cfg_t f = set_cf();
    row_back();
    row_slider("Radar radius", SL_RADIUS, 5, 250, s.radius_nm);
    row_switch("Auto zoom", SW_AUTO_ZOOM, f.auto_zoom);
    if (f.auto_zoom) row_slider("Aircraft to fit", SL_AUTO_COUNT, FLIGHT_AUTO_COUNT_MIN, FLIGHT_AUTO_COUNT_MAX, f.auto_zoom_count);
    row_text("Zoom presets", ">", NAV(P_ZOOM, 0));
}

// Radar zoom presets: tap one to remove it (kept at FLIGHT_ZOOM_MIN_N or more), step the candidate, add it.
void set_page_zoom(void)
{
    flight_cfg_t f = set_cf();
    char b[24];
    row_back();
    row_heading("Presets (tap to remove)");
    for (int i = 0; i < f.zoom_n && i < FLIGHT_ZOOM_MAX_N; i++) {
        snprintf(b, sizeof(b), "%u nm", (unsigned)f.zoom_nm[i]);
        if (f.zoom_n > FLIGHT_ZOOM_MIN_N) row_text(b, "Remove", A_ZOOM_DEL + (i << 8));
        else row_text(b, "", 0);
    }
    if (f.zoom_n >= FLIGHT_ZOOM_MAX_N) {
        row_info("Five presets is the maximum. Remove one to add another.", UI_COL_MUTED);
        return;
    }
    const int cand = set_zoom_candidate(&f);
    if (cand < 0) return;  // every table radius is already a preset
    snprintf(b, sizeof(b), "%d nm", cand);
    row_text("Next value", b, A_ZOOM_NEXT);
    row_text("Add preset", b, A_ZOOM_ADD);
}

// ---------- map and weather ----------
void set_page_radar_map(void)
{
    flight_cfg_t f = set_cf();
    row_back();
    row_text("Map background", MAP_NAME[f.map_mode > 2 ? 0 : f.map_mode], A_MAPMODE);
    row_text("Map type", set_map_kind_name(f.map_kind), A_MAPKIND);  // the awake radar; the screensaver one is on its Radar look page
    if (f.map_kind != MAPK_VECTOR || f.saver_map_kind != MAPK_VECTOR) row_text("Download map now", ">", A_MAPDL);  // brightness: Radar look, per mode
    row_text("Map lines and layers", ">", NAV(P_MAPLOOK, LOOK_AWAKE));
}

void set_page_mapdl(void)
{
    row_back();
    set_add_live(UI_COL_PHOSPHOR);
    if (set_cf().map_mode == MAP_OFF) row_info("The map background is off. Turn it on in Radar > Map.", UI_COL_MUTED);
}

void set_page_weather(void)
{
    flight_cfg_t f = set_cf();
    const int ci = wx_color_preset_find(&f);
    row_back();
    row_text("Weather radar", WX_NAME[f.wx_mode > WX_AWAKE_SAVER ? WX_OFF : f.wx_mode], A_WXMODE);
    row_text("Weather colour", ci >= 0 ? WX_COLOR_PRESETS[ci].name : "Custom", A_WXCOLOR);
    row_switch("Animate weather", SW_WXANIM, f.wx_anim);
    row_info("Opacity is set per mode on Radar look.", UI_COL_MUTED);
}

// ---------- radar look (the awake radar or the screensaver radar, chosen by g_set.ctx) ----------
// The "Editing" row flips between the two; both list exactly the same rows with their own values. Only the label rank
// (which aircraft get a label) and the smooth motion are one setting for both.
void set_page_radar_look(void)
{
    const bool saver_look = g_set.ctx == LOOK_SAVER;
    flight_cfg_t f = set_cf();
    const ui_cfg_t u = set_cu();
    const radar_look_t lk = flights_look(&f, saver_look);
    row_back();
    row_text("Editing", saver_look ? "Screensaver" : "Awake", A_RADAR_MODE);
    row_text("Radar theme", vm_theme_get(*lk.theme)->name, A_THEME);
    row_slider(saver_look ? "Rings, map and clock" : "Rings and compass", SL_DETAIL, SAVER_DETAIL_MIN, SAVER_DETAIL_MAX,
               saver_look ? u.saver_detail : f.radar_detail);
    if (saver_look) row_text("Map type", set_map_kind_name(*lk.map_kind), A_SAVER_MAPKIND);
    row_text("Map brightness", set_map_preset_name(*lk.map_preset), A_MAPPRESET);
    if (*lk.map_preset == MAP_PRESET_CUSTOM && *lk.map_kind != MAPK_VECTOR)
        row_slider("Photo brightness", SL_MAPBRIGHT, 40, 250, *lk.map_bright < 40 ? 150 : *lk.map_bright);
    row_slider("Weather opacity", SL_WXOP, 20, 100, *lk.wx_opacity < 20 ? 60 : *lk.wx_opacity);
    row_text("Clock on the radar", SET_CLK_SIZE[(saver_look ? u.saver_clock_size : u.awake_clock_size) & 3],
             saver_look ? A_SAVER_CLK : A_AWAKE_CLK);
    row_text("Clock type", RADAR_CLOCK_KIND_NAMES[u.radar_clock_kind % RADAR_CLOCK_KIND_COUNT], A_RADAR_CLOCK_KIND);
    row_text("Parts shown", ">", NAV(P_RADAR_ITEMS, g_set.ctx));
    row_text("Labels and icons", ">", NAV(P_RADAR_LABELS, g_set.ctx));
    row_text("Motion", ">", NAV(P_RADAR_MOTION, g_set.ctx));
    row_text("Map lines and layers", ">", NAV(P_MAPLOOK, g_set.ctx));
}

void set_page_radar_items(void)
{
    const ui_cfg_t u = set_cu();
    flight_cfg_t f = set_cf();
    const unsigned mask = g_set.ctx == LOOK_SAVER ? u.saver_items : f.radar_items;
    row_back();
    for (int i = 0; i < RADAR_I_COUNT; i++) row_switch(radar_item_name(i), SW_ITEM0 + i, (mask >> i) & 1);
}

void set_page_radar_labels(void)
{
    char b[24];
    const bool saver_look = g_set.ctx == LOOK_SAVER;
    flight_cfg_t f = set_cf();
    const ui_cfg_t u = set_cu();
    const radar_look_t lk = flights_look(&f, saver_look);
    row_back();
    row_text("Labels", LABEL_NAME[*lk.labels > 4 ? 0 : *lk.labels], A_LABELS);
    row_text("Label rank", LABELRANK_NAME[f.label_rank > 3 ? 0 : f.label_rank], A_LABELRANK);
    row_nm_limit("Hide labels beyond", f.label_max_nm, A_LABEL_MAX_NM);
    row_nm_limit("Hide map names beyond", f.names_max_nm, A_NAMES_MAX_NM);
    row_text("Open details", f.detail_open == DETAIL_OPEN_TAP ? "Tap" : "Long press", A_DETAIL_OPEN);
    snprintf(b, sizeof(b), "%d", *lk.icon_size);
    row_text("Icon size", b, A_ICON_SIZE);
    if ((saver_look ? u.saver_items : f.radar_items) & RADAR_I_RINGS) {
        snprintf(b, sizeof(b), "%d", *lk.rings);
        row_text("Range rings", b, A_RINGS);
    }
}

void set_page_radar_motion(void)
{
    char b[24];
    flight_cfg_t f = set_cf();
    const radar_look_t lk = flights_look(&f, g_set.ctx == LOOK_SAVER);
    row_back();
    row_text("Smooth motion", SMOOTH_NAME[f.smooth < FLIGHT_SMOOTH_COUNT ? f.smooth : FLIGHT_SMOOTH_NORMAL], A_SMOOTH);
    snprintf(b, sizeof(b), "%d points", *lk.trails);
    row_text("Trail length", b, A_TRAILS);
    row_slider("Sweep turn time", SL_SWEEP_S, 25, 60, *lk.sweep_s);
    row_text("Sweep style", SWEEP_NAME[*lk.sweep_style > SWEEP_LONG ? 0 : *lk.sweep_style], A_SWEEP_STYLE);
}

// Lines of the vector map for the look in g_set.ctx. The screensaver map also has its own on/off for lines, airports and
// cities; the layer mask and line look apply to the screensaver map like to the awake one.
void set_page_maplook(void)
{
    flight_cfg_t f = set_cf();
    const bool saver_look = g_set.ctx == LOOK_SAVER;
    char b[16];
    row_back();
    row_info(saver_look ? "Map of the screensaver" : "Map of the awake radar", UI_COL_MUTED);
    const radar_look_t lk = flights_look(&f, saver_look);
    if (*lk.map_preset == MAP_PRESET_CUSTOM && *lk.map_kind != MAPK_TILES)  // the presets set the line brightness themselves
        row_slider("Overall line brightness", SL_LINEBRIGHT, 20, 200, *lk.line_bright < 20 ? 100 : *lk.line_bright);
    snprintf(b, sizeof(b), "%d", *lk.line_width < 1 || *lk.line_width > 3 ? 2 : *lk.line_width);
    row_text("Line width", b, A_LINEWIDTH);
    if (saver_look) {
        row_switch("Map lines", SW_MAPSAVER, f.map_saver);
        row_switch("Airports", SW_SAVAPT, f.saver_airports);
        row_switch("Cities", SW_SAVCITY, f.saver_cities);
    }
    row_text("Map layers", ">", NAV(P_MAPLAYERS, g_set.ctx));
}

void set_page_maplayers(void)
{
    flight_cfg_t f = set_cf();
    const radar_look_t lk = flights_look(&f, g_set.ctx == LOOK_SAVER);
    row_back();
    for (int i = 0; i < VM_L_COUNT; i++) row_switch(vm_layer_name(i), SW_LAYER0 + i, (*lk.map_layers >> i) & 1);
    if (*lk.map_preset == MAP_PRESET_CUSTOM && *lk.map_kind != MAPK_TILES) row_text("Layer brightness", ">", NAV(P_LAYERB, g_set.ctx));
}

_Static_assert(FLIGHT_LAYER_N == VM_L_COUNT, "one brightness per map layer");

// One slider per layer that is on in the edited look; the per-layer value multiplies the overall line brightness.
void set_page_layerbright(void)
{
    flight_cfg_t f = set_cf();
    const radar_look_t lk = flights_look(&f, g_set.ctx == LOOK_SAVER);
    int shown = 0;
    row_back();
    for (int i = 0; i < VM_L_COUNT; i++) {
        if (!((*lk.map_layers >> i) & 1)) continue;
        const int v = lk.layer_bright[i];
        row_slider(vm_layer_name(i), SL_LAYERB0 + i, FLIGHT_LAYER_BRIGHT_MIN, FLIGHT_LAYER_BRIGHT_MAX,
                   v < FLIGHT_LAYER_BRIGHT_MIN || v > FLIGHT_LAYER_BRIGHT_MAX ? FLIGHT_LAYER_BRIGHT_DEFAULT : v);
        shown++;
    }
    if (!shown) row_info("No layers on", UI_COL_MUTED);
    else row_text("Reset all to 100%", "", A_LAYERB_RESET);
}
