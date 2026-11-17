// Internal API between the Flights app (flights_app.c) and its radar zoom slider (flights_zoom.c).
#pragma once
#include <stdbool.h>
#include "lvgl.h"

// ---- implemented by flights_app.c, called by the zoom code ----
void flights_render_radar(void);        // redraws the radar canvas
void flights_view_refresh(lv_timer_t *t);  // status line and snapshot refresh (the 1 s timer callback; NULL is allowed)
bool flights_list_shown(void);          // the list view is on screen instead of the radar

// ---- implemented by flights_zoom.c ----
void zoom_create(lv_obj_t *parent, int radius_px);  // builds the rim slider (hidden) and takes the initial zoom from the settings
void zoom_destroy(void);                // stops the zoom timers; the slider object dies with its screen
void zoom_show(void);                   // shows the slider (or keeps it shown) and re-arms the auto-hide
void zoom_hide(void);
void zoom_on_saver(void);               // dim / wake: hide the slider and re-apply the screen-fit offset
int zoom_view_nm(void);                 // radius shown on the radar, 0 until zoom_create() ran
void zoom_set_target(int nm);           // zooms to the level nearest to nm, exactly as a drag of the slider would
int zoom_nearest_index(int nm);         // index into the zoom levels nearest to nm
