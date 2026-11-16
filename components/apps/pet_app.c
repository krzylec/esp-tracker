// Pet: a calm pixel pet in a tiny cozy room. Stats and time decay live in pet_state.c, behaviour (walking, sleeping, eating) in
// pet_actor.c, sprites of the selected skin in pet_sprites.c; this file draws the room and the actor's pose and handles touches.
// The lamp is the state: on = awake and wandering, off = the room dims and the pet goes to bed.
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include "esp_log.h"
#include "esp_timer.h"
#include "apps_internal.h"
#include "pet_actor.h"
#include "pet_bg.h"
#include "pet_bgs.h"
#include "pet_props.h"
#include "pet_sprites.h"
#include "pet_state.h"
#include "pet_view.h"
#include "sound.h"
#include "timesync.h"
#include "ui_geom.h"

static const char *TAG = "pet";

#define SCREEN 466
#define FRAME_MS 200            // normal frame period
#define SAVER_FRAME_MS 1000     // screensaver: slow, cheap, calm
#define STATE_REFRESH_MS 5000   // stats / schedule re-read
#define PERF_MS 5000
#define ICON_SCALE (256 * 4)
#define FOOD_BTN_SCALE (256 * 3)
#define FOOD_EAT_SCALE (256 * 4)
#define HUNGRY_BELOW 30         // fullness under this: wistful face (never punishes)
#define HEART_RISE_PX 44
#define HEART_CYCLE_MS 1500
#define HEART_FADE_IN_MS 200
#define HEART_FADE_OUT_MS 600
#define ZZ_CYCLE_MS 1800        // zZz drifts up and right this long, fading in and out, then starts again
#define ZZ_DRIFT_X 16
#define ZZ_DRIFT_Y 14
#define ZZ_FADE_IN_MS 400
#define ZZ_FADE_OUT_MS 600
#define CRUMB_MS 350            // crumbs fly for this long after a bite
#define CRUMB_FADE_IN_MS 70
#define CRUMB_N 3
#define CRUMB_PX 6
#define LAMP_NIGHT_FROM_H 21    // scheduled lamp: off at 21:00, on at 07:00
#define LAMP_DAY_FROM_H 7
#define NIGHT_OPA 190           // lamp off: the room keeps this much of its brightness
#define BTN_OFF_OPA 60          // food buttons while the lamp is off (they sit above the dimming veil: about 80 * 190 / 255 as before)
#define SAVER_OPA 90            // screensaver brightness
#define STAR_OPA_DIM LV_OPA_40
#define DRIFT_PX 8              // saver burn-in drift range
#define DRIFT_EVERY_MS 30000
#define DT_MAX_MS 1000

#define PET_CX PET_ACT_CENTER_X
#define PET_CY 216
#define MOUTH_DY 22             // food is held at the mouth: this far below the sprite centre
#define ZONE_W 150
#define ZONE_H 160
#define LAMP_X PET_ROOM_LAMP_X
#define LAMP_Y PET_ROOM_LAMP_Y
#define LAMP_ZONE_W 96
#define LAMP_ZONE_H 110         // generous touch target; its bottom stays far above the exit strip
#define BTN_SIZE 64
#define BTN_CLICK_PAD 6
#define STAR_N 3
#define STAR_SIZE 4
#define STAR_STEP_MS 1000       // twinkle cadence (wall time, not ticks); frozen while the pet walks so it never adds a refresh

enum { SCHED_NIGHT = 0, SCHED_DAY = 1, SCHED_UNKNOWN = 2 };  // same coding as pet_state_t.sched_last

typedef struct { int dx, dy; } btn_pos_t;
// Bottom arc: the middle button sits lower. All stay above the 24 px exit strip and inside the glass.
static const btn_pos_t BTN_POS[3] = {{-84, -36}, {0, -4}, {84, -36}};
static const pet_icon_t FOOD_ICON[PET_FOOD_COUNT] = {PET_I_ONIGIRI, PET_I_FISH, PET_I_MOCHI};
static const int8_t CRUMB_OFS[CRUMB_N][2] = {{-30, 14}, {32, 8}, {4, 34}};  // from the food position, flying outwards

static lv_timer_t *s_timer;
static lv_obj_t *s_cont, *s_fx, *s_food, *s_btn[3], *s_dim;
static lv_obj_t *s_star[STAR_N], *s_crumb[CRUMB_N];
static lv_opa_t s_star_opa[STAR_N];             // what the stars show now: a style set to the same value would still invalidate
static pet_state_t s_st;
static pet_actor_t s_act;
static bool s_lamp, s_sky_night, s_saver, s_motion, s_stars_on;
static int s_room_lamp = -1, s_room_sky = -1;   // what the widgets currently show (-1 = nothing yet)
static uint32_t s_tick_n, s_refresh_t0, s_drift_t0, s_perf_t0, s_last_tick, s_period;
static uint32_t s_taps, s_feeds, s_lamp_taps;
static int s_shown_food = -1;
// PERF accumulators
static uint32_t s_perf_n, s_perf_max, s_perf_moving, s_perf_fast, s_perf_fades;
static uint64_t s_perf_sum;
// LVGL refresh cycles (REFR_START .. REFR_READY: render of all dirty strips plus their flushes)
static int64_t s_refr_t0;
static uint32_t s_refr_n, s_refr_max, s_walk_refr_n;
static uint64_t s_walk_refr_sum;  // refreshes that finished while the pet was walking: what a walking tick costs on the display
static uint64_t s_refr_sum;

static void place_center(lv_obj_t *o, int cx, int cy, int w, int h) { lv_obj_set_pos(o, cx - w / 2, cy - h / 2); }

// Idempotent: add/remove of HIDDEN invalidates the object even when the flag does not change, which redraws it every tick.
static void set_hidden(lv_obj_t *o, bool hidden)
{
    if (lv_obj_has_flag(o, LV_OBJ_FLAG_HIDDEN) == hidden) return;
    if (hidden) lv_obj_add_flag(o, LV_OBJ_FLAG_HIDDEN);
    else lv_obj_remove_flag(o, LV_OBJ_FLAG_HIDDEN);
}

static lv_obj_t *mk_img(lv_obj_t *parent, const lv_image_dsc_t *src, int scale)
{
    lv_obj_t *i = lv_image_create(parent);
    lv_image_set_src(i, src);
    lv_image_set_scale(i, scale);
    lv_image_set_antialias(i, false);
    lv_obj_remove_flag(i, LV_OBJ_FLAG_CLICKABLE);
    return i;
}

static lv_obj_t *mk_circle(lv_obj_t *parent, int size, uint32_t col, int x, int y)
{
    lv_obj_t *o = lv_obj_create(parent);
    lv_obj_remove_style_all(o);
    lv_obj_set_size(o, size, size);
    lv_obj_set_pos(o, x, y);
    lv_obj_set_style_radius(o, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(o, lv_color_hex(col), 0);
    lv_obj_set_style_bg_opa(o, LV_OPA_COVER, 0);
    lv_obj_remove_flag(o, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
    return o;
}

static lv_obj_t *mk_zone(lv_obj_t *parent, int w, int h, int x, int y, lv_event_cb_t cb)
{
    lv_obj_t *z = lv_obj_create(parent);  // invisible touch target (scaled images keep their small layout box)
    lv_obj_remove_style_all(z);
    lv_obj_set_size(z, w, h);
    lv_obj_set_pos(z, x, y);
    lv_obj_remove_flag(z, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(z, cb, LV_EVENT_CLICKED, NULL);
    return z;
}

// ---- state / schedule ----

// Wall clock decides the scheduled lamp, not the user's display-dimming schedule (which may be off).
static uint8_t scheduled_lamp(void)
{
    struct tm tm;
    if (!timesync_get(&tm)) return SCHED_UNKNOWN;
    return (tm.tm_hour >= LAMP_NIGHT_FROM_H || tm.tm_hour < LAMP_DAY_FROM_H) ? SCHED_NIGHT : SCHED_DAY;
}

// A touch on the lamp stays in force until the schedule next crosses a boundary (sched_last remembers the last value seen).
static void refresh_state(void)
{
    pet_state_get(&s_st);
    const uint8_t sched = scheduled_lamp();
    s_sky_night = sched == SCHED_NIGHT;
    if (sched != SCHED_UNKNOWN && pet_state_sched_exchange(sched) != sched) pet_state_set_lamp(sched == SCHED_DAY, false);
    s_lamp = pet_state_lamp();
    pet_actor_set_lamp(&s_act, s_lamp);
    pet_actor_set_hungry(&s_act, s_st.fullness < HUNGRY_BELOW);
    s_refresh_t0 = lv_tick_get();
}

static void feed_cb(lv_event_t *e)
{
    if (s_saver || !s_lamp) return;  // cozy: the lamp comes first
    const uint8_t food = (uint8_t)(uintptr_t)lv_event_get_user_data(e);
    if (!pet_actor_feed(&s_act, food)) return;  // busy eating or hopping
    pet_state_feed(food);
    s_feeds++;
    refresh_state();
}

static void pet_tap_cb(lv_event_t *e)
{
    if (s_saver) return;
    lv_indev_t *dev = lv_event_get_indev(e);
    lv_point_t pt;
    if (dev) {  // the zone spans the whole wander range: only a touch on the pet itself counts
        lv_indev_get_point(dev, &pt);
        if (abs(pt.x - s_act.pose.x) > ZONE_W / 2) return;
    }
    if (!pet_actor_pet(&s_act)) return;
    pet_state_pet();
    sound_play_happy();
    s_taps++;
    refresh_state();
}

static void lamp_cb(lv_event_t *e)
{
    (void)e;
    if (s_saver) return;
    s_lamp = !s_lamp;
    pet_state_set_lamp(s_lamp, true);
    pet_actor_set_lamp(&s_act, s_lamp);
    s_lamp_taps++;
}

// ---- room ----

static void apply_room(void)
{
    const bool n = s_sky_night;
    pet_bg_set_night(n);  // no-op unless the schedule crossed a boundary while the app is open; redraws the baked window sky
    pet_bg_set_lamp(s_lamp);  // lamp icon and glow are baked too: only their rectangle is recomposed
    s_stars_on = n && pet_bg_window_shown();
    for (int i = 0; i < STAR_N; i++) set_hidden(s_star[i], !s_stars_on);
    s_room_lamp = s_lamp;
    s_room_sky = n;
}

// Fast ticks only while something animates (the pose says walking/chewing/hopping, or the view still tweens); the saver stays calm.
static void update_period(const pet_pose_t *p, uint32_t view_need)
{
    uint32_t want = FRAME_MS;
    if (p->fast) want = p->moving ? PET_TICK_WALK_MS : PET_TICK_FAST_MS;
    if (view_need && view_need < want) want = view_need;  // a turn or a quick fade needs its own finer steps
    if (s_saver) want = SAVER_FRAME_MS;
    if (s_timer && want != s_period) {
        lv_timer_set_period(s_timer, want);
        s_period = want;
    }
}

// Whole-screen dimming and the controls follow the mode (normal / lamp off / screensaver).
static void apply_mode(void)
{
    // A black veil instead of the container's opa: with opa every image and shape under the pet is blended at less than full strength,
    // which defeats the fast opaque blit of the pre-composed background; the veil is one cheap alpha fill per strip.
    const uint8_t bright = s_saver ? SAVER_OPA : s_lamp ? LV_OPA_COVER : NIGHT_OPA;
    lv_obj_set_style_bg_opa(s_dim, (lv_opa_t)(LV_OPA_COVER - bright), 0);
    set_hidden(s_dim, bright == LV_OPA_COVER);
    for (int i = 0; i < 3; i++) {
        set_hidden(s_btn[i], s_saver);
        lv_obj_set_style_opa(s_btn[i], s_lamp ? LV_OPA_COVER : BTN_OFF_OPA, 0);
    }
    if (!s_saver) {
        lv_obj_set_style_translate_x(s_cont, 0, 0);
        lv_obj_set_style_translate_y(s_cont, 0, 0);
    }
    pet_bg_set_active(s_motion && !s_saver);  // saver or motion off: no timer, static scene
    update_period(&s_act.pose, 0);
}

// The rug, lamp, glow, plant and window are baked into the pre-composed background (pet_props.c); only the twinkling stars stay live,
// as tiny squares above the baked window (hidden until apply_room() knows the window is shown and it is night).
static void build_room(lv_obj_t *c)
{
    pet_bg_set_lamp(s_lamp);  // initial state, stored for the composite that pet_bg_build() makes next
    pet_bg_build(c, false);   // scenery and props behind everything
    static const int8_t STAR_XY[STAR_N][2] = {{12, 10}, {32, 38}, {26, 18}};  // in window sky pixels
    for (int i = 0; i < STAR_N; i++) {
        s_star[i] = mk_circle(c, STAR_SIZE, 0xfff2c8, PET_ROOM_WIN_X + PET_ROOM_WIN_BORDER + STAR_XY[i][0],
                              PET_ROOM_WIN_Y + PET_ROOM_WIN_BORDER + STAR_XY[i][1]);
        lv_obj_set_style_radius(s_star[i], 0, 0);
        lv_obj_add_flag(s_star[i], LV_OBJ_FLAG_HIDDEN);
    }
}

static void build_controls(lv_obj_t *c)
{
    pet_view_create(c, PET_CY);
    s_food = mk_img(c, pet_icon_img(PET_I_ONIGIRI), FOOD_EAT_SCALE);
    set_hidden(s_food, true);
    for (int i = 0; i < CRUMB_N; i++) {
        s_crumb[i] = mk_circle(c, CRUMB_PX, 0xfff2c8, 0, 0);
        lv_obj_set_style_radius(s_crumb[i], 0, 0);
        set_hidden(s_crumb[i], true);
    }
    s_fx = mk_img(c, pet_icon_img(PET_I_HEART), ICON_SCALE);
    set_hidden(s_fx, true);
    pet_bg_build(c, true);  // foreground layers: above the pet, below the buttons, never clickable
    s_dim = lv_obj_create(c);  // dimming veil over the whole scene (lamp off, screensaver); below the zones and buttons
    lv_obj_remove_style_all(s_dim);
    lv_obj_set_size(s_dim, SCREEN, SCREEN);
    lv_obj_set_pos(s_dim, 0, 0);
    lv_obj_set_style_bg_color(s_dim, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(s_dim, LV_OPA_TRANSP, 0);
    lv_obj_remove_flag(s_dim, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(s_dim, LV_OBJ_FLAG_HIDDEN);

    // Static and as wide as the wander range: a zone that follows the pet would invalidate its whole area on every walking step (an object
    // invalidates even when it draws nothing). pet_tap_cb() checks the touch against the pet's current position instead.
    mk_zone(c, ZONE_W + 2 * PET_WANDER_HALF_RANGE, ZONE_H, PET_CX - ZONE_W / 2 - PET_WANDER_HALF_RANGE, PET_CY - ZONE_H / 2, pet_tap_cb);
    mk_zone(c, LAMP_ZONE_W, LAMP_ZONE_H, LAMP_X - LAMP_ZONE_W / 2, LAMP_Y - LAMP_ZONE_H / 2, lamp_cb);  // above the pet zone: wins overlaps

    for (int i = 0; i < PET_FOOD_COUNT; i++) {
        lv_obj_t *b = mk_circle(c, BTN_SIZE, 0x2b201c, PET_CX - BTN_SIZE / 2 + BTN_POS[i].dx, SCREEN - 24 - BTN_SIZE + BTN_POS[i].dy);
        lv_obj_set_style_border_width(b, 2, 0);
        lv_obj_set_style_border_color(b, lv_color_hex(0x4a3a30), 0);
        lv_obj_set_style_bg_color(b, lv_color_hex(0x4a3a30), LV_STATE_PRESSED);
        lv_obj_add_flag(b, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_ext_click_area(b, BTN_CLICK_PAD);
        lv_obj_t *ic = mk_img(b, pet_icon_img(FOOD_ICON[i]), FOOD_BTN_SCALE);
        lv_obj_center(ic);
        lv_obj_add_event_cb(b, feed_cb, LV_EVENT_CLICKED, (void *)(uintptr_t)i);
        s_btn[i] = b;
    }
}

// ---- drawing the pose ----

// Trapezoid fade: rises over `in` ms, falls over the last `out` ms of `len`.
static lv_opa_t envelope(uint32_t t, uint32_t len, uint32_t in, uint32_t out)
{
    if (t >= len) return LV_OPA_TRANSP;
    const uint32_t a = t < in ? t * 255 / in : 255, rem = len - t, b = rem < out ? rem * 255 / out : 255;
    return (lv_opa_t)(a < b ? a : b);
}

static void draw_fx(const pet_pose_t *p)
{
    if (p->fx == PET_FX_HEART) {
        const uint32_t t = p->fx_ms % HEART_CYCLE_MS;
        const int rise = (int)(t * HEART_RISE_PX / HEART_CYCLE_MS);
        lv_image_set_src(s_fx, pet_icon_img(PET_I_HEART));
        place_center(s_fx, p->x + 78, PET_CY - 70 - rise, PET_ICON_PX, PET_ICON_PX);
        lv_obj_set_style_opa(s_fx, envelope(t, HEART_CYCLE_MS, HEART_FADE_IN_MS, HEART_FADE_OUT_MS), 0);
    } else if (p->fx == PET_FX_ZZ) {
        const uint32_t t = p->fx_ms % ZZ_CYCLE_MS;
        lv_image_set_src(s_fx, pet_icon_img(PET_I_ZZ));
        place_center(s_fx, p->x - 50 + (int)(t * ZZ_DRIFT_X / ZZ_CYCLE_MS), PET_CY - 50 - (int)(t * ZZ_DRIFT_Y / ZZ_CYCLE_MS),
                     PET_ICON_PX, PET_ICON_PX);
        lv_obj_set_style_opa(s_fx, envelope(t, ZZ_CYCLE_MS, ZZ_FADE_IN_MS, ZZ_FADE_OUT_MS), 0);
    }
    set_hidden(s_fx, p->fx == PET_FX_NONE);
}

// The meal: the food sits at the mouth and shrinks with every bite; crumbs fly for a moment after each bite, fading in and out.
static void draw_food(const pet_pose_t *p)
{
    const bool show = p->food >= 0 && p->food_pct > 0;
    set_hidden(s_food, !show);
    if (show) {
        if (p->food != s_shown_food) {
            lv_image_set_src(s_food, pet_icon_img(FOOD_ICON[p->food]));
            s_shown_food = p->food;
        }
        lv_image_set_scale(s_food, FOOD_EAT_SCALE * p->food_pct / 100);
        lv_obj_set_style_opa(s_food, p->food_opa, 0);
        place_center(s_food, p->x, PET_CY + MOUTH_DY, PET_ICON_PX, PET_ICON_PX);
    }
    const bool crumbs = p->bite >= 0 && p->bite_ms < CRUMB_MS;
    for (int i = 0; i < CRUMB_N; i++) {
        set_hidden(s_crumb[i], !crumbs);
        if (!crumbs) continue;
        const int fly = (int)(p->bite_ms / 20);
        place_center(s_crumb[i], p->x + CRUMB_OFS[i][0] * (10 + fly) / 10, PET_CY + MOUTH_DY + CRUMB_OFS[i][1] + fly, CRUMB_PX, CRUMB_PX);
        lv_obj_set_style_opa(s_crumb[i], envelope(p->bite_ms, CRUMB_MS, CRUMB_FADE_IN_MS, CRUMB_MS - CRUMB_FADE_IN_MS), 0);
    }
}

// The view tweens the sprite (crossfade, turn, breathing); the touch zone, food and effects follow the pose directly.
static uint32_t draw_pose(const pet_pose_t *p, uint32_t dt)
{
    const uint32_t need = pet_view_update(p, dt);
    draw_food(p);
    draw_fx(p);
    return need;
}

// Display events arrive on the LVGL thread, like everything here. A refresh that starts while another is measured cannot happen.
static void refr_event_cb(lv_event_t *e)
{
    const lv_event_code_t code = lv_event_get_code(e);
    if (code == LV_EVENT_REFR_START) {
        s_refr_t0 = esp_timer_get_time();
    } else if (code == LV_EVENT_REFR_READY && s_refr_t0) {
        const uint32_t us = (uint32_t)(esp_timer_get_time() - s_refr_t0);
        s_refr_t0 = 0;
        s_refr_n++;
        s_refr_sum += us;
        if (s_act.pose.moving) {
            s_walk_refr_n++;
            s_walk_refr_sum += us;
        }
        if (us > s_refr_max) s_refr_max = us;
    }
}

static void perf_report(uint32_t us)
{
    s_perf_n++;
    s_perf_sum += us;
    if (us > s_perf_max) s_perf_max = us;
    if (lv_tick_elaps(s_perf_t0) < PERF_MS) return;
    pet_bg_perf_t bp;
    pet_bg_perf_take(&bp);
    s_perf_fades += pet_view_take_fades();
    const uint32_t fills = pet_view_take_fills();
    ESP_LOGI(TAG, "PERF: %u frames in 5 s, avg %u us, worst %u us, moving %u, fast ticks %u, crossfades %u (saver %d, lamp %d, phase %d, fullness %u, mood %u); "
             "bg wakes %u, moves %u, avg %u us, worst %u us; lvgl refreshes %u, avg %u us, worst %u us, walking refreshes %u, walk avg %u us; "
             "bg composites %u (dirty-rect %u, avg %u px), avg %u us, worst %u us, longest slice %u us; cat blit fills %u",
             (unsigned)s_perf_n, (unsigned)(s_perf_n ? s_perf_sum / s_perf_n : 0), (unsigned)s_perf_max, (unsigned)s_perf_moving,
             (unsigned)s_perf_fast, (unsigned)s_perf_fades, s_saver, s_lamp, (int)s_act.phase, s_st.fullness, s_st.mood,
             (unsigned)bp.wakeups, (unsigned)bp.updates, (unsigned)(bp.wakeups ? bp.us_sum / bp.wakeups : 0), (unsigned)bp.us_max,
             (unsigned)s_refr_n, (unsigned)(s_refr_n ? s_refr_sum / s_refr_n : 0), (unsigned)s_refr_max,
             (unsigned)s_walk_refr_n, (unsigned)(s_walk_refr_n ? s_walk_refr_sum / s_walk_refr_n : 0),
             (unsigned)bp.comps, (unsigned)bp.comp_rects, (unsigned)(bp.comp_rects ? bp.comp_rect_px_sum / bp.comp_rects : 0),
             (unsigned)(bp.comps ? bp.comp_us_sum / bp.comps : 0), (unsigned)bp.comp_us_max, (unsigned)bp.comp_slice_max, (unsigned)fills);
    s_perf_n = s_perf_max = s_perf_moving = s_perf_fast = s_perf_fades = 0;
    s_perf_sum = 0;
    s_refr_n = s_refr_max = s_walk_refr_n = 0;
    s_refr_sum = s_walk_refr_sum = 0;
    s_perf_t0 = lv_tick_get();
}

static void tick(lv_timer_t *t)
{
    (void)t;
    const int64_t t0 = esp_timer_get_time();
    s_tick_n++;
    if (lv_tick_elaps(s_refresh_t0) >= STATE_REFRESH_MS) refresh_state();
    if ((int)s_lamp != s_room_lamp || (int)s_sky_night != s_room_sky) { apply_room(); apply_mode(); }

    uint32_t dt = lv_tick_elaps(s_last_tick);
    s_last_tick = lv_tick_get();
    if (dt > DT_MAX_MS) dt = DT_MAX_MS;
    const uint8_t ev = pet_actor_step(&s_act, dt);
    if (ev & PET_EV_BITE) sound_play_eat();
    if (ev & PET_EV_ATE) sound_play_happy();
    const pet_pose_t *p = pet_actor_pose(&s_act);
    const uint32_t view_need = draw_pose(p, dt);
    if (p->moving) s_perf_moving++;
    if (s_period == PET_TICK_FAST_MS || s_period == PET_TICK_WALK_MS) s_perf_fast++;
    update_period(p, view_need);

    if (s_stars_on && !p->moving) {  // a twinkle during a walk would add a second dirty area to every refresh
        const uint32_t step = lv_tick_get() / STAR_STEP_MS;
        for (int i = 0; i < STAR_N; i++) {
            const lv_opa_t want = ((step + (uint32_t)i) % 3) ? LV_OPA_COVER : STAR_OPA_DIM;
            if (want == s_star_opa[i]) continue;
            s_star_opa[i] = want;
            lv_obj_set_style_opa(s_star[i], want, 0);
        }
    }
    if (s_saver && lv_tick_elaps(s_drift_t0) >= DRIFT_EVERY_MS) {  // slow drift against burn-in; translate does not touch layout
        s_drift_t0 = lv_tick_get();
        lv_obj_set_style_translate_x(s_cont, (int)(s_tick_n * 7 % (2 * DRIFT_PX + 1)) - DRIFT_PX, 0);
        lv_obj_set_style_translate_y(s_cont, (int)(s_tick_n * 5 % (2 * DRIFT_PX + 1)) - DRIFT_PX, 0);
    }
    perf_report((uint32_t)(esp_timer_get_time() - t0));
}

// ---- app ----

static void reset_counters(void)
{
    s_tick_n = 0;
    s_taps = s_feeds = s_lamp_taps = 0;
    s_perf_n = s_perf_max = s_perf_moving = s_perf_fast = s_perf_fades = 0;
    s_perf_sum = 0;
    s_refr_t0 = 0;
    s_refr_n = s_refr_max = s_walk_refr_n = 0;
    s_refr_sum = s_walk_refr_sum = 0;
    for (int i = 0; i < STAR_N; i++) s_star_opa[i] = LV_OPA_COVER;
    s_shown_food = -1;
    s_stars_on = false;
    s_room_lamp = s_room_sky = -1;
    s_perf_t0 = s_drift_t0 = s_last_tick = lv_tick_get();
}

static void pet_create(lv_obj_t *scr)
{
    // The skin chosen in the panel / Settings takes effect here; a failed load falls back to the default skin.
    if (!pet_sprites_load(pet_state_get_skin()) && !pet_sprites_load(0)) return;  // logged; leaves an empty screen instead of crashing
    reset_counters();

    s_cont = lv_obj_create(scr);  // the only direct child of scr: the launcher shifts direct children
    lv_obj_remove_style_all(s_cont);
    lv_obj_set_size(s_cont, SCREEN, SCREEN);
    lv_obj_set_pos(s_cont, 0, 0);
    lv_obj_remove_flag(s_cont, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);

    refresh_state();
    s_motion = pet_state_get_motion();
    if (!pet_bg_load(pet_state_get_bg(), s_sky_night)) ESP_LOGW(TAG, "no background (see pet_bg log), plain room");
    pet_actor_init(&s_act, s_lamp, s_st.fullness < HUNGRY_BELOW, s_saver);
    build_room(s_cont);
    build_controls(s_cont);
    apply_room();
    s_period = FRAME_MS;
    s_timer = lv_timer_create(tick, FRAME_MS, NULL);
    lv_display_add_event_cb(lv_display_get_default(), refr_event_cb, LV_EVENT_REFR_START, NULL);
    lv_display_add_event_cb(lv_display_get_default(), refr_event_cb, LV_EVENT_REFR_READY, NULL);
    apply_mode();
    tick(s_timer);
    ESP_LOGI(TAG, "open: skin %s, bg %s (%s), motion %d, lamp %d (schedule %u), fullness %u, mood %u, fed %u, last_ts %u, saver %d",
             pet_skin_name(pet_state_get_skin()), pet_bg_name(pet_state_get_bg()), s_sky_night ? "night" : "day", s_motion, s_lamp, (unsigned)s_st.sched_last, s_st.fullness, s_st.mood, (unsigned)s_st.fed_count,
             (unsigned)s_st.last_ts, s_saver);
}

static void pet_destroy(void)
{
    if (s_timer) { lv_timer_delete(s_timer); s_timer = NULL; }
    // Two registrations; depending on the LVGL version one call removes one or all matches, a second call is harmless.
    lv_display_remove_event_cb_with_user_data(lv_display_get_default(), refr_event_cb, NULL);
    lv_display_remove_event_cb_with_user_data(lv_display_get_default(), refr_event_cb, NULL);
    pet_view_destroy();
    pet_bg_close();
    pet_state_flush();
    ESP_LOGI(TAG, "close: %u pets, %u feeds, %u lamp taps this visit", (unsigned)s_taps, (unsigned)s_feeds, (unsigned)s_lamp_taps);
    s_cont = s_fx = s_food = s_dim = NULL;  // the launcher deletes the screen and its children
    for (int i = 0; i < PET_FOOD_COUNT; i++) s_btn[i] = NULL;
    for (int i = 0; i < STAR_N; i++) s_star[i] = NULL;
    for (int i = 0; i < CRUMB_N; i++) s_crumb[i] = NULL;
    s_saver = false;
}

// The screensaver keeps the app open: dim, slow frames and no controls while active; a touch brings everything back.
static void pet_on_saver(bool active)
{
    s_saver = active;
    pet_actor_set_saver(&s_act, active);
    if (!s_cont) return;
    apply_mode();
}

// Heart icon: two arc lobes and two lines meeting at the bottom point.
static void pet_icon(lv_layer_t *layer, const lv_area_t *area, uint32_t color)
{
    int cx = (area->x1 + area->x2) / 2, cy = (area->y1 + area->y2) / 2;
    lv_draw_arc_dsc_t a;
    lv_draw_arc_dsc_init(&a);
    a.color = lv_color_hex(color);
    a.width = 5;
    a.radius = 8;
    a.rounded = 1;
    a.center.x = cx - 8; a.center.y = cy - 6;
    a.start_angle = 140; a.end_angle = 360;
    lv_draw_arc(layer, &a);
    a.center.x = cx + 8;
    a.start_angle = 180; a.end_angle = 40;
    lv_draw_arc(layer, &a);
    lv_draw_line_dsc_t l;
    lv_draw_line_dsc_init(&l);
    l.color = lv_color_hex(color);
    l.width = 5;
    l.round_start = l.round_end = 1;
    l.p1.x = cx - 14; l.p1.y = cy - 1; l.p2.x = cx; l.p2.y = cy + 16;
    lv_draw_line(layer, &l);
    l.p1.x = cx + 14;
    lv_draw_line(layer, &l);
}

const app_t APP_PET = {.name = "Pet", .icon = LV_SYMBOL_HOME, .color = 0xf2a0a8, .create = pet_create, .destroy = pet_destroy,
                       .draw_icon = pet_icon, .on_saver = pet_on_saver};
