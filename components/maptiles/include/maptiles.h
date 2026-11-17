#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/** Radar radius in screen pixels used for the one-time prefetch (must match R_PX in flights_app.c). */
#define MAPTILES_RADAR_RADIUS_PX 226

/** Mounts the tile cache (SPIFFS partition "storage") and starts the background fetch/decode task. Call after Wi-Fi started. */
esp_err_t maptiles_start(void);

/** Custom tile URL template with {z} {x} {y} (any order); NULL or "" uses the server of the selected style. */
void maptiles_set_url(const char *tmpl);
/** Tile source (MAPSTYLE_* in flights.h): 0 = Esri Canvas dark gray (no labels, default), 1 = Esri light gray (no labels),
 *  2 = OpenStreetMap standard (street names), 3 = Esri satellite imagery (no labels, stored as color).
 *  Changing the source (or the custom URL) clears the tile cache; the map is downloaded again by the follow check. */
void maptiles_set_style(int style);
/** Brightness of the painted map in percent (40..250, default 150): scales the lookup table, so it needs no new download. */
void maptiles_set_brightness(int pct);

/**
 * Keeps the downloaded map in step with the user: reads the flights config and does nothing for a vector-only map or when the map
 * is off. Otherwise it applies the tile source and starts a prefetch for the location in use (manual or GPS) when the place moved
 * more than ~20 km from the last prefetched one, the tile source / URL / zoom presets changed, or the last prefetch did not finish.
 * The tile task calls it ~15 s after the start and then every minute (no network access when nothing changed), so no caller is
 * needed. Once a prefetch has completed for the current place and settings, tiles are no longer requested from the network.
 * Returns ESP_OK when nothing needed doing or the prefetch was queued.
 */
esp_err_t maptiles_follow_location(void);

/**
 * Prefetch of the tiles around a place for the given radar radii (nautical miles), so that every zoom level shows its map
 * instantly and offline afterwards. `radius_px` is the radar radius on screen, `screen_px` the canvas size. Tiles already stored
 * are skipped. Runs in the background, one tile at a time (at most 90 tiles of 32 KB; the radii are worked off in the given
 * order and the cap cuts the last ones). A prefetch for a place more than ~20 km from the previous one clears the flash cache
 * first; when the cache is full the prefetch stops (tiles stay usable from RAM). A call always forces a fresh run (tiles may be
 * requested from the network again until it completes).
 * Returns ESP_ERR_INVALID_STATE while a previous prefetch is still running.
 */
esp_err_t maptiles_prefetch(double lat, double lon, int radius_px, int screen_px, const int *radii_nm, int n_radii);
/** Prefetch ("Download the map") for the location in use at the user's zoom presets. *total gets the tile count to fetch. */
esp_err_t maptiles_prefetch_here(int *total);
/** Progress of the prefetch: done == total when idle. */
void maptiles_prefetch_status(int *done, int *total);

/** Diagnostics of the tile module (for /api/status). */
typedef struct {
    int style;                  // MAPSTYLE_*, -1 = custom URL
    double anchor_lat, anchor_lon;  // place of the last completed or running prefetch (0 when none)
    int tiles_total, tiles_done, tiles_failed;  // of the current / last prefetch run (done = stored or already there)
    bool complete;              // the last prefetch for the anchor completed
    int last_http;              // HTTP status of the last failed download (0 = none or not an HTTP failure)
    int last_err;               // esp_err_t of the last failed download or decode
    uint32_t last_run_s;        // uptime in seconds when the last prefetch ended (0 = none since boot)
    uint32_t flash_free_bytes;  // free bytes of the tile partition
    uint32_t write_failures;    // tile writes that failed even after garbage collection (since boot)
    int gc_err;                 // esp_err_t of the last garbage collection (0 = ok)
    int gc_wipe_ms;             // duration of the garbage collection that follows a cache wipe
    uint32_t flash_tiles;       // tile files in the flash cache
    bool offline_only;          // the map is complete: tiles are read from flash only, never requested from the network
} maptiles_stats_t;
void maptiles_get_stats(maptiles_stats_t *out);

/** Increases whenever a tile finished loading: redraw the map when it changes. */
uint32_t maptiles_generation(void);

/**
 * Paints the map into an RGB565 canvas `dst` (w pixels wide) inside the disk of radius `radius_px` around (cx, cy).
 * The view is centered on lat/lon and drawn at `px_per_nm` pixels per nautical mile. Tiles that are not loaded yet are
 * requested in the background and left unpainted; *complete is false while any are missing (tiles that will never come, in
 * offline mode, do not count).
 * The tiles are already dark and dim (night-map levels or darkened photo), so aircraft and the sweep stay readable on top.
 */
void maptiles_render(uint16_t *dst, int w, int cx, int cy, int radius_px, double lat, double lon, float px_per_nm,
                     bool *complete);

#ifdef __cplusplus
}
#endif
