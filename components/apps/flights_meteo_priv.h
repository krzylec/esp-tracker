#pragma once
// Internal to flights_meteo.c / flights_meteo_draw.c: the content of the radar weather widget (layout, texts, drawing) and the small
// drawing helpers that the wind arrow on the edge ring shares with it.
#include <stdbool.h>
#include <stdint.h>
#include "lvgl.h"
#include "meteo.h"

#define WXW_DY 124         // center of the main row above / below the screen center
#define WXW_RGB_WIND 0x5ab4e6

uint32_t wxw_scale_rgb(uint32_t c, int pct);
void wxw_tri(lv_layer_t *l, const lv_point_t p[3], int ox, int oy, uint32_t rgb);

/** Measures and prepares everything the widget draws for one snapshot + config (LVGL thread; reads the language and units).
 *  The requested scale shrinks in steps until the strip fits the glass; text lines that do not fit are dropped (logged). */
void wxw_build(const meteo_data_t *d, const meteo_cfg_t *c);

int wxw_effective_pct(void);   // scale the last wxw_build actually used (0 before the first build)
/** Largest scale (METEO_WSIZE_MIN..MAX, 5 % steps) at which the chosen strip widgets fit the glass. Computed on local copies, the live
 *  layout is untouched; LVGL thread only (reads the language and units). */
int wxw_max_fit_pct(const meteo_data_t *d, const meteo_cfg_t *c);
int wxw_last_max_fit_pct(void);   // the same value as of the last wxw_build; a plain int read, safe from other tasks

int wxw_width(void);          // object size after the last build
int wxw_height(void);
int wxw_extra_height(void);   // part of the height that belongs to the extra rows (the object center moves by half of it)
bool wxw_empty(void);         // nothing chosen, or nothing has data: the object stays hidden

/** Draws the widget into the object area a. extras_below = the text lines grow toward the lower edge (else toward the upper one).
 *  pct = brightness of the radar face. */
void wxw_draw(lv_layer_t *l, const lv_area_t *a, bool extras_below, bool stale, int pct);
