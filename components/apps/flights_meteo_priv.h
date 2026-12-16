#pragma once
// Internal to flights_meteo.c / flights_meteo_draw.c: the content of the radar weather widget (layout, texts, drawing) and the small
// drawing helpers that the wind arrow on the edge ring shares with it.
#include <stdbool.h>
#include <stdint.h>
#include "lvgl.h"
#include "meteo.h"

// Center of the main row above / below the screen center. Nearer the center the glass chord is wider (row_limit); 100 keeps the
// strip's top edge (100 - 42 px at 100 %) clear of the center clock block and its chip (they end at about the center line).
#define WXW_DY 100
#define WXW_RGB_WIND 0x5ab4e6

uint32_t wxw_scale_rgb(uint32_t c, int pct);
void wxw_tri(lv_layer_t *l, const lv_point_t p[3], int ox, int oy, uint32_t rgb);

/** Measures and prepares everything the widget draws for one snapshot + config (LVGL thread; reads the language and units).
 *  The requested scale shrinks in steps until the strip fits the glass. */
void wxw_build(const meteo_data_t *d, const meteo_cfg_t *c);

/** Largest scale (METEO_WSIZE_MIN..MAX, 5 % steps) at which the chosen strip widgets fit the glass. Computed on local copies, the live
 *  layout is untouched; LVGL thread only (reads the language and units). */
int wxw_max_fit_pct(const meteo_data_t *d, const meteo_cfg_t *c);
/** The same plus the scale that is shown for c->widget_size (asked, or the max when asked does not fit): always from the given data and
 *  config, never from a cache. Same thread rule as wxw_max_fit_pct. */
void wxw_fit_report(const meteo_data_t *d, const meteo_cfg_t *c, int *max_fit, int *eff);

int wxw_width(void);          // object size after the last build
int wxw_height(void);

/** Largest distance of the row center from the screen center (up or down) at which the strip still fits the round glass. */
int wxw_dy_limit(void);

bool wxw_empty(void);         // nothing chosen, or nothing has data: the object stays hidden

/** Draws the widget centered in the object area a.
 *  pct = brightness of the radar face. */
void wxw_draw(lv_layer_t *l, const lv_area_t *a, bool stale, int pct);
