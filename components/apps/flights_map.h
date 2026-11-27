// Internal API between the Flights radar (flights_app.c) and its map layer code (flights_map.c): which map the static layer shows,
// its repaint key contribution, and the basemap / vector paint.
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "flights.h"
#include "vectormap.h"

// What the static layer shows under the aircraft (bit set): the dim raster basemap and/or the crisp vector overlay
enum { MV_TILES = 1, MV_VECTOR = 2, MV_DIM = 4, MV_SLINES = 8, MV_SAPT = 16, MV_SCITY = 32, MV_NOFILL = 64 };  // SLINES..SCITY: screensaver items; NOFILL: vector over the photo without area fills

int flights_map_view(const flight_cfg_t *cfg, bool in_saver);  // MV_* bits for the awake radar or the screensaver, 0 = no map
void flights_map_apply_brightness(const radar_look_t *lk);     // raster basemap brightness of the look (maptiles caches tiles at this level)
// mixes the map's part into the static layer key: kind / brightness (mv != 0) and the view center
uint64_t flights_map_key(uint64_t key, int mv, const radar_look_t *lk, double center_lat, double center_lon);
void flights_map_log(int mv, const radar_look_t *lk, bool saver);  // rare I log (kind, preset, brightness), only when one of the look's map inputs changed

// Paints the map under the aircraft into the RGB565 canvas `dst` (size x size, centred, radius r_px): raster tiles first, then vectors.
// Returns the number of vector labels written to vl. *tiles_complete is cleared when raster tiles were missing, *tiles_try_ms is stamped
// when the raster pass ran. max_labels 0 keeps dots and markers but draws no names.
int flights_map_paint(int mv, uint16_t *dst, int size, int r_px, double lat, double lon, float px_per_nm, int view_nm, int max_labels,
                      vm_label_t *vl, bool *tiles_complete, uint32_t *tiles_try_ms);
