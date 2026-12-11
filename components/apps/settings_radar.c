// Settings pages of the radar: hub, feed, units, zoom, map, weather, look (parts, labels, motion) and the vector map look.
#include <stdio.h>
#include <string.h>
#include "settings_internal.h"

// Tables of on-screen value names: [value][language], read with i18n_pick().
// indexed by ui_cfg_t.radar_clock_kind (RADAR_CLOCK_*)
static const char *const RADAR_CLOCK_KIND_NAMES[RADAR_CLOCK_KIND_COUNT][LANG_COUNT] = {
    I18N_PAIR("Digital", "Cyfrowy"), I18N_PAIR("Analog", "Analogowy"), I18N_PAIR("Both", "Oba")};

static const char *const ALT_NAME[][LANG_COUNT] = {I18N_PAIR("feet", "stopy"), I18N_PAIR("FL / ft", "FL / ft"), I18N_PAIR("meters", "metry")};
static const char *const SPD_NAME[][LANG_COUNT] = {I18N_PAIR("knots", "węzły"), I18N_PAIR("km/h", "km/h"), I18N_PAIR("mph", "mph")};
static const char *const DIST_NAME[][LANG_COUNT] = {I18N_PAIR("nm", "nm"), I18N_PAIR("km", "km"), I18N_PAIR("miles", "mile")};
static const char *const LABEL_NAME[][LANG_COUNT] = {
    I18N_PAIR("None", "Brak"), I18N_PAIR("Callsign", "Lot"), I18N_PAIR("Type", "Typ"), I18N_PAIR("Altitude", "Wysokość"),
    I18N_PAIR("Call + alt", "Lot + wys.")};
static const char *const LABELRANK_NAME[][LANG_COUNT] = {
    I18N_PAIR("Nearest", "Najbliższe"), I18N_PAIR("Lowest", "Najniższe"), I18N_PAIR("Fastest", "Najszybsze"),
    I18N_PAIR("Highest", "Najwyższe")};
static const char *const MAP_NAME[][LANG_COUNT] = {I18N_PAIR("Off", "Wył."), I18N_PAIR("After wake", "Po wybudz."), I18N_PAIR("Always", "Zawsze")};
static const char *const WX_NAME[][LANG_COUNT] = {  // indexed by WX_*
    I18N_PAIR("Off", "Wył."), I18N_PAIR("Awake", "Aktywny"), I18N_PAIR("Awake+saver", "Oba")};
static const char *const SWEEP_NAME[][LANG_COUNT] = {
    I18N_PAIR("Smooth trail", "Gładki ślad"), I18N_PAIR("Beam only", "Sama wiązka"), I18N_PAIR("Dual beam", "Dwie wiązki"),
    I18N_PAIR("Long tail", "Długi ogon")};
static const char *const SMOOTH_NAME[FLIGHT_SMOOTH_COUNT][LANG_COUNT] = {
    I18N_PAIR("Off", "Wył."), I18N_PAIR("Normal", "Normalna"), I18N_PAIR("High", "Wysoka"), I18N_PAIR("Max", "Maks.")};
// RADAR_I_* bit order; the English names also go to the web panel through radar_item_name()
static const char *const RADAR_ITEM_PL[RADAR_I_COUNT] = {"Samoloty", "Opisy samolotów", "Ślady", "Przemiatanie",
                                                         "Okręgi zasięgu", "Kompas i odległości", "Moja pozycja"};
// VM_L_* bit order and the vectormap theme order; the English names (vm_layer_name, vm_theme_t.name) also go to the web panel
static const char *const LAYER_PL[VM_L_COUNT] = {"Linie brzegowe", "Granice państw", "Regiony", "Rzeki", "Jeziora",
                                                 "Drogi", "Pasy startowe", "Miasta", "Lotniska"};
static const char *const THEME_PL[] = {"Klasyczny", "Vaporwave", "Fosfor", "Bursztyn", "Lodowy", "Mono", "Zachód"};

static const char *layer_label(int i) { return i18n_is_pl() ? LAYER_PL[i] : vm_layer_name(i); }

static const char *theme_label(int i)
{
    const int n = (int)(sizeof(THEME_PL) / sizeof(THEME_PL[0]));
    return i18n_is_pl() && i >= 0 && i < n ? THEME_PL[i] : vm_theme_get(i)->name;  // a theme added later shows its English name
}

const wx_color_preset_t WX_COLOR_PRESETS[] = {
    {I18N_PAIR("Radar colours", "Kolory radaru"), WX_COLOR_RAINVIEWER, {0, 0, 0}},
    {I18N_PAIR("Gray", "Szary"), WX_COLOR_GRAY, {0, 0, 0}},
    {I18N_PAIR("White", "Biały"), WX_COLOR_CUSTOM, {0xF0, 0xF0, 0xF0}},
    {I18N_PAIR("Cyan", "Cyjan"), WX_COLOR_CUSTOM, {0x30, 0xD0, 0xE8}},
    {I18N_PAIR("Blue", "Niebieski"), WX_COLOR_CUSTOM, {0x40, 0x70, 0xFF}},
    {I18N_PAIR("Orange", "Pomarańcz"), WX_COLOR_CUSTOM, {0xFF, 0x98, 0x20}},
    {I18N_PAIR("Green", "Zielony"), WX_COLOR_CUSTOM, {0x40, 0xE0, 0x60}},
    {I18N_PAIR("Pink", "Różowy"), WX_COLOR_CUSTOM, {0xFF, 0x70, 0xB8}},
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

static const struct { uint8_t kind; const char *name[LANG_COUNT]; } MAP_KINDS[] = {  // cycle order of the Map type rows
    {MAPK_VECTOR, I18N_PAIR("Vector", "Wektorowa")}, {MAPK_TILES, I18N_PAIR("Satellite", "Satelitarna")},
    {MAPK_BOTH, I18N_PAIR("Satellite + lines", "Sat. + linie")},
};
#define MAP_KIND_N ((int)(sizeof(MAP_KINDS) / sizeof(MAP_KINDS[0])))
static const char *const MAP_PRESET_NAMES[MAP_PRESET_COUNT][LANG_COUNT] = {  // indexed by MAP_PRESET_*
    [MAP_PRESET_VDARK] = I18N_PAIR("Very dark", "B. ciemna"), [MAP_PRESET_DARK] = I18N_PAIR("Dark", "Ciemna"),
    [MAP_PRESET_NORMAL] = I18N_PAIR("Normal", "Normalna"),
    [MAP_PRESET_LIGHT] = I18N_PAIR("Light", "Jasna"), [MAP_PRESET_VLIGHT] = I18N_PAIR("Very light", "B. jasna"),
    [MAP_PRESET_CUSTOM] = I18N_PAIR("Custom", "Własna"),
};

const char *set_map_kind_name(uint8_t kind)
{
    for (int i = 0; i < MAP_KIND_N; i++) if (MAP_KINDS[i].kind == kind) return i18n_pick(MAP_KINDS[i].name);
    return i18n_pick(MAP_KINDS[0].name);  // a removed or unknown value is shown (and treated by the core) as Vector
}

uint8_t set_map_kind_next(uint8_t kind)
{
    int cur = 0;
    for (int i = 0; i < MAP_KIND_N; i++) if (MAP_KINDS[i].kind == kind) cur = i;
    return MAP_KINDS[(cur + 1) % MAP_KIND_N].kind;
}

const char *set_map_preset_name(uint8_t preset)
{
    return i18n_pick(MAP_PRESET_NAMES[preset < MAP_PRESET_COUNT ? preset : MAP_PRESET_NORMAL]);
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
    else snprintf(b, sizeof(b), "%s", TR("Off", "Wył."));
    row_text(label, b, action);
}

// ---------- hub and data pages ----------
void set_page_radar_hub(void)
{
    row_back();
    row_text(TR("Feed & units", "Dane i jednostki"), ">", NAV(P_FEED, 0));
    row_text(TR("Map", "Mapa"), ">", NAV(P_RADAR_MAP, 0));
    row_text(TR("Radar look", "Wygląd radaru"), ">", NAV(P_RADAR, LOOK_AWAKE));
    row_text(TR("Weather", "Pogoda"), ">", NAV(P_WEATHER, 0));
    row_text(TR("Zoom", "Powiększenie"), ">", NAV(P_ZOOMSET, 0));
}

void set_page_feed(void)
{
    const settings_t s = set_cs();
    flight_cfg_t f = set_cf();
    row_back();
    row_slider(TR("Update every", "Odświeżaj co"), SL_REFRESH, 5, 120, s.refresh_s);
    row_slider(TR("Max aircraft", "Maks. samolotów"), SL_MAXAC, 5, FLIGHTS_MAX, f.max_aircraft);
    row_text(TR("Data source", "Źródło danych"), flights_source_name(f.source), A_FEED);
    row_switch(TR("Only this source", "Tylko to źródło"), SW_FEED_STRICT, f.source_strict);
    row_text(TR("Units", "Jednostki"), ">", NAV(P_UNITS, 0));
    row_switch(TR("Demo data", "Dane demo"), SW_DEMO, s.flights_demo);
    row_slider(TR("Demo aircraft", "Samoloty demo"), SL_DEMOCNT, FLIGHT_DEMO_MIN, FLIGHT_DEMO_MAX, f.demo_count);
}

void set_page_units(void)
{
    flight_cfg_t f = set_cf();
    row_back();
    row_text(TR("Altitude", "Wysokość"), i18n_pick(ALT_NAME[f.unit_alt > 2 ? 0 : f.unit_alt]), A_UNIT_ALT);
    row_text(TR("Speed", "Prędkość"), i18n_pick(SPD_NAME[f.unit_spd > 2 ? 0 : f.unit_spd]), A_UNIT_SPD);
    row_text(TR("Distance", "Odległość"), i18n_pick(DIST_NAME[f.unit_dist > 2 ? 0 : f.unit_dist]), A_UNIT_DIST);
}

void set_page_zoomset(void)
{
    const settings_t s = set_cs();
    flight_cfg_t f = set_cf();
    row_back();
    row_slider(TR("Radar radius", "Zasięg radaru"), SL_RADIUS, 5, 250, s.radius_nm);
    row_switch(TR("Auto zoom", "Automatyczne"), SW_AUTO_ZOOM, f.auto_zoom);
    if (f.auto_zoom) row_slider(TR("Aircraft to fit", "Samolotów w kadrze"), SL_AUTO_COUNT, FLIGHT_AUTO_COUNT_MIN, FLIGHT_AUTO_COUNT_MAX, f.auto_zoom_count);
    row_text(TR("Zoom presets", "Poziomy powiększenia"), ">", NAV(P_ZOOM, 0));
}

// Radar zoom presets: tap one to remove it (kept at FLIGHT_ZOOM_MIN_N or more), step the candidate, add it.
void set_page_zoom(void)
{
    flight_cfg_t f = set_cf();
    char b[24];
    row_back();
    row_heading(TR("Presets (tap to remove)", "Poziomy (dotknij, by usunąć)"));
    for (int i = 0; i < f.zoom_n && i < FLIGHT_ZOOM_MAX_N; i++) {
        snprintf(b, sizeof(b), "%u nm", (unsigned)f.zoom_nm[i]);
        if (f.zoom_n > FLIGHT_ZOOM_MIN_N) row_text(b, TR("Remove", "Usuń"), A_ZOOM_DEL + (i << 8));
        else row_text(b, "", 0);
    }
    if (f.zoom_n >= FLIGHT_ZOOM_MAX_N) {
        row_info(TR("Five presets is the maximum. Remove one to add another.", "Maksymalnie pięć poziomów. Usuń jeden, aby dodać nowy."), UI_COL_MUTED);
        return;
    }
    const int cand = set_zoom_candidate(&f);
    if (cand < 0) return;  // every table radius is already a preset
    snprintf(b, sizeof(b), "%d nm", cand);
    row_text(TR("Next value", "Następna wartość"), b, A_ZOOM_NEXT);
    row_text(TR("Add preset", "Dodaj poziom"), b, A_ZOOM_ADD);
}

// ---------- map and weather ----------
void set_page_radar_map(void)
{
    flight_cfg_t f = set_cf();
    row_back();
    row_text(TR("Map background", "Tło mapy"), i18n_pick(MAP_NAME[f.map_mode > 2 ? 0 : f.map_mode]), A_MAPMODE);
    row_text(TR("Map type", "Typ mapy"), set_map_kind_name(f.map_kind), A_MAPKIND);  // the awake radar; the screensaver one is on its Radar look page
    if (f.map_kind != MAPK_VECTOR || f.saver_map_kind != MAPK_VECTOR) row_text(TR("Download map now", "Pobierz mapę teraz"), ">", A_MAPDL);  // brightness: Radar look, per mode
    row_text(TR("Map lines and layers", "Linie i warstwy mapy"), ">", NAV(P_MAPLOOK, LOOK_AWAKE));
}

void set_page_mapdl(void)
{
    row_back();
    set_add_live(UI_COL_PHOSPHOR);
    if (set_cf().map_mode == MAP_OFF) row_info(TR("The map background is off. Turn it on in Radar > Map.", "Tło mapy jest wyłączone. Włącz je w Radar > Mapa."), UI_COL_MUTED);
}

void set_page_weather(void)
{
    flight_cfg_t f = set_cf();
    const int ci = wx_color_preset_find(&f);
    row_back();
    row_text(TR("Weather radar", "Radar opadów"), i18n_pick(WX_NAME[f.wx_mode > WX_AWAKE_SAVER ? WX_OFF : f.wx_mode]), A_WXMODE);
    row_text(TR("Weather colour", "Kolor opadów"), ci >= 0 ? i18n_pick(WX_COLOR_PRESETS[ci].name) : TR("Custom", "Własny"), A_WXCOLOR);
    row_switch(TR("Animate weather", "Animuj opady"), SW_WXANIM, f.wx_anim);
    row_info(TR("Opacity is set per mode on Radar look.", "Przezroczystość ustawiasz osobno dla trybu w Wyglądzie radaru."), UI_COL_MUTED);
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
    row_text(TR("Editing", "Edytujesz"), saver_look ? TR("Screensaver", "Wygaszacz") : TR("Awake", "Aktywny"), A_RADAR_MODE);
    row_text(TR("Radar theme", "Motyw radaru"), theme_label(*lk.theme), A_THEME);
    row_slider(saver_look ? TR("Rings, map and clock", "Okręgi, mapa i zegar") : TR("Rings and compass", "Okręgi i kompas"), SL_DETAIL, SAVER_DETAIL_MIN, SAVER_DETAIL_MAX,
               saver_look ? u.saver_detail : f.radar_detail);
    if (saver_look) row_text(TR("Map type", "Typ mapy"), set_map_kind_name(*lk.map_kind), A_SAVER_MAPKIND);
    row_text(TR("Map brightness", "Jasność mapy"), set_map_preset_name(*lk.map_preset), A_MAPPRESET);
    if (*lk.map_preset == MAP_PRESET_CUSTOM && *lk.map_kind != MAPK_VECTOR)
        row_slider(TR("Photo brightness", "Jasność zdjęć"), SL_MAPBRIGHT, 40, 250, *lk.map_bright < 40 ? 150 : *lk.map_bright);
    row_slider(TR("Weather opacity", "Krycie opadów"), SL_WXOP, 20, 100, *lk.wx_opacity < 20 ? 60 : *lk.wx_opacity);
    row_text(TR("Clock on the radar", "Zegar na radarze"), i18n_pick(SET_CLK_SIZE[(saver_look ? u.saver_clock_size : u.awake_clock_size) & 3]),
             saver_look ? A_SAVER_CLK : A_AWAKE_CLK);
    row_text(TR("Clock type", "Typ zegara"), i18n_pick(RADAR_CLOCK_KIND_NAMES[u.radar_clock_kind % RADAR_CLOCK_KIND_COUNT]), A_RADAR_CLOCK_KIND);
    row_text(TR("Parts shown", "Widoczne elementy"), ">", NAV(P_RADAR_ITEMS, g_set.ctx));
    row_text(TR("Labels and icons", "Opisy i ikony"), ">", NAV(P_RADAR_LABELS, g_set.ctx));
    row_text(TR("Motion", "Ruch"), ">", NAV(P_RADAR_MOTION, g_set.ctx));
    row_text(TR("Map lines and layers", "Linie i warstwy mapy"), ">", NAV(P_MAPLOOK, g_set.ctx));
}

void set_page_radar_items(void)
{
    const ui_cfg_t u = set_cu();
    flight_cfg_t f = set_cf();
    const unsigned mask = g_set.ctx == LOOK_SAVER ? u.saver_items : f.radar_items;
    row_back();
    for (int i = 0; i < RADAR_I_COUNT; i++) row_switch(i18n_is_pl() ? RADAR_ITEM_PL[i] : radar_item_name(i), SW_ITEM0 + i, (mask >> i) & 1);
}

void set_page_radar_labels(void)
{
    char b[24];
    const bool saver_look = g_set.ctx == LOOK_SAVER;
    flight_cfg_t f = set_cf();
    const ui_cfg_t u = set_cu();
    const radar_look_t lk = flights_look(&f, saver_look);
    row_back();
    row_text(TR("Labels", "Opisy"), i18n_pick(LABEL_NAME[*lk.labels > 4 ? 0 : *lk.labels]), A_LABELS);
    row_text(TR("Label rank", "Opisuj najpierw"), i18n_pick(LABELRANK_NAME[f.label_rank > 3 ? 0 : f.label_rank]), A_LABELRANK);
    row_nm_limit(TR("Hide labels beyond", "Ukryj opisy za"), f.label_max_nm, A_LABEL_MAX_NM);
    row_nm_limit(TR("Hide map names beyond", "Ukryj nazwy za"), f.names_max_nm, A_NAMES_MAX_NM);
    row_text(TR("Open details", "Otwórz szczegóły"), f.detail_open == DETAIL_OPEN_TAP ? TR("Tap", "Dotyk") : TR("Long press", "Przytrzym."), A_DETAIL_OPEN);
    snprintf(b, sizeof(b), "%d", *lk.icon_size);
    row_text(TR("Icon size", "Rozmiar ikon"), b, A_ICON_SIZE);
    if ((saver_look ? u.saver_items : f.radar_items) & RADAR_I_RINGS) {
        snprintf(b, sizeof(b), "%d", *lk.rings);
        row_text(TR("Range rings", "Okręgi zasięgu"), b, A_RINGS);
    }
}

void set_page_radar_motion(void)
{
    char b[24];
    flight_cfg_t f = set_cf();
    const radar_look_t lk = flights_look(&f, g_set.ctx == LOOK_SAVER);
    row_back();
    row_text(TR("Smooth motion", "Płynny ruch"), i18n_pick(SMOOTH_NAME[f.smooth < FLIGHT_SMOOTH_COUNT ? f.smooth : FLIGHT_SMOOTH_NORMAL]), A_SMOOTH);
    snprintf(b, sizeof(b), TR("%d points", "%d pkt"), *lk.trails);
    row_text(TR("Trail length", "Długość śladu"), b, A_TRAILS);
    row_slider(TR("Sweep turn time", "Czas obrotu"), SL_SWEEP_S, 25, 60, *lk.sweep_s);
    row_text(TR("Sweep style", "Styl przemiatania"), i18n_pick(SWEEP_NAME[*lk.sweep_style > SWEEP_LONG ? 0 : *lk.sweep_style]), A_SWEEP_STYLE);
}

// Lines of the vector map for the look in g_set.ctx. The screensaver map also has its own on/off for lines, airports and
// cities; the layer mask and line look apply to the screensaver map like to the awake one.
void set_page_maplook(void)
{
    flight_cfg_t f = set_cf();
    const bool saver_look = g_set.ctx == LOOK_SAVER;
    char b[16];
    row_back();
    row_info(saver_look ? TR("Map of the screensaver", "Mapa wygaszacza") : TR("Map of the awake radar", "Mapa radaru"), UI_COL_MUTED);
    const radar_look_t lk = flights_look(&f, saver_look);
    if (*lk.map_preset == MAP_PRESET_CUSTOM && *lk.map_kind != MAPK_TILES)  // the presets set the line brightness themselves
        row_slider(TR("Overall line brightness", "Jasność linii"), SL_LINEBRIGHT, 20, 200, *lk.line_bright < 20 ? 100 : *lk.line_bright);
    snprintf(b, sizeof(b), "%d", *lk.line_width < 1 || *lk.line_width > 3 ? 2 : *lk.line_width);
    row_text(TR("Line width", "Grubość linii"), b, A_LINEWIDTH);
    if (saver_look) {
        row_switch(TR("Map lines", "Linie mapy"), SW_MAPSAVER, f.map_saver);
        row_switch(TR("Airports", "Lotniska"), SW_SAVAPT, f.saver_airports);
        row_switch(TR("Cities", "Miasta"), SW_SAVCITY, f.saver_cities);
    }
    row_text(TR("Map layers", "Warstwy mapy"), ">", NAV(P_MAPLAYERS, g_set.ctx));
}

void set_page_maplayers(void)
{
    flight_cfg_t f = set_cf();
    const radar_look_t lk = flights_look(&f, g_set.ctx == LOOK_SAVER);
    row_back();
    for (int i = 0; i < VM_L_COUNT; i++) row_switch(layer_label(i), SW_LAYER0 + i, (*lk.map_layers >> i) & 1);
    if (*lk.map_preset == MAP_PRESET_CUSTOM && *lk.map_kind != MAPK_TILES) row_text(TR("Layer brightness", "Jasność warstw"), ">", NAV(P_LAYERB, g_set.ctx));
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
        row_slider(layer_label(i), SL_LAYERB0 + i, FLIGHT_LAYER_BRIGHT_MIN, FLIGHT_LAYER_BRIGHT_MAX,
                   v < FLIGHT_LAYER_BRIGHT_MIN || v > FLIGHT_LAYER_BRIGHT_MAX ? FLIGHT_LAYER_BRIGHT_DEFAULT : v);
        shown++;
    }
    if (!shown) row_info(TR("No layers on", "Brak włączonych warstw"), UI_COL_MUTED);
    else row_text(TR("Reset all to 100%", "Przywróć 100%"), "", A_LAYERB_RESET);
}
