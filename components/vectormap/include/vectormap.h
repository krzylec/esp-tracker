#pragma once
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define VM_MAX_LABELS 64

/** A text label the caller draws with LVGL (the map itself only paints pixels). Position = top-left of the text. */
#define VM_F_DIM      1u  // screensaver look: dim colors, only the items selected below
#define VM_F_LINES    2u  // (dim mode) coastline + country borders
#define VM_F_AIRPORTS 4u  // (dim mode) airport markers + ICAO codes
#define VM_F_CITIES   8u  // (dim mode) city dots + names
#define VM_F_NOFILL   16u // skip lake / built-up area fills (outlines stay): the lines sit on a photo without tinting it

typedef struct {
    int16_t x, y;
    uint8_t airport;  // 0 = city name, 1 = airport ICAO code
    uint8_t rank;     // city rank 0 (largest) .. 3 (small town); 0 for airports
    char text[16];
} vm_label_t;

// Layers of the awake map (bit mask, flight_cfg_t.map_layers). The screensaver look has its own switches (VM_F_*).
#define VM_L_COAST   0x001u
#define VM_L_BORDER  0x002u
#define VM_L_ADMIN   0x004u  // regions / states
#define VM_L_RIVER   0x008u
#define VM_L_LAKE    0x010u
#define VM_L_ROAD    0x020u
#define VM_L_RUNWAY  0x040u
#define VM_L_CITY    0x080u  // city dots + names
#define VM_L_AIRPORT 0x100u  // airport markers + ICAO codes
#define VM_L_COUNT   9  // number of layer bits above
#define VM_L_ALL     ((1u << VM_L_COUNT) - 1u)

/** Display name of layer bit i (0..VM_L_COUNT-1, VM_L_* order); NULL when out of range. */
const char *vm_layer_name(int i);
/** 0xRRGGBB -> RGB565 scaled by pct percent (saturating at 255 per channel). */
uint16_t vm_col565(uint32_t hex, int pct);

#define VM_PLANE_STOPS 6  // colors in a theme's aircraft palette

/** A color theme for the whole radar (map lines, labels, rings, sweep). Colors are 0xRRGGBB. Table: themes.c (append to add one). */
typedef struct {
    const char *name;
    uint32_t coast, border, admin, river, lake, lake_fill, road, runway, runway_edge;
    uint32_t urban, urban_fill;  // built-up area outline and its faint fill (stands out from roads and water)
    uint32_t city[4];  // dot color per city rank 0..3
    uint32_t airport, label, label_apt;
    uint32_t ring, axis, ring_text, north, wedge, beam, own, dash;  // radar face: rings, cross, distance text, N mark, sweep, own position, data-edge ring
    uint32_t plane[VM_PLANE_STOPS];  // aircraft colors from low to high (altitude, speed): the radar blends smoothly between the stops
} vm_theme_t;

/** Counters of the last vectormap_render call (diagnostics). */
typedef struct {
    uint16_t urban_rings;  // built-up area rings drawn
    uint16_t labels;       // labels placed (cities + airports)
    uint32_t render_ms;
} vm_stats_t;

void vectormap_get_stats(vm_stats_t *out);

int vm_theme_count(void);
/** Theme by index; an out-of-range index returns theme 0 (Classic). */
const vm_theme_t *vm_theme_get(int i);
/** Map look: theme, VM_L_* layers, line brightness in percent (20..200) and line width 1..3 (0 = auto = 2) of the awake map, and the
 *  detail level of the screensaver markers and names in percent (20..200, 100 = default; the saver lines use the line brightness,
 *  width and layers given here). layer_bright: VM_L_COUNT percents (20..200, index = VM_L_* bit position) multiplied with the line
 *  brightness for that layer's lines, fills, markers; NULL = all 100. Call before vectormap_render. */
void vectormap_set_style(int theme, unsigned layers, int line_bright_pct, int line_width, int saver_pct, const uint8_t *layer_bright);

/**
 * Paints the offline vector map (coastlines, country borders, city and airport markers) into an RGB565 canvas `dst`
 * (w pixels wide) inside the disk of radius `radius_px` around (cx, cy). Azimuthal equidistant projection centered on
 * lat/lon at `px_per_nm` pixels per nautical mile; `view_nm` is the radar radius shown (selects the level of detail).
 * `flags` = 0 draws everything (awake look). With VM_F_DIM (screensaver look) only the items asked for are drawn, all dimmed:
 * VM_F_LINES (the selected line layers, drawn like the awake map; borders slightly softer), VM_F_AIRPORTS (markers + ICAO),
 * VM_F_CITIES (dots + names, ranks 0/1 only). Labels (cities/airports that fit without overlapping) are
 * returned in `labels` (up to `max_labels`, at most VM_MAX_LABELS); pass max_labels = 0 for none.
 * Returns the number of labels. Draws only on top of the existing pixels (fill the canvas with black first).
 */
int vectormap_render(uint16_t *dst, int w, int cx, int cy, int radius_px, double lat, double lon, float px_per_nm,
                     int view_nm, unsigned flags, vm_label_t *labels, int max_labels);

#ifdef __cplusplus
}
#endif
