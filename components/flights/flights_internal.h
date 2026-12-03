// Shared between the files of the flights component (not part of its public API).
#pragma once
#include <stdbool.h>
#include "flights.h"

#define FLIGHTS_MAX_PARSED 700   // a 250 nm reply over Europe holds several hundred aircraft: parse them all so the wide view can pick from all
#define FLIGHTS_FETCH_MAX_NM 250 // the point feeds (adsb.lol, airplanes.live) stop at 250 nm

/** Status line of the snapshot ("Live: 40 aircraft", "Network error", ...). */
void flights_set_status(bool ok, const char *fmt, ...) __attribute__((format(printf, 2, 3)));

/** Great-circle distance (nm) and initial bearing (degrees, 0 = north) from the center: the same geometry as the azimuthal
 *  equidistant map, so aircraft stay on their spot on the map at any zoom. */
void flights_rel_pos(double clat, double clon, double lat, double lon, float *dist_nm, float *brg);
/** Point `dist_nm` away from (lat, lon) along `brg_deg` on the great circle. */
void flights_dest_point(double lat, double lon, double brg_deg, double dist_nm, double *out_lat, double *out_lon);

/** Filters, selects (nearest, or spread over the view from 100 nm on) and publishes `n` aircraft (dist/brg relative to the
 *  center) as the new snapshot. Reorders and modifies `all`. `demo_reason`: FLIGHT_DEMO_* (FLIGHT_DEMO_OFF = real data).
 *  Returns false (error status already set) when it ran out of memory and published nothing. */
bool flights_publish(aircraft_t *all, int n, double clat, double clon, int radius, uint8_t demo_reason);

#define FLIGHTS_MOVE_MIN_KN 20.0f  // slower aircraft are not moved by dead reckoning (taxiing, hovering)

// demo.c
/** Moves the artificial traffic (`count` aircraft around the center) on to now and publishes it. `reason`: FLIGHT_DEMO_*. */
void flights_demo_step(double clat, double clon, int radius, int count, uint8_t reason);

#define FLIGHTS_SIM_MAX_S 1800  // a night simulation lasts at most this long after the last real data
#define FLIGHTS_SIM_STEP_MIN_S 5
#define FLIGHTS_SIM_STEP_MAX_S 30  // the radar dead-reckons at most this long between two lists (flights_extrapolate)

/** Like flights_publish, for a simulated list: marks the snapshot `sim` (`sim_age_s` seconds after the last real data). */
void flights_publish_sim(aircraft_t *all, int n, double clat, double clon, int radius, int sim_age_s);

// sim.c
/** Remembers the last real reply (unfiltered) as the base of a later simulation. */
void flights_sim_save(const aircraft_t *all, int n, double clat, double clon, int radius);
/** True when there is a real reply to simulate from (an empty reply counts). */
bool flights_sim_has_base(void);
/** True when the base is older than FLIGHTS_SIM_MAX_S: nothing is simulated from it any more. */
bool flights_sim_over(void);
/** Forgets the base and frees its memory (the option was switched off). */
void flights_sim_release(void);
/** Publishes the base advanced to now (nothing once flights_sim_over()). `step_s` is the wanted pace (the refresh interval, clamped to
 *  FLIGHTS_SIM_STEP_MIN_S..FLIGHTS_SIM_STEP_MAX_S). Returns the seconds to wait for the next step. */
int flights_sim_step(int step_s);

/** Fetches the aircraft within `fetch_nm` of the point (plat, plon) from the configured source and parses them into `out` (at most
 *  `max`), with dist/brg relative to the view center (clat, clon); aircraft farther than ~1.5 x `view_nm` are dropped.
 *  Returns the number parsed, or -1 after setting an error status. */
int flights_fetch(double plat, double plon, int fetch_nm, double clat, double clon, int view_nm, const flight_cfg_t *c,
                  aircraft_t *out, int max);

// route.c
/** Allocates the route cache (PSRAM). Failure is not fatal: lookups then report FLIGHT_ROUTE_FAILED. */
void flights_route_init(void);
/** Frees the route cache (flights_start failed after flights_route_init). */
void flights_route_deinit(void);
/** Serves the pending route lookup, if any (one HTTPS request, at most ROUTE_TIMEOUT_MS). Flights task only. */
void flights_route_service(void);
#define FLIGHTS_ROUTE_PREFETCH_N 4      // nearest aircraft whose route is looked up in the background
#define FLIGHTS_ROUTE_PREFETCH_SCAN 12  // callsigns handed to flights_route_prefetch (some may be unusable)
/** Queues a background lookup for the first of the nearest FLIGHTS_ROUTE_PREFETCH_N callsigns without a cache entry (rate limited,
 *  cheap, never blocks). `callsigns` are in distance order. Flights task only; not for demo / simulated lists. */
void flights_route_prefetch(const char *const *callsigns, int n);
/** Closes the route connection when it was idle too long or Wi-Fi is down. Flights task only, call once per cycle. */
void flights_route_idle_check(bool wifi_up);
/** Wakes the flights task without asking for a refresh (it serves the route lookup and goes back to sleep). */
void flights_wake_task(void);

/** Wide views (more than FLIGHTS_FETCH_MAX_NM): fetches one sample point of the view, merges it into the aircraft pool and
 *  publishes the pool. Returns the seconds to wait before the next call. */
int flights_wide_cycle(double clat, double clon, int view_nm, const flight_cfg_t *c, int refresh_s);
/** Drops the wide-view pool (back to a normal view, or the radar was closed). */
void flights_wide_reset(void);
