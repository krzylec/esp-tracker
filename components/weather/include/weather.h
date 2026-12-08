#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define WEATHER_ATTRIBUTION "Weather data by RainViewer"

/** Starts the background task (idle until weather_set_enabled(true)). Call after Wi-Fi started. */
esp_err_t weather_start(void);

/**
 * Turns the overlay data on or off. Off: no network traffic at all; the tiles stay in PSRAM for 5 minutes (a quick wake-up shows
 * them at once) and are then freed. Cheap and idempotent: safe to call every second.
 */
void weather_set_enabled(bool on);

/** Radar frames known (0 = list not loaded yet), oldest first, at most 6 (about the last hour, 10 minutes apart). */
int weather_frame_count(void);
/** Unix time of frame `idx` (0 = oldest), 0 if unknown. */
uint32_t weather_frame_time(int idx);

/** Increases whenever a tile or the frame list arrived: repaint the overlay when it changes. */
uint32_t weather_generation(void);

/** Tile download outcomes since boot (for /api/status or /api/diag). */
typedef struct {
    uint32_t tiles_ok;      // tiles decoded and cached
    uint32_t tiles_404;     // the server has no such tile (negative-cached for 2 minutes)
    uint32_t decode_fail;   // PNG did not decode (negative-cached)
    uint32_t net_errors;    // network / server errors (the overlay backs off for a minute)
    uint32_t queue_full;    // a request that could not be queued
    uint32_t list_rejected; // frame list came back with no valid frame (the known frames were kept)
    uint32_t conn_retries;  // a reused keep-alive connection failed and the request was retried on a new one
    uint32_t stale_used;    // tile lookups answered with a tile of another frame while the exact one downloads
} weather_diag_t;
void weather_diag_get(weather_diag_t *out);

#define WEATHER_COLOR_RAINVIEWER 0 // same values as flight_cfg_t.wx_color_mode
#define WEATHER_COLOR_GRAY 1
#define WEATHER_COLOR_CUSTOM 2

/** Overlay colour: RainViewer palette, gray, or `rgb` (r, g, b) scaled by the echo strength. Call from the LVGL thread (as
 *  weather_render); idempotent, logs once when the value changes. rgb may be NULL unless mode is custom. */
void weather_set_color(int mode, const uint8_t rgb[3]);

/**
 * Blends the rain overlay of frame `frame_idx` onto the RGB565 canvas `dst` (w pixels wide) inside the disk of radius `radius_px`
 * around (cx, cy), with the same projection as maptiles_render() / vectormap_render() so everything lines up. `opacity` 20..100 %.
 * Never blocks on the network: tiles that are not in RAM are requested in the background and skipped; *complete is false while any
 * is missing (or the frame list is not loaded yet).
 */
void weather_render(uint16_t *dst, int w, int cx, int cy, int radius_px, double lat, double lon, float px_per_nm, int frame_idx,
                    int opacity, bool *complete);

#ifdef __cplusplus
}
#endif
