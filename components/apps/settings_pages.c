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

const char *const SET_CLK_SIZE[4][LANG_COUNT] = {
    I18N_PAIR("Off", "Wył."), I18N_PAIR("Small", "Mały"), I18N_PAIR("Medium", "Średni"), I18N_PAIR("Large", "Duży")};  // declared in settings_internal.h
static const char *const CLOCK_POS[CLOCK_POS_COUNT][LANG_COUNT] = {
    I18N_PAIR("Top", "Góra"), I18N_PAIR("Center", "Środek"), I18N_PAIR("Bottom", "Dół"), I18N_PAIR("Bouncing", "W ruchu")};
static const char *const SAVER_MODE[][LANG_COUNT] = {
    I18N_PAIR("Flight radar", "Radar lotów"), I18N_PAIR("Clock", "Zegar"), I18N_PAIR("Auto (night: clock)", "Auto (noc: zegar)")};
static const char *const ROT_NAME[][LANG_COUNT] = {
    I18N_PAIR("0 deg", "0°"), I18N_PAIR("90 deg", "90°"), I18N_PAIR("180 deg", "180°"), I18N_PAIR("270 deg", "270°"), I18N_PAIR("Auto", "Auto")};


static void saver_name(int s, char *b, size_t n)
{
    if (s == 0) snprintf(b, n, "%s", TR("Off", "Wył."));
    else snprintf(b, n, "%d min", s / 60);
}

// ---------- live text (refreshed by the app timer) ----------
static void fmt_time(char *b, size_t n)
{
    struct tm t;
    ui_cfg_t u = set_cu();
    if (!timesync_get(&t)) { snprintf(b, n, "%s", TR("Time not set yet (needs Wi-Fi)", "Brak godziny (potrzebne Wi-Fi)")); return; }
    if (u.clock_24h) strftime(b, n, "%H:%M:%S   %Y-%m-%d", &t);
    else strftime(b, n, "%I:%M:%S %p   %Y-%m-%d", &t);
}

static void fmt_mapdl(char *b, size_t n)
{
    int done = 0, total = 0;
    maptiles_prefetch_status(&done, &total);
    if (total == 0 || done >= total) snprintf(b, n, "%s", TR("Map is ready for this location.\nIt works offline now.", "Mapa dla tego miejsca jest gotowa.\nDziała teraz offline."));
    else snprintf(b, n, TR("Downloading map tiles\n%d / %d", "Pobieranie kafelków mapy\n%d / %d"), done, total);
}

static void fmt_location(char *b, size_t n)
{
    double la, lo;
    const char *src;
    location_get(&la, &lo, &src);
    gps_status_t g;
    gps_get_status(&g);
    char gs[64];
    if (g.sim) snprintf(gs, sizeof(gs), "%s", TR("GPS simulation", "Symulacja GPS"));
    else if (!g.module_present) snprintf(gs, sizeof(gs), "%s", TR("GPS module not found", "Nie znaleziono modułu GPS"));
    else if (g.fix == 0) snprintf(gs, sizeof(gs), TR("GPS searching, %d sats", "GPS szuka, satelity: %d"), g.sats);
    else snprintf(gs, sizeof(gs), TR("GPS %dD fix, %d sats", "GPS: pozycja %dD, satelity: %d"), g.fix, g.sats);
    snprintf(b, n, TR("In use (%s)\n%.4f, %.4f\n%s", "W użyciu (%s)\n%.4f, %.4f\n%s"), src, la, lo, gs);
}

static void fmt_system(char *b, size_t n)
{
    wifi_status_t w;
    wifi_mgr_get_status(&w);
    const esp_app_desc_t *d = esp_app_get_description();
    int64_t up = esp_timer_get_time() / 1000000;
    power_status_t p;
    power_get(&p);
    char bat[48];
    if (p.available && p.battery) snprintf(bat, sizeof(bat), "%d%% %d.%02d V%s", p.percent, p.mv / 1000, (p.mv % 1000) / 10,
                                           p.state == POWER_CHARGING ? TR(" charging", " ładowanie") : "");
    else if (p.available && p.vbus) snprintf(bat, sizeof(bat), "%s", TR("USB power, no battery", "Zasilanie USB, brak baterii"));
    else snprintf(bat, sizeof(bat), "%s", TR("no battery data", "brak danych o baterii"));
    char url[48];
    if (w.sta_connected) snprintf(url, sizeof(url), "http://%s", w.ip);
    else snprintf(url, sizeof(url), "%s", TR("no network", "brak sieci"));
    snprintf(b, n, TR("Firmware %s\nUp %dh %02dm\nBattery %s\nRAM %u KB   PSRAM %.1f MB\nPanel %s", "Firmware %s\nCzas pracy %dh %02dm\nBateria %s\nRAM %u KB   PSRAM %.1f MB\nPanel %s"), d ? d->version : "?",
             (int)(up / 3600), (int)(up / 60 % 60), bat, (unsigned)(esp_get_free_heap_size() / 1024),
             heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1048576.0, url);
}

static void fmt_calendar(char *b, size_t n)
{
    calfeed_status_t st;
    calfeed_status(&st);
    if (!st.enabled) snprintf(b, n, "%s", TR("Calendar sync is off", "Synchronizacja kalendarza jest wyłączona"));
    else if (st.last_error[0]) snprintf(b, n, TR("%u events\n%s", "Wydarzenia: %u\n%s"), (unsigned)st.events, st.last_error);
    else if (st.last_sync <= 0) snprintf(b, n, "%s", TR("Waiting for the first sync", "Czekam na pierwszą synchronizację"));
    else snprintf(b, n, TR("%u events, %u source(s) OK", "Wydarzenia: %u, źródła OK: %u"), (unsigned)st.events, (unsigned)st.sources_ok);
}

// The former GPS app: status, satellites, position, UTC, frame counters, link and the last NMEA sentence type.
static void fmt_gps(char *b, size_t n)
{
    gps_status_t g;
    gps_get_status(&g);
    const char *st;
    if (g.sim) st = TR("SIMULATION", "SYMULACJA");
    else if (!g.module_present) st = TR("No GPS module", "Brak modułu GPS");
    else if (!g.frames_recent) st = TR("Module found, no data", "Moduł wykryty, brak danych");
    else if (g.fix == 0) st = TR("Searching satellites", "Szukam satelitów");
    else st = g.fix == 3 ? TR("Pozycja 3D", "Pozycja 3D") : TR("Pozycja 2D", "Pozycja 2D");

    char lines[GPS_RECENT_LINES][GPS_LINE_MAX];
    int cnt = gps_get_recent(lines, GPS_RECENT_LINES);
    char nm[16] = "";
    if (cnt > 0) {
        strlcpy(nm, lines[cnt - 1], sizeof(nm));
        char *c = strchr(nm, ',');
        if (c) *c = 0;  // keep only the sentence type, e.g. $GPGGA
    }
    if (g.module_present) {
        snprintf(b, n, TR("%s\nSat: %d  HDOP: %.1f\n%.5f  %.5f\nalt %.0f m  UTC %s\nframes ok/bad: %u/%u\n%s%s\n%s", "%s\nSat.: %d  HDOP: %.1f\n%.5f  %.5f\nwys. %.0f m  UTC %s\nramki ok/błędne: %u/%u\n%s%s\n%s"), st, g.sats, g.hdop,
                 g.lat, g.lon, g.alt_m, g.utc, (unsigned)g.frames_ok, (unsigned)g.frames_bad, g.link,
                 g.frames_recent ? "" : TR("\nConnect antenna, go outside", "\nPodłącz antenę, wyjdź na zewnątrz"), nm[0] ? nm : TR("NMEA: none", "NMEA: brak"));
    } else {
        snprintf(b, n, TR("%s\nModule not responding\n%s\nor enable simulation\n%s", "%s\nModuł nie odpowiada\n%s\nlub włącz symulację\n%s"), st, g.link, nm[0] ? nm : TR("NMEA: none", "NMEA: brak"));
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
    row_text(TR("Info", "Informacje"), ">", NAV(P_INFO, 0));    // first: the QR code and the connection state are what a new owner needs
    row_text("Radar", ">", NAV(P_FLIGHTS, 0));
    row_text(TR("Weather", "Pogoda"), ">", NAV(P_METEO, 0));
    row_text(TR("Screen", "Ekran"), ">", NAV(P_DISPLAY, 0));
    row_text(TR("Screensaver", "Wygaszacz"), ">", NAV(P_SAVER, 0));
    row_text(TR("Clock & time", "Zegar i czas"), ">", NAV(P_CLOCK, 0));
    row_text(TR("Network", "Sieć"), ">", NAV(P_NETMENU, 0));
    row_text(TR("Location & GPS", "Lokalizacja i GPS"), ">", NAV(P_LOCATION, 0));
    row_text(TR("System", "System"), ">", NAV(P_SYSTEM, 0));
    // the English word stays in the Polish label, so someone who does not read Polish still finds the way back
    row_text(TR("Language", "Język / Language"), i18n_lang_name(i18n_lang()), A_LANG);
}

static void build_display(void)
{
    settings_t s = set_cs();
    row_back();
    row_slider(TR("Brightness", "Jasność"), SL_BRIGHT, 1, 100, s.brightness);
    row_text(TR("Rotation", "Obrót"), i18n_pick(ROT_NAME[s.rotation > 4 ? 0 : s.rotation]), A_ROT);
    if (s.rotation == 4) row_info(TR("Auto rotation is calibrated in the web panel (Screen)", "Automatyczny obrót kalibrujesz w panelu WWW (Ekran)"), UI_COL_MUTED);
    row_text(TR("Night mode", "Tryb nocny"), ">", NAV(P_NIGHT, 0));
    row_text(TR("Pixel cleaning", "Czyszczenie pikseli"), ">", NAV(P_PCLEAN, 0));
    row_text(TR("Screen fit", "Dopasowanie ekranu"), ">", NAV(P_FIT, 0));
    row_text(TR("Backgrounds", "Tła"), ">", NAV(P_BG, 0));
}

static void build_night(void)
{
    char b[40];
    ui_cfg_t u = set_cu();
    row_back();
    row_switch(TR("Night mode", "Tryb nocny"), SW_NIGHT, u.night_on);
    if (!u.night_on) return;
    snprintf(b, sizeof(b), "%02d:00", u.night_start_h);
    row_text(TR("Night starts", "Noc od"), b, A_NIGHT_START);
    snprintf(b, sizeof(b), "%02d:00", u.night_end_h);
    row_text(TR("Night ends", "Noc do"), b, A_NIGHT_END);
    row_slider(TR("Night brightness", "Jasność w nocy"), SL_NIGHT_BRIGHT, 1, 100, u.night_bright);
    row_switch(TR("No requests (SIM)", "Bez zapytań (SIM)"), SW_NIGHT_SIM, u.night_sim);
    row_text(TR("Hide at night", "Ukryj w nocy"), ">", NAV(P_NIGHT_HIDE, 0));
}

static void build_night_hide(void)
{
    ui_cfg_t u = set_cu();
    row_back();
    row_switch(TR("Hide home time", "Ukryj czas na głównym"), SW_NIGHT_HOME, u.night_hide_home);
    row_switch(TR("Hide saver clock", "Ukryj zegar wygaszacza"), SW_NIGHT_SAVCLK, u.night_hide_saver_clock);
    row_switch(TR("Hide saver labels", "Ukryj opisy wygaszacza"), SW_NIGHT_RTEXT, u.night_hide_radar_text);
}

static void build_pclean(void)
{
    char b[40];
    ui_cfg_t u = set_cu();
    row_back();
    row_switch(TR("Pixel cleaning", "Czyszczenie pikseli"), SW_PCLEAN, u.pclean_on);
    if (u.pclean_on) {
        snprintf(b, sizeof(b), "%02d:00", u.pclean_h);
        row_text(TR("Cleaning starts", "Czyszczenie od"), b, A_PCLEAN_H);
        row_slider(TR("Cleaning length", "Czas czyszczenia"), SL_PCLEAN_MIN, PCLEAN_MIN_MIN, PCLEAN_MIN_MAX, u.pclean_min);
    }
    row_text(TR("Clean screen now", "Wyczyść ekran teraz"), ">", NAV(P_PCLEAN_CONFIRM, 0));
}

// Background pictures: one page per slot (on / off, dim, what is stored). The files are uploaded from the web panel (Screen).
static const char *const BG_SLOT_NAME[BG_SLOTS][LANG_COUNT] = {
    I18N_PAIR("Radar", "Radar"), I18N_PAIR("Radar screensaver", "Wygaszacz radaru"), I18N_PAIR("Home", "Ekran główny"),
    I18N_PAIR("Home / clock saver", "Główny / wygaszacz zegara")};
static const char *const BG_SLOT_TITLE[BG_SLOTS][LANG_COUNT] = {  
    I18N_PAIR("Radar", "Radar"), I18N_PAIR("Radar saver", "Wygaszacz radaru"), I18N_PAIR("Home", "Główny"), I18N_PAIR("Home saver", "Wygaszacz zegara")};    // titles fit the round glass

static void build_bg(void)
{
    row_back();
    for (int i = 0; i < BG_SLOTS; i++) row_text(i18n_pick(BG_SLOT_NAME[i]), ">", NAV(P_BG_SLOT, i));
}

static void build_bg_slot(void)
{
    char b[96];
    const int i = g_set.ctx >= 0 && g_set.ctx < BG_SLOTS ? g_set.ctx : 0;
    const ui_cfg_t u = set_cu();
    bg_info_t bi;
    bg_image_info(i, &bi);
    if (!bi.present) snprintf(b, sizeof(b), "%s", TR("No picture: upload it in the web panel", "Brak obrazu: wgraj go w panelu WWW"));
    else if (!bi.ok) snprintf(b, sizeof(b), "%.80s", bi.err);
    else if (bi.frames > 1) snprintf(b, sizeof(b), TR("GIF %ux%u, %u frames, %u KB", "GIF %ux%u, klatki: %u, %u KB"), bi.w, bi.h, bi.frames, (unsigned)((bi.bytes + 512) / 1024));
    else snprintf(b, sizeof(b), "%s %ux%u, %u KB", bi.kind[0] == 'g' ? "GIF" : "PNG", bi.w, bi.h, (unsigned)((bi.bytes + 512) / 1024));
    set_title(i18n_pick(BG_SLOT_TITLE[i]), UI_COL_PHOSPHOR);
    row_back();
    row_info(b, bi.present && !bi.ok ? UI_COL_AMBER : UI_COL_MUTED);
    row_switch(TR("Show", "Pokaż"), SW_BG0 + i, (u.bg_on >> i) & 1);
    row_slider(TR("Dim", "Przyciemnienie"), SL_BG0 + i, 0, 100, u.bg_dim[i]);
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
    row_text(TR("Starts after", "Włącz po"), b, A_SAVER_T);
    row_text(TR("Shows", "Treść"), i18n_pick(SAVER_MODE[u.saver_mode]), A_SAVER_MODE);
    row_slider(TR("Backlight", "Podświetlenie"), SL_SAVER_DIM, 5, 100, u.saver_dim);
    row_text(TR("Clock size", "Rozmiar zegara"), i18n_pick(SET_CLK_SIZE[u.saver_clock_size & 3]), A_SAVER_CLK);  // the Clock screensaver and the radar clock
    row_text(TR("Radar look", "Wygląd radaru"), ">", NAV(P_RADAR, LOOK_SAVER));
}

static void build_fit(void)
{
    ui_cfg_t u = set_cu();
    row_back();
    row_info(TR("Move the amber ring until it touches the glass edge all around. Shift moves the whole picture on every screen.", "Zwiększaj margines, aż bursztynowy pierścień dotknie krawędzi szkła na całym obwodzie. Przesunięcie przesuwa cały obraz na każdym ekranie."), UI_COL_MUTED);
    fit_preview_begin(u.fit_inset, u.fit_dx, u.fit_dy);
    row_slider(TR("Edge margin", "Margines krawędzi"), SL_FIT, 0, 45, u.fit_inset);
    row_slider(TR("Shift right", "Przesuń w prawo"), SL_FITX, 0, 40, u.fit_dx + 20);
    row_slider(TR("Shift down", "Przesuń w dół"), SL_FITY, 0, 40, u.fit_dy + 20);
}

static void build_clock(void)
{
    ui_cfg_t u = set_cu();
    row_back();
    set_add_live(UI_COL_PHOSPHOR);
    row_text(TR("Time zone", "Strefa czasowa"), settings_tz_name(u.tz), A_TZ);
    row_switch(TR("24-hour clock", "Zegar 24-godzinny"), SW_24H, u.clock_24h);
    row_text(TR("Clock style", "Styl zegara"), u.clock_style ? TR("Analog", "Analogowy") : TR("Digital", "Cyfrowy"), A_STYLE);
    row_text(TR("Analog style", "Styl analogowy"), aface_style_label(u.analog_style), A_ANALOG_STYLE);
    row_text(TR("Digital style", "Styl cyfrowy"), u.digital_style == 1 ? TR("Neon", "Neon") : u.digital_style == 2 ? TR("Amber", "Amber") : TR("Default", "Domyślny"), A_DIGITAL_STYLE);
    static const char *const PARTS[ANALOG_HIDE_COUNT][LANG_COUNT] = {
        I18N_PAIR("Minute marks", "Kreski minut"), I18N_PAIR("Hour indices", "Kreski godzin"),
        I18N_PAIR("Numerals", "Cyfry"), I18N_PAIR("Second hand", "Wskazówka sekund")};
    for (int i = 0; i < ANALOG_HIDE_COUNT; i++) row_switch(i18n_pick(PARTS[i]), SW_AH0 + i, !((u.analog_hide >> i) & 1));
    row_switch(TR("Second hand as radar (60 s)", "Wskazówka sekund jako radar (60 s)"), SW_SEC_RADAR, u.analog_sec_radar);
    row_switch(TR("Show seconds", "Pokaż sekundy"), SW_SECONDS, u.show_seconds);
    row_text(TR("Where the clock shows", "Gdzie pokazać zegar"), ">", NAV(P_CLOCK_POS, 0));
}

static void build_clock_pos(void)
{
    ui_cfg_t u = set_cu();
    row_back();
    row_text(TR("Clock position", "Pozycja zegara"), i18n_pick(CLOCK_POS[u.clock_pos % CLOCK_POS_COUNT]), A_CLOCK_POS);
    row_text(TR("Clock on the radar", "Zegar na radarze"), i18n_pick(CLOCK_POS[u.radar_clock_pos % CLOCK_POS_COUNT]), A_RADAR_CLOCK_POS);  // awake and screensaver
    if (u.clock_pos == CLOCK_POS_BOUNCE || u.radar_clock_pos == CLOCK_POS_BOUNCE) {  // one speed for every bouncing clock
        row_slider(TR("Bounce speed", "Szybkość ruchu"), SL_BOUNCE, UICFG_BOUNCE_SPEED_MIN, UICFG_BOUNCE_SPEED_MAX,
                   u.bounce_speed < UICFG_BOUNCE_SPEED_MIN || u.bounce_speed > UICFG_BOUNCE_SPEED_MAX ? UICFG_BOUNCE_SPEED_DEFAULT : u.bounce_speed);
    }
    row_switch(TR("Aircraft over the clock", "Samoloty nad zegarem"), SW_AIRCRAFT_OVER_CLOCK, u.aircraft_over_clock);
    row_switch(TR("Meeting under the clock", "Spotkanie pod zegarem"), SW_CAL_CHIP, u.cal_chip);
    row_info(TR("The radar clock position is shared by the awake radar and the screensaver. Its size is set on Radar look.", "Pozycja zegara na radarze jest wspólna dla radaru i wygaszacza. Rozmiar ustawisz w Wyglądzie radaru."), UI_COL_MUTED);
    row_switch(TR("Time on home screen", "Czas na ekranie głównym"), SW_HOMECLK, u.home_clock);
    row_switch(TR("Open Clock by tapping the time", "Zegar po dotknięciu godziny"), SW_CLOCK_TAP, u.clock_tap);
    if (u.clock_tap) {
        const bool tappable = u.home_clock && !u.night_hide_home;
        row_info(tappable ? TR("The Clock tile is then hidden from the menu.", "Kafelek Zegar jest wtedy ukryty w menu.")
                          : TR("The Clock tile stays while the time is hidden (switch off, or hidden at night).", "Kafelek Zegar zostaje, gdy czas jest ukryty (wyłączony lub ukryty w nocy)."),
                 UI_COL_MUTED);
    }
}

static void build_netmenu(void)
{
    row_back();
    row_text("Wi-Fi", ">", NAV(P_WIFI, 0));
    row_text(TR("Calendar", "Kalendarz"), ">", NAV(P_CALENDAR, 0));
}

static void build_location(void)
{
    settings_t s = set_cs();
    row_back();
    row_text(TR("Source", "Źródło"), s.loc_source == LOC_GPS ? "GPS" : TR("Manual", "Ręcznie"), A_LOCSRC);
    set_add_live(UI_COL_PHOSPHOR);
    row_info(TR("Set the coordinates in the web panel (Radar, Location)", "Współrzędne ustawisz w panelu WWW (Radar, Lokalizacja)"), UI_COL_MUTED);
    row_text("GPS", ">", NAV(P_GPS, 0));
}

static void build_gps(void)
{
    gps_status_t g;
    gps_get_status(&g);
    row_back();
    set_add_live(UI_COL_TEXT);
    row_switch(TR("Simulation", "Symulacja"), SW_GPS_SIM, g.sim);
}

static void build_system(void)
{
    row_back();
    row_slider(TR("Speaker volume", "Głośność"), SL_VOLUME, 0, 100, set_cu().volume);
    row_text(TR("Sound test", "Test dźwięku"), ">", A_SOUND);  // plays the short test sound at the saved volume
    row_text(TR("Restart", "Uruchom ponownie"), ">", NAV(P_CONFIRM, 0));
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
        snprintf(status, sizeof(status), TR("Wi-Fi: connected to %s", "Wi-Fi: połączono z %s"), w.ssid);
        row_info(status, UI_COL_PHOSPHOR);
        snprintf(qr, sizeof(qr), "http://%s", w.ip);
        info_qr_row(qr, TR("Scan to open the web panel (or tracker.local)", "Zeskanuj, aby otworzyć panel WWW (lub tracker.local)"), w.ip);
        break;
    case INFO_CONNECTING:
        snprintf(status, sizeof(status), TR("Wi-Fi: connecting to %s...", "Wi-Fi: łączenie z %s..."), w.target);
        row_info(status, UI_COL_AMBER);
        break;
    case INFO_AP_PAGE:
        row_info(TR("Wi-Fi: not connected (phone joined the setup network)", "Wi-Fi: brak połączenia (telefon dołączył do sieci konfiguracyjnej)"), UI_COL_AMBER);
        info_qr_row("http://192.168.4.1/?setup=1", TR("Scan to open the setup page and pick your Wi-Fi", "Zeskanuj, aby otworzyć stronę konfiguracji i wybrać Wi-Fi"), "192.168.4.1");
        break;
    case INFO_JOIN_AP: {
        char pw[16] = "";
        wifi_mgr_ap_password(pw);
        row_info(TR("Wi-Fi: not connected", "Wi-Fi: brak połączenia"), UI_COL_AMBER);
        snprintf(qr, sizeof(qr), "WIFI:T:WPA;S:%s;P:%s;;", WIFI_MGR_AP_SSID, pw);
        info_qr_row(qr, TR("Scan to join the setup Wi-Fi " WIFI_MGR_AP_SSID ", then scan the next code", "Zeskanuj, aby dołączyć do sieci konfiguracyjnej " WIFI_MGR_AP_SSID ", potem zeskanuj kolejny kod"), NULL);
        break;
    }
    case INFO_OFFLINE:
        row_info(TR("Wi-Fi: not connected", "Wi-Fi: brak połączenia"), UI_COL_AMBER);
        row_text(TR("Phone setup (QR code)", "Konfiguracja z telefonu (QR)"), ">", A_PHONE);
        break;
    }
    set_add_live(UI_COL_TEXT);
    row_info(TR("Maps: Natural Earth, OurAirports (public domain); tiles: Esri, HERE, Garmin, OpenStreetMap contributors. Weather: RainViewer.", "Mapy: Natural Earth, OurAirports (domena publiczna); kafelki: Esri, HERE, Garmin, współtwórcy OpenStreetMap. Pogoda: RainViewer."), UI_COL_MUTED);
}

static void build_confirm(void)
{
    row_info(TR("Restart the board now?", "Uruchomić ponownie urządzenie?"), UI_COL_TEXT);
    row_text(TR("Restart", "Uruchom ponownie"), "", A_RESTART);
    row_text(TR("Cancel", "Anuluj"), "", A_BACK);
}

static void build_calendar(void)
{
    cal_cfg_t c;
    calfeed_get(&c);
    row_back();
    set_add_live(UI_COL_TEXT);
    row_switch(TR("Calendar sync", "Synchronizacja kalendarza"), SW_CAL_ENABLE, c.enabled);
    row_switch(TR("Wake screen on notification", "Wybudź ekran przy powiadomieniu"), SW_CAL_WAKE, c.wake_screen);
    row_slider(TR("Minutes before", "Minut wcześniej"), SL_CAL_LEAD, 1, 60, c.lead_min);
    if (c.lead_min > 1) row_slider(TR("Second reminder", "Drugie przypomnienie"), SL_CAL_LEAD2, 0, c.lead_min - 1, c.lead2_min < c.lead_min ? c.lead2_min : 0);
    else row_info(TR("Second reminder: Off (raise Minutes before to use it)", "Drugie przypomnienie: wył. (zwiększ Minut wcześniej, aby go użyć)"), UI_COL_MUTED);
    row_slider(TR("Refresh every", "Odświeżaj co"), SL_CAL_REFRESH, 2, 60, c.refresh_min);
    row_switch(TR("Quiet hours", "Godziny ciszy"), SW_CAL_QUIET, c.quiet_on);
    if (c.quiet_on) {
        row_slider(TR("From hour", "Od godziny"), SL_CAL_QFROM, 0, 23, c.quiet_from > 23 ? 22 : c.quiet_from);
        row_slider(TR("To hour", "Do godziny"), SL_CAL_QTO, 0, 23, c.quiet_to > 23 ? 7 : c.quiet_to);
    }
    row_info(TR("Set the links in the web panel (Network, Calendar notifications).", "Linki ustawisz w panelu WWW (Sieć, Powiadomienia kalendarza)."), UI_COL_MUTED);
    row_text(TR("Delete calendar data", "Usuń dane kalendarza"), ">", NAV(P_CAL_CONFIRM, 0));
}

static void build_cal_confirm(void)
{
    row_info(TR("Disable calendar sync and delete the saved links and all calendar data?", "Wyłączyć synchronizację kalendarza i usunąć zapisane linki oraz wszystkie dane kalendarza?"), UI_COL_TEXT);
    row_text(TR("Delete", "Usuń"), "", A_CAL_WIPE);
    row_text(TR("Cancel", "Anuluj"), "", A_BACK);
}

static void build_pclean_confirm(void)
{
    row_info(TR("Starts a colour cycle of about 1 minute. Touch the screen to stop it.", "Włącza cykl kolorów na około minutę. Dotknij ekranu, aby go zatrzymać."), UI_COL_TEXT);
    row_text(TR("Start", "Start"), "", A_PCLEAN_NOW);
    row_text(TR("Back", "Wstecz"), "", A_BACK);
}

typedef struct {
    const char *title[LANG_COUNT];
    void (*build)(void);
} page_def_t;

static const page_def_t PAGES[P_COUNT] = {
    [P_MAIN] = {I18N_PAIR("Settings", "Ustawienia"), build_main},
    [P_DISPLAY] = {I18N_PAIR("Screen", "Ekran"), build_display},
    [P_NIGHT] = {I18N_PAIR("Night mode", "Tryb nocny"), build_night},
    [P_NIGHT_HIDE] = {I18N_PAIR("Hide at night", "Ukryj w nocy"), build_night_hide},
    [P_PCLEAN] = {I18N_PAIR("Pixel cleaning", "Czyszczenie pikseli"), build_pclean},
    [P_PCLEAN_CONFIRM] = {I18N_PAIR("Clean screen", "Czyść ekran"), build_pclean_confirm},
    [P_FIT] = {I18N_PAIR("Screen fit", "Dopasowanie"), build_fit},
    [P_BG] = {I18N_PAIR("Backgrounds", "Tła"), build_bg},
    [P_BG_SLOT] = {I18N_PAIR("Background", "Tło"), build_bg_slot},
    [P_SAVER] = {I18N_PAIR("Screensaver", "Wygaszacz"), build_saver},
    [P_CLOCK] = {I18N_PAIR("Clock & time", "Zegar i czas"), build_clock},
    [P_CLOCK_POS] = {I18N_PAIR("Placement", "Położenie"), build_clock_pos},
    [P_NETMENU] = {I18N_PAIR("Network", "Sieć"), build_netmenu},
    [P_WIFI] = {I18N_PAIR("Wi-Fi", "Wi-Fi"), set_page_wifi},
    [P_SCAN] = {I18N_PAIR("Networks", "Sieci"), set_page_scan},
    [P_PASS] = {I18N_PAIR("Password", "Hasło"), set_page_pass},
    [P_NET] = {I18N_PAIR("Network", "Sieć"), set_page_net},
    [P_CONNECT] = {I18N_PAIR("Wi-Fi", "Wi-Fi"), set_page_connect},
    [P_CALENDAR] = {I18N_PAIR("Calendar", "Kalendarz"), build_calendar},
    [P_CAL_CONFIRM] = {I18N_PAIR("Delete", "Usuń"), build_cal_confirm},
    [P_LOCATION] = {I18N_PAIR("Location", "Lokalizacja"), build_location},
    [P_GPS] = {I18N_PAIR("GPS", "GPS"), build_gps},
    [P_SYSTEM] = {I18N_PAIR("System", "System"), build_system},
    [P_INFO] = {I18N_PAIR("Info", "Informacje"), build_info},
    [P_CONFIRM] = {I18N_PAIR("Restart", "Restart"), build_confirm},
    [P_FLIGHTS] = {I18N_PAIR("Radar", "Radar"), set_page_radar_hub},
    [P_FEED] = {I18N_PAIR("Feed", "Dane"), set_page_feed},
    [P_UNITS] = {I18N_PAIR("Units", "Jednostki"), set_page_units},
    [P_ZOOMSET] = {I18N_PAIR("Zoom", "Powiększenie"), set_page_zoomset},
    [P_ZOOM] = {I18N_PAIR("Zoom presets", "Poziomy powiększenia"), set_page_zoom},
    [P_RADAR_MAP] = {I18N_PAIR("Map", "Mapa"), set_page_radar_map},
    [P_MAPDL] = {I18N_PAIR("Map", "Mapa"), set_page_mapdl},
    [P_WEATHER] = {I18N_PAIR("Weather", "Pogoda"), set_page_weather},
    [P_RADAR] = {I18N_PAIR("Radar look", "Wygląd radaru"), set_page_radar_look},
    [P_RADAR_ITEMS] = {I18N_PAIR("Parts shown", "Elementy"), set_page_radar_items},
    [P_RADAR_LABELS] = {I18N_PAIR("Labels", "Opisy"), set_page_radar_labels},
    [P_RADAR_MOTION] = {I18N_PAIR("Motion", "Ruch"), set_page_radar_motion},
    [P_MAPLOOK] = {I18N_PAIR("Map look", "Wygląd mapy"), set_page_maplook},
    [P_MAPLAYERS] = {I18N_PAIR("Map layers", "Warstwy mapy"), set_page_maplayers},
    [P_LAYERB] = {I18N_PAIR("Layer brightness", "Jasność warstw"), set_page_layerbright},
    [P_METEO] = {I18N_PAIR("Weather", "Pogoda"), set_page_meteo},
    [P_METEO_WIDGET] = {I18N_PAIR("Radar widgets", "Widżety radaru"), set_page_meteo_widget},
};

void set_build(page_t p)
{
    if (p >= P_COUNT || !PAGES[p].build) p = P_MAIN;
    set_title(i18n_pick(PAGES[p].title), UI_COL_PHOSPHOR);
    PAGES[p].build();
}
