// Flights: radar zoom slider along the left rim (levels, debounced redraw and settings commit, auto-hide).
#include <stdlib.h>
#include "apps_internal.h"
#include "flights.h"
#include "settings.h"
#include "flights_view.h"

#define ZOOM_N 10
#define FETCH_MAX_NM 250
#define ZOOM_RENDER_DEBOUNCE_MS 170  // redraw of the static layer (map, rings) once the arc stopped moving
#define ZOOM_COMMIT_MS 700           // saving the radius to the settings (refetches the aircraft)
#define ZOOM_HIDE_MS 4000            // the slider disappears after this long without a touch

static const int ZOOM_LEVELS[ZOOM_N] = {5, 10, 25, 50, 100, 150, 250, 500, 1000, 2500};  // beyond 250 nm only the map grows: the feeds stop at 250 nm

static lv_obj_t *s_zoom;          // rim slider: radar zoom
static int s_view_nm;             // radius shown on the radar (the zoom); settings hold the fetch radius
static lv_timer_t *s_zoom_timer;  // debounces saving the zoom to the settings
static lv_timer_t *s_zoom_hide;   // hides the slider again a few seconds after the last touch
static lv_timer_t *s_zoom_rt;     // one-shot: redraws the static layer once the zoom arc stopped moving

int zoom_view_nm(void) { return s_view_nm; }

int zoom_nearest_index(int nm)
{
    int best = 0;
    for (int i = 1; i < ZOOM_N; i++)
        if (abs(ZOOM_LEVELS[i] - nm) < abs(ZOOM_LEVELS[best] - nm)) best = i;
    return best;
}

// saves the chosen zoom as the radar radius shortly after the finger stops, which also refetches the aircraft for that radius
static void zoom_commit_cb(lv_timer_t *t)
{
    s_zoom_timer = NULL;  // one-shot timers delete themselves
    settings_t s;
    settings_get(&s);
    const int fetch = s_view_nm > FETCH_MAX_NM ? FETCH_MAX_NM : s_view_nm;  // the feeds stop at 250 nm
    if (s.radius_nm != fetch) {
        s.radius_nm = (uint16_t)fetch;
        settings_update(&s);
    }
    flights_set_view_nm(s_view_nm);
    flights_refresh_now();
}

static void zoom_render_cb(lv_timer_t *t)
{
    s_zoom_rt = NULL;  // one-shot timers delete themselves
    if (!flights_list_shown()) flights_render_radar();
}

// restarts a one-shot timer, creating it when it is not pending
static void arm_once(lv_timer_t **slot, lv_timer_cb_t cb, uint32_t ms)
{
    if (*slot) {
        lv_timer_reset(*slot);
    } else {
        *slot = lv_timer_create(cb, ms, NULL);
        lv_timer_set_repeat_count(*slot, 1);
    }
}

static void zoom_apply_index(int idx)
{
    if (idx < 0) idx = 0;
    if (idx >= ZOOM_N) idx = ZOOM_N - 1;
    if (ZOOM_LEVELS[idx] == s_view_nm) return;
    s_view_nm = ZOOM_LEVELS[idx];
    flights_view_refresh(NULL);  // new status line right away
    flights_render_radar();      // aircraft use the new scale at once; the static layer (map, rings) follows after the debounce below
    arm_once(&s_zoom_rt, zoom_render_cb, ZOOM_RENDER_DEBOUNCE_MS);
    arm_once(&s_zoom_timer, zoom_commit_cb, ZOOM_COMMIT_MS);
}

static void zoom_changed(lv_event_t *e)
{
    zoom_apply_index(ZOOM_N - 1 - lv_arc_get_value(s_zoom));
}

void zoom_set_target(int nm)
{
    if (!s_zoom) return;
    const int idx = zoom_nearest_index(nm);
    lv_arc_set_value(s_zoom, ZOOM_N - 1 - idx);  // keep the knob where the radius is
    zoom_apply_index(idx);
}

static void zoom_hide_cb(lv_timer_t *t)
{
    s_zoom_hide = NULL;  // one-shot
    if (s_zoom) lv_obj_add_flag(s_zoom, LV_OBJ_FLAG_HIDDEN);
}

void zoom_hide(void)
{
    if (s_zoom_hide) { lv_timer_delete(s_zoom_hide); s_zoom_hide = NULL; }
    if (s_zoom) lv_obj_add_flag(s_zoom, LV_OBJ_FLAG_HIDDEN);
}

// the slider is a child of the screen, so it follows the screen-fit offset
static void zoom_apply_fit(void)
{
    int fx, fy;
    launcher_fit_offset(&fx, &fy);
    lv_obj_set_style_translate_x(s_zoom, fx, 0);
    lv_obj_set_style_translate_y(s_zoom, fy, 0);
}

// shows the slider (or keeps it shown) and schedules it to disappear after 4 s without a touch
void zoom_show(void)
{
    if (!s_zoom) return;
    zoom_apply_fit();
    lv_obj_remove_flag(s_zoom, LV_OBJ_FLAG_HIDDEN);
    arm_once(&s_zoom_hide, zoom_hide_cb, ZOOM_HIDE_MS);
}

void zoom_on_saver(void)
{
    zoom_hide();  // hidden while dimmed and after waking up too: swipe right to bring it back
    if (s_zoom) zoom_apply_fit();
}

static void zoom_touched(lv_event_t *e) { zoom_show(); }  // dragging keeps the slider visible

// zoom slider along the LEFT rim of the round screen: drag the knob up to zoom in, down to zoom out
void zoom_create(lv_obj_t *scr, int radius_px)
{
    settings_t cs;
    settings_get(&cs);
    const int idx = zoom_nearest_index(cs.radius_nm);
    s_view_nm = ZOOM_LEVELS[idx];
    flights_set_view_nm(s_view_nm);
    s_zoom = lv_arc_create(scr);
    lv_obj_set_size(s_zoom, 2 * (radius_px - 8), 2 * (radius_px - 8));  // ring radius 218, drawn 20 px wide (198..218): well clear of the glass edge (233 px)
    lv_obj_center(s_zoom);
    lv_arc_set_rotation(s_zoom, 0);
    lv_arc_set_bg_angles(s_zoom, 130, 230);  // left side only, 100 degrees around 9 o'clock: stays clear of the bottom exit strip
    lv_arc_set_range(s_zoom, 0, ZOOM_N - 1);
    lv_arc_set_value(s_zoom, ZOOM_N - 1 - idx);  // up = zoom in, down = zoom out
    lv_obj_set_style_bg_opa(s_zoom, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(s_zoom, 0, 0);
    lv_obj_set_style_pad_all(s_zoom, 0, 0);
    // a thick, translucent track: the width is also the grab zone (a press within two widths of the rim starts the drag)
    lv_obj_set_style_arc_width(s_zoom, 20, LV_PART_MAIN);
    lv_obj_set_style_arc_color(s_zoom, lv_color_hex(0x3a424c), LV_PART_MAIN);
    lv_obj_set_style_arc_opa(s_zoom, LV_OPA_50, LV_PART_MAIN);
    lv_obj_set_style_arc_width(s_zoom, 20, LV_PART_INDICATOR);
    lv_obj_set_style_arc_color(s_zoom, lv_color_hex(0x2f8f5a), LV_PART_INDICATOR);
    lv_obj_set_style_arc_opa(s_zoom, LV_OPA_60, LV_PART_INDICATOR);
    lv_obj_set_style_bg_color(s_zoom, lv_color_hex(0xffffff), LV_PART_KNOB);
    lv_obj_set_style_pad_all(s_zoom, 7, LV_PART_KNOB);  // a big handle (about 34 px) is easy to hit with a thumb
    // without advanced hit testing the arc swallows every touch inside its square (radar taps and swipes died):
    // with it only the ring itself (within its angle range) belongs to the slider
    lv_obj_add_flag(s_zoom, LV_OBJ_FLAG_ADV_HITTEST);
    lv_obj_set_ext_click_area(s_zoom, 12);
    lv_obj_remove_flag(s_zoom, LV_OBJ_FLAG_GESTURE_BUBBLE);  // dragging along the rim must not count as a swipe
    lv_obj_add_event_cb(s_zoom, zoom_changed, LV_EVENT_VALUE_CHANGED, NULL);
    lv_obj_add_event_cb(s_zoom, zoom_touched, LV_EVENT_PRESSING, NULL);
    lv_obj_add_flag(s_zoom, LV_OBJ_FLAG_HIDDEN);  // appears on a swipe to the right
}

void zoom_destroy(void)
{
    if (s_zoom_rt) { lv_timer_delete(s_zoom_rt); s_zoom_rt = NULL; }
    if (s_zoom_timer) { lv_timer_delete(s_zoom_timer); s_zoom_timer = NULL; }
    if (s_zoom_hide) { lv_timer_delete(s_zoom_hide); s_zoom_hide = NULL; }
    s_zoom = NULL;
}
