#pragma once
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define FLIGHTS_MAX 100
#define FLIGHT_TRAIL_MAX 8

// aircraft_t.flags
#define FLIGHT_F_HIGHLIGHT 0x01  // matches the callsign highlight list
#define FLIGHT_F_MILITARY 0x02   // military flag from the ADS-B database
#define FLIGHT_F_EMERGENCY 0x04  // squawk 7500 / 7600 / 7700

// aircraft_t.category: which silhouette the radar draws (derived from the emitter category, the type code and the military flag)
enum { AC_CAT_UNKNOWN = 0, AC_CAT_AIRLINER, AC_CAT_LIGHT, AC_CAT_HELI, AC_CAT_JET, AC_CAT_MIL, AC_CAT_GLIDER, AC_CAT_VEHICLE, AC_CAT_COUNT };

typedef struct {
    float lat, lon;
} flight_pos_t;

typedef struct {
    float east, north;  // nm from the snapshot center, same great-circle geometry as dist_nm / brg
} flight_off_t;

#define FLIGHT_TRAIL_DEF 5  // default trail length (points)
#define FLIGHT_BLEND_S 4.0f  // the first real data after a night simulation takes over this smoothly
#define FLIGHT_BLEND_LIVE_S 1.5f  // every later list: the small correction toward the fresh fix fades out this fast

typedef struct {
    char hex[8];
    char callsign[10];
    char type[6];        // ICAO type, e.g. B738
    char reg[12];        // registration
    char cat[3];         // ADS-B emitter category, e.g. A3 (large), A5 (heavy), A7 (rotorcraft), C2 (ground vehicle)
    char squawk[5];
    double lat, lon;
    int alt_ft;          // barometric altitude, -1 if unknown
    bool on_ground;
    float gs_kn;         // ground speed
    float track;         // heading over ground, degrees
    int vs_fpm;          // vertical speed, feet per minute (0 if unknown)
    float dist_nm;       // distance from the radar center
    float brg;           // bearing from the radar center, degrees (0 = north)
    uint8_t flags;       // FLIGHT_F_*
    uint8_t trail_n;     // valid entries in trail
    float blend_e, blend_n;  // nm; the shown position starts this far off (where the simulation had it) and settles within FLIGHT_BLEND_S
    flight_off_t trail[FLIGHT_TRAIL_MAX];  // previous positions, oldest first
    uint8_t category;    // AC_CAT_*
    float blend_s;       // seconds the blend offset takes to die out (0 = FLIGHT_BLEND_S)
} aircraft_t;

// ---------- configuration (stored in NVS as one blob, edited from the web panel) ----------
enum { UNIT_ALT_FT = 0, UNIT_ALT_FL = 1, UNIT_ALT_M = 2 };        // FL = flight level above 18000 ft
enum { UNIT_SPD_KT = 0, UNIT_SPD_KMH = 1, UNIT_SPD_MPH = 2 };
enum { UNIT_DIST_NM = 0, UNIT_DIST_KM = 1, UNIT_DIST_MI = 2 };
enum { LABEL_NONE = 0, LABEL_CALLSIGN = 1, LABEL_TYPE = 2, LABEL_ALT = 3, LABEL_CALLSIGN_ALT = 4 };
enum { COLOR_ALT = 0, COLOR_SPEED = 1, COLOR_SINGLE = 2 };
enum { SRC_ADSBLOL = 0, SRC_AIRPLANES_LIVE = 1, SRC_CUSTOM = 2, SRC_ADSBFI = 3, SRC_COUNT };  // stored values: append only
enum { MAP_OFF = 0, MAP_ON_WAKE = 1, MAP_ALWAYS = 2 };
enum { LABELRANK_NEAREST = 0, LABELRANK_LOWEST = 1, LABELRANK_FASTEST = 2, LABELRANK_HIGHEST = 3 };
#define FLIGHT_ZOOM_MIN_N 2       // zoom presets the user can keep: at least two, at most five
#define FLIGHT_ZOOM_MAX_N 5
// Number of vector-map layers (== VM_L_COUNT in vectormap.h; flights.c asserts it, this header does not include vectormap.h)
#define FLIGHT_LAYER_N 9
#define FLIGHT_LAYER_BRIGHT_MIN 20
#define FLIGHT_LAYER_BRIGHT_MAX 200
#define FLIGHT_LAYER_BRIGHT_DEFAULT 100
#define FLIGHT_ZOOM_NM_MAX 2500   // the farthest radar radius (nm)
#define FLIGHT_AUTO_COUNT_MIN 3   // auto zoom: aircraft the view should hold
#define FLIGHT_AUTO_COUNT_MAX 30
#define FLIGHT_AUTO_COUNT_DEF 12
#define DETAIL_OPEN_LONG 0  // flight_cfg_t.detail_open values: hold on an aircraft opens its card (default; a tap does nothing)
#define DETAIL_OPEN_TAP 1   // a tap on an aircraft opens its card
#define WX_OFF 0         // flight_cfg_t.wx_mode values
#define WX_AWAKE 1
#define WX_AWAKE_SAVER 2
#define WX_COLOR_RAINVIEWER 0  // flight_cfg_t.wx_color_mode values: RainViewer's own palette (default)
#define WX_COLOR_GRAY 1        // neutral grays
#define WX_COLOR_CUSTOM 2      // wx_color_rgb scaled by the echo strength
#define WX_COLOR_DEF_R 0xA0    // default custom tint: light gray-blue
#define WX_COLOR_DEF_G 0xA8
#define WX_COLOR_DEF_B 0xB8
#define MAPSTYLE_ESRI_IMAGERY 3 // map_style is fixed to this value (the Esri satellite photo, no text); the other former sources (0..2, 4) are gone, the number is kept for stored blobs
// map brightness presets (map_preset / saver_map_preset): derived map_bright + line_bright come from a table in flights_map_cfg.c; CUSTOM keeps the sliders
enum { MAP_PRESET_VDARK = 0, MAP_PRESET_DARK = 1, MAP_PRESET_NORMAL = 2, MAP_PRESET_LIGHT = 3, MAP_PRESET_VLIGHT = 4, MAP_PRESET_CUSTOM = 5, MAP_PRESET_COUNT = 6 };
enum { MAPK_STREETS = 0, MAPK_TILES = 1, MAPK_VECTOR = 2, MAPK_BOTH = 3 };  // map type: VECTOR = vector map only (default, offline), TILES = Esri satellite photo tiles, BOTH = vector lines over the photo; STREETS is the removed "vector + street tiles" and is migrated to VECTOR by cfg_sanitize (value kept for stored blobs)
enum { SWEEP_SMOOTH = 0, SWEEP_BEAM = 1, SWEEP_DUAL = 2, SWEEP_LONG = 3 };  // beam: no trail, the cheapest; dual: two opposite beams; long: a slowly fading tail

typedef struct {
    uint8_t version;
    // units
    uint8_t unit_alt, unit_spd, unit_dist;
    // filters
    uint8_t hide_ground;     // hide aircraft on the ground
    uint8_t hide_vehicles;   // hide ground vehicles / obstacles (category C*)
    uint8_t only_moving;     // hide aircraft slower than 30 kt
    uint8_t max_aircraft;    // radar / list cap, 5..FLIGHTS_MAX
    uint16_t alt_min_ft;     // altitude window, 0 / 0 = no limit
    uint16_t alt_max_ft;
    uint8_t callsign_only;   // 1 = show only callsigns matching the highlight list
    char callsigns[40];      // comma separated callsign prefixes, e.g. "LOT,RYR,WZZ"
    // radar look
    uint8_t rings;           // 1..4
    uint8_t labels;          // LABEL_*
    uint8_t label_count;     // how many nearest aircraft get a label (0..20)
    uint8_t icon_size;       // 1 small, 2 medium, 3 large
    uint8_t color_mode;      // COLOR_*
    uint8_t trails;          // trail length in points, 1..FLIGHT_TRAIL_MAX; shown or not: RADAR_I_TRAILS in radar_items / saver_items
    uint8_t smooth;          // FLIGHT_SMOOTH_*: 0 off, 1 dead reckoning between updates (older blobs / backups stored 0 or 1), 2..3 smoother
    // sweep animation
    uint8_t sweep;           // legacy mirror of radar_items & RADAR_I_SWEEP (kept for older firmware and backups)
    uint8_t sweep_s;         // seconds per revolution, 25..60 (default 30)
    // alert
    uint8_t alert_nm;        // highlight when an aircraft is closer than this, 0 = off
    // data source
    uint8_t source;          // SRC_*
    char custom_url[96];     // for SRC_CUSTOM; may contain {lat} {lon} {r}
    // map background (appended later: older stored blobs are shorter and get these defaults)
    uint8_t map_mode;        // MAP_*: off / only after the screen was woken / always
    char map_url[96];        // UNUSED since the custom tile source was removed (kept for the blob layout; sanitize clears it)
    uint8_t sweep_style;     // SWEEP_*: smooth fading trail or a lone beam (lightest on the CPU)
    uint8_t map_kind;        // awake kind: MAPK_VECTOR (default), MAPK_TILES (satellite photo) or MAPK_BOTH; a stored MAPK_STREETS becomes MAPK_VECTOR
    uint8_t map_saver;       // 1 = show the vector map (dim, no labels) in the screensaver too
    // weather radar overlay (RainViewer), appended later: older blobs get these defaults
    uint8_t wx_mode;         // WX_* : 0 = off (default), 1 = awake only, 2 = awake and in the screensaver (newest frame, dimmed)
    uint8_t wx_opacity;      // 20..100 %, default 60
    uint8_t wx_anim;         // 1 = loop the last ~hour of radar frames
    // which aircraft get the label (appended later; sits in the former tail padding, so the size is unchanged)
    uint8_t label_rank;      // LABELRANK_*: the label_count nearest / lowest / fastest / highest aircraft
    // screensaver map items (appended later; map_saver above is the "map lines" switch). Older blobs get airports on, cities off.
    uint8_t saver_airports;  // 1 = dim airport markers + ICAO codes in the screensaver (default)
    uint8_t saver_cities;    // 1 = dim city dots + names in the screensaver (default off)
    // tile source of the map background (appended later; older blobs get 0)
    uint8_t map_style;       // UNUSED selector, always MAPSTYLE_ESRI_IMAGERY after sanitize (kept for the blob layout)
    uint8_t map_bright;      // map background brightness in percent, 40..250 (default 150); 0 in older blobs = default
    // radar look of the vector map (appended later; blobs of 268 bytes or less get these defaults)
    uint8_t theme;           // color theme index (vm_theme_t table in vectormap/themes.c), 0 = Classic
    uint8_t line_bright;     // brightness of the map lines in percent, 20..200 (default 100)
    uint8_t line_width;      // map line width 1..3 (default 2)
    uint16_t map_layers;     // VM_L_* mask of the awake map (default all)
    // parts of the awake radar (appended later; older blobs get all of them, the sweep bit from `sweep`)
    uint8_t radar_items;     // RADAR_I_* mask (settings.h); `sweep` above mirrors its sweep bit for older firmware
    // artificial traffic (appended later; older blobs get the default)
    uint8_t demo_count;      // number of artificial aircraft, FLIGHT_DEMO_MIN..FLIGHT_DEMO_MAX (default FLIGHT_DEMO_DEF)
    // feed fallback (appended later; 0 in older blobs = the default: switch)
    uint8_t source_strict;   // 1 = only `source`; 0 = another public feed takes over while `source` keeps failing
    // layers of the screensaver map (appended later; older blobs keep the pre-filled default: all layers)
    uint16_t saver_map_layers;  // VM_L_* mask used while the screensaver runs (default all)
    // The screensaver gets its own copy of every look value of the awake radar, and the awake radar its own face brightness
    // (appended later; blobs of 280 bytes or less: the saver_* values are copied from the awake ones, radar_detail = 100).
    uint8_t radar_detail;    // brightness of the rings, compass and own mark of the awake radar, 20..200 % (default 100); the saver's: ui_cfg_t.saver_detail
    uint8_t saver_rings;     // 1..4
    uint8_t saver_labels;    // LABEL_*
    uint8_t saver_icon_size; // 1 small, 2 medium, 3 large
    uint8_t saver_trails;    // trail length in points, 1..FLIGHT_TRAIL_MAX
    uint8_t saver_sweep_style;  // SWEEP_*
    uint8_t saver_sweep_s;   // seconds per revolution, 25..60
    uint8_t saver_theme;     // color theme index
    uint8_t saver_line_bright;  // 20..200 %
    uint8_t saver_line_width;   // 1..3
    // radar zoom presets and auto zoom (appended later; blobs of 290 bytes or less get the defaults: auto zoom off)
    uint8_t zoom_n;          // number of presets on the zoom slider, FLIGHT_ZOOM_MIN_N..FLIGHT_ZOOM_MAX_N
    uint8_t auto_zoom;       // 1 = the radar picks the radius so that about auto_zoom_count aircraft fit
    uint8_t auto_zoom_count; // FLIGHT_AUTO_COUNT_MIN..FLIGHT_AUTO_COUNT_MAX (default FLIGHT_AUTO_COUNT_DEF)
    uint8_t zoom_rsv;        // keeps zoom_nm on the 2-byte alignment explicitly (always 0)
    uint16_t zoom_nm[FLIGHT_ZOOM_MAX_N];  // ascending, unique, 1..FLIGHT_ZOOM_NM_MAX nautical miles; the first zoom_n are used
    // weather overlay colour (appended later; blobs of 304 bytes or less get WX_COLOR_RAINVIEWER and the default custom colour)
    uint8_t wx_color_mode;   // WX_COLOR_*
    uint8_t wx_color_rgb[3]; // tint for WX_COLOR_CUSTOM: r, g, b (default WX_COLOR_DEF_R/G/B)
    // saver map look in the same terms as the awake one (appended later; blobs of 308 bytes or less are migrated once, see cfg_load)
    uint8_t cfg_rev;         // 0 = blob from before the saver map look values (migrated on load), 1 = current
    uint8_t saver_map_bright;   // like map_bright, for the screensaver
    uint8_t saver_wx_opacity;   // like wx_opacity, for the screensaver
    uint8_t cfg_rsv;         // keeps the size even, no implicit padding (always 0)
    // brightness of each vector-map layer (appended later; blobs of 312 bytes or less keep the pre-filled default 100). Index = VM_L_* bit
    // number; the effective line brightness is line_bright * layer_bright[i] / 100.
    uint8_t layer_bright[FLIGHT_LAYER_N];        // awake radar, FLIGHT_LAYER_BRIGHT_MIN..MAX %
    uint8_t saver_layer_bright[FLIGHT_LAYER_N];  // screensaver radar
    // declutter at wide views, shared by both looks (appended later; 0 = no limit)
    uint16_t label_max_nm;   // aircraft labels hidden above this view radius (the selected aircraft keeps its label)
    uint16_t names_max_nm;   // map names (cities, ICAO codes) hidden above this view radius; dots and markers stay
    // how the aircraft detail card opens (appended later; blobs of 334 bytes or less keep the pre-filled DETAIL_OPEN_LONG)
    uint8_t detail_open;     // DETAIL_OPEN_*
    uint8_t detail_rsv;      // keeps the size even, no implicit padding (always 0)
    // map mode and brightness preset per look (appended later; blobs of 336 bytes or less: awake and saver preset MAP_PRESET_CUSTOM so the
    // sliders stay as they were, saver_map_kind derived from the old saver behaviour). map_kind above is the awake kind.
    uint8_t map_preset;      // MAP_PRESET_*, awake radar
    uint8_t saver_map_kind;  // MAPK_VECTOR / MAPK_TILES / MAPK_BOTH, screensaver
    uint8_t saver_map_preset;  // MAP_PRESET_*, screensaver
    uint8_t map_rsv;         // keeps the size even, no implicit padding (always 0)
} flight_cfg_t;  // 340 bytes: the struct is 2-byte aligned and 340 is even, so there is no padding

/** The look values of one side (awake radar or screensaver): pointers into a flight_cfg_t, so one table of rows / one drawing
 *  path serves both. */
typedef struct {
    uint8_t *rings, *labels, *icon_size, *trails, *sweep_style, *sweep_s, *theme, *line_bright, *line_width;
    uint16_t *map_layers;
    uint8_t *map_bright, *wx_opacity;
    uint8_t *layer_bright;  // FLIGHT_LAYER_N entries
    uint8_t *map_kind, *map_preset;  // MAPK_* / MAP_PRESET_*
} radar_look_t;

static inline radar_look_t flights_look(flight_cfg_t *c, bool saver)
{
    return saver ? (radar_look_t){&c->saver_rings, &c->saver_labels, &c->saver_icon_size, &c->saver_trails, &c->saver_sweep_style,
                                  &c->saver_sweep_s, &c->saver_theme, &c->saver_line_bright, &c->saver_line_width, &c->saver_map_layers,
                                  &c->saver_map_bright, &c->saver_wx_opacity, c->saver_layer_bright, &c->saver_map_kind, &c->saver_map_preset}
                 : (radar_look_t){&c->rings, &c->labels, &c->icon_size, &c->trails, &c->sweep_style, &c->sweep_s, &c->theme,
                                  &c->line_bright, &c->line_width, &c->map_layers, &c->map_bright, &c->wx_opacity, c->layer_bright,
                                  &c->map_kind, &c->map_preset};
}

// Why the radar shows artificial traffic (flights_snapshot_t.demo_reason).
enum {
    FLIGHT_DEMO_OFF = 0,  // real data
    FLIGHT_DEMO_SETTING,  // the user switched the demo on
    FLIGHT_DEMO_NO_WIFI,  // by itself: no network
    FLIGHT_DEMO_NIGHT,    // by itself: a night without requests, after the simulation from the last real data ran out
};
#define FLIGHT_DEMO_MIN 1
#define FLIGHT_DEMO_MAX 50
#define FLIGHT_DEMO_DEF 16

typedef struct {
    aircraft_t list[FLIGHTS_MAX];  // sorted by distance, nearest first
    int count;                     // entries in list
    int total;                     // aircraft received before filtering / truncation
    double center_lat, center_lon;
    int radius_nm;
    bool demo;                     // artificial traffic (demo_reason says why)
    uint8_t demo_reason;           // FLIGHT_DEMO_*
    bool ok;                       // last update succeeded
    char status[48];
    uint32_t age_ms;               // time since last successful update, UINT32_MAX if never
    bool alert;                    // an aircraft is inside the alert distance
    char alert_hex[8];
    bool sim;                      // night simulation: positions are computed from old data, nothing was requested
    uint16_t sim_age_s;            // seconds of simulated flight since the last real data (sim only)
} flights_snapshot_t;

/** Loads the configuration and starts the background fetch task (live API or demo data per settings). */
esp_err_t flights_start(void);
/** Copies the latest data. The snapshot is large (~17 KB): allocate it in PSRAM, never on a stack or in internal .bss. */
void flights_get(flights_snapshot_t *out);
/** Number of aircraft the radar currently has (snapshot count) without copying the snapshot; 0 before start. */
int flights_aircraft_count(void);
/** Display name of feed SRC_* ("adsb.lol", "custom", ...); "?" when out of range. */
const char *flights_source_name(int src);
/** The feed (SRC_*) the last request went to: the configured one, or the one that took over while it fails. */
int flights_source_in_use(void);
/** Number of aircraft feed requests started since boot (to see that nothing is requested during the night simulation). */
uint32_t flights_request_count(void);
/** Aircraft ignored since boot because the feed gave no hex address. */
uint32_t flights_feed_rejected(void);
/** Feed failure history since boot (times are uptime seconds, 0 = never). */
typedef struct {
    uint32_t fails;          // failed fetches (also "No Wi-Fi" cycles)
    uint32_t last_fail_s;
    uint32_t last_ok_s;
    char last_reason[48];    // the status text of the last failure
    char last_source[16];    // the feed that failed
} flights_fail_stats_t;
void flights_fail_stats(flights_fail_stats_t *out);
/** Requests an immediate refresh (e.g. after a settings change). */
void flights_refresh_now(void);
/** Radius the radar currently shows, 0 when it is closed. Above 250 nm (the reach of the feeds) the whole view is sampled
 *  point by point; up to 250 nm the fetch radius is settings_t.radius_nm. */
void flights_set_view_nm(int nm);
/** Zoom state for diagnostics (the radar writes it, /api/flights reads it). */
typedef struct {
    int view_nm;            // target radius of the radar view
    bool auto_active;       // auto zoom switched on
    uint32_t auto_steps;    // automatic zoom steps since the radar opened
} flights_zoom_diag_t;
void flights_zoom_diag_set(const flights_zoom_diag_t *d);
void flights_zoom_diag_get(flights_zoom_diag_t *out);
/** Trail points recorded since boot (diagnostics: a trail that stays short or empty shows here). */
uint32_t flights_trail_points(void);
/** Stops fetching while true (a firmware upload is running); a fetch already in progress finishes first. */
void flights_set_paused(bool paused);

void flights_cfg_get(flight_cfg_t *out);
/** Validates, saves and applies a configuration (also triggers a refresh). */
esp_err_t flights_cfg_set(const flight_cfg_t *in);
void flights_cfg_defaults(flight_cfg_t *out);

/** Touches on the radar that woke the screen and were therefore ignored (diagnostics, /api/diag "radar_wake_touches_dropped"). */
void flights_note_wake_touch_dropped(void);
uint32_t flights_wake_touches_dropped(void);

/** flight_route_t.state */
enum { FLIGHT_ROUTE_NONE = 0, FLIGHT_ROUTE_LOADING, FLIGHT_ROUTE_OK, FLIGHT_ROUTE_FAILED };

/** Origin and destination of a flight (adsbdb callsign API; the ADS-B feeds carry none). Codes are IATA, or ICAO when the airport has
 *  no IATA code; names are the city (or the airport name), plain ASCII, possibly shortened. */
typedef struct {
    char from_code[5], to_code[5];
    char from_name[24], to_name[24];
    char airline[28];  // airline name from the same reply ("" when unknown), plain ASCII
    uint8_t state;  // FLIGHT_ROUTE_*; the other fields are valid only when OK
} flight_route_t;

/** Route of the flight with this callsign. Never blocks: returns the cached result (true only for state OK) and, when the callsign is
 *  unknown, starts a lookup in the flights task (one request at a time, the latest callsign asked for goes first); ask again later.
 *  Failures are remembered for a while before the next attempt. Callsign: [A-Za-z0-9], at most 8 characters, else FAILED at once. */
bool flights_route_get(const char *callsign, flight_route_t *out);

/** Route lookup counters since boot (skipped lookups, e.g. no Wi-Fi, are not counted). */
typedef struct {
    uint32_t lookups, ok, unknown, error;
    uint32_t reused, new_conn;                 // lookups sent over an open connection / over a fresh TLS connection
    uint32_t prefetch_requests, prefetch_hits; // background lookups queued / answers that were ready when the card asked
    int last_status;      // HTTP status of the last lookup, 0 = no reply (connect / TLS error)
    uint32_t last_ms;      // duration of the last lookup
} flights_route_stats_t;

void flights_route_stats(flights_route_stats_t *out);

/** Aircraft database fields of the SELECTED aircraft only (kept out of aircraft_t: ~6 KB less PSRAM). 0 / "" = unknown. */
typedef struct {
    char hex[8];
    char desc[32];           // full type name, e.g. "BOEING 737-800"
    char operator_name[28];  // owner / operator (ownOp)
    int year;                // year of manufacture
} flight_detail_t;

/** Tells the feed parser which aircraft to keep details for ("" = none). Any thread; clears the details when the hex changes. */
void flights_set_selected_hex(const char *hex);
/** Copies the details of `hex` when the last feed reply held it (true), false while they are not known yet. Any thread. */
bool flights_get_selected_detail(const char *hex, flight_detail_t *out);
/** Diagnostics: feed replies that held / lacked the selected aircraft since boot. */
void flights_detail_stats(uint32_t *hits, uint32_t *misses);

/** AC_CAT_* from the ADS-B emitter category (e.g. "A3"), the ICAO type code and the aircraft flags (FLIGHT_F_*). */
uint8_t flights_classify(const char *cat, const char *type, uint8_t flags);

/** East / north offset (nautical miles) from the radar center, advanced by `age_s` seconds of flight. */
void flights_extrapolate(const aircraft_t *a, float age_s, float *east_nm, float *north_nm);
/** Same, with the blend correction settling the way smoothing level `level` (flight_cfg_t.smooth) wants. */
void flights_extrapolate_lvl(const aircraft_t *a, float age_s, uint8_t level, float *east_nm, float *north_nm);

/** flight_cfg_t.smooth: how smoothly the radar animates aircraft (applies to the awake radar and the screensaver). */
enum { FLIGHT_SMOOTH_OFF = 0, FLIGHT_SMOOTH_NORMAL = 1, FLIGHT_SMOOTH_HIGH = 2, FLIGHT_SMOOTH_MAX = 3, FLIGHT_SMOOTH_COUNT };

/** What one smoothing level does; the one table of these numbers is in flights.c. */
typedef struct {
    float blend_s;         // a new list: the correction toward the fresh fix dies out in this many seconds
    bool ease_blend;       // true = ease-out (fast first, then slowly), false = linear
    float heading_tau_s;   // time constant of the drawn heading following the track; 0 = the heading snaps to the data
    bool fine_heading;     // true = 72 icon headings (5 degrees), false = 36 (10 degrees)
    bool subpixel;         // true = icons are positioned with 1/16 pixel accuracy
    float fade_s;          // an aircraft appears / disappears over this many seconds; 0 = at once
    uint16_t frame_ms;     // frame period while aircraft move (0 = the usual period of the mode)
} flight_smooth_t;

/** Parameters of a level; any value above FLIGHT_SMOOTH_MAX is treated as FLIGHT_SMOOTH_MAX. Never NULL. */
const flight_smooth_t *flights_smooth_params(uint8_t level);

/** True when dead reckoning moves this aircraft (airborne and faster than a taxiing speed). */
bool flights_aircraft_moves(const aircraft_t *a);

// text helpers honoring the configured units
void flights_fmt_alt(const flight_cfg_t *c, const aircraft_t *a, char *out, size_t n);
void flights_fmt_speed(const flight_cfg_t *c, float kn, char *out, size_t n);
void flights_fmt_dist(const flight_cfg_t *c, float nm, char *out, size_t n);
const char *flights_unit_dist(const flight_cfg_t *c);

#ifdef __cplusplus
}
#endif
