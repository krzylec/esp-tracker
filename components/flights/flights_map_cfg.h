// Internal API: the map, weather overlay and declutter part of flight_cfg_t (defaults, sanitize, saver-look migration). Used by flights.c only.
#pragma once
#include "flights.h"

void flights_cfg_map_defaults(flight_cfg_t *c);        // fresh defaults of the awake map and weather overlay fields (not the saver look)
void flights_cfg_saver_map_defaults(flight_cfg_t *c);  // saver map look; also the one-time migration of blobs without cfg_rev
void flights_cfg_map_presets_migrate(flight_cfg_t *c); // blob of 336 bytes or less: both presets CUSTOM (sliders kept), saver kind from the old behaviour; call before sanitize
void flights_map_preset_apply(flight_cfg_t *c);        // writes map_bright / line_bright (awake and saver) for every look whose preset is not CUSTOM
void flights_cfg_sanitize_map(flight_cfg_t *c);        // clamps the map, overlay, layer brightness and declutter fields to valid values
