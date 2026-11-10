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
 *  center) as the new snapshot. Reorders and modifies `all`. */
void flights_publish(aircraft_t *all, int n, double clat, double clon, int radius, bool demo);

/** Fetches the aircraft within `fetch_nm` of the point (plat, plon) from the configured source and parses them into `out` (at most
 *  `max`), with dist/brg relative to the view center (clat, clon); aircraft farther than ~1.5 x `view_nm` are dropped.
 *  Returns the number parsed, or -1 after setting an error status. */
int flights_fetch(double plat, double plon, int fetch_nm, double clat, double clon, int view_nm, const flight_cfg_t *c,
                  aircraft_t *out, int max);

/** Wide views (more than FLIGHTS_FETCH_MAX_NM): fetches one sample point of the view, merges it into the aircraft pool and
 *  publishes the pool. Returns the seconds to wait before the next call. */
int flights_wide_cycle(double clat, double clon, int view_nm, const flight_cfg_t *c, int refresh_s);
/** Drops the wide-view pool (back to a normal view, or the radar was closed). */
void flights_wide_reset(void);
