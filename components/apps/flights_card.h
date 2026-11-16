// Detail card of the selected aircraft on the live radar: callsign / type, route (origin -> destination), altitude, speed, position.
#pragma once
#include <stdbool.h>
#include "lvgl.h"
#include "flights.h"

/** Creates the (hidden) card on `scr`. LVGL thread. The card is deleted together with the screen. */
void flights_card_create(lv_obj_t *scr);
/** Shows the card for `a`, or hides it when `a` is NULL. Starts the route lookup of the aircraft on first sight (never blocks). */
void flights_card_update(const aircraft_t *a, const flight_cfg_t *cfg);
bool flights_card_visible(void);
