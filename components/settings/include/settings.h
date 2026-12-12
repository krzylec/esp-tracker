#pragma once
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum { LOC_MANUAL = 0, LOC_GPS = 1 } loc_source_t;

// Background images (the picture files live in the "storage" flash partition, see bg_image.h). One slot per screen and state.
#define BG_SLOTS 4
enum { BG_SLOT_RADAR = 0, BG_SLOT_RADAR_SAVER = 1, BG_SLOT_HOME = 2, BG_SLOT_HOME_SAVER = 3 };
#define BG_DIM_DEF 40  // default opacity %: a static bright picture burns an AMOLED

typedef struct {
    uint32_t version;
    char wifi_ssid[33];
    char wifi_pass[65];
    double lat;            // manual location
    double lon;
    uint16_t radius_nm;    // radar radius [nautical miles]
    uint16_t refresh_s;    // flight data refresh [s]
    uint8_t brightness;    // 1..100 %
    uint8_t loc_source;    // loc_source_t
    uint8_t start_app;     // start app index (0 = launcher)
    uint8_t rotation;      // 0..3 = 0/90/180/270 degrees clockwise, 4 = auto (IMU)
    uint8_t flights_demo;  // 1 = use simulated aircraft instead of the live API
    uint16_t saver_s;      // idle seconds before the flight-tracker screensaver starts, 0 = off
} settings_t;

/** Display / clock preferences (own NVS blob, independent from settings_t). */
typedef struct {
    uint8_t version;
    uint8_t tz;             // index into the time zone table (settings_tz_*)
    uint8_t clock_24h;      // 1 = 24 h, 0 = 12 h with AM/PM
    uint8_t clock_style;    // 0 = digital, 1 = analog
    uint8_t saver_mode;     // 0 = flight radar, 1 = clock, 2 = auto (radar by day, clock at night)
    uint8_t saver_dim;      // screen brightness during the screensaver, % of the normal brightness (5..100)
    uint8_t night_on;       // 1 = night mode: lower brightness between night_start_h and night_end_h
    uint8_t night_start_h;  // 0..23
    uint8_t night_end_h;    // 0..23
    uint8_t night_bright;   // absolute brightness at night, % (1..100)
    uint8_t home_clock;     // 1 = show the time in the middle of the home screen
    uint8_t show_seconds;   // 1 = clock shows seconds
    uint8_t saver_clock_size;  // clock on the screensaver: 0 = off, 1 = small, 2 = medium, 3 = large
    uint8_t volume;         // speaker volume 0..100
    uint8_t fit_inset;      // screen fit: pixels between the radar edge ring and the 233 px glass radius (0..45, default 7)
    int8_t fit_dx;          // screen fit: shift of the whole picture to the right in pixels (-20..20)
    int8_t fit_dy;          // screen fit: shift of the whole picture down in pixels (-20..20)
    // screensaver content (appended later: older blobs get the defaults = everything shown at the default level)
    uint8_t saver_items;    // RADAR_I_* mask: what the radar draws in the screensaver (flight_cfg_t.radar_items: awake)
    uint8_t saver_detail;   // brightness of the static parts (rings, compass, map, clock) in the screensaver, % (20..200, default 100)
    // night mode extras (appended later: older blobs get the defaults = nothing hidden, no pixel cleaning)
    uint8_t night_hide_home;       // 1 = no time / date on the home screen at night
    uint8_t night_hide_saver_clock;  // 1 = no clock in the screensaver at night (radar label and the clock screensaver)
    uint8_t night_hide_radar_text;   // 1 = no aircraft labels, compass and ring distances in the screensaver at night
    uint8_t pclean_on;      // 1 = run the pixel cleaning routine once a day
    uint8_t pclean_h;       // local hour (0..23) at which it may start, while the screen is idle
    uint8_t pclean_min;     // duration in minutes (PCLEAN_MIN_MIN..PCLEAN_MIN_MAX)
    uint8_t night_sim;      // 1 = no aircraft requests at night: the radar simulates from the last data (marked SIM, at most 30 min)
    uint8_t clock_tap;      // 0 = Clock app opens from its home menu tile, 1 = from a tap on the time (tile hidden)
    // clock position (appended later: older blobs get 0 = top, where the clocks were before)
    uint8_t clock_pos;      // Clock app and clock screensaver: 0 = top, 1 = center, 2 = bottom, 3 = bouncing (digital face; the analog dial is fixed)
    uint8_t radar_clock_pos;  // clock on the radar: 0 = top, 1 = center (just above the own-position mark), 2 = bottom (all three saver only), 3 = bouncing (saver and awake)
    // background images (appended later: older blobs get every slot off and dim BG_DIM_DEF)
    uint8_t bg_on;          // bit mask of BG_SLOT_*: the slots that show their picture
    uint8_t bg_dim[BG_SLOTS];  // opacity of each slot's picture, % (0..100)
    // awake radar clock and bounce speed (appended later: older blobs keep a visible bouncing clock, everything else off / 100 %)
    uint8_t awake_clock_size;  // clock on the awake radar: 0 = off, 1..3 like saver_clock_size
    uint8_t bounce_speed;      // speed of a bouncing clock, % of the base speed (UICFG_BOUNCE_SPEED_MIN..MAX)
    // radar clock extras (appended later: older blobs get aircraft below the clock label and the meeting chip on)
    uint8_t aircraft_over_clock;  // 1 = aircraft fly over the radar clock (the clock text is drawn under them)
    uint8_t cal_chip;             // 1 = a reminded meeting stays as a chip under the radar clock until CAL_PIN_AFTER_S after its start
    // analog clock look and radar clock kind (appended later: older blobs get the pilot dial, digital clock on the radar)
    uint8_t analog_style;   // analog clock look (analog_face.h aface_style_t): 0 = simple, 1 = pilot, 2 = cockpit, 3 = diver
    uint8_t radar_clock_kind; // clock on the radar: RADAR_CLOCK_DIGITAL, RADAR_CLOCK_ANALOG or RADAR_CLOCK_BOTH
    // analog dial parts (appended later: older blobs show every part of the style)
    uint8_t analog_hide;    // ANALOG_HIDE_* bits: parts of the analog dial left out (0 = the style as designed)
    // UI language (appended later: older blobs get English)
    uint8_t lang;           // lang_t in i18n.h: 0 = English, 1 = Polish
    // analog second hand look (appended later: older blobs keep the hand)
    uint8_t analog_sec_radar;  // 1 = the second hand is a radar sweep that makes one turn a minute
    // digital clock style (appended later: older blobs get the default white look)
    uint8_t digital_style;  // 0 = default (white), 1 = neon (cyan/magenta), 2 = amber (orange VFD)
} ui_cfg_t;

// Numbers match aface_style_t in analog_face.h (settings must not depend on the launcher component).
#define ANALOG_STYLE_COUNT 7
#define ANALOG_STYLE_DEF 1
#define RADAR_CLOCK_DIGITAL 0
#define RADAR_CLOCK_ANALOG 1
#define RADAR_CLOCK_BOTH 2
#define RADAR_CLOCK_KIND_COUNT 3
// Bits match AFACE_HIDE_* in analog_face.h; the second hand bit is applied by the callers through aface_t.seconds.
#define ANALOG_HIDE_MARKS 0x01        // minute marks
#define ANALOG_HIDE_INDICES 0x02      // hour indices
#define ANALOG_HIDE_TOP 0x04          // numerals (Cockpit dial)
#define ANALOG_HIDE_SECOND_HAND 0x08  // second hand of the analog dial (the digital seconds keep show_seconds)
#define ANALOG_HIDE_MASK 0x0F
#define ANALOG_HIDE_COUNT 4

#define UICFG_BOUNCE_SPEED_MIN 10
#define UICFG_BOUNCE_SPEED_MAX 150
#define UICFG_BOUNCE_SPEED_DEFAULT 60

/** Highest valid ui_cfg_t.saver_mode (2 = auto). */
#define SAVER_MODE_MAX 2
#define CLOCK_POS_COUNT 4       // number of valid clock_pos / radar_clock_pos values: top, center, bottom, bouncing
#define CLOCK_POS_BOUNCE 3      // the clock drifts around the screen
#define PCLEAN_MIN_MIN 1
#define PCLEAN_MIN_MAX 10
#define PCLEAN_MIN_DEF 3
#define PCLEAN_H_DEF 3

// Parts of the radar, one list for both looks: ui_cfg_t.saver_items (screensaver) and flight_cfg_t.radar_items (awake).
// The map items live in flight_cfg_t too (awake: map_layers; screensaver: map_saver, saver_airports, saver_cities).
#define RADAR_I_AIRCRAFT 0x01u
#define RADAR_I_LABELS   0x02u  // aircraft labels
#define RADAR_I_TRAILS   0x04u
#define RADAR_I_SWEEP    0x08u
#define RADAR_I_RINGS    0x10u  // range rings + the cross
#define RADAR_I_COMPASS  0x20u  // N/E/S/W marks + ring distances
#define RADAR_I_OWN      0x40u  // own position mark
#define RADAR_I_COUNT    7
#define RADAR_I_ALL      ((1u << RADAR_I_COUNT) - 1u)
/** Display name of RADAR_I_* bit i (0..RADAR_I_COUNT-1); NULL when out of range. */
const char *radar_item_name(int i);
#define SAVER_DETAIL_MIN 20
#define SAVER_DETAIL_MAX 200
#define SAVER_DETAIL_DEF 100

void uicfg_get(ui_cfg_t *out);
/** Factory values of the display / clock preferences (nothing is saved). */
void uicfg_defaults(ui_cfg_t *out);
/** Validates, saves and applies (time zone) the preferences. */
esp_err_t uicfg_update(const ui_cfg_t *in);
/** Time zone presets: name for display, POSIX TZ string for tzset(). */
int settings_tz_count(void);
const char *settings_tz_name(int i);
const char *settings_tz_posix(int i);

typedef void (*settings_listener_t)(const settings_t *s);

/** Initializes NVS and loads settings (or defaults). */
esp_err_t settings_init(void);
/** Copy of the current settings (thread-safe). */
void settings_get(settings_t *out);
/** Factory values (nothing is saved; the Wi-Fi password field is left empty). */
void settings_defaults(settings_t *out);
/** Valid ranges of settings_t fields (settings_update rejects values outside them). */
#define SETTINGS_LAT_MAX 90.0
#define SETTINGS_LON_MAX 180.0
#define SETTINGS_RADIUS_MIN 1
#define SETTINGS_RADIUS_MAX 250
#define SETTINGS_REFRESH_MIN 5
#define SETTINGS_REFRESH_MAX 300
#define SETTINGS_SAVER_MAX 3600
/** Validates, saves settings to NVS and calls the listener.
 *  Returns ESP_ERR_INVALID_ARG (nothing changed) when a field is outside its valid range or lat/lon is NaN/inf;
 *  ESP_ERR_NO_MEM when the deferred writer task cannot be created (the RAM copy is still updated, but not persisted).
 *  The flash write itself is deferred: later failures are reported by settings_flush_error(). */
esp_err_t settings_update(const settings_t *in);
/** Last error of a deferred NVS write (ESP_OK after a successful write) and the number of failed writes since boot. */
esp_err_t settings_flush_error(void);
uint32_t settings_flush_fail_count(void);
/** Queues a small NVS value in namespace "tracker" for the deferred writer (never blocks on flash; safe from the LVGL thread).
 *  The latest value per key wins. key: at most 15 chars; blob up to SETTINGS_DEFER_MAX bytes. */
#define SETTINGS_DEFER_MAX 64
esp_err_t settings_defer_blob(const char *key, const void *data, size_t len);
esp_err_t settings_defer_i32(const char *key, int32_t value);
/** Writes pending settings to NVS now (they are normally written ~500 ms after the last change). Call before esp_restart(). */
void settings_flush(void);

/** Home menu layout (own NVS blob, deferred write). Apps are identified by a 16-bit hash of their name so that the layout
 *  survives a different registration order. Apps that are not listed are appended after the listed ones, visible. */
#define MENU_MAX 16
typedef struct {
    uint16_t id;      // menu_app_id(app name)
    uint8_t hidden;   // 1 = no tile on the home screen
    uint8_t pad;
} menu_entry_t;
typedef struct {
    uint8_t version;
    uint8_t count;        // used entries of e[], in display order
    uint16_t start_id;    // app opened at boot, 0 = the menu itself
    menu_entry_t e[MENU_MAX];
} menu_cfg_t;

uint16_t menu_app_id(const char *name);   // never 0
void menucfg_get(menu_cfg_t *out);
esp_err_t menucfg_update(const menu_cfg_t *in);
/** Single listener called after every change (from the updating thread). */
void settings_set_listener(settings_listener_t cb);

/** Panel password (HTTP Basic auth, user "admin"). Stored separately from settings_t. */
bool panel_password_get(char out[33]);         // true if a password is set
esp_err_t panel_password_set(const char *pw);  // "" clears it; max 32 characters

#ifdef __cplusplus
}
#endif
