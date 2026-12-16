#pragma once
// Weather icons drawn with the LVGL draw API (no image assets, no heap). Call from an LV_EVENT_DRAW_MAIN / DRAW_POST callback.
#include "lvgl.h"
#include "meteo.h"

/** Draws a weather icon centered at (cx, cy) inside a size x size box (usable from 16 px up). pct = brightness 0..100 (100 = full).
 *  Nothing is painted in black: the background around the icon stays visible (the tile icon below is the exception). */
void wx_icon_draw(lv_layer_t *l, meteo_icon_t icon, int cx, int cy, int size, uint8_t pct);

/** Icons of the radar strip widgets that have no weather-code icon. */
typedef enum { WX_GLYPH_DROP, WX_GLYPH_GAUGE, WX_GLYPH_THERMO, WX_GLYPH_SUN, WX_GLYPH_AIR, WX_GLYPH_CLOUD, WX_GLYPH_COUNT } wx_glyph_t;
/** Same box and brightness rules as wx_icon_draw. */
void wx_glyph_draw(lv_layer_t *l, wx_glyph_t g, int cx, int cy, int size, uint8_t pct);

/** Small ring used as the degree sign (Montserrat has no U+00B0): outer radius r, centered at (x, y). */
void wx_degree_draw(lv_layer_t *l, int x, int y, int r, lv_color_t c);

/** Launcher tile icon: a sun behind a cloud in one colour (app_t.draw_icon signature). */
void wx_tile_icon_draw(lv_layer_t *l, const lv_area_t *area, uint32_t color);
