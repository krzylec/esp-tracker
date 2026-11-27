// Map-related part of the flight config: defaults, sanitize and the saver map look migration. The NVS blob layout stays in flights.h / flights.c.
#include "flights_map_cfg.h"
#include "vectormap.h"

// The dimmed screensaver map drew only coast and borders at fixed levels (25 % lines, 45 % weather) before it had look values of its own;
// these values reproduce that look. Used for fresh defaults and for the one-time migration of blobs without cfg_rev.
#define SAVER_LINE_BRIGHT_DEF 25
#define SAVER_WX_PCT_DEF 45
#define SAVER_WX_OPACITY_MIN 1  // below the awake minimum on purpose: the migrated 45 % of a low awake value

void flights_cfg_saver_map_defaults(flight_cfg_t *c)
{
    c->saver_line_bright = SAVER_LINE_BRIGHT_DEF;
    c->saver_line_width = 1;  // the old dimmed map always drew 1 px lines
    c->saver_map_layers = VM_L_COAST | VM_L_BORDER;
    c->saver_map_bright = c->map_bright;
    unsigned wx = (unsigned)c->wx_opacity * SAVER_WX_PCT_DEF / 100;
    c->saver_wx_opacity = (uint8_t)(wx < SAVER_WX_OPACITY_MIN ? SAVER_WX_OPACITY_MIN : wx);
    c->cfg_rev = 1;
    flights_map_preset_apply(c);  // fresh defaults: the saver is on the DARK preset; a CUSTOM migrated blob is left alone
}

// Brightness of the photo (map_bright, 40..250 %) and of the vector lines (line_bright, 20..200 %) per preset. Index = MAP_PRESET_*.
// NORMAL equals the former defaults (150 / 100). The photo gain is map_bright * 1.4 / 100 (maptiles_render.c), so VLIGHT brightens
// the photo about 1.4x; the lines use the vector theme colours scaled by line_bright.
static const struct {
    uint8_t map_bright;
    uint8_t line_bright;
} PRESETS[MAP_PRESET_CUSTOM] = {
    [MAP_PRESET_VDARK] = {60, 25},
    [MAP_PRESET_DARK] = {100, 45},
    [MAP_PRESET_NORMAL] = {150, 100},
    [MAP_PRESET_LIGHT] = {200, 150},
    [MAP_PRESET_VLIGHT] = {250, 200},
};

void flights_map_preset_apply(flight_cfg_t *c)
{
    if (c->map_preset < MAP_PRESET_CUSTOM) {
        c->map_bright = PRESETS[c->map_preset].map_bright;
        c->line_bright = PRESETS[c->map_preset].line_bright;
    }
    if (c->saver_map_preset < MAP_PRESET_CUSTOM) {
        c->saver_map_bright = PRESETS[c->saver_map_preset].map_bright;
        c->saver_line_bright = PRESETS[c->saver_map_preset].line_bright;
    }
}

void flights_cfg_map_presets_migrate(flight_cfg_t *c)
{
    c->map_preset = MAP_PRESET_CUSTOM;
    c->saver_map_preset = MAP_PRESET_CUSTOM;
    // the saver showed the photo for MAPK_TILES (with map_mode ALWAYS) and the dim vector map otherwise
    c->saver_map_kind = c->map_kind == MAPK_TILES ? MAPK_TILES : MAPK_VECTOR;
}

void flights_cfg_map_defaults(flight_cfg_t *c)
{
    c->map_mode = MAP_ON_WAKE;
    c->map_kind = MAPK_VECTOR;  // vector map is the default look (offline, crisp); the satellite photo is an option
    c->map_saver = 0;
    c->theme = 0;
    c->line_bright = 100;
    c->line_width = 2;
    c->map_layers = VM_L_ALL;
    c->saver_airports = 1;
    c->map_style = MAPSTYLE_ESRI_IMAGERY;
    c->map_bright = 150;
    c->saver_cities = 0;
    c->wx_mode = WX_OFF;
    c->wx_opacity = 60;
    c->wx_anim = 0;
    c->wx_color_mode = WX_COLOR_RAINVIEWER;
    c->wx_color_rgb[0] = WX_COLOR_DEF_R;
    c->wx_color_rgb[1] = WX_COLOR_DEF_G;
    c->wx_color_rgb[2] = WX_COLOR_DEF_B;
    c->label_max_nm = 0;  // 0 = no declutter limit
    c->names_max_nm = 0;
    c->map_preset = MAP_PRESET_NORMAL;
    c->saver_map_kind = MAPK_VECTOR;
    c->saver_map_preset = MAP_PRESET_DARK;
    c->map_rsv = 0;
}

void flights_cfg_sanitize_map(flight_cfg_t *c)
{
    if (c->map_mode > MAP_ALWAYS) c->map_mode = MAP_ON_WAKE;
    c->map_url[0] = 0;  // the custom tile source is gone: the field is unused
    c->map_layers &= VM_L_ALL;
    c->saver_map_layers &= VM_L_ALL;
    if (c->map_kind != MAPK_TILES && c->map_kind != MAPK_BOTH) c->map_kind = MAPK_VECTOR;  // also migrates the removed "vector + street tiles" (0) and any bad value
    if (c->saver_map_kind != MAPK_TILES && c->saver_map_kind != MAPK_BOTH) c->saver_map_kind = MAPK_VECTOR;
    if (c->map_preset >= MAP_PRESET_COUNT) c->map_preset = MAP_PRESET_CUSTOM;  // unknown value: keep the sliders as they are
    if (c->saver_map_preset >= MAP_PRESET_COUNT) c->saver_map_preset = MAP_PRESET_CUSTOM;
    c->map_rsv = 0;
    c->map_saver = !!c->map_saver;
    c->saver_airports = !!c->saver_airports;
    c->map_style = MAPSTYLE_ESRI_IMAGERY;  // the only source left; older blobs held 0..2 or 4
    if (c->map_bright < 40 || c->map_bright > 250) c->map_bright = 150;  // also catches the 0 of older blobs
    c->saver_cities = !!c->saver_cities;
    if (c->wx_mode > WX_AWAKE_SAVER) c->wx_mode = WX_AWAKE;  // 1 keeps its old meaning; junk falls back to the awake-only overlay
    if (c->wx_opacity < 20 || c->wx_opacity > 100) c->wx_opacity = 60;
    c->wx_anim = !!c->wx_anim;
    if (c->wx_color_mode > WX_COLOR_CUSTOM) c->wx_color_mode = WX_COLOR_RAINVIEWER;  // RGB bytes accept any value
    if (c->saver_map_bright < 40 || c->saver_map_bright > 250) c->saver_map_bright = c->map_bright;
    if (c->saver_wx_opacity < SAVER_WX_OPACITY_MIN || c->saver_wx_opacity > 100) c->saver_wx_opacity = c->wx_opacity;
    c->cfg_rsv = 0;
    // also catches the 0 bytes of a blob that ends before the arrays
    for (int i = 0; i < FLIGHT_LAYER_N; i++) {
        if (c->layer_bright[i] < FLIGHT_LAYER_BRIGHT_MIN || c->layer_bright[i] > FLIGHT_LAYER_BRIGHT_MAX) c->layer_bright[i] = FLIGHT_LAYER_BRIGHT_DEFAULT;
        if (c->saver_layer_bright[i] < FLIGHT_LAYER_BRIGHT_MIN || c->saver_layer_bright[i] > FLIGHT_LAYER_BRIGHT_MAX)
            c->saver_layer_bright[i] = FLIGHT_LAYER_BRIGHT_DEFAULT;
    }
    if (c->label_max_nm > FLIGHT_ZOOM_NM_MAX) c->label_max_nm = FLIGHT_ZOOM_NM_MAX;
    if (c->names_max_nm > FLIGHT_ZOOM_NM_MAX) c->names_max_nm = FLIGHT_ZOOM_NM_MAX;
    flights_map_preset_apply(c);  // last: the derived values replace whatever the sliders held for a non-CUSTOM preset
}
