// Tilt game: roll the ball by tilting the board, collect coins, avoid the red holes.
// On first run an axis calibration ("tilt right", "tilt toward the bottom") maps sensor axes to screen axes,
// so it works regardless of how the IMU is mounted.
#include <math.h>
#include <stdio.h>
#include <string.h>
#include "apps_internal.h"
#include "imu.h"
#include "nvs.h"
#include "esp_random.h"
#include "esp_log.h"
#include "settings.h"

static const char *TAG = "tilt";

#define CX 233
#define CY 233
#define ARENA_R 215
#define BALL_R 14
#define COIN_R 10
#define HOLE_R 17
#define NHOLES 3
#define GAME_S 45
#define ACC_PX 1700.0f     // px/s^2 per g of tilt
#define DEADZONE 0.03f
#define MAX_V 520.0f

typedef enum { ST_CAL_X, ST_CAL_Y, ST_READY, ST_PLAY, ST_OVER } state_t;
// Calibration: unit vectors (in IMU sensor axes) pointing "screen right" and "screen down" when the board is tilted.
typedef struct { float ux[3], uy[3]; } cal_t;

static const int HOLE_POS[NHOLES][2] = {{100, -80}, {-110, -30}, {20, 120}};

static lv_timer_t *s_timer;
static lv_obj_t *s_ball, *s_coin, *s_hole[NHOLES], *s_msg, *s_sub, *s_score, *s_time;
static state_t s_state;
static cal_t s_cal;
static bool s_cal_valid;
static float s_rest[3];
static float s_acc_sum[3];
static int s_acc_n;
static bool s_wait_return;
static float s_peak[3], s_peak_n;  // strongest tilt seen during the current calibration step
static float s_px, s_py, s_vx, s_vy;
static float s_cx, s_cy;      // coin position relative to center
static int s_score_n, s_best;
static uint32_t s_end_ms, s_last_ms;

// ---------- vector helpers ----------
static float dot3(const float a[3], const float b[3]) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; }
static float norm3(const float a[3]) { return sqrtf(dot3(a, a)); }

// ---------- persistence ----------
static void load_nvs(void)
{
    nvs_handle_t h;
    s_cal_valid = false;
    s_best = 0;
    if (nvs_open("tracker", NVS_READONLY, &h) != ESP_OK) return;
    size_t len = sizeof(s_cal);
    if (nvs_get_blob(h, "tilt_cal2", &s_cal, &len) == ESP_OK && len == sizeof(s_cal) && norm3(s_cal.ux) > 0.9f &&
        norm3(s_cal.uy) > 0.9f)
        s_cal_valid = true;
    int32_t b = 0;
    if (nvs_get_i32(h, "tilt_best", &b) == ESP_OK) s_best = b;
    nvs_close(h);
}

// Both writes are queued for the settings writer task: they run on the LVGL thread and flash must not stall it.
_Static_assert(sizeof(cal_t) <= SETTINGS_DEFER_MAX, "tilt calibration does not fit a deferred NVS slot");

static void save_cal(void)
{
    esp_err_t e = settings_defer_blob("tilt_cal2", &s_cal, sizeof(s_cal));
    if (e != ESP_OK) ESP_LOGE(TAG, "tilt calibration not saved: %s", esp_err_to_name(e));
}

static void save_best(void)
{
    esp_err_t e = settings_defer_i32("tilt_best", s_best);
    if (e != ESP_OK) ESP_LOGE(TAG, "tilt record not saved: %s", esp_err_to_name(e));
}

// ---------- UI helpers ----------
static lv_obj_t *circle(lv_obj_t *p, int r, uint32_t fill, int border, uint32_t bcol)
{
    lv_obj_t *o = lv_obj_create(p);
    lv_obj_set_size(o, 2 * r, 2 * r);
    lv_obj_set_style_radius(o, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(o, lv_color_hex(fill), 0);
    lv_obj_set_style_bg_opa(o, fill ? LV_OPA_COVER : LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(o, border, 0);
    lv_obj_set_style_border_color(o, lv_color_hex(bcol), 0);
    lv_obj_set_style_pad_all(o, 0, 0);
    lv_obj_remove_flag(o, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_remove_flag(o, LV_OBJ_FLAG_CLICKABLE);
    return o;
}

static void place(lv_obj_t *o, int r, float x, float y)
{
    lv_obj_set_pos(o, CX + (int)x - r, CY + (int)y - r);
}

static lv_obj_t *label(lv_obj_t *p, const lv_font_t *f, uint32_t col, int y)
{
    lv_obj_t *l = lv_label_create(p);
    lv_obj_set_width(l, 320);
    lv_obj_set_style_text_font(l, f, 0);
    lv_obj_set_style_text_color(l, lv_color_hex(col), 0);
    lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(l, LV_ALIGN_CENTER, 0, y);
    return l;
}

static void show_msg(const char *big, const char *small)
{
    // called every 16 ms by the tick: setting identical text would invalidate and re-layout the labels each time
    if (strcmp(lv_label_get_text(s_msg), big) != 0) lv_label_set_text(s_msg, big);
    if (strcmp(lv_label_get_text(s_sub), small) != 0) lv_label_set_text(s_sub, small);
    lv_obj_remove_flag(s_msg, LV_OBJ_FLAG_HIDDEN);
    lv_obj_remove_flag(s_sub, LV_OBJ_FLAG_HIDDEN);
}

static void hide_msg(void)
{
    lv_obj_add_flag(s_msg, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(s_sub, LV_OBJ_FLAG_HIDDEN);
}

static void show_play_objects(bool on)
{
    lv_obj_t *o[] = {s_ball, s_coin, s_hole[0], s_hole[1], s_hole[2], s_score, s_time};
    for (size_t i = 0; i < sizeof(o) / sizeof(o[0]); i++) {
        if (on) lv_obj_remove_flag(o[i], LV_OBJ_FLAG_HIDDEN);
        else lv_obj_add_flag(o[i], LV_OBJ_FLAG_HIDDEN);
    }
}

// ---------- game logic ----------
static void new_coin(void)
{
    for (int tries = 0; tries < 30; tries++) {
        float a = (esp_random() % 6283) / 1000.0f;
        float r = 40 + (esp_random() % 1300) / 10.0f;  // 40..170 px
        float x = r * cosf(a), y = r * sinf(a);
        bool ok = hypotf(x - s_px, y - s_py) > 60;
        for (int i = 0; i < NHOLES && ok; i++) ok = hypotf(x - HOLE_POS[i][0], y - HOLE_POS[i][1]) > 55;
        if (ok || tries == 29) { s_cx = x; s_cy = y; break; }
    }
    place(s_coin, COIN_R, s_cx, s_cy);
}

static void update_labels(uint32_t now)
{
    char b[24];
    snprintf(b, sizeof(b), TR("Score %d", "Wynik %d"), s_score_n);
    lv_label_set_text(s_score, b);
    int left = (int)((s_end_ms > now ? s_end_ms - now : 0) / 1000) + 1;
    snprintf(b, sizeof(b), "%d s", left > GAME_S ? GAME_S : left);
    lv_label_set_text(s_time, b);
}

static void start_game(uint32_t now)
{
    memcpy(s_rest, s_acc_sum, sizeof(s_rest));  // rest pose = average of the samples collected while waiting
    s_px = s_py = s_vx = s_vy = 0;
    s_score_n = 0;
    s_end_ms = now + GAME_S * 1000;
    new_coin();
    hide_msg();
    show_play_objects(true);
    place(s_ball, BALL_R, 0, 0);
    update_labels(now);
    s_state = ST_PLAY;
}

static void end_game(void)
{
    s_state = ST_OVER;
    bool record = s_score_n > s_best;
    if (record) { s_best = s_score_n; save_best(); }
    char b[64];
    snprintf(b, sizeof(b), TR("Time up!\nScore %d", "Koniec czasu!\nWynik %d"), s_score_n);
    char sb[96];
    snprintf(sb, sizeof(sb), TR("%sBest %d\nTap to play again", "%sNajlepszy %d\nDotknij, by zagrać ponownie"), record ? TR("New record!\n", "Nowy rekord!\n") : "", s_best);
    show_play_objects(false);
    show_msg(b, sb);
}

static void enter_cal(state_t st)
{
    s_state = st;
    s_acc_n = 0;
    memset(s_acc_sum, 0, sizeof(s_acc_sum));
    memset(s_peak, 0, sizeof(s_peak));
    s_peak_n = 0;
    s_wait_return = false;
    show_play_objects(false);
    if (st == ST_CAL_X) show_msg(TR("Calibration", "Kalibracja"), TR("Hold the board flat, then\ntilt it to the RIGHT and back", "Połóż urządzenie płasko, potem\nprzechyl je w PRAWO i wróć"));
    else show_msg(TR("Calibration", "Kalibracja"), TR("Now tilt it toward the\nBOTTOM of the screen and back", "Teraz przechyl je w stronę\nDOLNEJ krawędzi ekranu i wróć"));
}

static void enter_ready(void)
{
    s_state = ST_READY;
    s_acc_n = 0;
    memset(s_acc_sum, 0, sizeof(s_acc_sum));
    char sb[80];
    snprintf(sb, sizeof(sb), TR("Hold the board level\nTap to start\nBest %d", "Trzymaj urządzenie płasko\nDotknij, by zacząć\nNajlepszy %d"), s_best);
    show_play_objects(false);
    show_msg(TR("Tilt Ball", "Kulka"), sb);
}

static void accumulate(const float a[3])
{
    // running average used as the rest pose
    s_acc_n++;
    for (int i = 0; i < 3; i++) s_acc_sum[i] += (a[i] - s_acc_sum[i]) / (s_acc_n < 30 ? s_acc_n : 30);
}

static void tick(lv_timer_t *t)
{
    uint32_t now = lv_tick_get();
    float dt = (now - s_last_ms) / 1000.0f;
    s_last_ms = now;
    if (dt <= 0 || dt > 0.1f) dt = 0.016f;

    float a[3];
    if (!imu_get_accel(a)) {
        if (s_state != ST_READY) { s_state = ST_READY; }
        show_play_objects(false);
        show_msg(TR("No IMU", "Brak czujnika"), TR("Motion sensor not found", "Nie znaleziono czujnika ruchu"));
        return;
    }

    switch (s_state) {
    case ST_CAL_X:
    case ST_CAL_Y: {
        if (s_acc_n < 30) { accumulate(a); break; }  // learn the rest pose first (~0.5 s)
        float t[3] = {a[0] - s_acc_sum[0], a[1] - s_acc_sum[1], a[2] - s_acc_sum[2]};
        float n = norm3(t);
        if (!s_wait_return) {
            if (n > s_peak_n) { memcpy(s_peak, t, sizeof(t)); s_peak_n = n; }  // remember the strongest tilt
            if (s_peak_n > 0.35f && n < 0.12f) {  // tilted, then came back: step finished
                float u[3];
                memcpy(u, s_peak, sizeof(u));
                if (s_state == ST_CAL_Y) {  // keep only the part perpendicular to the X direction
                    float d = dot3(u, s_cal.ux);
                    for (int i = 0; i < 3; i++) u[i] -= d * s_cal.ux[i];
                }
                float un = norm3(u);
                if (un < 0.25f) {  // wrong direction (same as X): try again
                    s_peak_n = 0;
                    memset(s_peak, 0, sizeof(s_peak));
                    show_msg(TR("Calibration", "Kalibracja"), TR("Tilt toward the BOTTOM\nof the screen, then back", "Przechyl w stronę DOŁU\nekranu i wróć"));
                    break;
                }
                for (int i = 0; i < 3; i++) u[i] /= un;
                if (s_state == ST_CAL_X) memcpy(s_cal.ux, u, sizeof(u));
                else memcpy(s_cal.uy, u, sizeof(u));
                s_wait_return = true;
                show_msg(TR("Got it", "Gotowe"), TR("Keep the board level", "Trzymaj urządzenie płasko"));
            }
            break;
        }
        if (n < 0.12f) {
            if (s_state == ST_CAL_X) enter_cal(ST_CAL_Y);
            else { save_cal(); s_cal_valid = true; enter_ready(); }
        }
        break;
    }
    case ST_READY:
    case ST_OVER:
        accumulate(a);
        break;
    case ST_PLAY: {
        float tv[3] = {a[0] - s_rest[0], a[1] - s_rest[1], a[2] - s_rest[2]};
        float ax = dot3(tv, s_cal.ux);
        float ay = dot3(tv, s_cal.uy);
        if (fabsf(ax) < DEADZONE) ax = 0;
        if (fabsf(ay) < DEADZONE) ay = 0;
        s_vx += ax * ACC_PX * dt;
        s_vy += ay * ACC_PX * dt;
        float damp = powf(0.45f, dt);  // rolling friction
        s_vx *= damp;
        s_vy *= damp;
        float sp = hypotf(s_vx, s_vy);
        if (sp > MAX_V) { s_vx *= MAX_V / sp; s_vy *= MAX_V / sp; }
        s_px += s_vx * dt;
        s_py += s_vy * dt;
        float dist = hypotf(s_px, s_py), lim = ARENA_R - BALL_R - 2;
        if (dist > lim) {  // bounce off the circular wall
            float nx = s_px / dist, ny = s_py / dist;
            s_px = nx * lim;
            s_py = ny * lim;
            float vn = s_vx * nx + s_vy * ny;
            if (vn > 0) { s_vx -= 1.6f * vn * nx; s_vy -= 1.6f * vn * ny; }
        }
        place(s_ball, BALL_R, s_px, s_py);
        if (hypotf(s_px - s_cx, s_py - s_cy) < BALL_R + COIN_R) { s_score_n++; new_coin(); }
        for (int i = 0; i < NHOLES; i++) {
            if (hypotf(s_px - HOLE_POS[i][0], s_py - HOLE_POS[i][1]) < HOLE_R + 6) {
                if (s_score_n > 0) s_score_n--;
                s_px = s_py = s_vx = s_vy = 0;  // fell in: back to the center
                place(s_ball, BALL_R, 0, 0);
            }
        }
        update_labels(now);
        if (now >= s_end_ms) end_game();
        break;
    }
    }
}

static void tap_cb(lv_event_t *e)
{
    uint32_t now = lv_tick_get();
    if (s_state == ST_READY || s_state == ST_OVER) {
        if (s_acc_n < 5) return;  // wait until the rest pose is known
        if (!s_cal_valid) { enter_cal(ST_CAL_X); return; }
        start_game(now);
    }
}

static void long_press_cb(lv_event_t *e)
{
    if (s_state == ST_READY || s_state == ST_OVER) enter_cal(ST_CAL_X);  // redo the axis calibration
}

// ---------- create / destroy ----------
static void tilt_create(lv_obj_t *scr)
{
    load_nvs();
    lv_obj_t *arena = circle(scr, ARENA_R, 0, 3, 0x2a3038);
    lv_obj_set_pos(arena, CX - ARENA_R, CY - ARENA_R);
    for (int i = 0; i < NHOLES; i++) {
        s_hole[i] = circle(scr, HOLE_R, 0x14090a, 3, 0xff4d4d);
        place(s_hole[i], HOLE_R, HOLE_POS[i][0], HOLE_POS[i][1]);
    }
    s_coin = circle(scr, COIN_R, 0xffc247, 0, 0);
    s_ball = circle(scr, BALL_R, 0x4da3ff, 2, 0xffffff);
    place(s_ball, BALL_R, 0, 0);
    s_score = label(scr, UI_FONT_M, 0xe8eaed, -185);
    s_time = label(scr, UI_FONT_M, 0x8b929c, 185);
    s_msg = label(scr, UI_FONT_L, 0xffffff, -60);
    s_sub = label(scr, UI_FONT_M, 0x8b929c, 30);
    lv_obj_add_flag(scr, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(scr, tap_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_add_event_cb(scr, long_press_cb, LV_EVENT_LONG_PRESSED, NULL);

    s_last_ms = lv_tick_get();
    if (s_cal_valid) enter_ready();
    else enter_cal(ST_CAL_X);
    s_timer = lv_timer_create(tick, 16, NULL);
}

static void tilt_destroy(void)
{
    if (s_timer) { lv_timer_delete(s_timer); s_timer = NULL; }
}

const app_t APP_TILT = {.name = "Game", .name_pl = "Kulka", .icon = LV_SYMBOL_PLAY, .color = 0x8a3ffc, .create = tilt_create,
                        .destroy = tilt_destroy, .keep_awake = true,
                        .draw_icon = launcher_icon_ball};
