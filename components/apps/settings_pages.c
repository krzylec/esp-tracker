// Settings pages: one builder per page (rows are added to the page list), the page table and the live text of the pages.
#include <stdio.h>
#include <string.h>
#include <time.h>
#include "settings_internal.h"
#include "analog_face.h"
#include "gps.h"
#include "wifi_mgr.h"
#include "power.h"
#include "timesync.h"
#include "calfeed.h"
#include "maptiles.h"
#include "bg_image.h"
#include "esp_app_desc.h"
#include "esp_system.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"

#define LIVE_MAX 256
#define QR_ROW_H 176
#define QR_SIZE 140

const char *const SET_CLK_SIZE[4] = {"Off", "Small", "Medium", "Large"};  // declared in settings_internal.h
static const char *const CLOCK_POS[CLOCK_POS_COUNT] = {"Top", "Center", "Bottom", "Bouncing"};
static const char *SAVER_MODE[] = {"Flight radar", "Clock", "Auto (night: clock)"};
static const char *ROT_NAME[] = {"0 deg", "90 deg", "180 deg", "270 deg", "Auto"};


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
    case P_INFO: fmt_system(b, n); break;
    case P_CALENDAR: fmt_calendar(b, n); break;
    case P_GPS: fmt_gps(b, n); break;
    case P_METEO: set_meteo_live_text(b, n); break;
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
    row_text("Info", ">", NAV(P_INFO, 0));  // first: the QR code and the connection state are what a new owner needs
    row_text("Radar", ">", NAV(P_FLIGHTS, 0));
    row_text("Weather", ">", NAV(P_METEO, 0));
    row_text("Screen", ">", NAV(P_DISPLAY, 0));
    row_text("Screensaver", ">", NAV(P_SAVER, 0));
    row_text("Clock & time", ">", NAV(P_CLOCK, 0));
    row_text("Network", ">", NAV(P_NETMENU, 0));
    row_text("Location & GPS", ">", NAV(P_LOCATION, 0));
    row_text("System", ">", NAV(P_SYSTEM, 0));
    // the English word stays in the Polish label, so someone who does not read Polish still finds the way back
    row_text(TR("Language", "Język / Language"), i18n_lang_name(i18n_lang()), A_LANG);
}

static void build_display(void)
{
    settings_t s = set_cs();
    row_back();
    row_slider("Brightness", SL_BRIGHT, 1, 100, s.brightness);
    row_text("Rotation", ROT_NAME[s.rotation > 4 ? 0 : s.rotation], A_ROT);
    if (s.rotation == 4) row_info("Auto rotation is calibrated in the web panel (Screen)", UI_COL_MUTED);
    row_text("Night mode", ">", NAV(P_NIGHT, 0));
    row_text("Pixel cleaning", ">", NAV(P_PCLEAN, 0));
    row_text("Screen fit", ">", NAV(P_FIT, 0));
    row_text("Backgrounds", ">", NAV(P_BG, 0));
}

static void build_night(void)
{
    char b[40];
    ui_cfg_t u = set_cu();
    row_back();
    row_switch("Night mode", SW_NIGHT, u.night_on);
    if (!u.night_on) return;
    snprintf(b, sizeof(b), "%02d:00", u.night_start_h);
    row_text("Night starts", b, A_NIGHT_START);
    snprintf(b, sizeof(b), "%02d:00", u.night_end_h);
    row_text("Night ends", b, A_NIGHT_END);
    row_slider("Night brightness", SL_NIGHT_BRIGHT, 1, 100, u.night_bright);
    row_switch("No requests (SIM)", SW_NIGHT_SIM, u.night_sim);
    row_text("Hide at night", ">", NAV(P_NIGHT_HIDE, 0));
}

static void build_night_hide(void)
{
    ui_cfg_t u = set_cu();
    row_back();
    row_switch("Hide home time", SW_NIGHT_HOME, u.night_hide_home);
    row_switch("Hide saver clock", SW_NIGHT_SAVCLK, u.night_hide_saver_clock);
    row_switch("Hide saver labels", SW_NIGHT_RTEXT, u.night_hide_radar_text);
}

static void build_pclean(void)
{
    char b[40];
    ui_cfg_t u = set_cu();
    row_back();
    row_switch("Pixel cleaning", SW_PCLEAN, u.pclean_on);
    if (u.pclean_on) {
        snprintf(b, sizeof(b), "%02d:00", u.pclean_h);
        row_text("Cleaning starts", b, A_PCLEAN_H);
        row_slider("Cleaning length", SL_PCLEAN_MIN, PCLEAN_MIN_MIN, PCLEAN_MIN_MAX, u.pclean_min);
    }
    row_text("Clean screen now", ">", NAV(P_PCLEAN_CONFIRM, 0));
}

// Background pictures: one page per slot (on / off, dim, what is stored). The files are uploaded from the web panel (Screen).
static const char *const BG_SLOT_NAME[BG_SLOTS] = {"Radar", "Radar screensaver", "Home", "Home / clock saver"};
static const char *const BG_SLOT_TITLE[BG_SLOTS] = {"Radar", "Radar saver", "Home", "Home saver"};  // titles fit the round glass

static void build_bg(void)
{
    row_back();
    for (int i = 0; i < BG_SLOTS; i++) row_text(BG_SLOT_NAME[i], ">", NAV(P_BG_SLOT, i));
}

static void build_bg_slot(void)
{
    char b[96];
    const int i = g_set.ctx >= 0 && g_set.ctx < BG_SLOTS ? g_set.ctx : 0;
    const ui_cfg_t u = set_cu();
    bg_info_t bi;
    bg_image_info(i, &bi);
    if (!bi.present) snprintf(b, sizeof(b), "No picture: upload it in the web panel");
    else if (!bi.ok) snprintf(b, sizeof(b), "%.80s", bi.err);
    else if (bi.frames > 1) snprintf(b, sizeof(b), "GIF %ux%u, %u frames, %u KB", bi.w, bi.h, bi.frames, (unsigned)((bi.bytes + 512) / 1024));
    else snprintf(b, sizeof(b), "%s %ux%u, %u KB", bi.kind[0] == 'g' ? "GIF" : "PNG", bi.w, bi.h, (unsigned)((bi.bytes + 512) / 1024));
    set_title(BG_SLOT_TITLE[i], UI_COL_PHOSPHOR);
    row_back();
    row_info(b, bi.present && !bi.ok ? UI_COL_AMBER : UI_COL_MUTED);
    row_switch("Show", SW_BG0 + i, (u.bg_on >> i) & 1);
    row_slider("Dim", SL_BG0 + i, 0, 100, u.bg_dim[i]);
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
    row_text("Clock size", SET_CLK_SIZE[u.saver_clock_size & 3], A_SAVER_CLK);  // the Clock screensaver and the radar clock
    row_text("Radar look", ">", NAV(P_RADAR, LOOK_SAVER));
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
    row_text("Analog style", aface_style_name(u.analog_style), A_ANALOG_STYLE);
    static const char *const PARTS[ANALOG_HIDE_COUNT] = {"Minute marks", "Hour indices", "Numerals, 12 marker", "Second hand"};
    for (int i = 0; i < ANALOG_HIDE_COUNT; i++) row_switch(PARTS[i], SW_AH0 + i, !((u.analog_hide >> i) & 1));
    row_switch("Show seconds", SW_SECONDS, u.show_seconds);
    row_text("Where the clock shows", ">", NAV(P_CLOCK_POS, 0));
}

static void build_clock_pos(void)
{
    ui_cfg_t u = set_cu();
    row_back();
    row_text("Clock position", CLOCK_POS[u.clock_pos % CLOCK_POS_COUNT], A_CLOCK_POS);
    row_text("Clock on the radar", CLOCK_POS[u.radar_clock_pos % CLOCK_POS_COUNT], A_RADAR_CLOCK_POS);  // awake and screensaver
    if (u.clock_pos == CLOCK_POS_BOUNCE || u.radar_clock_pos == CLOCK_POS_BOUNCE) {  // one speed for every bouncing clock
        row_slider("Bounce speed", SL_BOUNCE, UICFG_BOUNCE_SPEED_MIN, UICFG_BOUNCE_SPEED_MAX,
                   u.bounce_speed < UICFG_BOUNCE_SPEED_MIN || u.bounce_speed > UICFG_BOUNCE_SPEED_MAX ? UICFG_BOUNCE_SPEED_DEFAULT : u.bounce_speed);
    }
    row_switch("Aircraft over the clock", SW_AIRCRAFT_OVER_CLOCK, u.aircraft_over_clock);
    row_switch("Meeting under the clock", SW_CAL_CHIP, u.cal_chip);
    row_info("The radar clock position is shared by the awake radar and the screensaver. Its size is set on Radar look.", UI_COL_MUTED);
    row_switch("Time on home screen", SW_HOMECLK, u.home_clock);
    row_switch("Open Clock by tapping the time", SW_CLOCK_TAP, u.clock_tap);
    if (u.clock_tap) {
        const bool tappable = u.home_clock && !u.night_hide_home;
        row_info(tappable ? "The Clock tile is then hidden from the menu."
                          : "The Clock tile stays while the time is hidden (switch off, or hidden at night).",
                 UI_COL_MUTED);
    }
}

static void build_netmenu(void)
{
    row_back();
    row_text("Wi-Fi", ">", NAV(P_WIFI, 0));
    row_text("Calendar", ">", NAV(P_CALENDAR, 0));
}

static void build_location(void)
{
    settings_t s = set_cs();
    row_back();
    row_text("Source", s.loc_source == LOC_GPS ? "GPS" : "Manual", A_LOCSRC);
    set_add_live(UI_COL_PHOSPHOR);
    row_info("Set the coordinates in the web panel (Radar, Location)", UI_COL_MUTED);
    row_text("GPS", ">", NAV(P_GPS, 0));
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
    row_back();
    row_slider("Speaker volume", SL_VOLUME, 0, 100, set_cu().volume);
    row_text("Sound test", ">", A_SOUND);  // plays the short test sound at the saved volume
    row_text("Restart", ">", NAV(P_CONFIRM, 0));
}

// The Info page shows the connection state and a QR code that fits it, so a state change rebuilds the page (set_info_changed).
typedef enum { INFO_ONLINE, INFO_CONNECTING, INFO_AP_PAGE, INFO_JOIN_AP, INFO_OFFLINE } info_state_t;

static info_state_t s_info_state;
static char s_info_ip[16];

static info_state_t info_state(const wifi_status_t *w)
{
    if (w->sta_connected) return INFO_ONLINE;
    if (w->target[0] && !w->failed) return INFO_CONNECTING;
    if (!w->ap_active) return INFO_OFFLINE;
    return w->ap_clients > 0 ? INFO_AP_PAGE : INFO_JOIN_AP;
}

bool set_info_changed(void)
{
    wifi_status_t w;
    wifi_mgr_get_status(&w);
    return info_state(&w) != s_info_state || strcmp(w.ip, s_info_ip) != 0;
}

// big_text (optional) sits right under the code in the large font: the address is what people type when scanning is not an option.
static void info_qr_row(const char *data, const char *hint, const char *big_text)
{
    lv_obj_t *r = row_base(QR_ROW_H);
    lv_obj_t *q = app_make_qr(r, QR_SIZE);
    lv_obj_center(q);
    lv_qrcode_update(q, data, strlen(data));
    if (big_text) {
        lv_obj_t *l = row_info(big_text, UI_COL_PHOSPHOR);
        lv_obj_set_style_text_font(l, UI_FONT_L, 0);
        lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_set_width(l, lv_pct(100));
    }
    row_info(hint, UI_COL_MUTED);
}

static void build_info(void)
{
    wifi_status_t w;
    wifi_mgr_get_status(&w);
    s_info_state = info_state(&w);
    strlcpy(s_info_ip, w.ip, sizeof(s_info_ip));
    char status[96], qr[80];
    row_back();
    switch (s_info_state) {
    case INFO_ONLINE:
        snprintf(status, sizeof(status), "Wi-Fi: connected to %s", w.ssid);
        row_info(status, UI_COL_PHOSPHOR);
        snprintf(qr, sizeof(qr), "http://%s", w.ip);
        info_qr_row(qr, "Scan to open the web panel (or tracker.local)", w.ip);
        break;
    case INFO_CONNECTING:
        snprintf(status, sizeof(status), "Wi-Fi: connecting to %s...", w.target);
        row_info(status, UI_COL_AMBER);
        break;
    case INFO_AP_PAGE:
        row_info("Wi-Fi: not connected (phone joined the setup network)", UI_COL_AMBER);
        info_qr_row("http://192.168.4.1/?setup=1", "Scan to open the setup page and pick your Wi-Fi", "192.168.4.1");
        break;
    case INFO_JOIN_AP: {
        char pw[16] = "";
        wifi_mgr_ap_password(pw);
        row_info("Wi-Fi: not connected", UI_COL_AMBER);
        snprintf(qr, sizeof(qr), "WIFI:T:WPA;S:%s;P:%s;;", WIFI_MGR_AP_SSID, pw);
        info_qr_row(qr, "Scan to join the setup Wi-Fi " WIFI_MGR_AP_SSID ", then scan the next code", NULL);
        break;
    }
    case INFO_OFFLINE:
        row_info("Wi-Fi: not connected", UI_COL_AMBER);
        row_text("Phone setup (QR code)", ">", A_PHONE);
        break;
    }
    set_add_live(UI_COL_TEXT);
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
    if (c.lead_min > 1) row_slider("Second reminder", SL_CAL_LEAD2, 0, c.lead_min - 1, c.lead2_min < c.lead_min ? c.lead2_min : 0);
    else row_info("Second reminder: Off (raise Minutes before to use it)", UI_COL_MUTED);
    row_slider("Refresh every", SL_CAL_REFRESH, 2, 60, c.refresh_min);
    row_switch("Quiet hours", SW_CAL_QUIET, c.quiet_on);
    if (c.quiet_on) {
        row_slider("From hour", SL_CAL_QFROM, 0, 23, c.quiet_from > 23 ? 22 : c.quiet_from);
        row_slider("To hour", SL_CAL_QTO, 0, 23, c.quiet_to > 23 ? 7 : c.quiet_to);
    }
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

typedef struct {
    const char *title;
    void (*build)(void);
} page_def_t;

static const page_def_t PAGES[P_COUNT] = {
    [P_MAIN] = {"Settings", build_main},
    [P_DISPLAY] = {"Screen", build_display},
    [P_NIGHT] = {"Night mode", build_night},
    [P_NIGHT_HIDE] = {"Hide at night", build_night_hide},
    [P_PCLEAN] = {"Pixel cleaning", build_pclean},
    [P_PCLEAN_CONFIRM] = {"Clean screen", build_pclean_confirm},
    [P_FIT] = {"Screen fit", build_fit},
    [P_BG] = {"Backgrounds", build_bg},
    [P_BG_SLOT] = {"Background", build_bg_slot},
    [P_SAVER] = {"Screensaver", build_saver},
    [P_CLOCK] = {"Clock & time", build_clock},
    [P_CLOCK_POS] = {"Placement", build_clock_pos},
    [P_NETMENU] = {"Network", build_netmenu},
    [P_WIFI] = {"Wi-Fi", set_page_wifi},
    [P_SCAN] = {"Networks", set_page_scan},
    [P_PASS] = {"Password", set_page_pass},
    [P_NET] = {"Network", set_page_net},
    [P_CONNECT] = {"Wi-Fi", set_page_connect},
    [P_CALENDAR] = {"Calendar", build_calendar},
    [P_CAL_CONFIRM] = {"Delete", build_cal_confirm},
    [P_LOCATION] = {"Location", build_location},
    [P_GPS] = {"GPS", build_gps},
    [P_SYSTEM] = {"System", build_system},
    [P_INFO] = {"Info", build_info},
    [P_CONFIRM] = {"Restart", build_confirm},
    [P_FLIGHTS] = {"Radar", set_page_radar_hub},
    [P_FEED] = {"Feed", set_page_feed},
    [P_UNITS] = {"Units", set_page_units},
    [P_ZOOMSET] = {"Zoom", set_page_zoomset},
    [P_ZOOM] = {"Zoom presets", set_page_zoom},
    [P_RADAR_MAP] = {"Map", set_page_radar_map},
    [P_MAPDL] = {"Map", set_page_mapdl},
    [P_WEATHER] = {"Weather", set_page_weather},
    [P_RADAR] = {"Radar look", set_page_radar_look},
    [P_RADAR_ITEMS] = {"Parts shown", set_page_radar_items},
    [P_RADAR_LABELS] = {"Labels", set_page_radar_labels},
    [P_RADAR_MOTION] = {"Motion", set_page_radar_motion},
    [P_MAPLOOK] = {"Map look", set_page_maplook},
    [P_MAPLAYERS] = {"Map layers", set_page_maplayers},
    [P_LAYERB] = {"Layer brightness", set_page_layerbright},
    [P_METEO] = {"Weather", set_page_meteo},
};

void set_build(page_t p)
{
    if (p >= P_COUNT || !PAGES[p].build) p = P_MAIN;
    set_title(PAGES[p].title, UI_COL_PHOSPHOR);
    PAGES[p].build();
}
