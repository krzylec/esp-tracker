// Settings pages: one builder per page (rows are added to the page list), the page table and the live text of the pages.
#include <stdio.h>
#include <string.h>
#include <time.h>
#include "settings_internal.h"
#include "gps.h"
#include "wifi_mgr.h"
#include "power.h"
#include "timesync.h"
#include "calfeed.h"
#include "maptiles.h"
#include "bg_image.h"
#include "pet_state.h"
#include "pet_skins.h"
#include "pet_bgs.h"
#include "esp_app_desc.h"
#include "esp_system.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"

#define LIVE_MAX 256
#define QR_ROW_H 176
#define QR_SIZE 140

static const char *CLK_SIZE[] = {"Off", "Small", "Medium", "Large"};
static const char *const CLOCK_POS[CLOCK_POS_COUNT] = {"Top", "Center", "Bottom"};
static const char *SAVER_MODE[] = {"Flight radar", "Clock", "Auto (night: clock)", "Pet"};
static const char *ROT_NAME[] = {"0 deg", "90 deg", "180 deg", "270 deg", "Auto"};
static const char *ALT_NAME[] = {"feet", "FL / ft", "meters"};
static const char *SPD_NAME[] = {"knots", "km/h", "mph"};
static const char *DIST_NAME[] = {"nm", "km", "miles"};
static const char *LABEL_NAME[] = {"None", "Callsign", "Type", "Altitude", "Call + alt"};
static const char *LABELRANK_NAME[] = {"Nearest", "Lowest", "Fastest", "Highest"};
static const char *MAP_NAME[] = {"Off", "After wake", "Always"};
static const char *WX_NAME[] = {"Off", "Awake", "Awake+saver"};  // indexed by WX_*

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
static const char *SWEEP_NAME[] = {"Smooth trail", "Beam only", "Dual beam", "Long tail"};
static const char *SMOOTH_NAME[FLIGHT_SMOOTH_COUNT] = {"Off", "Normal", "High", "Max"};

static void saver_name(int s, char *b, size_t n)
{
    if (s == 0) snprintf(b, n, "Off");
    else snprintf(b, n, "%d min", s / 60);
}

// ---------- live text (refreshed by the app timer) ----------
static void fmt_time(char *b, size_t n)
{
    struct tm t;
    ui_cfg_t u = set_cu();
    if (!timesync_get(&t)) { snprintf(b, n, "Time not set yet (needs Wi-Fi)"); return; }
    if (u.clock_24h) strftime(b, n, "%H:%M:%S   %Y-%m-%d", &t);
    else strftime(b, n, "%I:%M:%S %p   %Y-%m-%d", &t);
}

static void fmt_mapdl(char *b, size_t n)
{
    int done = 0, total = 0;
    maptiles_prefetch_status(&done, &total);
    if (total == 0 || done >= total) snprintf(b, n, "Map is ready for this location.\nIt works offline now.");
    else snprintf(b, n, "Downloading map tiles\n%d / %d", done, total);
}

static void fmt_location(char *b, size_t n)
{
    double la, lo;
    const char *src;
    location_get(&la, &lo, &src);
    gps_status_t g;
    gps_get_status(&g);
    char gs[64];
    if (g.sim) snprintf(gs, sizeof(gs), "GPS simulation");
    else if (!g.module_present) snprintf(gs, sizeof(gs), "GPS module not found");
    else if (g.fix == 0) snprintf(gs, sizeof(gs), "GPS searching, %d sats", g.sats);
    else snprintf(gs, sizeof(gs), "GPS %dD fix, %d sats", g.fix, g.sats);
    snprintf(b, n, "In use (%s)\n%.4f, %.4f\n%s", src, la, lo, gs);
}

static void fmt_system(char *b, size_t n)
{
    wifi_status_t w;
    wifi_mgr_get_status(&w);
    const esp_app_desc_t *d = esp_app_get_description();
    int64_t up = esp_timer_get_time() / 1000000;
    power_status_t p;
    power_get(&p);
    char bat[48] = "no battery data";
    if (p.available && p.battery) snprintf(bat, sizeof(bat), "%d%% %d.%02d V%s", p.percent, p.mv / 1000, (p.mv % 1000) / 10,
                                           p.state == POWER_CHARGING ? " charging" : "");
    else if (p.available && p.vbus) snprintf(bat, sizeof(bat), "USB power, no battery");
    char url[48] = "no network";
    if (w.sta_connected) snprintf(url, sizeof(url), "http://%s", w.ip);
    snprintf(b, n, "Firmware %s\nUp %dh %02dm\nBattery %s\nRAM %u KB   PSRAM %.1f MB\nPanel %s", d ? d->version : "?",
             (int)(up / 3600), (int)(up / 60 % 60), bat, (unsigned)(esp_get_free_heap_size() / 1024),
             heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1048576.0, url);
}

static void fmt_calendar(char *b, size_t n)
{
    calfeed_status_t st;
    calfeed_status(&st);
    if (!st.enabled) snprintf(b, n, "Calendar sync is off");
    else if (st.last_error[0]) snprintf(b, n, "%u events\n%s", (unsigned)st.events, st.last_error);
    else if (st.last_sync <= 0) snprintf(b, n, "Waiting for the first sync");
    else snprintf(b, n, "%u events, %u source(s) OK", (unsigned)st.events, (unsigned)st.sources_ok);
}

// The former GPS app: status, satellites, position, UTC, frame counters, link and the last NMEA sentence type.
static void fmt_gps(char *b, size_t n)
{
    gps_status_t g;
    gps_get_status(&g);
    const char *st;
    if (g.sim) st = "SIMULATION";
    else if (!g.module_present) st = "No GPS module";
    else if (!g.frames_recent) st = "Module found, no data";
    else if (g.fix == 0) st = "Searching satellites";
    else st = g.fix == 3 ? "Fix 3D" : "Fix 2D";

    char lines[GPS_RECENT_LINES][GPS_LINE_MAX];
    int cnt = gps_get_recent(lines, GPS_RECENT_LINES);
    char nm[16] = "";
    if (cnt > 0) {
        strlcpy(nm, lines[cnt - 1], sizeof(nm));
        char *c = strchr(nm, ',');
        if (c) *c = 0;  // keep only the sentence type, e.g. $GPGGA
    }
    if (g.module_present) {
        snprintf(b, n, "%s\nSat: %d  HDOP: %.1f\n%.5f  %.5f\nalt %.0f m  UTC %s\nframes ok/bad: %u/%u\n%s%s\n%s", st, g.sats, g.hdop,
                 g.lat, g.lon, g.alt_m, g.utc, (unsigned)g.frames_ok, (unsigned)g.frames_bad, g.link,
                 g.frames_recent ? "" : "\nConnect antenna, go outside", nm[0] ? nm : "NMEA: none");
    } else {
        snprintf(b, n, "%s\nModule not responding\n%s\nor enable simulation\n%s", st, g.link, nm[0] ? nm : "NMEA: none");
    }
}

void set_live_text(char *b, size_t n)
{
    b[0] = 0;
    if (set_wifi_live_text(g_set.page, b, n)) return;
    switch (g_set.page) {
    case P_CLOCK: fmt_time(b, n); break;
    case P_MAPDL: fmt_mapdl(b, n); break;
    case P_LOCATION: fmt_location(b, n); break;
    case P_SYSTEM: fmt_system(b, n); break;
    case P_CALENDAR: fmt_calendar(b, n); break;
    case P_GPS: fmt_gps(b, n); break;
    default: break;
    }
}

lv_obj_t *set_add_live(uint32_t col)
{
    char b[LIVE_MAX];
    set_live_text(b, sizeof(b));
    g_set.live = row_info(b, col);
    return g_set.live;
}

// ---------- pages ----------
static void build_main(void)
{
    row_text("Info", ">", NAV(P_SYSTEM, 0));
    row_text("Display", ">", NAV(P_DISPLAY, 0));
    row_text("Screensaver", ">", NAV(P_SAVER, 0));
    row_text("Radar look", ">", NAV(P_RADAR, LOOK_AWAKE));
    row_text("Clock & time", ">", NAV(P_CLOCK, 0));
    row_text("Wi-Fi", ">", NAV(P_WIFI, 0));
    row_text("Flights & map", ">", NAV(P_FLIGHTS, 0));
    row_text("Location", ">", NAV(P_LOCATION, 0));
    row_text("GPS", ">", NAV(P_GPS, 0));
    row_text("Calendar", ">", NAV(P_CALENDAR, 0));
}

static void build_display(void)
{
    char b[40];
    settings_t s = set_cs();
    ui_cfg_t u = set_cu();
    row_back();
    row_slider("Brightness", SL_BRIGHT, 1, 100, s.brightness);
    row_switch("Night mode", SW_NIGHT, u.night_on);
    if (u.night_on) {
        snprintf(b, sizeof(b), "%02d:00", u.night_start_h);
        row_text("Night starts", b, A_NIGHT_START);
        snprintf(b, sizeof(b), "%02d:00", u.night_end_h);
        row_text("Night ends", b, A_NIGHT_END);
        row_slider("Night brightness", SL_NIGHT_BRIGHT, 1, 100, u.night_bright);
        row_switch("No requests (SIM)", SW_NIGHT_SIM, u.night_sim);
        row_switch("Hide home time", SW_NIGHT_HOME, u.night_hide_home);
        row_switch("Hide saver clock", SW_NIGHT_SAVCLK, u.night_hide_saver_clock);
        row_switch("Hide saver labels", SW_NIGHT_RTEXT, u.night_hide_radar_text);
    }
    row_switch("Pixel cleaning", SW_PCLEAN, u.pclean_on);
    if (u.pclean_on) {
        snprintf(b, sizeof(b), "%02d:00", u.pclean_h);
        row_text("Cleaning starts", b, A_PCLEAN_H);
        row_slider("Cleaning length", SL_PCLEAN_MIN, PCLEAN_MIN_MIN, PCLEAN_MIN_MAX, u.pclean_min);
    }
    row_text("Clean screen now", ">", NAV(P_PCLEAN_CONFIRM, 0));
    row_text("Rotation", ROT_NAME[s.rotation > 4 ? 0 : s.rotation], A_ROT);
    if (s.rotation == 4) row_info("Auto rotation is calibrated in the web panel (Display tab)", UI_COL_MUTED);
    row_slider("Speaker volume", SL_VOLUME, 0, 100, u.volume);
    row_text("Screen fit", ">", NAV(P_FIT, 0));
    row_text("Backgrounds", ">", NAV(P_BG, 0));
}

// Background pictures: on / off and dim per slot, and what is stored. The files are uploaded from the web panel (Display tab).
static const char *const BG_SLOT_NAME[BG_SLOTS] = {"Radar", "Radar screensaver", "Home", "Home / clock saver"};

static void build_bg(void)
{
    char b[96];
    const ui_cfg_t u = set_cu();
    row_back();
    for (int i = 0; i < BG_SLOTS; i++) {
        bg_info_t bi;
        bg_image_info(i, &bi);
        if (!bi.present) snprintf(b, sizeof(b), "No picture: upload it in the web panel");
        else if (!bi.ok) snprintf(b, sizeof(b), "%.80s", bi.err);
        else if (bi.frames > 1) snprintf(b, sizeof(b), "GIF %ux%u, %u frames, %u KB", bi.w, bi.h, bi.frames, (unsigned)((bi.bytes + 512) / 1024));
        else snprintf(b, sizeof(b), "%s %ux%u, %u KB", bi.kind[0] == 'g' ? "GIF" : "PNG", bi.w, bi.h, (unsigned)((bi.bytes + 512) / 1024));
        row_heading(BG_SLOT_NAME[i]);
        row_info(b, bi.present && !bi.ok ? UI_COL_AMBER : UI_COL_MUTED);
        row_switch("Show", SW_BG0 + i, (u.bg_on >> i) & 1);
        row_slider("Dim", SL_BG0 + i, 0, 100, u.bg_dim[i]);
    }
}

// When the screensaver starts, what it shows and how bright. Backlight dims the whole panel; what the radar draws in it
// is edited on the Radar look page (the "Screensaver" side).
static void build_saver(void)
{
    char b[40];
    settings_t s = set_cs();
    ui_cfg_t u = set_cu();
    row_back();
    saver_name(s.saver_s, b, sizeof(b));
    row_text("Starts after", b, A_SAVER_T);
    row_text("Shows", SAVER_MODE[u.saver_mode], A_SAVER_MODE);
    row_slider("Backlight", SL_SAVER_DIM, 5, 100, u.saver_dim);
    row_text("Clock", CLK_SIZE[u.saver_clock_size], A_SAVER_CLK);
    row_text("Pet skin", pet_skin_name(pet_state_get_skin()), A_PET_SKIN);  // applies when the Pet app opens next
    row_text("Pet background", pet_bg_name(pet_state_get_bg()), A_PET_BG);
    row_text("Pet motion", pet_state_get_motion() ? "On" : "Off", A_PET_MOTION);
    row_text("Radar look", ">", NAV(P_RADAR, LOOK_SAVER));
}

// the radar parts (RADAR_I_*) of the look being edited
static void row_items(unsigned mask)
{
    for (int i = 0; i < RADAR_I_COUNT; i++) row_switch(radar_item_name(i), SW_ITEM0 + i, (mask >> i) & 1);
}

// The one place for the look of the radar. The "Editing" row flips between the awake radar and the screensaver radar; both
// sides list exactly the same rows, with their own values. Only the label rank (which aircraft get a label) is one setting.
static void build_radar(void)
{
    char b[24];
    const bool saver_look = g_set.ctx == LOOK_SAVER;
    flight_cfg_t f = set_cf();
    ui_cfg_t u = set_cu();
    const radar_look_t lk = flights_look(&f, saver_look);
    const unsigned items = saver_look ? u.saver_items : f.radar_items;
    row_back();
    row_text("Editing", saver_look ? "Screensaver" : "Awake", A_RADAR_MODE);
    row_heading("Shown");
    row_items(items);
    row_heading("Look");
    if (items & RADAR_I_RINGS) {
        snprintf(b, sizeof(b), "%d", *lk.rings);
        row_text("Range rings", b, A_RINGS);
    }
    row_text("Labels", LABEL_NAME[*lk.labels > 4 ? 0 : *lk.labels], A_LABELS);
    row_text("Label rank", LABELRANK_NAME[f.label_rank > 3 ? 0 : f.label_rank], A_LABELRANK);
    row_text("Smooth motion", SMOOTH_NAME[f.smooth < FLIGHT_SMOOTH_COUNT ? f.smooth : FLIGHT_SMOOTH_NORMAL], A_SMOOTH);  // one setting for both looks
    snprintf(b, sizeof(b), "%d", *lk.icon_size);
    row_text("Icon size", b, A_ICON_SIZE);
    snprintf(b, sizeof(b), "%d points", *lk.trails);
    row_text("Trail length", b, A_TRAILS);
    row_slider("Sweep turn time", SL_SWEEP_S, 25, 60, *lk.sweep_s);
    row_text("Sweep style", SWEEP_NAME[*lk.sweep_style > SWEEP_LONG ? 0 : *lk.sweep_style], A_SWEEP_STYLE);
    row_text("Radar theme", vm_theme_get(*lk.theme)->name, A_THEME);
    row_slider(saver_look ? "Rings, map and clock" : "Rings and compass", SL_DETAIL, SAVER_DETAIL_MIN, SAVER_DETAIL_MAX,
               saver_look ? u.saver_detail : f.radar_detail);
    row_text("Map lines and layers", ">", NAV(P_MAPLOOK, g_set.ctx));
}

static void build_fit(void)
{
    ui_cfg_t u = set_cu();
    row_back();
    row_info("Move the amber ring until it touches the glass edge all around. Shift moves the whole picture on every screen.", UI_COL_MUTED);
    fit_preview_begin(u.fit_inset, u.fit_dx, u.fit_dy);
    row_slider("Edge margin", SL_FIT, 0, 45, u.fit_inset);
    row_slider("Shift right", SL_FITX, 0, 40, u.fit_dx + 20);
    row_slider("Shift down", SL_FITY, 0, 40, u.fit_dy + 20);
}

static void build_clock(void)
{
    ui_cfg_t u = set_cu();
    row_back();
    set_add_live(UI_COL_PHOSPHOR);
    row_text("Time zone", settings_tz_name(u.tz), A_TZ);
    row_switch("24-hour clock", SW_24H, u.clock_24h);
    row_text("Clock style", u.clock_style ? "Analog" : "Digital", A_STYLE);
    row_text("Clock position", CLOCK_POS[u.clock_pos % CLOCK_POS_COUNT], A_CLOCK_POS);
    row_text("Radar clock position", CLOCK_POS[u.radar_clock_pos % CLOCK_POS_COUNT], A_RADAR_CLOCK_POS);
    row_switch("Show seconds", SW_SECONDS, u.show_seconds);
    row_switch("Time on home screen", SW_HOMECLK, u.home_clock);
    row_switch("Open Clock by tapping the time", SW_CLOCK_TAP, u.clock_tap);
    if (u.clock_tap) {
        const bool tappable = u.home_clock && !u.night_hide_home;
        row_info(tappable ? "The Clock tile is then hidden from the menu."
                          : "The Clock tile stays while the time is hidden (switch off, or hidden at night).",
                 UI_COL_MUTED);
    }
}

static void build_flights_feed(const settings_t *s, const flight_cfg_t *f)
{
    row_slider("Radar radius", SL_RADIUS, 5, 250, s->radius_nm);
    row_switch("Auto zoom", SW_AUTO_ZOOM, f->auto_zoom);
    if (f->auto_zoom) row_slider("Aircraft to fit", SL_AUTO_COUNT, FLIGHT_AUTO_COUNT_MIN, FLIGHT_AUTO_COUNT_MAX, f->auto_zoom_count);
    row_text("Zoom presets", ">", NAV(P_ZOOM, 0));
    row_slider("Update every", SL_REFRESH, 5, 120, s->refresh_s);
    row_slider("Max aircraft", SL_MAXAC, 5, FLIGHTS_MAX, f->max_aircraft);
    row_text("Data source", flights_source_name(f->source), A_FEED);
    row_switch("Only this source", SW_FEED_STRICT, f->source_strict);
    row_text("Altitude", ALT_NAME[f->unit_alt > 2 ? 0 : f->unit_alt], A_UNIT_ALT);
    row_text("Speed", SPD_NAME[f->unit_spd > 2 ? 0 : f->unit_spd], A_UNIT_SPD);
    row_text("Distance", DIST_NAME[f->unit_dist > 2 ? 0 : f->unit_dist], A_UNIT_DIST);
}

static void build_flights_map(const settings_t *s, const flight_cfg_t *f)
{
    row_text("Radar look", ">", NAV(P_RADAR, LOOK_AWAKE));
    row_text("Map background", MAP_NAME[f->map_mode > 2 ? 0 : f->map_mode], A_MAPMODE);
    row_text("Map type", f->map_kind == MAPK_TILES ? "Satellite" : "Vector", A_MAPKIND);
    if (f->map_kind != MAPK_VECTOR) {
        row_slider("Map brightness", SL_MAPBRIGHT, 40, 250, f->map_bright < 40 ? 150 : f->map_bright);
        row_text("Download map now", ">", A_MAPDL);
    }
    row_text("Weather radar", WX_NAME[f->wx_mode > WX_AWAKE_SAVER ? WX_OFF : f->wx_mode], A_WXMODE);
    {
        const int ci = wx_color_preset_find(f);
        row_text("Weather colour", ci >= 0 ? WX_COLOR_PRESETS[ci].name : "Custom", A_WXCOLOR);
    }
    row_slider("Weather opacity", SL_WXOP, 20, 100, f->wx_opacity < 20 ? 60 : f->wx_opacity);
    row_switch("Animate weather", SW_WXANIM, f->wx_anim);
    row_switch("Demo data", SW_DEMO, s->flights_demo);
    row_slider("Demo aircraft", SL_DEMOCNT, FLIGHT_DEMO_MIN, FLIGHT_DEMO_MAX, f->demo_count);
}

static void build_flights(void)
{
    settings_t s = set_cs();
    flight_cfg_t f = set_cf();
    row_back();
    build_flights_feed(&s, &f);
    build_flights_map(&s, &f);
}

// Lines and layers of the vector map for the look in g_set.ctx. The screensaver map also has its own on/off for lines,
// airports and cities (it is drawn dim, only the items asked for).
static void build_maplook(void)
{
    flight_cfg_t f = set_cf();
    const bool saver_look = g_set.ctx == LOOK_SAVER;
    char b[16];
    row_back();
    row_info(saver_look ? "Map of the screensaver" : "Map of the awake radar", UI_COL_MUTED);
    const radar_look_t lk = flights_look(&f, saver_look);
    row_slider("Line brightness", SL_LINEBRIGHT, 20, 200, *lk.line_bright < 20 ? 100 : *lk.line_bright);
    snprintf(b, sizeof(b), "%d", *lk.line_width < 1 || *lk.line_width > 3 ? 2 : *lk.line_width);
    row_text("Line width", b, A_LINEWIDTH);
    if (saver_look) {
        row_switch("Map lines", SW_MAPSAVER, f.map_saver);
        row_switch("Airports", SW_SAVAPT, f.saver_airports);
        row_switch("Cities", SW_SAVCITY, f.saver_cities);
    }
    if (!saver_look || f.map_saver) {
        for (int i = 0; i < VM_L_COUNT; i++) row_switch(vm_layer_name(i), SW_LAYER0 + i, (*lk.map_layers >> i) & 1);
    }
}

static void build_mapdl(void)
{
    row_back();
    set_add_live(UI_COL_PHOSPHOR);
    if (set_cf().map_mode == MAP_OFF) row_info("The map background is off. Turn it on in Flights & map.", UI_COL_MUTED);
}

static void build_location(void)
{
    settings_t s = set_cs();
    row_back();
    row_text("Source", s.loc_source == LOC_GPS ? "GPS" : "Manual", A_LOCSRC);
    set_add_live(UI_COL_PHOSPHOR);
    row_info("Set the coordinates in the web panel (Location tab)", UI_COL_MUTED);
}

static void build_gps(void)
{
    gps_status_t g;
    gps_get_status(&g);
    row_back();
    set_add_live(UI_COL_TEXT);
    row_switch("Simulation", SW_GPS_SIM, g.sim);
}

static void build_system(void)
{
    wifi_status_t w;
    wifi_mgr_get_status(&w);
    row_back();
    set_add_live(UI_COL_TEXT);
    if (w.sta_connected) {  // QR code that opens the web panel (the former Info app)
        lv_obj_t *r = row_base(QR_ROW_H);
        lv_obj_t *q = app_make_qr(r, QR_SIZE);
        lv_obj_center(q);
        char url[40];
        snprintf(url, sizeof(url), "http://%s", w.ip);
        lv_qrcode_update(q, url, strlen(url));
        row_info("Scan to open the web panel (or tracker.local)", UI_COL_MUTED);
    }
    row_text("Sound test", ">", A_SOUND);  // plays the short test sound at the saved volume
    row_text("Restart", ">", NAV(P_CONFIRM, 0));
    row_info("Maps: Natural Earth, OurAirports (public domain); tiles: Esri, HERE, Garmin, OpenStreetMap contributors. Weather: RainViewer.", UI_COL_MUTED);
}

static void build_confirm(void)
{
    row_info("Restart the board now?", UI_COL_TEXT);
    row_text("Restart", "", A_RESTART);
    row_text("Cancel", "", A_BACK);
}

static void build_calendar(void)
{
    cal_cfg_t c;
    calfeed_get(&c);
    row_back();
    set_add_live(UI_COL_TEXT);
    row_switch("Calendar sync", SW_CAL_ENABLE, c.enabled);
    row_switch("Wake screen on notification", SW_CAL_WAKE, c.wake_screen);
    row_slider("Minutes before", SL_CAL_LEAD, 1, 60, c.lead_min);
    row_slider("Refresh every", SL_CAL_REFRESH, 2, 60, c.refresh_min);
    row_info("Set the links in the web panel (Network, Calendar notifications).", UI_COL_MUTED);
    row_text("Delete calendar data", ">", NAV(P_CAL_CONFIRM, 0));
}

static void build_cal_confirm(void)
{
    row_info("Disable calendar sync and delete the saved links and all calendar data?", UI_COL_TEXT);
    row_text("Delete", "", A_CAL_WIPE);
    row_text("Cancel", "", A_BACK);
}

static void build_pclean_confirm(void)
{
    row_info("Starts a colour cycle of about 1 minute. Touch the screen to stop it.", UI_COL_TEXT);
    row_text("Start", "", A_PCLEAN_NOW);
    row_text("Back", "", A_BACK);
}

// Radar zoom presets: tap one to remove it (kept at FLIGHT_ZOOM_MIN_N or more), step the candidate, add it.
static void build_zoom(void)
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

typedef struct {
    const char *title;
    void (*build)(void);
} page_def_t;

static const page_def_t PAGES[P_COUNT] = {
    [P_MAIN] = {"Settings", build_main},       [P_DISPLAY] = {"Display", build_display},      [P_CLOCK] = {"Clock", build_clock},
    [P_WIFI] = {"Wi-Fi", set_page_wifi},       [P_SCAN] = {"Networks", set_page_scan},        [P_PASS] = {"Password", set_page_pass},
    [P_NET] = {"Network", set_page_net},       [P_CONNECT] = {"Wi-Fi", set_page_connect},     [P_FLIGHTS] = {"Flights", build_flights},
    [P_MAPDL] = {"Map", build_mapdl},          [P_LOCATION] = {"Location", build_location},   [P_SYSTEM] = {"Info", build_system},
    [P_CONFIRM] = {"Restart", build_confirm},  [P_FIT] = {"Screen fit", build_fit},           [P_MAPLOOK] = {"Map look", build_maplook},
    [P_SAVER] = {"Screensaver", build_saver},  [P_CALENDAR] = {"Calendar", build_calendar},   [P_CAL_CONFIRM] = {"Delete", build_cal_confirm},
    [P_PCLEAN_CONFIRM] = {"Clean screen", build_pclean_confirm}, [P_BG] = {"Backgrounds", build_bg},
    [P_GPS] = {"GPS", build_gps},              [P_RADAR] = {"Radar look", build_radar},
    [P_ZOOM] = {"Zoom presets", build_zoom},
};

void set_build(page_t p)
{
    if (p >= P_COUNT || !PAGES[p].build) p = P_MAIN;
    set_title(PAGES[p].title, UI_COL_PHOSPHOR);
    PAGES[p].build();
}
