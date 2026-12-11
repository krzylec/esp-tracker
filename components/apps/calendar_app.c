// Calendar: month grid and day agenda from components/calfeed (iCal sync), a live "next up" line and a manual sync.
// This file owns the state (shown month / day), the header, the footer and the refresh timer; the views are in
// calendar_month.c, calendar_day.c and calendar_detail.c, shared helpers in calendar_util.c.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "apps_internal.h"
#include "calendar_internal.h"
#include "esp_heap_caps.h"
#include "settings.h"
#include "timesync.h"
#include "ui_geom.h"
#include "ui_theme.h"

#define REFRESH_MS 10000
#define PENDING_REFRESH_MS 2000     // faster while a manual sync is running
#define SYNC_WAIT_MS 20000          // "Syncing..." never stays longer than this
#define SWIPE_CLICK_GUARD_MS 400

#define TITLE_BTN_SIZE 36
#define TITLE_BTN_Y 34              // keeps the button corners inside the glass
#define TITLE_BTN_OFS 96            // distance of a button centre from the centre line
#define TITLE_W 150
#define TITLE_TOUCH_PAD 10
#define NEXT_Y 326
#define NEXT_SUB_Y 352
#define SYNC_Y 372
#define FOOTER_Y 394                // the launcher's exit strip is the bottom 24 px: no button below this
#define FOOTER_H TITLE_BTN_SIZE
#define BTN_W 80  // fits the Polish captions ("MIESIĄC", "POBIERZ")
#define BTN_GAP 6
#define FOOTER_W (3 * BTN_W + 2 * BTN_GAP)
#define LINE_MARGIN 12              // distance from the glass edge for the footer lines
#define NEXT_LINE_H 23              // line height of UI_FONT_M
#define SMALL_LINE_H 17
#define FEED_HEAD 48
#define FEED_HINT 72
#define STEP_NEXT 1
#define STEP_PREV (-1)

typedef enum { CAL_VIEW_MONTH, CAL_VIEW_DAY } cal_view_t;

typedef struct {
    bool problem;                   // the feed cannot deliver events: off, no URL, never synced
    char head[FEED_HEAD];
    char hint[FEED_HINT];
} feed_note_t;

static lv_timer_t *s_timer;
static lv_obj_t *s_title, *s_next_main, *s_next_sub, *s_sync, *s_btn_month;
static cal_data_t s_data;
static cal_view_t s_view;
static cal_date_t s_month, s_day;    // month.day is always 1
static bool s_date_valid;            // set once the clock is known; the views stay hidden before
static bool s_day_reset;             // jump to "now" / the top at the next day render
static bool s_sync_pending;
static int64_t s_sync_prev;          // last_sync before the manual sync, to see when a new one arrived
static uint32_t s_sync_t0;
static uint32_t s_swipe_tick;
static bool s_swipe_seen;
static uint32_t s_sig;      // refresh_signature() of the last drawn state
static bool s_sig_valid;
static char s_empty[FEED_HEAD + FEED_HINT + 4];   // text of an empty day when the feed is the reason (head + ". " + hint)

bool cal_swipe_recent(void)
{
    return s_swipe_seen && lv_tick_elaps(s_swipe_tick) < SWIPE_CLICK_GUARD_MS;
}

// ---------- data ----------
// Takes one snapshot of the feed cache. False while the clock is not set.
static bool load_data(void)
{
    ui_cfg_t u;
    uicfg_get(&u);
    s_data.h24 = u.clock_24h;
    s_data.n = 0;
    s_data.cov_from = s_data.cov_to = 0;
    if (!timesync_get(&s_data.now_tm)) return false;
    s_data.now = time(NULL);
    if (calfeed_coverage(&s_data.cov_from, &s_data.cov_to))
        s_data.n = calfeed_events_range(s_data.cov_from, s_data.cov_to, s_data.ev, CAL_CACHE_EVENTS);
    else
        s_data.cov_from = s_data.cov_to = 0;
    return true;
}

// Why there are no events to show: sync off, no URL, never synced.
static void feed_check(const calfeed_status_t *st, feed_note_t *n)
{
    cal_cfg_t cfg;
    calfeed_get(&cfg);
    n->problem = true;
    n->hint[0] = 0;
    if (!st->enabled) {
        strlcpy(n->head, TR("Sync is off", "Synchronizacja wyłączona"), sizeof(n->head));
        strlcpy(n->hint, TR("Turn it on in Settings > Calendar", "Włącz w Ustawienia > Kalendarz"), sizeof(n->hint));
    } else if (!cfg.url[0][0] && !cfg.url[1][0]) {
        strlcpy(n->head, TR("No calendar link", "Brak linku do kalendarza"), sizeof(n->head));
        strlcpy(n->hint, TR("Add the iCal URL in Settings > Calendar", "Dodaj adres iCal w Ustawienia > Kalendarz"), sizeof(n->hint));
    } else if (!st->last_sync && st->last_error[0]) {
        strlcpy(n->head, TR("Sync failed", "Błąd synchronizacji"), sizeof(n->head));
        strlcpy(n->hint, st->last_error, sizeof(n->hint));
    } else if (!st->last_sync) {
        strlcpy(n->head, TR("Waiting for the first sync...", "Czekam na pierwszą synchronizację..."), sizeof(n->head));
    } else {
        n->problem = false;
    }
}

// ---------- header and footer ----------
static void set_title(void)
{
    char t[CALUI_TEXT], u[CALUI_TEXT];
    if (s_view == CAL_VIEW_MONTH) snprintf(t, sizeof(t), "%s %d", i18n_month(s_month.mon, true), s_month.year);
    else cal_fmt_date(t, sizeof(t), cal_date_start(s_day));
    ui_theme_upper(t, u, sizeof(u));
    cal_set_text(s_title, u);
}

static void update_sync_line(const calfeed_status_t *st)
{
    char b[CALUI_TEXT] = "";
    uint32_t col = UI_COL_MUTED;
    if (s_sync_pending) {
        strlcpy(b, TR("Syncing...", "Synchronizuję..."), sizeof(b));
    } else if (st->last_sync) {
        char hm[16];
        cal_fmt_time(hm, sizeof(hm), st->last_sync, s_data.h24);
        if (st->last_error[0]) {   // the cache is older than the last attempt
            snprintf(b, sizeof(b), TR("Synced %.8s, %.22s", "Pobrano %.8s, %.22s"), hm, st->last_error);  // precisions keep the line inside CALUI_TEXT
            col = UI_COL_AMBER;
        } else {
            snprintf(b, sizeof(b), TR("Synced %s", "Pobrano %s"), hm);
        }
    } else if (st->enabled) {
        strlcpy(b, TR("Not synced yet", "Jeszcze bez synchronizacji"), sizeof(b));
    }
    cal_set_label(s_sync, b, col);
}

static void update_footer(const calfeed_status_t *st, bool time_ok, const feed_note_t *note)
{
    char head[CALUI_TEXT], detail[CALUI_TEXT] = "";
    uint32_t col = UI_COL_AMBER;
    if (!time_ok) {
        strlcpy(head, TR("Waiting for the time...", "Czekam na ustawienie czasu..."), sizeof(head));
        col = UI_COL_MUTED;
    } else if (note->problem) {
        strlcpy(head, note->head, sizeof(head));
        strlcpy(detail, note->hint, sizeof(detail));
    } else {
        col = cal_next_up(&s_data, head, sizeof(head), detail, sizeof(detail)) ? UI_COL_PHOSPHOR : UI_COL_TEXT;
    }
    cal_set_label(s_next_main, head, col);
    cal_set_label(s_next_sub, detail, UI_COL_MUTED);
    update_sync_line(st);
}

// ---------- views ----------
static const char *empty_text(void)
{
    if (s_empty[0]) return s_empty;
    const bool covered = cal_data_covers(&s_data, cal_date_start(s_day), cal_date_start(cal_date_add_days(s_day, 1)));
    return covered ? TR("No events", "Brak wydarzeń") : TR("This day is outside the synced range", "Ten dzień jest poza zakresem synchronizacji");
}

static void redraw(void)
{
    set_title();
    if (!s_date_valid) return;
    if (s_view == CAL_VIEW_MONTH) {
        cal_month_show(s_month, &s_data);
    } else {
        cal_day_show(s_day, &s_data, empty_text(), s_day_reset);
        s_day_reset = false;
    }
}

static void apply_view(void)
{
    const bool month = s_view == CAL_VIEW_MONTH;
    cal_month_set_hidden(!month);
    cal_day_set_hidden(month);
    if (month) lv_obj_add_flag(s_btn_month, LV_OBJ_FLAG_HIDDEN);
    else lv_obj_remove_flag(s_btn_month, LV_OBJ_FLAG_HIDDEN);
    redraw();
}

static void sync_pending_check(const calfeed_status_t *st)
{
    if (!s_sync_pending) return;
    if (st->last_sync != s_sync_prev || lv_tick_elaps(s_sync_t0) > SYNC_WAIT_MS) {
        s_sync_pending = false;
        lv_timer_set_period(s_timer, REFRESH_MS);
    }
}

// Everything the views are drawn from; unchanged since the last refresh = no need to copy the cache and rebuild (the rebuild
// costs ~43 mktime calls on the LVGL thread). The minute is part of it: "now" markers and the next-event line move with it.
static uint32_t refresh_signature(const calfeed_status_t *st, bool time_ok)
{
    ui_cfg_t u;
    uicfg_get(&u);
    uint32_t sig = calfeed_cache_gen();
    sig = sig * 31 + (uint32_t)(time(NULL) / 60);
    sig = sig * 31 + (uint32_t)st->last_sync;
    sig = sig * 31 + (uint32_t)(st->sources_ok * 7 + st->sources_err);
    sig = sig * 31 + (uint32_t)(u.clock_24h ? 2 : 1) + (time_ok ? 4 : 0);
    return sig;
}

static void refresh(void)
{
    calfeed_status_t st;
    feed_note_t note;
    calfeed_status(&st);
    feed_check(&st, &note);
    struct tm probe;
    const bool clock_ok = timesync_get(&probe);
    const uint32_t sig = refresh_signature(&st, clock_ok);
    const bool unchanged = s_sig_valid && s_date_valid && sig == s_sig;
    const bool time_ok = unchanged ? clock_ok : load_data();
    sync_pending_check(&st);
    if (!note.problem) s_empty[0] = 0;
    else if (note.hint[0]) snprintf(s_empty, sizeof(s_empty), "%s. %s", note.head, note.hint);
    else strlcpy(s_empty, note.head, sizeof(s_empty));
    update_footer(&st, time_ok, &note);
    if (!time_ok) return;
    if (unchanged) return;   // the views already show this state
    s_sig = sig;
    s_sig_valid = true;
    if (!s_date_valid) {   // first render once the clock is known: open on the current month
        const cal_date_t today = cal_date_from_tm(&s_data.now_tm);
        s_month = (cal_date_t){.year = today.year, .mon = today.mon, .day = 1};
        s_day = today;
        s_date_valid = true;
        apply_view();
        return;
    }
    redraw();
}

static void timer_cb(lv_timer_t *t)
{
    (void)t;
    refresh();
}

// ---------- navigation ----------
static void step(int dir)
{
    if (!s_date_valid) return;
    if (s_view == CAL_VIEW_MONTH) {
        s_month = cal_date_add_months(s_month, dir);
    } else {
        s_day = cal_date_add_days(s_day, dir);
        s_day_reset = true;
    }
    redraw();
}

// Month view: current month, and the day agenda when already there. Day view: today, scrolled to "now".
static void go_today(void)
{
    if (!s_date_valid) return;
    const cal_date_t today = cal_date_from_tm(&s_data.now_tm);
    const bool this_month = s_month.year == today.year && s_month.mon == today.mon;
    s_month = (cal_date_t){.year = today.year, .mon = today.mon, .day = 1};
    s_day = today;
    s_day_reset = true;
    if (s_view == CAL_VIEW_MONTH && this_month) {
        s_view = CAL_VIEW_DAY;
        apply_view();
    } else {
        redraw();
    }
}

static void on_day(cal_date_t day)
{
    s_day = day;
    s_day_reset = true;
    s_view = CAL_VIEW_DAY;
    apply_view();
}

static void on_event(const cal_event_view_t *e)
{
    cal_detail_show(e, &s_data);
}

static void nav_cb(lv_event_t *e)
{
    step((int)(intptr_t)lv_event_get_user_data(e));
}

static void today_cb(lv_event_t *e)
{
    (void)e;
    go_today();
}

static void month_cb(lv_event_t *e)
{
    (void)e;
    s_month = (cal_date_t){.year = s_day.year, .mon = s_day.mon, .day = 1};
    s_view = CAL_VIEW_MONTH;
    apply_view();
}

static void sync_cb(lv_event_t *e)
{
    (void)e;
    calfeed_status_t st;
    calfeed_status(&st);
    if (st.enabled && !s_sync_pending) {
        s_sync_pending = true;
        s_sync_prev = st.last_sync;
        s_sync_t0 = lv_tick_get();
        calfeed_sync_now();
        lv_timer_set_period(s_timer, PENDING_REFRESH_MS);
    }
    refresh();   // shows "Syncing..." (or the reason there is nothing to sync) at once
}

static void gesture_cb(lv_event_t *e)
{
    (void)e;
    if (cal_detail_visible()) return;
    const lv_dir_t dir = lv_indev_get_gesture_dir(lv_indev_active());
    if (dir != LV_DIR_LEFT && dir != LV_DIR_RIGHT) return;
    s_swipe_seen = true;
    s_swipe_tick = lv_tick_get();
    step(dir == LV_DIR_LEFT ? STEP_NEXT : STEP_PREV);
}

// ---------- build ----------
static lv_obj_t *make_button(lv_obj_t *parent, const char *caption, int w, lv_event_cb_t cb, intptr_t arg)
{
    lv_obj_t *b = lv_button_create(parent);
    lv_obj_set_size(b, w, TITLE_BTN_SIZE);
    ui_theme_button(b, caption, false);
    lv_obj_add_event_cb(b, cb, LV_EVENT_CLICKED, (void *)arg);
    return b;
}

static void build_header(lv_obj_t *scr)
{
    lv_obj_t *prev = make_button(scr, LV_SYMBOL_LEFT, TITLE_BTN_SIZE, nav_cb, STEP_PREV);
    lv_obj_align(prev, LV_ALIGN_TOP_MID, -TITLE_BTN_OFS, TITLE_BTN_Y);
    lv_obj_t *next = make_button(scr, LV_SYMBOL_RIGHT, TITLE_BTN_SIZE, nav_cb, STEP_NEXT);
    lv_obj_align(next, LV_ALIGN_TOP_MID, TITLE_BTN_OFS, TITLE_BTN_Y);

    s_title = lv_label_create(scr);
    ui_theme_heading(s_title, "", UI_FONT_M);
    lv_label_set_long_mode(s_title, LV_LABEL_LONG_DOT);
    lv_obj_set_width(s_title, TITLE_W);
    lv_obj_set_style_text_align(s_title, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(s_title, LV_ALIGN_TOP_MID, 0, TITLE_BTN_Y + (TITLE_BTN_SIZE - NEXT_LINE_H) / 2);
    lv_obj_add_flag(s_title, LV_OBJ_FLAG_CLICKABLE);   // tapping the title is the Today shortcut
    lv_obj_set_ext_click_area(s_title, TITLE_TOUCH_PAD);
    lv_obj_add_event_cb(s_title, today_cb, LV_EVENT_CLICKED, NULL);
}

static lv_obj_t *footer_line(lv_obj_t *scr, const lv_font_t *font, uint32_t col, int y, int h)
{
    lv_obj_t *l = cal_label(scr, font, col, ui_chord_w(y + h, LINE_MARGIN));
    lv_obj_set_height(l, h);
    lv_label_set_long_mode(l, LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_text(l, "");
    lv_obj_align(l, LV_ALIGN_TOP_MID, 0, y);
    return l;
}

static void build_footer(lv_obj_t *scr)
{
    s_next_main = footer_line(scr, UI_FONT_M, UI_COL_TEXT, NEXT_Y, NEXT_LINE_H);
    s_next_sub = footer_line(scr, UI_FONT_S, UI_COL_MUTED, NEXT_SUB_Y, SMALL_LINE_H);
    s_sync = footer_line(scr, UI_FONT_S, UI_COL_MUTED, SYNC_Y, SMALL_LINE_H);

    lv_obj_t *row = cal_plain_obj(scr, FOOTER_W, FOOTER_H);
    lv_obj_align(row, LV_ALIGN_TOP_MID, 0, FOOTER_Y);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(row, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(row, BTN_GAP, 0);
    s_btn_month = make_button(row, TR("Month", "Miesiąc"), BTN_W, month_cb, 0);
    make_button(row, TR("Today", "Dziś"), BTN_W, today_cb, 0);
    make_button(row, TR("Sync", "Pobierz"), BTN_W, sync_cb, 0);
    lv_obj_add_flag(s_btn_month, LV_OBJ_FLAG_HIDDEN);   // the month view is the first one
}

static void calendar_create(lv_obj_t *scr)
{
    s_view = CAL_VIEW_MONTH;
    s_date_valid = s_day_reset = s_sync_pending = s_swipe_seen = s_sig_valid = false;
    s_empty[0] = 0;
    build_header(scr);
    s_data.ev = heap_caps_calloc(CAL_CACHE_EVENTS, sizeof(*s_data.ev), MALLOC_CAP_SPIRAM);
    if (!s_data.ev || !cal_month_create(scr, on_day) || !cal_day_create(scr, on_event)) {
        lv_obj_t *l = cal_label(scr, UI_FONT_S, UI_COL_AMBER, 0);
        lv_label_set_text(l, TR("Out of memory", "Brak pamięci"));
        lv_obj_center(l);
        return;   // no timer: nothing to refresh
    }
    build_footer(scr);
    cal_detail_create(scr);   // last: it covers everything while open
    lv_obj_add_event_cb(scr, gesture_cb, LV_EVENT_GESTURE, NULL);
    s_timer = lv_timer_create(timer_cb, REFRESH_MS, NULL);
    refresh();
}

static void calendar_destroy(void)
{
    if (s_timer) { lv_timer_delete(s_timer); s_timer = NULL; }
    cal_detail_destroy();
    cal_day_destroy();
    cal_month_destroy();
    free(s_data.ev);   // heap_caps_calloc memory is released by free()
    memset(&s_data, 0, sizeof(s_data));
    s_title = s_next_main = s_next_sub = s_sync = s_btn_month = NULL;
}

const app_t APP_CALENDAR = {.name = "Calendar", .name_pl = "Kalendarz", .icon = LV_SYMBOL_LIST, .color = 0x3b82f6, .create = calendar_create, .destroy = calendar_destroy};
