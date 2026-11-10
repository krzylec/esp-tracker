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
/** Tile source: 0 = Esri Canvas dark gray (no labels, default), 1 = Esri light gray (no labels), 2 = OpenStreetMap standard.
 *  Changing the source (or the custom URL) clears the tile cache: download the map again afterwards. */
void maptiles_set_style(int style);
/** Brightness of the painted map in percent (40..250, default 150): scales the lookup table, so it needs no new download. */
void maptiles_set_brightness(int pct);

/**
 * One-time prefetch of the tiles around the user's location for the given radar radii (nautical miles), so that every
 * zoom level shows its map instantly and offline afterwards. `radius_px` is the radar radius on screen, `screen_px` the
 * canvas size. Tiles already stored are skipped. Runs in the background, one tile at a time (at most 90 tiles of 32 KB;
 * the radii are worked off in the given order and the cap cuts the last ones). A prefetch for a place more than ~20 km from the
 * previous one clears the flash cache first; when the cache is full the prefetch stops (tiles stay usable from RAM).
 * Returns ESP_ERR_INVALID_STATE while a previous prefetch is still running.
 */
esp_err_t maptiles_prefetch(double lat, double lon, int radius_px, int screen_px, const int *radii_nm, int n_radii);
/** Prefetch for the location in use (manual or GPS) at all radar zoom levels. *total gets the tile count to fetch. */
esp_err_t maptiles_prefetch_here(int *total);
/** Progress of the prefetch: done == total when idle. */
void maptiles_prefetch_status(int *done, int *total);

/** Increases whenever a tile finished loading: redraw the map when it changes. */
uint32_t maptiles_generation(void);

/**
 * Paints the map into an RGB565 canvas `dst` (w pixels wide) inside the disk of radius `radius_px` around (cx, cy).
 * The view is centered on lat/lon and drawn at `px_per_nm` pixels per nautical mile. Tiles that are not loaded yet are
 * requested in the background and left unpainted; *complete is false while any are missing.
 * The tiles are already dark and dim (inverted OSM colors), so aircraft and the sweep stay readable on top.
 */
void maptiles_render(uint16_t *dst, int w, int cx, int cy, int radius_px, double lat, double lon, float px_per_nm,
                     bool *complete);

#ifdef __cplusplus
}
#endif
