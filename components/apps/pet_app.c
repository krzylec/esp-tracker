// Pet: a calm pixel cat in a tiny cozy room. Stats and time decay live in pet_state.c; this file is the UI only.
// Sprites are const I4 images in flash (pet_sprites.c) scaled with lv_image; one 200 ms timer swaps frames.
#include <stdint.h>
#include <stdio.h>
#include <time.h>
#include "esp_log.h"
#include "esp_timer.h"
#include "apps_internal.h"
#include "pet_sprites.h"
#include "pet_state.h"
#include "sound.h"
#include "timesync.h"
#include "ui_geom.h"

static const char *TAG = "pet";

#define SCREEN 466
#define FRAME_MS 200            // normal frame period
#define SAVER_FRAME_MS 1000     // screensaver: slow, cheap, calm
#define STATE_REFRESH_MS 5000   // stats / day-night re-read
#define PERF_MS 5000
#define SPRITE_PX 32
#define ICON_PX 16
#define PET_SCALE (256 * 6)     // 6x: chunky pixels
#define ICON_SCALE (256 * 4)
#define FOOD_SCALE (256 * 3)
#define HUNGRY_BELOW 30         // fullness under this: wistful face (never punishes)
#define EAT_MS 1600
#define HAPPY_MS 1800
#define TAP_GAP_MS 500          // a new pet tap is ignored while the last happy reaction is this young
#define HEART_RISE_PX 44
#define NIGHT_FROM_H 21         // the pet falls asleep at 21:00 and wakes at 07:00
#define NIGHT_TO_H 7
#define NIGHT_OPA 190
#define SAVER_OPA 90
#define DRIFT_PX 8              // saver burn-in drift range
#define DRIFT_EVERY_MS 30000

#define PET_CX 233
#define PET_CY 216
#define BTN_SIZE 64
#define BTN_CLICK_PAD 6
#define STAR_N 3

typedef enum { A_IDLE, A_EAT, A_HAPPY, A_HUNGRY, A_SLEEP } anim_t;

typedef struct { int dx, dy; } btn_pos_t;
// Bottom arc: the middle button sits lower. All stay above the 24 px exit strip and inside the glass.
static const btn_pos_t BTN_POS[3] = {{-84, -36}, {0, -4}, {84, -36}};

static const uint8_t IDLE_SEQ[] = {PET_F_IDLE_A, PET_F_IDLE_A, PET_F_IDLE_A, PET_F_IDLE_A, PET_F_IDLE_B, PET_F_IDLE_B, PET_F_IDLE_B,
                                   PET_F_IDLE_B, PET_F_IDLE_A, PET_F_IDLE_A, PET_F_IDLE_A, PET_F_IDLE_A, PET_F_IDLE_B, PET_F_IDLE_B,
                                   PET_F_IDLE_B, PET_F_IDLE_B, PET_F_IDLE_A, PET_F_IDLE_A, PET_F_IDLE_A, PET_F_BLINK};
static const uint8_t HUNGRY_SEQ[] = {PET_F_HUNGRY_A, PET_F_HUNGRY_A, PET_F_HUNGRY_A, PET_F_HUNGRY_A, PET_F_HUNGRY_A,
                                     PET_F_HUNGRY_A, PET_F_HUNGRY_A, PET_F_HUNGRY_A, PET_F_HUNGRY_A, PET_F_HUNGRY_B};
static const uint8_t SLEEP_SEQ[] = {PET_F_SLEEP_A, PET_F_SLEEP_A, PET_F_SLEEP_A, PET_F_SLEEP_A, PET_F_SLEEP_A,
                                    PET_F_SLEEP_B, PET_F_SLEEP_B, PET_F_SLEEP_B, PET_F_SLEEP_B, PET_F_SLEEP_B};
static const uint8_t EAT_SEQ[] = {PET_F_EAT_A, PET_F_EAT_B};
static const uint8_t HAPPY_SEQ[] = {PET_F_HAPPY_A, PET_F_HAPPY_B};

typedef struct { const uint8_t *seq; uint8_t len; } seq_t;
#define SEQ(a) {(a), sizeof(a)}
static const seq_t SEQS[] = {[A_IDLE] = SEQ(IDLE_SEQ), [A_EAT] = SEQ(EAT_SEQ), [A_HAPPY] = SEQ(HAPPY_SEQ),
                             [A_HUNGRY] = SEQ(HUNGRY_SEQ), [A_SLEEP] = SEQ(SLEEP_SEQ)};

static lv_timer_t *s_timer;
static lv_obj_t *s_cont, *s_pet, *s_fx, *s_glow, *s_sky, *s_sun, *s_moon, *s_moon_mask, *s_btn[3];
static lv_obj_t *s_star[STAR_N];
static pet_state_t s_st;
static bool s_night, s_room_night, s_saver;
static anim_t s_ovr;               // timed reaction (A_EAT / A_HAPPY) or A_IDLE = none
static uint32_t s_ovr_t0;
static uint32_t s_tick_n, s_refresh_t0, s_drift_t0, s_perf_t0;
static int s_frame = -1;
static uint32_t s_taps, s_feeds;
// PERF accumulators
static uint32_t s_perf_n, s_perf_max;
static uint64_t s_perf_sum;

static void place_center(lv_obj_t *o, int cx, int cy, int w, int h) { lv_obj_set_pos(o, cx - w / 2, cy - h / 2); }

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

// ---- state / reactions ----

static void refresh_state(void)
{
    pet_state_get(&s_st);
    // The pet's day follows the wall clock, not the user's display-dimming schedule (which may be off).
    struct tm tm;
    s_night = timesync_get(&tm) && (tm.tm_hour >= NIGHT_FROM_H || tm.tm_hour < NIGHT_TO_H);
    s_refresh_t0 = lv_tick_get();
}

static void start_reaction(anim_t a)
{
    s_ovr = a;
    s_ovr_t0 = lv_tick_get();
}

static void feed_cb(lv_event_t *e)
{
    if (s_saver) return;
    uint8_t food = (uint8_t)(uintptr_t)lv_event_get_user_data(e);
    pet_state_feed(food);
    sound_play_eat();
    s_feeds++;
    refresh_state();
    start_reaction(A_EAT);
}

static void pet_tap_cb(lv_event_t *e)
{
    (void)e;
    if (s_saver) return;
    if (s_ovr == A_HAPPY && lv_tick_elaps(s_ovr_t0) < TAP_GAP_MS) return;
    pet_state_pet();
    sound_play_happy();
    s_taps++;
    refresh_state();
    start_reaction(A_HAPPY);
}

static anim_t current_anim(void)
{
    if (s_ovr != A_IDLE) {
        uint32_t el = lv_tick_elaps(s_ovr_t0);
        if (s_ovr == A_EAT && el >= EAT_MS) start_reaction(A_HAPPY);  // a bite is followed by a happy moment
        else if (s_ovr == A_HAPPY && el >= HAPPY_MS) s_ovr = A_IDLE;
    }
    if (s_ovr != A_IDLE && !s_saver) return s_ovr;
    if (s_night) return A_SLEEP;
    if (s_saver) return A_IDLE;
    return s_st.fullness < HUNGRY_BELOW ? A_HUNGRY : A_IDLE;
}

// ---- room ----

static void apply_room(void)
{
    const bool n = s_night;
    lv_obj_set_style_bg_color(s_sky, lv_color_hex(n ? 0x141028 : 0x5e7a8c), 0);
    lv_obj_set_style_bg_color(s_moon_mask, lv_color_hex(n ? 0x141028 : 0x5e7a8c), 0);
    if (n) { lv_obj_remove_flag(s_moon, LV_OBJ_FLAG_HIDDEN); lv_obj_remove_flag(s_moon_mask, LV_OBJ_FLAG_HIDDEN); lv_obj_add_flag(s_sun, LV_OBJ_FLAG_HIDDEN); }
    else { lv_obj_add_flag(s_moon, LV_OBJ_FLAG_HIDDEN); lv_obj_add_flag(s_moon_mask, LV_OBJ_FLAG_HIDDEN); lv_obj_remove_flag(s_sun, LV_OBJ_FLAG_HIDDEN); }
    for (int i = 0; i < STAR_N; i++) {
        if (n) lv_obj_remove_flag(s_star[i], LV_OBJ_FLAG_HIDDEN);
        else lv_obj_add_flag(s_star[i], LV_OBJ_FLAG_HIDDEN);
    }
    lv_obj_set_style_bg_opa(s_glow, n ? 40 : LV_OPA_TRANSP, 0);  // the lamp glows at night
    s_room_night = n;
}

// Whole-screen dimming and the controls follow the mode (normal / night / screensaver).
static void apply_mode(void)
{
    lv_obj_set_style_opa(s_cont, s_saver ? SAVER_OPA : s_night ? NIGHT_OPA : LV_OPA_COVER, 0);
    for (int i = 0; i < 3; i++) {
        if (s_saver) lv_obj_add_flag(s_btn[i], LV_OBJ_FLAG_HIDDEN);
        else lv_obj_remove_flag(s_btn[i], LV_OBJ_FLAG_HIDDEN);
    }
    if (!s_saver) {
        lv_obj_set_style_translate_x(s_cont, 0, 0);
        lv_obj_set_style_translate_y(s_cont, 0, 0);
    }
    if (s_timer) lv_timer_set_period(s_timer, s_saver ? SAVER_FRAME_MS : FRAME_MS);
}

static void build_room(lv_obj_t *c)
{
    s_glow = mk_circle(c, 170, 0xffc880, 372 - 85, 290 - 85);
    lv_obj_set_style_bg_opa(s_glow, LV_OPA_TRANSP, 0);

    lv_obj_t *win = lv_obj_create(c);  // window, sky inside
    lv_obj_remove_style_all(win);
    lv_obj_set_size(win, 100, 72);
    lv_obj_set_pos(win, SCREEN / 2 - 50, 52);
    lv_obj_set_style_radius(win, 14, 0);
    lv_obj_set_style_border_width(win, 4, 0);
    lv_obj_set_style_border_color(win, lv_color_hex(0x6b4a36), 0);
    lv_obj_set_style_bg_opa(win, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(win, lv_color_hex(0x141028), 0);
    lv_obj_remove_flag(win, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
    s_sky = win;
    s_sun = mk_circle(win, 26, 0xf8d98a, 56, 8);
    s_moon = mk_circle(win, 28, 0xf5e6b0, 52, 8);
    s_moon_mask = mk_circle(win, 24, 0x141028, 62, 4);
    static const int8_t STAR_XY[STAR_N][2] = {{12, 10}, {32, 38}, {26, 18}};
    for (int i = 0; i < STAR_N; i++) {
        s_star[i] = mk_circle(win, 4, 0xfff2c8, STAR_XY[i][0], STAR_XY[i][1]);
        lv_obj_set_style_radius(s_star[i], 0, 0);
    }

    lv_obj_t *rug = mk_circle(c, 220, 0x5a3a3e, 0, 0);  // round rug: a flattened ellipse
    lv_obj_set_size(rug, 230, 60);
    lv_obj_set_pos(rug, PET_CX - 115, 296);
    lv_obj_set_style_border_width(rug, 4, 0);
    lv_obj_set_style_border_color(rug, lv_color_hex(0x7a5058), 0);

    lv_obj_t *plant = mk_img(c, pet_icons[PET_I_PLANT], ICON_SCALE);
    place_center(plant, 92, 296, ICON_PX, ICON_PX);
    lv_obj_t *lamp = mk_img(c, pet_icons[PET_I_LAMP], ICON_SCALE);
    place_center(lamp, 372, 290, ICON_PX, ICON_PX);
}

static void build_controls(lv_obj_t *c)
{
    s_pet = mk_img(c, pet_frames[PET_F_IDLE_A], PET_SCALE);
    place_center(s_pet, PET_CX, PET_CY, SPRITE_PX, SPRITE_PX);
    s_fx = mk_img(c, pet_icons[PET_I_HEART], ICON_SCALE);
    lv_obj_add_flag(s_fx, LV_OBJ_FLAG_HIDDEN);

    lv_obj_t *zone = lv_obj_create(c);  // tap zone over the pet (the scaled image keeps its small layout box)
    lv_obj_remove_style_all(zone);
    lv_obj_set_size(zone, 180, 160);
    lv_obj_set_pos(zone, PET_CX - 90, PET_CY - 80);
    lv_obj_remove_flag(zone, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(zone, pet_tap_cb, LV_EVENT_CLICKED, NULL);

    static const pet_icon_t FOOD_ICON[3] = {PET_I_ONIGIRI, PET_I_FISH, PET_I_MOCHI};
    for (int i = 0; i < 3; i++) {
        lv_obj_t *b = mk_circle(c, BTN_SIZE, 0x2b201c, PET_CX - BTN_SIZE / 2 + BTN_POS[i].dx, SCREEN - 24 - BTN_SIZE + BTN_POS[i].dy);
        lv_obj_set_style_border_width(b, 2, 0);
        lv_obj_set_style_border_color(b, lv_color_hex(0x4a3a30), 0);
        lv_obj_set_style_bg_color(b, lv_color_hex(0x4a3a30), LV_STATE_PRESSED);
        lv_obj_add_flag(b, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_ext_click_area(b, BTN_CLICK_PAD);
        lv_obj_t *ic = mk_img(b, pet_icons[FOOD_ICON[i]], FOOD_SCALE);
        lv_obj_center(ic);
        lv_obj_add_event_cb(b, feed_cb, LV_EVENT_CLICKED, (void *)(uintptr_t)i);
        s_btn[i] = b;
    }
}

// ---- frame update ----

static void update_fx(anim_t a, uint32_t phase)
{
    if (a == A_HAPPY || a == A_EAT) {
        int rise = (int)(lv_tick_elaps(s_ovr_t0) * HEART_RISE_PX / (EAT_MS + HAPPY_MS)) % HEART_RISE_PX;
        lv_image_set_src(s_fx, pet_icons[a == A_HAPPY ? PET_I_HEART : PET_I_SPARK]);
        place_center(s_fx, PET_CX + 78, PET_CY - 70 - rise, ICON_PX, ICON_PX);
        lv_obj_set_style_opa(s_fx, (lv_opa_t)(LV_OPA_COVER - rise * 3), 0);
        lv_obj_remove_flag(s_fx, LV_OBJ_FLAG_HIDDEN);
    } else if (a == A_SLEEP) {
        lv_image_set_src(s_fx, pet_icons[PET_I_ZZ]);
        place_center(s_fx, PET_CX + 60 + 14 * (int)(phase & 1), PET_CY - 62 - 12 * (int)(phase & 1), ICON_PX, ICON_PX);
        lv_obj_set_style_opa(s_fx, LV_OPA_COVER, 0);
        lv_obj_remove_flag(s_fx, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_add_flag(s_fx, LV_OBJ_FLAG_HIDDEN);
    }
}

static void perf_report(uint32_t us)
{
    s_perf_n++;
    s_perf_sum += us;
    if (us > s_perf_max) s_perf_max = us;
    if (lv_tick_elaps(s_perf_t0) < PERF_MS) return;
    ESP_LOGI(TAG, "PERF: %u frames in 5 s, avg %u us, worst %u us (saver %d, night %d, fullness %u, mood %u)", (unsigned)s_perf_n,
             (unsigned)(s_perf_n ? s_perf_sum / s_perf_n : 0), (unsigned)s_perf_max, s_saver, s_night, s_st.fullness, s_st.mood);
    s_perf_n = s_perf_max = 0;
    s_perf_sum = 0;
    s_perf_t0 = lv_tick_get();
}

static void tick(lv_timer_t *t)
{
    (void)t;
    int64_t t0 = esp_timer_get_time();
    s_tick_n++;
    if (lv_tick_elaps(s_refresh_t0) >= STATE_REFRESH_MS) refresh_state();
    if (s_night != s_room_night) { apply_room(); apply_mode(); }

    anim_t a = current_anim();
    const seq_t *q = &SEQS[a];
    int f = q->seq[s_tick_n % q->len];
    if (f != s_frame) {
        lv_image_set_src(s_pet, pet_frames[f]);
        s_frame = f;
    }
    update_fx(a, s_tick_n / 4);  // zZz moves about every 0.8 s
    if (s_night) {
        for (int i = 0; i < STAR_N; i++) lv_obj_set_style_opa(s_star[i], ((s_tick_n / 10 + i) % 3) ? LV_OPA_COVER : LV_OPA_40, 0);
    }
    if (s_saver && lv_tick_elaps(s_drift_t0) >= DRIFT_EVERY_MS) {  // slow drift against burn-in; translate does not touch layout
        s_drift_t0 = lv_tick_get();
        lv_obj_set_style_translate_x(s_cont, (int)(s_tick_n * 7 % (2 * DRIFT_PX + 1)) - DRIFT_PX, 0);
        lv_obj_set_style_translate_y(s_cont, (int)(s_tick_n * 5 % (2 * DRIFT_PX + 1)) - DRIFT_PX, 0);
    }
    perf_report((uint32_t)(esp_timer_get_time() - t0));
}

// ---- app ----

static void pet_create(lv_obj_t *scr)
{
    if (!pet_sprites_load()) return;  // logged; leaves an empty screen instead of crashing on NULL sprites
    s_ovr = A_IDLE;
    s_frame = -1;
    s_tick_n = 0;
    s_taps = s_feeds = 0;
    s_perf_n = s_perf_max = 0;
    s_perf_sum = 0;
    s_perf_t0 = s_drift_t0 = lv_tick_get();

    s_cont = lv_obj_create(scr);  // the only direct child of scr: the launcher shifts direct children
    lv_obj_remove_style_all(s_cont);
    lv_obj_set_size(s_cont, SCREEN, SCREEN);
    lv_obj_set_pos(s_cont, 0, 0);
    lv_obj_remove_flag(s_cont, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);

    refresh_state();
    build_room(s_cont);
    build_controls(s_cont);
    apply_room();
    s_timer = lv_timer_create(tick, FRAME_MS, NULL);
    apply_mode();
    tick(s_timer);
    ESP_LOGI(TAG, "open: fullness %u, mood %u, fed %u, last_ts %u, night %d, saver %d", s_st.fullness, s_st.mood, (unsigned)s_st.fed_count,
             (unsigned)s_st.last_ts, s_night, s_saver);
}

static void pet_destroy(void)
{
    if (s_timer) { lv_timer_delete(s_timer); s_timer = NULL; }
    pet_state_flush();
    ESP_LOGI(TAG, "close: %u pets, %u feeds this visit", (unsigned)s_taps, (unsigned)s_feeds);
    s_cont = s_pet = s_fx = s_glow = s_sky = s_sun = s_moon = s_moon_mask = NULL;  // the launcher deletes the screen and its children
    for (int i = 0; i < 3; i++) s_btn[i] = NULL;
    for (int i = 0; i < STAR_N; i++) s_star[i] = NULL;
    s_saver = false;
}

// The screensaver keeps the app open: dim, slow frames and no controls while active; a touch brings everything back.
static void pet_on_saver(bool active)
{
    s_saver = active;
    if (!s_cont) return;
    if (!active) s_ovr = A_IDLE;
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
