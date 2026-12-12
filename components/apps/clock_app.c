// Clock app with five pages (swipe left / right): Clock, World clocks, Stopwatch, Timer, Alarms.
// The clock page is also the clock screensaver (app_t.saver_clock). Alarms and the timer live in components/alarm, so they keep
// running and ring when this app is closed.
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <time.h>
#include "esp_log.h"
#include "esp_random.h"
#include "apps_internal.h"
#include "settings.h"
#include "timesync.h"
#include "alarm.h"
#include "calfeed.h"
#include "ui_geom.h"
#include "ui_bounce.h"
#include "analog_face.h"

#define R_FACE 205
#define ACCENT 0x3ddc84
#define MUTED 0x8b929c
#define ORANGE 0xff9f43
#define CARD 0x14181f

// clock page layout: label centers relative to the screen center (digital face at the CENTER position)
#define TIME_DY (-18)
#define SEC_DY 36
#define DATE_DY 52
#define ZONE_DY 100
#define DATE_DY_ANALOG 70
// TOP / BOTTOM move the digital block this far up / down; with the large saver size the block still ends above the exit strip
#define CLOCK_BLOCK_SHIFT 75

enum { PG_CLOCK, PG_WORLD, PG_STOP, PG_TIMER, PG_ALARM, PG_N };

// button / row ids
enum { A_SW_START = 1, A_SW_LAP, A_TM_START, A_TM_RESET, A_TM_ADD, A_ED_HM, A_ED_HP, A_ED_MM, A_ED_MP, A_ED_DONE,
       A_PRE = 10, A_DAY = 20, A_OPEN = 30, A_WORLD = 40, A_SWITCH = 50 };

static const int PRESET_MIN[4] = {1, 5, 10, 30};

static lv_obj_t *s_pg[PG_N];
static lv_obj_t *s_dots, *s_dot[PG_N];
static int s_page;
static lv_timer_t *s_timer;
static bool s_saver;  // the launcher runs this app as the screensaver: use the saver clock size, show only the clock page
static int s_last_sec = -1;

// clock page
static lv_obj_t *s_time, *s_sec, *s_date, *s_zone, *s_wait;
static lv_obj_t *s_face;
// what the dial draw callback shows; clock_update changes it and invalidates s_face only when it differs
static struct { int h, m, s; uint8_t style, hide; bool seconds, radar; int tenth; } s_shown = {-1, -1, -1, 0, 0, false, false, 0};
static void face_show(int h, int m, int s, uint8_t style, uint8_t hide, bool seconds, bool radar);

// world clocks
static lv_obj_t *s_w_name[3], *s_w_time[3], *s_w_day[3];

// stopwatch
static lv_obj_t *s_sw_time, *s_sw_start_lbl, *s_sw_lap_lbl, *s_sw_laps[3];
static bool s_sw_run;
static uint32_t s_sw_t0, s_sw_acc;
static uint32_t s_laps[3];
static int s_nlaps;

// timer
static lv_obj_t *s_tm_time, *s_tm_start_lbl;
static uint32_t s_tm_last = 300;  // last started duration [s]

// alarms
static lv_obj_t *s_al_time[ALARM_COUNT], *s_al_days[ALARM_COUNT], *s_al_sw[ALARM_COUNT];
static lv_obj_t *s_ed, *s_ed_title, *s_ed_time, *s_ed_day[7];
static int s_ed_idx = -1;

// ---------- helpers ----------
static void set_vis(lv_obj_t *o, bool v)
{
    if (v) lv_obj_remove_flag(o, LV_OBJ_FLAG_HIDDEN); else lv_obj_add_flag(o, LV_OBJ_FLAG_HIDDEN);
}

static void set_text(lv_obj_t *l, const char *t)
{
    if (strcmp(lv_label_get_text(l), t)) lv_label_set_text(l, t);
}

static lv_obj_t *mk_label(lv_obj_t *parent, const lv_font_t *f, uint32_t col, int x, int y)
{
    lv_obj_t *l = lv_label_create(parent);
    lv_obj_set_style_text_font(l, f, 0);
    lv_obj_set_style_text_color(l, lv_color_hex(col), 0);
    lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_text(l, "");
    lv_obj_align(l, LV_ALIGN_CENTER, x, y);
    return l;
}

static lv_obj_t *mk_page(lv_obj_t *scr)
{
    lv_obj_t *p = lv_obj_create(scr);  // transparent full-screen container (the launcher shifts it as a whole for screen fit / drift)
    lv_obj_set_size(p, 466, 466);
    lv_obj_set_pos(p, 0, 0);
    lv_obj_set_style_bg_opa(p, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(p, 0, 0);
    lv_obj_set_style_pad_all(p, 0, 0);
    lv_obj_remove_flag(p, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_remove_flag(p, LV_OBJ_FLAG_CLICKABLE);
    return p;
}

static lv_obj_t *mk_btn(lv_obj_t *parent, const char *text, int w, int h, int x, int y, lv_event_cb_t cb, int id, uint32_t col)
{
    lv_obj_t *b = lv_button_create(parent);
    lv_obj_set_size(b, w, h);
    lv_obj_align(b, LV_ALIGN_CENTER, x, y);
    lv_obj_set_style_radius(b, 14, 0);
    lv_obj_set_style_bg_color(b, lv_color_mix(lv_color_hex(col), lv_color_black(), 40), 0);
    lv_obj_set_style_bg_color(b, lv_color_mix(lv_color_hex(col), lv_color_black(), 110), LV_STATE_PRESSED);
    lv_obj_set_style_bg_opa(b, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(b, 2, 0);
    lv_obj_set_style_border_color(b, lv_color_hex(col), 0);
    lv_obj_set_style_shadow_width(b, 0, 0);
    lv_obj_set_style_pad_all(b, 0, 0);
    lv_obj_set_ext_click_area(b, 4);
    lv_obj_t *l = lv_label_create(b);
    lv_label_set_text(l, text);
    lv_obj_set_style_text_font(l, UI_FONT_S, 0);
    lv_obj_set_style_text_color(l, lv_color_white(), 0);
    lv_obj_center(l);
    lv_obj_add_event_cb(b, cb, LV_EVENT_SHORT_CLICKED, (void *)(intptr_t)id);
    return b;
}

static lv_obj_t *btn_label(lv_obj_t *b) { return lv_obj_get_child(b, 0); }

static lv_obj_t *mk_card(lv_obj_t *parent, int y, int h, lv_event_cb_t cb, int id)
{
    lv_obj_t *c = lv_obj_create(parent);
    lv_obj_set_size(c, 300, h);
    lv_obj_align(c, LV_ALIGN_CENTER, 0, y);
    lv_obj_set_style_radius(c, 16, 0);
    lv_obj_set_style_bg_color(c, lv_color_hex(CARD), 0);
    lv_obj_set_style_bg_opa(c, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(c, 0, 0);
    lv_obj_set_style_pad_all(c, 0, 0);
    lv_obj_remove_flag(c, LV_OBJ_FLAG_SCROLLABLE);
    if (cb) {
        lv_obj_add_flag(c, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_event_cb(c, cb, LV_EVENT_SHORT_CLICKED, (void *)(intptr_t)id);
    }
    return c;
}

static void fmt_hms(char *b, size_t n, uint32_t s)
{
    if (s >= 3600) snprintf(b, n, "%u:%02u:%02u", (unsigned)(s / 3600), (unsigned)(s / 60 % 60), (unsigned)(s % 60));
    else snprintf(b, n, "%02u:%02u", (unsigned)(s / 60), (unsigned)(s % 60));
}

static void days_text(uint8_t d, char *b, size_t n)
{
    if (d == 0 || d == 0x7f) { snprintf(b, n, "%s", TR("Every day", "Codziennie")); return; }
    if (d == 0x1f) { snprintf(b, n, "%s", TR("Mon - Fri", "Pn - Pt")); return; }
    if (d == 0x60) { snprintf(b, n, "%s", TR("Weekend", "Weekend")); return; }
    b[0] = 0;
    for (int i = 0; i < 7; i++)   // bit 0 = Monday; i18n weekdays count from Sunday
        if (d & (1 << i)) { strlcat(b, i18n_weekday((i + 1) % 7, true), n); strlcat(b, " ", n); }
}

static const char *TAG_CLK = "clock";

// Local time shown in another time zone. Computed from the zone's POSIX rule, never by switching the process TZ (that raced with
// mktime / localtime in the other tasks). A broken rule string falls back to UTC and is logged once.
static void time_in_tz(int idx, time_t now, struct tm *out)
{
    static bool s_warned;
    int32_t off = 0;
    if (!calfeed_tz_offset(settings_tz_posix(idx), now, &off) && !s_warned) {
        s_warned = true;
        ESP_LOGW(TAG_CLK, "world clock: unreadable zone rule for index %d, showing UTC", idx);
    }
    const time_t shifted = now + off;
    gmtime_r(&shifted, out);
}

// ---------- page 0: bouncing digital block (CLOCK_POS_BOUNCE) ----------
// The block drifts like the DVD logo. The motion is a translate style on the four labels, so it never fights with the
// lv_obj_align offsets that clock_update sets. The 100 ms tick timer drives it, so no extra timer has to be created or freed.
#define IDLE_TICK_MS 100         // page tick (seconds, timers); only the bounce mode needs a faster one
#define BOUNCE_TICK_MS 33
#define BOUNCE_SUB 16           // position unit: 1/16 px, for smooth sub-pixel motion at ~25 px/s
#define BOUNCE_SPEED_MIN 20      // px/s per axis
#define BOUNCE_SPEED_RANGE 11
#define BOUNCE_R_SAFE 225        // the block corners stay inside this radius (display radius is 233)
#define BOUNCE_MAX_DT_MS 200     // clamp after a stall so the block does not jump
#define BOUNCE_START_SPREAD 41   // random start offset within +-40 px

static bool s_bounce;
static int s_bx, s_by, s_bvx, s_bvy;  // offset from the layout position [1/16 px] and velocity [1/16 px/s]
static int s_b_hw, s_b_top, s_b_bot;  // block extent relative to the screen center: half width, top and bottom edge [px]
static uint32_t s_b_t0;
static int s_b_pct = UI_BOUNCE_PCT_DEFAULT;  // speed setting the velocities were scaled with

static void bounce_apply(void)
{
    lv_obj_t *o[4] = {s_time, s_sec, s_date, s_zone};
    const int x = s_bx / BOUNCE_SUB, y = s_by / BOUNCE_SUB;
    // at ~1 px per step an axis often stays put: skip it so nothing is invalidated and redrawn for nothing
    for (int i = 0; i < 4; i++) {
        if (lv_obj_get_style_translate_x(o[i], 0) != x) lv_obj_set_style_translate_x(o[i], x, 0);
        if (lv_obj_get_style_translate_y(o[i], 0) != y) lv_obj_set_style_translate_y(o[i], y, 0);
    }
}

// squared distance from the screen center to the farthest corner of the block shifted by (ox, oy) [1/16 px]
static int64_t bounce_far2(int ox, int oy)
{
    int64_t x = (int64_t)s_b_hw + abs(ox) / BOUNCE_SUB;
    int y1 = abs(s_b_top + oy / BOUNCE_SUB), y2 = abs(s_b_bot + oy / BOUNCE_SUB);
    int64_t y = y1 > y2 ? y1 : y2;
    return x * x + y * y;
}

// recompute the block extent after the text or the saver scale changed (once a second, not per frame)
static void bounce_measure(void)
{
    lv_obj_update_layout(s_date);
    int sc = lv_obj_get_style_transform_scale_x(s_time, 0);
    int tw = lv_obj_get_width(s_time) * sc / 256;
    int dw = lv_obj_get_width(s_date), zw = lv_obj_get_width(s_zone);
    int w = tw > dw ? tw : dw;
    if (zw > w) w = zw;
    int grow = (sc - 256) * 48 / 256;
    s_b_hw = w / 2;
    s_b_top = TIME_DY - lv_obj_get_height(s_time) * sc / 512;
    int zb = ZONE_DY + lv_obj_get_height(s_zone) / 2, db = DATE_DY + grow + lv_obj_get_height(s_date) / 2;
    s_b_bot = zb > db ? zb : db;
}

static void bounce_set(bool on)
{
    if (on == s_bounce) return;
    s_bounce = on;
    if (s_timer) lv_timer_set_period(s_timer, on ? BOUNCE_TICK_MS : IDLE_TICK_MS);  // ~30 fps keeps the 20-30 px/s drift at about 1 px per step
    if (on) {
        s_bx = ((int)(esp_random() % BOUNCE_START_SPREAD) - BOUNCE_START_SPREAD / 2) * BOUNCE_SUB;
        s_by = ((int)(esp_random() % BOUNCE_START_SPREAD) - BOUNCE_START_SPREAD / 2) * BOUNCE_SUB;
        const int bvx = (BOUNCE_SPEED_MIN + (int)(esp_random() % BOUNCE_SPEED_RANGE)) * BOUNCE_SUB;
        const int bvy = (BOUNCE_SPEED_MIN + (int)(esp_random() % BOUNCE_SPEED_RANGE)) * BOUNCE_SUB;
        ui_cfg_t u;
        uicfg_get(&u);
        s_b_pct = ui_bounce_clamp_pct(u.bounce_speed);
        s_bvx = ui_bounce_scale(bvx, s_b_pct, 100) * ((esp_random() & 1) ? 1 : -1);
        s_bvy = ui_bounce_scale(bvy, s_b_pct, 100) * ((esp_random() & 1) ? 1 : -1);
        s_b_t0 = lv_tick_get();
        bounce_measure();
        if (bounce_far2(s_bx, s_by) > (int64_t)BOUNCE_R_SAFE * BOUNCE_R_SAFE) s_bx = s_by = 0;
        ESP_LOGI(TAG_CLK, "bounce clock started (saver=%d, speed %d%%, block half width %d, top %d, bottom %d)", s_saver, s_b_pct, s_b_hw, s_b_top,
                 s_b_bot);
    } else {
        s_bx = s_by = 0;
        if (s_time) bounce_apply();
        ESP_LOGI(TAG_CLK, "bounce clock stopped");
    }
}

// the speed setting changed from the panel while the block moves: rescale, each axis keeps its direction
static void bounce_follow_speed(int pct)
{
    pct = ui_bounce_clamp_pct(pct);
    if (pct == s_b_pct) return;
    s_bvx = ui_bounce_scale(s_bvx, pct, s_b_pct);
    s_bvy = ui_bounce_scale(s_bvy, pct, s_b_pct);
    ESP_LOGI(TAG_CLK, "bounce speed %d%% -> %d%%", s_b_pct, pct);
    s_b_pct = pct;
}

// one animation step; a move that would leave the safe circle is undone and that axis reflects (a move toward the center is always allowed)
static void bounce_step(void)
{
    uint32_t now = lv_tick_get();
    uint32_t dt = now - s_b_t0;
    s_b_t0 = now;
    if (dt > BOUNCE_MAX_DT_MS) dt = BOUNCE_MAX_DT_MS;
    const int64_t lim = (int64_t)BOUNCE_R_SAFE * BOUNCE_R_SAFE;

    int nx = s_bx + (int)((int64_t)s_bvx * dt / 1000);
    int64_t f = bounce_far2(nx, s_by);
    if (f > lim && f > bounce_far2(s_bx, s_by)) s_bvx = -s_bvx;
    else s_bx = nx;

    int ny = s_by + (int)((int64_t)s_bvy * dt / 1000);
    f = bounce_far2(s_bx, ny);
    if (f > lim && f > bounce_far2(s_bx, s_by)) s_bvy = -s_bvy;
    else s_by = ny;
    bounce_apply();
}

// ---------- page 0: clock ----------
static void clock_update(const struct tm *tm, bool ok)
{
    ui_cfg_t u;
    uicfg_get(&u);
    bool analog = u.clock_style == 1;
    // night mode: the clock screensaver goes fully black (nothing static left to burn in)
    const bool blank = s_saver && u.night_hide_saver_clock && timesync_is_night_cfg(&u);
    set_vis(s_wait, !ok && !blank);
    set_vis(s_face, ok && !blank && analog);
    set_vis(s_time, ok && !blank && !analog);
    set_vis(s_sec, ok && !blank && !analog && u.show_seconds);
    set_vis(s_date, ok && !blank);
    set_vis(s_zone, ok && !blank);
    // the motion idles while the block is hidden (night blank, no time, analog face)
    const bool want_bounce = ok && !blank && !analog && u.clock_pos == CLOCK_POS_BOUNCE;
    bounce_set(want_bounce);
    if (want_bounce) bounce_follow_speed(u.bounce_speed);
    if (blank) return;
    if (!ok) { set_text(s_wait, TR("Waiting for the time\n(needs Wi-Fi)", "Czekam na czas\n(wymaga Wi-Fi)")); return; }

    char b[32];
    if (analog) {
        const bool sec = u.show_seconds && !(u.analog_hide & ANALOG_HIDE_SECOND_HAND);
        face_show(tm->tm_hour, tm->tm_min, sec ? tm->tm_sec : 0, u.analog_style, (uint8_t)(u.analog_hide & ANALOG_HIDE_MASK), sec, u.analog_sec_radar);
        lv_obj_align(s_date, LV_ALIGN_CENTER, 0, DATE_DY_ANALOG);  // the dial fills the screen: the position setting does not apply
        lv_obj_align(s_zone, LV_ALIGN_CENTER, 0, ZONE_DY);
    } else {
        const int dy = ui_clock_dy(u.clock_pos, -CLOCK_BLOCK_SHIFT, 0);  // the whole digital block moves together
        lv_obj_align(s_time, LV_ALIGN_CENTER, 0, TIME_DY + dy);
        lv_obj_align(s_zone, LV_ALIGN_CENTER, 0, ZONE_DY + dy);
        if (u.clock_24h) strftime(b, sizeof(b), "%H:%M", tm);
        else { strftime(b, sizeof(b), "%I:%M", tm); if (b[0] == '0') memmove(b, b + 1, strlen(b)); }
        set_text(s_time, b);
        // digital clock style: 0 = default (white), 1 = neon (cyan/magenta), 2 = amber (orange VFD)
        uint32_t time_col = 0xffffff, sec_col = ACCENT, date_col = MUTED, zone_col = 0x6b7280;
        if (u.digital_style == 1) { time_col = 0x00ffff; sec_col = 0xff00ff; date_col = 0x00cccc; zone_col = 0x8800aa; }
        else if (u.digital_style == 2) { time_col = 0xff9f43; sec_col = 0xffb86b; date_col = 0xcc7700; zone_col = 0x995500; }
        lv_obj_set_style_text_color(s_time, lv_color_hex(time_col), 0);
        lv_obj_set_style_text_color(s_sec, lv_color_hex(sec_col), 0);
        lv_obj_set_style_text_color(s_date, lv_color_hex(date_col), 0);
        lv_obj_set_style_text_color(s_zone, lv_color_hex(zone_col), 0);
        // saver clock size: small = normal, medium = 1.5x, large = 2x (scaled in place)
        int sz = u.saver_clock_size;
        int sc = (s_saver && sz == 2) ? 384 : (s_saver && sz == 3) ? 512 : 256;
        if (lv_obj_get_style_transform_scale_x(s_time, 0) != sc) {
            lv_obj_set_style_transform_scale(s_time, sc, 0);
            lv_obj_update_layout(s_time);
            lv_obj_set_style_transform_pivot_x(s_time, lv_obj_get_width(s_time) / 2, 0);
            lv_obj_set_style_transform_pivot_y(s_time, lv_obj_get_height(s_time) / 2, 0);
        }
        if (u.show_seconds) { snprintf(b, sizeof(b), "%02d", tm->tm_sec); set_text(s_sec, b); }
        int grow = (sc - 256) * 48 / 256;  // keep the date and seconds below the enlarged time
        lv_obj_align(s_date, LV_ALIGN_CENTER, 0, DATE_DY + grow + dy);
        lv_obj_align(s_sec, LV_ALIGN_CENTER, 0, SEC_DY + grow + dy);
    }
    if (i18n_is_pl()) snprintf(b, sizeof(b), "%s, %d %s", i18n_weekday(tm->tm_wday, false), tm->tm_mday, i18n_month_of_day(tm->tm_mon));
    else snprintf(b, sizeof(b), "%s, %02d %s", i18n_weekday(tm->tm_wday, false), tm->tm_mday, i18n_month(tm->tm_mon, false));
    set_text(s_date, b);
    set_text(s_zone, u.clock_24h ? settings_tz_name(u.tz) : (tm->tm_hour >= 12 ? "PM" : "AM"));
    if (s_bounce) bounce_measure();
}

static void clock_click_cb(lv_event_t *e)
{
    if (s_saver) return;
    ui_cfg_t u;
    uicfg_get(&u);
    u.clock_style ^= 1;
    uicfg_update(&u);
    s_last_sec = -1;
}

// Absolute object coordinates: the launcher may shift the page (screen fit, burn-in drift), so the center is not a constant.
static aface_t face_of(lv_obj_t *o)
{
    lv_area_t a;
    lv_obj_get_coords(o, &a);
    return (aface_t){.cx = (a.x1 + a.x2) / 2, .cy = (a.y1 + a.y2) / 2, .r = R_FACE, .style = s_shown.style, .pct = 100,
                     .seconds = s_shown.seconds, .sec_radar = s_shown.radar, .sec_frac = (float)s_shown.tenth / 10.0f, .skip_cardinals = false, .hide = s_shown.hide};
}

static void face_draw_cb(lv_event_t *e)
{
    lv_layer_t *layer = lv_event_get_layer(e);
    const aface_t f = face_of(lv_event_get_target_obj(e));
    aface_draw_dial(layer, &f);
    if (s_shown.h >= 0) aface_draw_hands(layer, &f, s_shown.h, s_shown.m, s_shown.s, NULL, 0);
}

// Dirty only the boxes of the hands as currently shown (measure-only pass), not the whole 466 px dial.
static void face_invalidate_hands(void)
{
    if (s_shown.h < 0) return;
    const aface_t f = face_of(s_face);
    lv_area_t boxes[AFACE_MAX_BOXES];
    const int n = aface_draw_hands(NULL, &f, s_shown.h, s_shown.m, s_shown.s, boxes, AFACE_MAX_BOXES);
    for (int i = 0; i < n; i++) lv_obj_invalidate_area(s_face, &boxes[i]);
}

// The radar sweep moves in tenths of a second between the 1 s updates (the 100 ms page tick calls this).
static void face_sweep_tick(void)
{
    if (!s_shown.radar || !s_shown.seconds || s_shown.h < 0) return;
    struct timeval tv;
    if (gettimeofday(&tv, NULL) != 0) return;
    const int tenth = (int)(tv.tv_usec / 100000);
    if (tenth == s_shown.tenth) return;
    face_invalidate_hands();
    s_shown.tenth = tenth;
    face_invalidate_hands();
}

// A new time only repaints the old and the new hand areas; a new look (style, dial parts, second hand) or the first draw
// repaints the dial.
static void face_show(int h, int m, int s, uint8_t style, uint8_t hide, bool seconds, bool radar)
{
    const bool full = s_shown.h < 0 || s_shown.style != style || s_shown.hide != hide || s_shown.seconds != seconds || s_shown.radar != radar;
    if (!full && s_shown.h == h && s_shown.m == m && s_shown.s == s) return;
    if (!full) face_invalidate_hands();
    s_shown.h = h; s_shown.m = m; s_shown.s = s; s_shown.tenth = 0;
    s_shown.style = style; s_shown.hide = hide; s_shown.seconds = seconds; s_shown.radar = radar;
    if (full) lv_obj_invalidate(s_face);
    else face_invalidate_hands();
}

static void build_clock(lv_obj_t *p)
{
    lv_obj_add_flag(p, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(p, clock_click_cb, LV_EVENT_SHORT_CLICKED, NULL);
    s_face = lv_obj_create(p);  // transparent full-screen container for the analog dial
    lv_obj_set_size(s_face, 466, 466);
    lv_obj_set_pos(s_face, 0, 0);
    lv_obj_set_style_bg_opa(s_face, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(s_face, 0, 0);
    lv_obj_set_style_pad_all(s_face, 0, 0);
    lv_obj_remove_flag(s_face, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_remove_flag(s_face, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(s_face, face_draw_cb, LV_EVENT_DRAW_MAIN, NULL);
    s_time = mk_label(p, UI_FONT_XL, 0xffffff, 0, TIME_DY);
    s_sec = mk_label(p, UI_FONT_L, ACCENT, 0, SEC_DY);
    s_date = mk_label(p, UI_FONT_M, MUTED, 0, DATE_DY);
    s_zone = mk_label(p, UI_FONT_S, 0x6b7280, 0, ZONE_DY);
    s_wait = mk_label(p, UI_FONT_M, MUTED, 0, 0);
}

// ---------- page 1: world clocks ----------
static void world_update(void)
{
    time_t now = time(NULL);
    struct tm loc;
    const bool ok = timesync_get(&loc) && now > 0;   // false until SNTP set the clock
    alarm_cfg_t c;
    alarm_get(&c);
    ui_cfg_t u;
    uicfg_get(&u);
    for (int i = 0; i < 3; i++) {
        set_text(s_w_name[i], settings_tz_name(c.world_tz[i]));
        if (!ok) { set_text(s_w_time[i], "--:--"); set_text(s_w_day[i], ""); continue; }
        struct tm t;
        time_in_tz(c.world_tz[i], now, &t);
        char b[16];
        if (u.clock_24h) strftime(b, sizeof(b), "%H:%M", &t);
        else { strftime(b, sizeof(b), "%I:%M %p", &t); if (b[0] == '0') memmove(b, b + 1, strlen(b)); }
        set_text(s_w_time[i], b);
        int dd = t.tm_yday - loc.tm_yday;
        if (dd > 300) dd = -1; else if (dd < -300) dd = 1;  // year wrap
        set_text(s_w_day[i], dd == 0 ? TR("Today", "Dziś") : dd > 0 ? TR("Tomorrow", "Jutro") : TR("Yesterday", "Wczoraj"));
    }
}

static void world_cb(lv_event_t *e)
{
    int i = (int)(intptr_t)lv_event_get_user_data(e) - A_WORLD;
    if (i < 0 || i > 2) return;
    alarm_cfg_t c;
    alarm_get(&c);
    c.world_tz[i] = (c.world_tz[i] + 1) % settings_tz_count();
    alarm_set(&c);
    world_update();
}

static void build_world(lv_obj_t *p)
{
    lv_obj_t *title = mk_label(p, UI_FONT_M, 0xffffff, 0, -185);
    lv_label_set_text(title, TR("World clocks", "Zegary świata"));
    for (int i = 0; i < 3; i++) {
        int y = -112 + i * 80;
        lv_obj_t *card = mk_card(p, y, 70, world_cb, A_WORLD + i);
        s_w_name[i] = lv_label_create(card);
        lv_obj_set_style_text_font(s_w_name[i], UI_FONT_S, 0);
        lv_obj_set_style_text_color(s_w_name[i], lv_color_hex(0xe8eaed), 0);
        lv_obj_set_width(s_w_name[i], 150);
        lv_label_set_long_mode(s_w_name[i], LV_LABEL_LONG_DOT);
        lv_obj_align(s_w_name[i], LV_ALIGN_LEFT_MID, 16, -10);
        s_w_day[i] = lv_label_create(card);
        lv_obj_set_style_text_font(s_w_day[i], UI_FONT_S, 0);
        lv_obj_set_style_text_color(s_w_day[i], lv_color_hex(MUTED), 0);
        lv_obj_align(s_w_day[i], LV_ALIGN_LEFT_MID, 16, 14);
        s_w_time[i] = lv_label_create(card);
        lv_obj_set_style_text_font(s_w_time[i], UI_FONT_L, 0);
        lv_obj_set_style_text_color(s_w_time[i], lv_color_hex(0xffffff), 0);
        lv_obj_align(s_w_time[i], LV_ALIGN_RIGHT_MID, -16, 0);
        lv_label_set_text(s_w_name[i], "");
        lv_label_set_text(s_w_day[i], "");
        lv_label_set_text(s_w_time[i], "");
    }
    lv_obj_t *hint = mk_label(p, UI_FONT_S, MUTED, 0, 150);
    lv_label_set_text(hint, TR("Tap a row to change its time zone", "Dotknij wiersza, by zmienić strefę czasową"));
}

// ---------- page 2: stopwatch ----------
static uint32_t sw_elapsed(void) { return s_sw_acc + (s_sw_run ? lv_tick_elaps(s_sw_t0) : 0); }

static void fmt_sw(char *b, size_t n, uint32_t ms)
{
    uint32_t s = ms / 1000;
    if (s >= 3600) snprintf(b, n, "%u:%02u:%02u", (unsigned)(s / 3600), (unsigned)(s / 60 % 60), (unsigned)(s % 60));
    else snprintf(b, n, "%02u:%02u.%u", (unsigned)(s / 60), (unsigned)(s % 60), (unsigned)(ms / 100 % 10));
}

static void stop_update(void)
{
    char b[24];
    fmt_sw(b, sizeof(b), sw_elapsed());
    set_text(s_sw_time, b);
    set_text(s_sw_start_lbl, s_sw_run ? TR("Stop", "Stop") : TR("Start", "Start"));
    set_text(s_sw_lap_lbl, s_sw_run ? TR("Lap", "Okrążenie") : TR("Reset", "Zeruj"));
    for (int i = 0; i < 3; i++) {
        if (i < s_nlaps) { snprintf(b, sizeof(b), TR("Lap %d   ", "Okr. %d   "), s_nlaps - i); char t[24]; fmt_sw(t, sizeof(t), s_laps[i]); strlcat(b, t, sizeof(b)); }
        else b[0] = 0;
        set_text(s_sw_laps[i], b);
    }
}

static void stop_cb(lv_event_t *e)
{
    int id = (int)(intptr_t)lv_event_get_user_data(e);
    if (id == A_SW_START) {
        if (s_sw_run) { s_sw_acc = sw_elapsed(); s_sw_run = false; }
        else { s_sw_t0 = lv_tick_get(); s_sw_run = true; }
    } else if (s_sw_run) {  // lap: the newest first, the last 3 are kept
        memmove(&s_laps[1], &s_laps[0], 2 * sizeof(s_laps[0]));
        s_laps[0] = sw_elapsed();
        s_nlaps++;
    } else {  // reset
        s_sw_acc = 0;
        s_nlaps = 0;
    }
    stop_update();
}

static void build_stop(lv_obj_t *p)
{
    s_sw_time = mk_label(p, UI_FONT_XL, 0xffffff, 0, -95);
    lv_obj_t *b1 = mk_btn(p, TR("Start", "Start"), 130, 56, -75, -15, stop_cb, A_SW_START, ACCENT);
    lv_obj_t *b2 = mk_btn(p, TR("Lap", "Okr."), 130, 56, 75, -15, stop_cb, A_SW_LAP, ORANGE);
    s_sw_start_lbl = btn_label(b1);
    s_sw_lap_lbl = btn_label(b2);
    for (int i = 0; i < 3; i++) s_sw_laps[i] = mk_label(p, UI_FONT_M, i == 0 ? 0xe8eaed : MUTED, 0, 60 + i * 30);
}

// ---------- page 3: timer ----------
static void timer_update(void)
{
    alarm_timer_t t;
    alarm_timer_state(&t);
    char b[16];
    uint32_t shown = t.state == ALARM_TIMER_IDLE ? s_tm_last : t.remaining_s;
    fmt_hms(b, sizeof(b), shown);
    set_text(s_tm_time, b);
    lv_obj_set_style_text_color(s_tm_time, lv_color_hex(t.state == ALARM_TIMER_RUNNING ? ACCENT : t.state == ALARM_TIMER_IDLE ? MUTED : 0xffffff), 0);
    set_text(s_tm_start_lbl, t.state == ALARM_TIMER_RUNNING ? TR("Pause", "Pauza") : t.state == ALARM_TIMER_PAUSED ? TR("Resume", "Wznów") : TR("Start", "Start"));
}

static void timer_cb(lv_event_t *e)
{
    int id = (int)(intptr_t)lv_event_get_user_data(e);
    alarm_timer_t t;
    alarm_timer_state(&t);
    if (id >= A_PRE && id < A_PRE + 4) {
        s_tm_last = PRESET_MIN[id - A_PRE] * 60;
        alarm_timer_start(s_tm_last);
    } else if (id == A_TM_ADD) {
        alarm_timer_add(60);
        if (t.state == ALARM_TIMER_IDLE) s_tm_last = 60;
    } else if (id == A_TM_START) {
        if (t.state == ALARM_TIMER_RUNNING) alarm_timer_pause();
        else if (t.state == ALARM_TIMER_PAUSED) alarm_timer_resume();
        else alarm_timer_start(s_tm_last);
    } else if (id == A_TM_RESET) {
        alarm_timer_reset();
    }
    timer_update();
}

static void build_timer(lv_obj_t *p)
{
    s_tm_time = mk_label(p, UI_FONT_XL, 0xffffff, 0, -110);
    for (int i = 0; i < 4; i++) {
        char b[8];
        snprintf(b, sizeof(b), "%d min", PRESET_MIN[i]);
        mk_btn(p, b, 62, 42, -105 + i * 70, -35, timer_cb, A_PRE + i, 0x4dd0ff);
    }
    mk_btn(p, "+1 min", 120, 44, 0, 25, timer_cb, A_TM_ADD, 0x4dd0ff);
    lv_obj_t *b1 = mk_btn(p, TR("Start", "Start"), 130, 56, -75, 95, timer_cb, A_TM_START, ACCENT);
    mk_btn(p, TR("Reset", "Zeruj"), 130, 56, 75, 95, timer_cb, A_TM_RESET, 0xff6b6b);
    s_tm_start_lbl = btn_label(b1);
}

// ---------- page 4: alarms ----------
static void alarms_update(void)
{
    alarm_cfg_t c;
    alarm_get(&c);
    ui_cfg_t u;
    uicfg_get(&u);
    for (int i = 0; i < ALARM_COUNT; i++) {
        char b[24];
        if (u.clock_24h) snprintf(b, sizeof(b), "%02d:%02d", c.a[i].hour, c.a[i].min);
        else snprintf(b, sizeof(b), "%d:%02d %s", c.a[i].hour % 12 ? c.a[i].hour % 12 : 12, c.a[i].min, c.a[i].hour >= 12 ? "PM" : "AM");
        set_text(s_al_time[i], b);
        lv_obj_set_style_text_color(s_al_time[i], lv_color_hex(c.a[i].on ? 0xffffff : 0x6b7280), 0);
        char d[24];
        days_text(c.a[i].days, d, sizeof(d));
        set_text(s_al_days[i], c.a[i].label[0] ? c.a[i].label : d);
        if (c.a[i].on != lv_obj_has_state(s_al_sw[i], LV_STATE_CHECKED)) {
            if (c.a[i].on) lv_obj_add_state(s_al_sw[i], LV_STATE_CHECKED); else lv_obj_remove_state(s_al_sw[i], LV_STATE_CHECKED);
        }
    }
}

static void ed_update(void)
{
    if (s_ed_idx < 0) return;
    alarm_cfg_t c;
    alarm_get(&c);
    ui_cfg_t u;
    uicfg_get(&u);
    char b[24];
    snprintf(b, sizeof(b), TR("Alarm %d", "Budzik %d"), s_ed_idx + 1);
    set_text(s_ed_title, b);
    const alarm_entry_t *a = &c.a[s_ed_idx];
    if (u.clock_24h) snprintf(b, sizeof(b), "%02d:%02d", a->hour, a->min);
    else snprintf(b, sizeof(b), "%d:%02d %s", a->hour % 12 ? a->hour % 12 : 12, a->min, a->hour >= 12 ? "PM" : "AM");
    set_text(s_ed_time, b);
    for (int i = 0; i < 7; i++) {
        bool on = a->days & (1 << i);
        lv_obj_set_style_bg_color(s_ed_day[i], lv_color_hex(on ? 0x1f6b44 : 0x1b2029), 0);
        lv_obj_set_style_border_color(s_ed_day[i], lv_color_hex(on ? ACCENT : 0x3a4250), 0);
    }
}

static void open_cb(lv_event_t *e)
{
    s_ed_idx = (int)(intptr_t)lv_event_get_user_data(e) - A_OPEN;
    set_vis(s_ed, true);
    ed_update();
}

static void switch_cb(lv_event_t *e)
{
    int i = (int)(intptr_t)lv_event_get_user_data(e) - A_SWITCH;
    if (i < 0 || i >= ALARM_COUNT) return;
    alarm_cfg_t c;
    alarm_get(&c);
    c.a[i].on = lv_obj_has_state(lv_event_get_target_obj(e), LV_STATE_CHECKED) ? 1 : 0;
    alarm_set(&c);
    alarms_update();
}

static void ed_cb(lv_event_t *e)
{
    int id = (int)(intptr_t)lv_event_get_user_data(e);
    if (s_ed_idx < 0) return;
    alarm_cfg_t c;
    alarm_get(&c);
    alarm_entry_t *a = &c.a[s_ed_idx];
    bool repeat = lv_event_get_code(e) == LV_EVENT_LONG_PRESSED_REPEAT;
    if (id == A_ED_HP) a->hour = (a->hour + 1) % 24;
    else if (id == A_ED_HM) a->hour = (a->hour + 23) % 24;
    else if (id == A_ED_MP) a->min = (a->min + (repeat ? 5 : 1)) % 60;
    else if (id == A_ED_MM) a->min = (a->min + 60 - (repeat ? 5 : 1)) % 60;
    else if (id >= A_DAY && id < A_DAY + 7) a->days ^= (1 << (id - A_DAY));
    else if (id == A_ED_DONE) {
        a->on = 1;  // closing the editor turns the alarm on: the usual intent after setting a time
        alarm_set(&c);
        s_ed_idx = -1;
        set_vis(s_ed, false);
        alarms_update();
        return;
    }
    alarm_set(&c);
    ed_update();
}

static void build_alarms(lv_obj_t *p)
{
    lv_obj_t *t = mk_label(p, UI_FONT_M, 0xffffff, 0, -185);
    lv_label_set_text(t, TR("Alarms", "Budziki"));
    for (int i = 0; i < ALARM_COUNT; i++) {
        lv_obj_t *card = mk_card(p, -112 + i * 80, 70, open_cb, A_OPEN + i);
        s_al_time[i] = lv_label_create(card);
        lv_obj_set_style_text_font(s_al_time[i], UI_FONT_L, 0);
        lv_obj_align(s_al_time[i], LV_ALIGN_LEFT_MID, 16, -9);
        s_al_days[i] = lv_label_create(card);
        lv_obj_set_style_text_font(s_al_days[i], UI_FONT_S, 0);
        lv_obj_set_style_text_color(s_al_days[i], lv_color_hex(MUTED), 0);
        lv_obj_set_width(s_al_days[i], 170);
        lv_label_set_long_mode(s_al_days[i], LV_LABEL_LONG_DOT);
        lv_obj_align(s_al_days[i], LV_ALIGN_LEFT_MID, 16, 20);
        s_al_sw[i] = lv_switch_create(card);
        lv_obj_set_size(s_al_sw[i], 54, 30);
        lv_obj_align(s_al_sw[i], LV_ALIGN_RIGHT_MID, -14, 0);
        lv_obj_set_style_bg_color(s_al_sw[i], lv_color_hex(0x2a2f38), LV_PART_MAIN);
        lv_obj_set_style_bg_color(s_al_sw[i], lv_color_hex(ACCENT), LV_PART_INDICATOR | LV_STATE_CHECKED);
        lv_obj_set_style_bg_color(s_al_sw[i], lv_color_white(), LV_PART_KNOB);
        lv_obj_set_ext_click_area(s_al_sw[i], 8);
        lv_obj_add_event_cb(s_al_sw[i], switch_cb, LV_EVENT_VALUE_CHANGED, (void *)(intptr_t)(A_SWITCH + i));
        lv_label_set_text(s_al_time[i], "");
        lv_label_set_text(s_al_days[i], "");
    }
    lv_obj_t *h = mk_label(p, UI_FONT_S, MUTED, 0, 150);
    lv_label_set_text(h, TR("Tap an alarm to edit it. Hold the ringing\nscreen to snooze.", "Dotknij budzika, by go zmienić. Gdy dzwoni,\nprzytrzymaj ekran, by włączyć drzemkę."));

    // editor (covers the page while open)
    s_ed = lv_obj_create(p);
    lv_obj_set_size(s_ed, 466, 466);
    lv_obj_set_pos(s_ed, 0, 0);
    lv_obj_set_style_bg_color(s_ed, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(s_ed, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(s_ed, 0, 0);
    lv_obj_set_style_radius(s_ed, 0, 0);
    lv_obj_set_style_pad_all(s_ed, 0, 0);
    lv_obj_remove_flag(s_ed, LV_OBJ_FLAG_SCROLLABLE);
    s_ed_title = mk_label(s_ed, UI_FONT_M, 0xffffff, 0, -150);
    s_ed_time = mk_label(s_ed, UI_FONT_XL, 0xffffff, 0, -85);
    const char *const HB[4] = {TR("Hour -", "Godz. -"), TR("Hour +", "Godz. +"), "Min -", "Min +"};
    static const int HID[4] = {A_ED_HM, A_ED_HP, A_ED_MM, A_ED_MP};
    for (int i = 0; i < 4; i++) {
        lv_obj_t *b = mk_btn(s_ed, HB[i], 64, 46, -114 + i * 76, -20, ed_cb, HID[i], 0x4dd0ff);
        lv_obj_add_event_cb(b, ed_cb, LV_EVENT_LONG_PRESSED_REPEAT, (void *)(intptr_t)HID[i]);
    }
    const char *const DN[7] = {TR("M", "Pn"), TR("T", "Wt"), TR("W", "Śr"), TR("T", "Cz"), TR("F", "Pt"), TR("S", "So"), TR("S", "Nd")};  // Polish needs two letters: P, S repeat
    for (int i = 0; i < 7; i++) {
        lv_obj_t *b = mk_btn(s_ed, DN[i], 38, 38, (i - 3) * 42, 42, ed_cb, A_DAY + i, 0x3a4250);
        s_ed_day[i] = b;
    }
    lv_obj_t *n = mk_label(s_ed, UI_FONT_S, MUTED, 0, 82);
    lv_label_set_text(n, TR("No day selected = every day", "Bez wybranego dnia = codziennie"));
    mk_btn(s_ed, TR("Done", "Gotowe"), 140, 46, 0, 135, ed_cb, A_ED_DONE, ACCENT);
    set_vis(s_ed, false);
}

// ---------- pages, dots, swipe ----------
static void dots_update(void)
{
    for (int i = 0; i < PG_N; i++)
        lv_obj_set_style_bg_color(s_dot[i], lv_color_hex(i == s_page ? ORANGE : 0x3a4250), 0);
}

static void show_page(int i)
{
    if (i < 0 || i >= PG_N) return;
    s_page = i;
    for (int k = 0; k < PG_N; k++) set_vis(s_pg[k], k == i);
    dots_update();
    s_last_sec = -1;  // refresh at once
    if (i != PG_CLOCK) bounce_set(false);  // the 30 fps tick is only for the drift animation on the clock page
    if (i == PG_STOP) stop_update();
    if (i == PG_TIMER) timer_update();
    if (i == PG_ALARM) alarms_update();
}

static void gesture_cb(lv_event_t *e)
{
    if (s_saver || s_ed_idx >= 0) return;
    lv_dir_t d = lv_indev_get_gesture_dir(lv_indev_active());
    if (d == LV_DIR_LEFT) show_page(s_page + 1);
    else if (d == LV_DIR_RIGHT) show_page(s_page - 1);
}

static void tick(lv_timer_t *t)
{
    struct tm tm;
    bool ok = timesync_get(&tm);
    bool sec_changed = !ok ? s_last_sec != -2 : tm.tm_sec != s_last_sec;
    switch (s_page) {
    case PG_CLOCK:
        if (sec_changed) clock_update(&tm, ok);
        else face_sweep_tick();
        if (s_bounce) bounce_step();
        break;
    case PG_WORLD:
        if (sec_changed) world_update();
        break;
    case PG_STOP:
        stop_update();
        break;
    case PG_TIMER:
        timer_update();
        break;
    default:
        break;
    }
    if (sec_changed) s_last_sec = ok ? tm.tm_sec : -2;
}

static void clock_create(lv_obj_t *scr)
{
    s_page = PG_CLOCK;
    s_ed_idx = -1;
    s_last_sec = -1;
    lv_obj_add_event_cb(scr, gesture_cb, LV_EVENT_GESTURE, NULL);

    for (int i = 0; i < PG_N; i++) s_pg[i] = mk_page(scr);
    build_clock(s_pg[PG_CLOCK]);
    build_world(s_pg[PG_WORLD]);
    build_stop(s_pg[PG_STOP]);
    build_timer(s_pg[PG_TIMER]);
    build_alarms(s_pg[PG_ALARM]);

    s_dots = lv_obj_create(scr);  // page dots above the bottom exit strip
    lv_obj_set_size(s_dots, 100, 12);
    lv_obj_align(s_dots, LV_ALIGN_TOP_MID, 0, 420);
    lv_obj_set_style_bg_opa(s_dots, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(s_dots, 0, 0);
    lv_obj_set_style_pad_all(s_dots, 0, 0);
    lv_obj_remove_flag(s_dots, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_remove_flag(s_dots, LV_OBJ_FLAG_CLICKABLE);
    for (int i = 0; i < PG_N; i++) {
        s_dot[i] = lv_obj_create(s_dots);
        lv_obj_set_size(s_dot[i], 8, 8);
        lv_obj_set_pos(s_dot[i], 4 + i * 18, 2);
        lv_obj_set_style_radius(s_dot[i], LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_border_width(s_dot[i], 0, 0);
        lv_obj_set_style_bg_opa(s_dot[i], LV_OPA_COVER, 0);
        lv_obj_remove_flag(s_dot[i], LV_OBJ_FLAG_CLICKABLE);
    }
    set_vis(s_dots, !s_saver);
    show_page(PG_CLOCK);
    s_timer = lv_timer_create(tick, IDLE_TICK_MS, NULL);
    tick(NULL);
}

static void clock_on_saver(bool active)
{
    s_saver = active;
    if (!s_timer) return;
    if (active) {
        s_ed_idx = -1;
        set_vis(s_ed, false);
        show_page(PG_CLOCK);
    }
    set_vis(s_dots, !active);
    s_last_sec = -1;
    tick(NULL);
}

static void clock_destroy(void)
{
    s_saver = false;
    if (s_bounce) {
        s_bounce = false;  // the objects go away with the screen: only reset the state
        ESP_LOGI(TAG_CLK, "bounce clock stopped (app closed)");
    }
    if (s_timer) { lv_timer_delete(s_timer); s_timer = NULL; }
    s_ed_idx = -1;
    // the launcher deletes the screen and all objects on it: drop every pointer to them (the stopwatch and the last timer length stay)
    memset(s_pg, 0, sizeof(s_pg));
    memset(s_dot, 0, sizeof(s_dot));
    memset(s_w_name, 0, sizeof(s_w_name));
    memset(s_w_time, 0, sizeof(s_w_time));
    memset(s_w_day, 0, sizeof(s_w_day));
    memset(s_sw_laps, 0, sizeof(s_sw_laps));
    memset(s_al_time, 0, sizeof(s_al_time));
    memset(s_al_days, 0, sizeof(s_al_days));
    memset(s_al_sw, 0, sizeof(s_al_sw));
    memset(s_ed_day, 0, sizeof(s_ed_day));
    s_dots = s_time = s_sec = s_date = s_zone = s_wait = NULL;
    s_face = NULL;
    s_shown.h = -1;  // a re-created face must draw its hands again
    s_sw_time = s_sw_start_lbl = s_sw_lap_lbl = s_tm_time = s_tm_start_lbl = NULL;
    s_ed = s_ed_title = s_ed_time = NULL;
    s_page = 0;
    s_last_sec = -1;
}

static void icon_clock(lv_layer_t *layer, const lv_area_t *area, uint32_t color)
{
    int cx = (area->x1 + area->x2) / 2, cy = (area->y1 + area->y2) / 2;
    lv_draw_arc_dsc_t a;
    lv_draw_arc_dsc_init(&a);
    a.color = lv_color_hex(color);
    a.width = 3;
    a.center.x = cx; a.center.y = cy; a.radius = 22;
    a.start_angle = 0; a.end_angle = 360;
    lv_draw_arc(layer, &a);
    lv_draw_line_dsc_t l;
    lv_draw_line_dsc_init(&l);
    l.color = lv_color_hex(color);
    l.width = 3;
    l.round_start = l.round_end = 1;
    l.p1.x = cx; l.p1.y = cy; l.p2.x = cx; l.p2.y = cy - 14;
    lv_draw_line(layer, &l);
    l.p2.x = cx + 10; l.p2.y = cy + 4;
    lv_draw_line(layer, &l);
}

const app_t APP_CLOCK = {.name = "Clock", .name_pl = "Zegar", .icon = LV_SYMBOL_BELL, .color = 0xff9f43, .create = clock_create, .destroy = clock_destroy,
                         .saver_clock = true, .draw_icon = icon_clock, .on_saver = clock_on_saver};
