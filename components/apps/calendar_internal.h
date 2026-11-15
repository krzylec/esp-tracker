#pragma once
// Internal interfaces of the Calendar app: calendar_app.c (state, header, footer, timer), calendar_month.c (month grid),
// calendar_day.c (agenda of one day), calendar_detail.c (event sheet) and calendar_util.c (dates, formatting, event state).
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <time.h>
#include "calfeed.h"
#include "lvgl.h"

#define CALUI_DAY_S 86400
#define CALUI_TEXT 64          // longest composed line (title + prefix)

/** A calendar date in the device zone; mon is 0..11, day 1..31. */
typedef struct {
    int16_t year;
    int8_t mon;
    int8_t day;
} cal_date_t;

/** What the views draw: one snapshot of the feed cache, taken by calendar_app.c at every refresh. */
typedef struct {
    cal_event_view_t *ev;      // PSRAM, CAL_CACHE_EVENTS entries, sorted by start, ASCII
    int n;
    int64_t now;
    struct tm now_tm;          // local
    bool h24;
    int64_t cov_from, cov_to;  // the cache answers for [cov_from, cov_to); cov_to == 0: nothing synced
} cal_data_t;

typedef enum { CAL_EV_UPCOMING, CAL_EV_RUNNING, CAL_EV_FINISHED } cal_ev_state_t;

// ---------- calendar_util.c ----------
cal_date_t cal_date_from_tm(const struct tm *t);
bool cal_date_eq(cal_date_t a, cal_date_t b);
int64_t cal_date_start(cal_date_t d);                       // local midnight as unix seconds
cal_date_t cal_date_add_days(cal_date_t d, int delta);
cal_date_t cal_date_add_months(cal_date_t d, int delta);    // result is the 1st of the month; unchanged outside 2000..2099
int cal_weekday_mon(cal_date_t d);                          // 0 = Monday
const char *cal_month_name(int mon);
const char *cal_weekday_short(int wd_mon);                  // "Mon".."Sun"
void cal_fmt_time(char *b, size_t n, int64_t t, bool h24);
void cal_fmt_date(char *b, size_t n, int64_t t);            // "Fri 14 Nov"
void cal_fmt_duration(char *b, size_t n, int64_t seconds);
void cal_fmt_length(const cal_event_view_t *e, char *b, size_t n);   // "45 min", "All day", "3 days"
uint32_t cal_src_color(uint8_t src);
const char *cal_src_name(uint8_t src);
bool cal_ev_overlaps(const cal_event_view_t *e, int64_t from, int64_t to);
cal_ev_state_t cal_ev_state(const cal_event_view_t *e, int64_t now);
bool cal_data_covers(const cal_data_t *d, int64_t from, int64_t to);
/** "Now: ..." / "Next: ..." line and its detail line; true when an event is running. Both texts are always set. */
bool cal_next_up(const cal_data_t *d, char *head, size_t hn, char *detail, size_t dn);
/** Transparent, borderless, non-scrolling and non-clickable box: the base of every container of the app. */
lv_obj_t *cal_plain_obj(lv_obj_t *parent, int w, int h);
/** Label in `font` and `color`; `w` <= 0 keeps the width automatic. */
lv_obj_t *cal_label(lv_obj_t *parent, const lv_font_t *font, uint32_t color, int w);
void cal_set_text(lv_obj_t *l, const char *t);
/** Text and colour of a label; nothing is redrawn when both are already set. */
void cal_set_label(lv_obj_t *l, const char *t, uint32_t color);
uint32_t cal_hash(uint32_t h, const void *data, size_t n);
#define CAL_HASH_SEED 2166136261u

// ---------- calendar_app.c ----------
/** True shortly after a swipe: the release that ends a swipe must not count as a tap. */
bool cal_swipe_recent(void);

// ---------- calendar_month.c ----------
typedef void (*cal_day_cb_t)(cal_date_t day);
/** Builds the weekday header and the fixed set of day cells (hidden until shown). False when out of memory. */
bool cal_month_create(lv_obj_t *parent, cal_day_cb_t on_day);
/** Fills the cells for the month of `month` (day is ignored); only touches what changed. */
void cal_month_show(cal_date_t month, const cal_data_t *d);
void cal_month_set_hidden(bool hidden);
void cal_month_destroy(void);

// ---------- calendar_day.c ----------
typedef void (*cal_event_cb_t)(const cal_event_view_t *e);
bool cal_day_create(lv_obj_t *parent, cal_event_cb_t on_event);
/** Lists the events of `day`; `empty_text` is shown when there are none; `reset_scroll` jumps to the "now" line (today) or the top. */
void cal_day_show(cal_date_t day, const cal_data_t *d, const char *empty_text, bool reset_scroll);
void cal_day_set_hidden(bool hidden);
void cal_day_destroy(void);

// ---------- calendar_detail.c ----------
/** Builds the (hidden) full-screen sheet; create it last so it is on top. */
void cal_detail_create(lv_obj_t *parent);
void cal_detail_show(const cal_event_view_t *e, const cal_data_t *d);
void cal_detail_hide(void);
bool cal_detail_visible(void);
void cal_detail_destroy(void);
