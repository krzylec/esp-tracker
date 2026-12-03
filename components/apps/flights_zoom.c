// Flights: radar zoom. Rim slider along the left edge (user presets), eased radius animation, auto zoom that fits N aircraft.
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include "esp_log.h"
#include "apps_internal.h"
#include "flights.h"
#include "settings.h"
#include "flights_view.h"

#define FETCH_MAX_NM 250             // the feeds stop at 250 nm; beyond it only the map grows
#define ZOOM_STEPS 8                 // arc positions between two presets: manual drags snap, the auto zoom parks the knob in between
#define ZOOM_COMMIT_MS 700           // saving the radius to the settings (refetches the aircraft)
#define ZOOM_HIDE_MS 4000            // the slider disappears after this long without a touch
#define ANIM_PERIOD_MS 30            // frame period of the radius easing
#define ANIM_TAU_MS 110.0f           // time constant of the easing (about 0.35 s to settle)
#define ANIM_SETTLED 0.004f          // ln(ratio) under which the radius counts as arrived
#define AUTO_MARGIN 1.2f             // the N-th nearest aircraft sits at 1/1.2 of the radius, not on the rim
#define AUTO_HYSTERESIS 0.15f        // ln(ratio) the wanted radius must differ by before the view moves (no breathing)
#define AUTO_MIN_GAP_MS 4000         // minimum time between two automatic steps
#define AUTO_RESUME_MS 120000        // a manual drag pauses the auto zoom this long
#define ARC_START_DEG 158            // the slider covers 80 degrees on the left rim, a little above 9 o'clock (clear of the bottom exit strip and the top clock)
#define ARC_END_DEG 238
#define TRACK_W 14                   // track width = grab zone
#define KNOB_PAD 5
#define LABEL_INSET 52               // the radius label sits this far inside the track, next to the knob

static const char *TAG = "zoom";

static uint16_t s_nm[FLIGHT_ZOOM_MAX_N];  // presets in use (ascending)
static int s_n;
static lv_obj_t *s_zoom;          // rim slider: radar zoom
static lv_obj_t *s_label;         // radius readout that follows the knob
static int s_arc_r;               // radius of the slider ring in pixels
static flight_cfg_t s_ucfg;       // copy of the config for the distance unit of the readout
static int s_view_nm;             // target radius; fetching and the static layer (map, rings) follow it
static float s_view_f;            // radius drawn right now: eases towards s_view_nm
static lv_timer_t *s_anim;        // easing frames, alive only while the radius moves
static uint32_t s_anim_ms;        // tick of the previous easing frame
static lv_timer_t *s_zoom_timer;  // debounces saving the zoom to the settings
static lv_timer_t *s_zoom_hide;   // hides the slider again a few seconds after the last touch
static bool s_manual;             // the slider was moved by hand: the auto zoom waits
static uint32_t s_manual_ms;
static uint32_t s_auto_ms;        // tick of the last automatic step
static uint32_t s_auto_steps;
static bool s_auto_on;

int zoom_view_nm(void) { return s_view_nm; }
float zoom_view_nm_f(void) { return s_view_f > 0 ? s_view_f : (float)s_view_nm; }
bool zoom_animating(void) { return s_anim != NULL; }

static void publish_diag(void)
{
    const flights_zoom_diag_t d = {.view_nm = s_view_nm, .auto_active = s_auto_on, .auto_steps = s_auto_steps};
    flights_zoom_diag_set(&d);
}

static int nearest_index(int nm)
{
    int best = 0;
    for (int i = 1; i < s_n; i++)
        if (abs((int)s_nm[i] - nm) < abs((int)s_nm[best] - nm)) best = i;
    return best;
}

// arc value for a radius: the smallest radius is the top of the arc (up = zoom in); in between it is interpolated on a log scale
static int knob_value_for(float nm)
{
    const int top = (s_n - 1) * ZOOM_STEPS;
    if (nm <= s_nm[0]) return top;
    if (nm >= s_nm[s_n - 1]) return 0;
    int i = 0;
    while (i < s_n - 2 && nm > s_nm[i + 1]) i++;
    const float t = logf(nm / s_nm[i]) / logf((float)s_nm[i + 1] / s_nm[i]);
    return top - (int)lroundf((i + t) * ZOOM_STEPS);
}

// readout next to the knob: the radius in the user's distance unit; follows the knob while the radius eases
static void update_label(void)
{
    if (!s_label || !s_zoom) return;
    char b[24];
    flights_fmt_dist(&s_ucfg, zoom_view_nm_f(), b, sizeof(b));
    if (strcmp(lv_label_get_text(s_label), b)) lv_label_set_text(s_label, b);
    const int range = (s_n - 1) * ZOOM_STEPS;
    const float deg = ARC_START_DEG + (float)(ARC_END_DEG - ARC_START_DEG) * (float)lv_arc_get_value(s_zoom) / (float)(range > 0 ? range : 1);
    const float rad = deg * 3.14159265f / 180.0f, r = (float)(s_arc_r - LABEL_INSET);
    lv_obj_align(s_label, LV_ALIGN_CENTER, (int)(r * cosf(rad)), (int)(r * sinf(rad)));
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

// saves the chosen zoom as the radar radius shortly after the finger stops, which also refetches the aircraft for that radius
static void zoom_commit_cb(lv_timer_t *t)
{
    s_zoom_timer = NULL;  // one-shot timers delete themselves
    settings_t s;
    settings_get(&s);
    const int fetch = s_view_nm > FETCH_MAX_NM ? FETCH_MAX_NM : s_view_nm;
    if (s.radius_nm != fetch) {
        s.radius_nm = (uint16_t)fetch;
        settings_update(&s);
    }
    flights_set_view_nm(s_view_nm);
    flights_refresh_now();
}

// one easing frame: the drawn radius covers a fixed share of the remaining distance (in log scale, so zooming in and out feel alike)
static void anim_cb(lv_timer_t *t)
{
    const uint32_t dt = lv_tick_elaps(s_anim_ms);
    s_anim_ms = lv_tick_get();
    const float k = 1.0f - expf(-(float)(dt > 100 ? 100 : dt) / ANIM_TAU_MS);
    const float target = logf((float)s_view_nm), now = logf(s_view_f);
    if (fabsf(target - now) < ANIM_SETTLED) {
        s_view_f = (float)s_view_nm;
        s_anim = NULL;
        lv_timer_delete(t);  // the last frame below sees zoom_animating() == false, so the static layer may rebuild
    } else {
        s_view_f = expf(now + (target - now) * k);
    }
    update_label();
    if (!flights_list_shown()) flights_render_radar();
}

// starts easing towards nm
static void set_radius(int nm)
{
    if (nm == s_view_nm) return;
    s_view_nm = nm;
    if (!s_anim) {
        s_anim = lv_timer_create(anim_cb, ANIM_PERIOD_MS, NULL);
        s_anim_ms = lv_tick_get();
    }
    publish_diag();
    flights_view_refresh(NULL);  // new status line right away
}

static void zoom_apply_index(int idx)
{
    if (idx < 0) idx = 0;
    if (idx >= s_n) idx = s_n - 1;
    s_manual = true;
    s_manual_ms = lv_tick_get();
    lv_arc_set_value(s_zoom, (s_n - 1 - idx) * ZOOM_STEPS);  // a drag snaps to the presets
    update_label();
    if (s_nm[idx] == s_view_nm) return;
    set_radius(s_nm[idx]);
    arm_once(&s_zoom_timer, zoom_commit_cb, ZOOM_COMMIT_MS);
}

static void zoom_changed(lv_event_t *e)
{
    zoom_apply_index(s_n - 1 - (lv_arc_get_value(s_zoom) + ZOOM_STEPS / 2) / ZOOM_STEPS);
}

// ---- auto zoom ----

// the feed radius while the auto zoom runs: the largest preset the feeds can deliver, so the aircraft just outside the view are known
static int auto_fetch_nm(void)
{
    int fetch = 0;
    for (int i = 0; i < s_n; i++)
        if (s_nm[i] <= FETCH_MAX_NM) fetch = s_nm[i];
    return fetch > 0 ? fetch : FETCH_MAX_NM;
}

static void ensure_auto_fetch(int fetch)
{
    settings_t s;
    settings_get(&s);
    if (s.radius_nm == fetch) return;
    s.radius_nm = (uint16_t)fetch;
    settings_update(&s);  // deferred NVS worker; only when the radius really differs, never on every step
    flights_refresh_now();
}

// the radius that holds about `want` aircraft: the distance of the want-th nearest (the list is sorted by distance), with some air around it
static int auto_wanted_nm(const flights_snapshot_t *f, int want, int lo, int hi)
{
    float nm = (float)hi;
    if (f->count >= want) nm = f->list[want - 1].dist_nm * AUTO_MARGIN;
    if (nm < lo) nm = (float)lo;
    if (nm > hi) nm = (float)hi;
    return (int)lroundf(nm);
}

static void auto_step(const flight_cfg_t *c, const flights_snapshot_t *f, bool hold)
{
    if (hold || !f->ok || f->sim) return;
    if (s_manual && lv_tick_elaps(s_manual_ms) < AUTO_RESUME_MS) return;
    s_manual = false;
    const int fetch = auto_fetch_nm();
    ensure_auto_fetch(fetch);
    const int hi = fetch < s_nm[s_n - 1] ? fetch : s_nm[s_n - 1];
    const int lo = s_nm[0] < hi ? s_nm[0] : hi;
    const int want = auto_wanted_nm(f, c->auto_zoom_count, lo, hi);
    const bool at_limit = (want == lo || want == hi) && want != s_view_nm;
    if (!at_limit && fabsf(logf((float)want / (float)s_view_nm)) < AUTO_HYSTERESIS) return;
    if (lv_tick_elaps(s_auto_ms) < AUTO_MIN_GAP_MS) return;
    s_auto_ms = lv_tick_get();
    s_auto_steps++;
    ESP_LOGI(TAG, "auto zoom %d -> %d nm (%d aircraft in the list, want %d)", s_view_nm, want, f->count, c->auto_zoom_count);
    lv_arc_set_value(s_zoom, knob_value_for((float)want));
    flights_set_view_nm(want);  // leaves the wide-sampling mode when the view was beyond 250 nm
    set_radius(want);
}

// takes over the presets from the settings; the knob and the view follow
static void sync_presets(const flight_cfg_t *c)
{
    if (s_n == c->zoom_n && !memcmp(s_nm, c->zoom_nm, sizeof(s_nm))) return;
    memcpy(s_nm, c->zoom_nm, sizeof(s_nm));
    s_n = c->zoom_n;
    lv_arc_set_range(s_zoom, 0, (s_n - 1) * ZOOM_STEPS);
    if (!c->auto_zoom) {
        const int idx = nearest_index(s_view_nm);
        set_radius(s_nm[idx]);  // a preset that was removed: move to the closest remaining one
        arm_once(&s_zoom_timer, zoom_commit_cb, ZOOM_COMMIT_MS);
    }
    lv_arc_set_value(s_zoom, knob_value_for((float)s_view_nm));
}

void zoom_on_cfg(const flight_cfg_t *c, const flights_snapshot_t *f, bool hold)
{
    if (!s_zoom) return;
    s_ucfg = *c;  // distance unit of the readout
    sync_presets(c);
    if (s_auto_on != (c->auto_zoom != 0)) {
        s_auto_on = c->auto_zoom != 0;
        s_manual = false;
        publish_diag();
    }
    if (s_auto_on) auto_step(c, f, hold);
}

// ---- slider widget ----

static void zoom_hide_cb(lv_timer_t *t)
{
    s_zoom_hide = NULL;  // one-shot
    if (s_zoom) lv_obj_add_flag(s_zoom, LV_OBJ_FLAG_HIDDEN);
    if (s_label) lv_obj_add_flag(s_label, LV_OBJ_FLAG_HIDDEN);
}

void zoom_hide(void)
{
    if (s_zoom_hide) { lv_timer_delete(s_zoom_hide); s_zoom_hide = NULL; }
    if (s_zoom) lv_obj_add_flag(s_zoom, LV_OBJ_FLAG_HIDDEN);
    if (s_label) lv_obj_add_flag(s_label, LV_OBJ_FLAG_HIDDEN);
}

// the slider is a child of the screen, so it follows the screen-fit offset
static void zoom_apply_fit(void)
{
    int fx, fy;
    launcher_fit_offset(&fx, &fy);
    lv_obj_set_style_translate_x(s_zoom, fx, 0);
    lv_obj_set_style_translate_y(s_zoom, fy, 0);
    if (s_label) { lv_obj_set_style_translate_x(s_label, fx, 0); lv_obj_set_style_translate_y(s_label, fy, 0); }
}

// shows the slider (or keeps it shown) and schedules it to disappear after 4 s without a touch
void zoom_show(void)
{
    if (!s_zoom) return;
    zoom_apply_fit();
    lv_obj_remove_flag(s_zoom, LV_OBJ_FLAG_HIDDEN);
    if (s_label) { update_label(); lv_obj_remove_flag(s_label, LV_OBJ_FLAG_HIDDEN); }
    arm_once(&s_zoom_hide, zoom_hide_cb, ZOOM_HIDE_MS);
}

void zoom_on_saver(void)
{
    zoom_hide();  // hidden while dimmed and after waking up too: swipe right to bring it back
    if (s_zoom) zoom_apply_fit();
}

static void zoom_touched(lv_event_t *e) { zoom_show(); }  // dragging keeps the slider visible

static void style_arc(lv_obj_t *a)
{
    lv_obj_set_style_bg_opa(a, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(a, 0, 0);
    lv_obj_set_style_pad_all(a, 0, 0);
    // a thick, translucent track: the width is also the grab zone (a press within two widths of the rim starts the drag)
    lv_obj_set_style_arc_width(a, TRACK_W, LV_PART_MAIN);
    lv_obj_set_style_arc_color(a, lv_color_hex(0x2a3038), LV_PART_MAIN);
    lv_obj_set_style_arc_opa(a, LV_OPA_70, LV_PART_MAIN);
    lv_obj_set_style_arc_width(a, TRACK_W, LV_PART_INDICATOR);
    lv_obj_set_style_arc_color(a, lv_color_hex(0x35c27a), LV_PART_INDICATOR);
    lv_obj_set_style_arc_rounded(a, true, LV_PART_MAIN);  // rounded ends look like a slider, not a gauge
    lv_obj_set_style_arc_rounded(a, true, LV_PART_INDICATOR);
    lv_obj_set_style_arc_opa(a, LV_OPA_80, LV_PART_INDICATOR);
    lv_obj_set_style_bg_color(a, lv_color_hex(0xffffff), LV_PART_KNOB);
    lv_obj_set_style_pad_all(a, KNOB_PAD, LV_PART_KNOB);  // a handle of about 24 px; the ext click area below keeps it easy to hit
}

// zoom slider along the LEFT rim of the round screen: drag the knob up to zoom in, down to zoom out
void zoom_create(lv_obj_t *scr, int radius_px)
{
    flight_cfg_t fc;
    flights_cfg_get(&fc);
    memcpy(s_nm, fc.zoom_nm, sizeof(s_nm));
    s_n = fc.zoom_n;
    s_auto_on = fc.auto_zoom != 0;
    settings_t cs;
    settings_get(&cs);
    s_view_nm = s_nm[nearest_index(cs.radius_nm)];
    s_view_f = (float)s_view_nm;
    flights_set_view_nm(s_view_nm);
    publish_diag();
    s_zoom = lv_arc_create(scr);
    s_arc_r = radius_px - 8;  // the track (TRACK_W wide) stays well clear of the glass edge
    lv_obj_set_size(s_zoom, 2 * s_arc_r, 2 * s_arc_r);
    lv_obj_center(s_zoom);
    lv_arc_set_rotation(s_zoom, 0);
    lv_arc_set_bg_angles(s_zoom, ARC_START_DEG, ARC_END_DEG);
    lv_arc_set_range(s_zoom, 0, (s_n - 1) * ZOOM_STEPS);
    lv_arc_set_value(s_zoom, knob_value_for((float)s_view_nm));
    style_arc(s_zoom);
    // without advanced hit testing the arc swallows every touch inside its square (radar taps and swipes died):
    // with it only the ring itself (within its angle range) belongs to the slider
    lv_obj_add_flag(s_zoom, LV_OBJ_FLAG_ADV_HITTEST);
    lv_obj_set_ext_click_area(s_zoom, 16);
    lv_obj_remove_flag(s_zoom, LV_OBJ_FLAG_GESTURE_BUBBLE);  // dragging along the rim must not count as a swipe
    lv_obj_add_event_cb(s_zoom, zoom_changed, LV_EVENT_VALUE_CHANGED, NULL);
    lv_obj_add_event_cb(s_zoom, zoom_touched, LV_EVENT_PRESSING, NULL);
    s_ucfg = fc;
    s_label = lv_label_create(scr);
    lv_obj_set_style_text_font(s_label, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(s_label, lv_color_hex(0xdfeee5), 0);
    lv_obj_set_style_bg_color(s_label, lv_color_hex(0x0b1210), 0);
    lv_obj_set_style_bg_opa(s_label, LV_OPA_70, 0);
    lv_obj_set_style_radius(s_label, 9, 0);
    lv_obj_set_style_pad_hor(s_label, 7, 0);
    lv_obj_set_style_pad_ver(s_label, 3, 0);
    lv_obj_remove_flag(s_label, LV_OBJ_FLAG_CLICKABLE);
    update_label();
    lv_obj_add_flag(s_label, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(s_zoom, LV_OBJ_FLAG_HIDDEN);  // appears on a swipe to the right
}

void zoom_destroy(void)
{
    if (s_anim) { lv_timer_delete(s_anim); s_anim = NULL; }
    if (s_zoom_timer) {  // a zoom change in the last moments is saved, not lost (only the deferred settings update runs)
        lv_timer_t *pending = s_zoom_timer;
        zoom_commit_cb(pending);  // clears s_zoom_timer
        lv_timer_delete(pending);
    }
    if (s_zoom_hide) { lv_timer_delete(s_zoom_hide); s_zoom_hide = NULL; }
    s_label = NULL;  // the objects die with their screen
    s_zoom = NULL;
}
