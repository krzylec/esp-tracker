// Calendar app helpers: dates in the device zone, text formatting and the state of an event relative to "now".
#include <stdio.h>
#include <string.h>
#include "calendar_internal.h"

#define NOON_HOUR 12            // normalising a date at noon keeps DST changes away from the day boundary
#define NOEND_RUN_S 1800        // an event without an end counts as running for this long
#define LONG_COUNTDOWN_S (6 * 3600)
#define YEAR_MIN 2000
#define YEAR_MAX 2099
#define FNV_PRIME 16777619u

static const char *const k_months[12] = {"January", "February", "March", "April", "May", "June",
                                         "July", "August", "September", "October", "November", "December"};
static const char *const k_wdays[7] = {"Mon", "Tue", "Wed", "Thu", "Fri", "Sat", "Sun"};
static const uint32_t k_src_color[CAL_SRC_COUNT] = {0x4dd0ff, 0xffa030, 0xb070ff};
static const char *const k_src_name[CAL_SRC_COUNT] = {"Google", "Outlook", "Outlook 2"};

// ---------- dates ----------
cal_date_t cal_date_from_tm(const struct tm *t)
{
    return (cal_date_t){.year = (int16_t)(t->tm_year + 1900), .mon = (int8_t)t->tm_mon, .day = (int8_t)t->tm_mday};
}

bool cal_date_eq(cal_date_t a, cal_date_t b)
{
    return a.year == b.year && a.mon == b.mon && a.day == b.day;
}

// Fills `t` with the date shifted by `delta` days (mktime normalises overflowing days and months) at the given hour.
static time_t date_tm(cal_date_t d, int delta, int hour, struct tm *t)
{
    memset(t, 0, sizeof(*t));
    t->tm_year = d.year - 1900;
    t->tm_mon = d.mon;
    t->tm_mday = d.day + delta;
    t->tm_hour = hour;
    t->tm_isdst = -1;
    return mktime(t);
}

int64_t cal_date_start(cal_date_t d)
{
    struct tm t;
    const time_t r = date_tm(d, 0, 0, &t);
    return r == (time_t)-1 ? 0 : (int64_t)r;
}

cal_date_t cal_date_add_days(cal_date_t d, int delta)
{
    struct tm t;
    if (date_tm(d, delta, NOON_HOUR, &t) == (time_t)-1) return d;
    return cal_date_from_tm(&t);
}

cal_date_t cal_date_add_months(cal_date_t d, int delta)
{
    const int m = d.year * 12 + d.mon + delta;
    if (m / 12 < YEAR_MIN || m / 12 > YEAR_MAX) return d;
    return (cal_date_t){.year = (int16_t)(m / 12), .mon = (int8_t)(m % 12), .day = 1};
}

int cal_weekday_mon(cal_date_t d)
{
    struct tm t;
    if (date_tm(d, 0, NOON_HOUR, &t) == (time_t)-1) return 0;
    return (t.tm_wday + 6) % 7;
}

const char *cal_month_name(int mon)
{
    return k_months[(unsigned)mon < 12 ? mon : 0];
}

const char *cal_weekday_short(int wd_mon)
{
    return k_wdays[(unsigned)wd_mon < 7 ? wd_mon : 0];
}

// ---------- formatting ----------
void cal_fmt_time(char *b, size_t n, int64_t t, bool h24)
{
    const time_t ts = (time_t)t;
    struct tm tm;
    localtime_r(&ts, &tm);
    if (h24) { strftime(b, n, "%H:%M", &tm); return; }
    char s[12];
    strftime(s, sizeof(s), "%I:%M %p", &tm);
    snprintf(b, n, "%s", s[0] == '0' ? s + 1 : s);
}

void cal_fmt_date(char *b, size_t n, int64_t t)
{
    const time_t ts = (time_t)t;
    struct tm tm;
    localtime_r(&ts, &tm);
    snprintf(b, n, "%s %d %.3s", cal_weekday_short((tm.tm_wday + 6) % 7), tm.tm_mday, cal_month_name(tm.tm_mon));
}

void cal_fmt_duration(char *b, size_t n, int64_t s)
{
    b[0] = 0;
    if (s <= 0) return;
    if (s >= CALUI_DAY_S && s % CALUI_DAY_S == 0) {
        const int days = (int)(s / CALUI_DAY_S);
        snprintf(b, n, "%d day%s", days, days == 1 ? "" : "s");
        return;
    }
    const int m = (int)((s + 30) / 60);
    if (m < 60) snprintf(b, n, "%d min", m < 1 ? 1 : m);
    else if (m % 60 == 0) snprintf(b, n, "%d h", m / 60);
    else snprintf(b, n, "%d h %d min", m / 60, m % 60);
}

// All-day: "All day" / "3 days" (day counts are rounded because of DST days); timed: the duration, empty without an end.
void cal_fmt_length(const cal_event_view_t *e, char *b, size_t n)
{
    if (!e->all_day) { cal_fmt_duration(b, n, e->end - e->start); return; }
    const int days = (int)((e->end - e->start + CALUI_DAY_S / 2) / CALUI_DAY_S);
    if (days > 1) snprintf(b, n, "%d days", days);
    else snprintf(b, n, "All day");
}

uint32_t cal_src_color(uint8_t src)
{
    return k_src_color[src < CAL_SRC_COUNT ? src : 0];
}

const char *cal_src_name(uint8_t src)
{
    return k_src_name[src < CAL_SRC_COUNT ? src : 0];
}

// ---------- events ----------
bool cal_ev_overlaps(const cal_event_view_t *e, int64_t from, int64_t to)
{
    return e->start < to && (e->end > from || e->start >= from);
}

cal_ev_state_t cal_ev_state(const cal_event_view_t *e, int64_t now)
{
    const int64_t end = e->end > e->start ? e->end : e->start + NOEND_RUN_S;
    if (now < e->start) return CAL_EV_UPCOMING;
    return now < end ? CAL_EV_RUNNING : CAL_EV_FINISHED;
}

bool cal_data_covers(const cal_data_t *d, int64_t from, int64_t to)
{
    return d->cov_to > 0 && from >= d->cov_from && to <= d->cov_to;
}

// "in 25 min (10:30)", "today 18:00", "tomorrow 09:00", "Mon 17 Nov, 09:00".
static void fmt_until(char *b, size_t n, const cal_data_t *d, int64_t start)
{
    char hm[16];
    cal_fmt_time(hm, sizeof(hm), start, d->h24);
    const int64_t delta = start - d->now;
    if (delta < 60) { snprintf(b, n, "starting now (%s)", hm); return; }
    const int m = (int)((delta + 59) / 60);
    if (delta < 3600) { snprintf(b, n, "in %d min (%s)", m, hm); return; }
    if (delta < LONG_COUNTDOWN_S) { snprintf(b, n, "in %d h %d min (%s)", m / 60, m % 60, hm); return; }
    const time_t ts = (time_t)start;
    struct tm t;
    localtime_r(&ts, &t);
    const int64_t days = (cal_date_start(cal_date_from_tm(&t)) - cal_date_start(cal_date_from_tm(&d->now_tm)) + CALUI_DAY_S / 2) / CALUI_DAY_S;
    if (days <= 0) snprintf(b, n, "today %s", hm);
    else if (days == 1) snprintf(b, n, "tomorrow %s", hm);
    else snprintf(b, n, "%s %d %.3s, %s", cal_weekday_short((t.tm_wday + 6) % 7), t.tm_mday, cal_month_name(t.tm_mon), hm);
}

bool cal_next_up(const cal_data_t *d, char *head, size_t hn, char *detail, size_t dn)
{
    const cal_event_view_t *run = NULL, *next = NULL;
    for (int i = 0; i < d->n && !next; i++) {   // sorted by start: the first upcoming one ends the scan
        const cal_event_view_t *e = &d->ev[i];
        if (e->all_day) continue;
        const cal_ev_state_t st = cal_ev_state(e, d->now);
        if (st == CAL_EV_RUNNING) run = e;      // the latest one that started wins
        else if (st == CAL_EV_UPCOMING) next = e;
    }
    char hm[16], left[24];
    if (run) {
        snprintf(head, hn, "Now: %s", run->title);
        if (run->end > run->start) {
            cal_fmt_time(hm, sizeof(hm), run->end, d->h24);
            cal_fmt_duration(left, sizeof(left), run->end - d->now);
            snprintf(detail, dn, "until %s, %s left", hm, left);
        } else {
            cal_fmt_time(hm, sizeof(hm), run->start, d->h24);
            snprintf(detail, dn, "started %s", hm);
        }
        return true;
    }
    if (next) {
        snprintf(head, hn, "Next: %s", next->title);
        fmt_until(detail, dn, d, next->start);
        return false;
    }
    snprintf(head, hn, "Free");
    snprintf(detail, dn, "No upcoming events");
    return false;
}

// ---------- LVGL and hashing ----------
lv_obj_t *cal_plain_obj(lv_obj_t *parent, int w, int h)
{
    lv_obj_t *o = lv_obj_create(parent);
    lv_obj_set_size(o, w, h);
    lv_obj_set_style_bg_opa(o, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(o, 0, 0);
    lv_obj_set_style_radius(o, 0, 0);
    lv_obj_set_style_pad_all(o, 0, 0);
    lv_obj_remove_flag(o, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    return o;
}

lv_obj_t *cal_label(lv_obj_t *parent, const lv_font_t *font, uint32_t color, int w)
{
    lv_obj_t *l = lv_label_create(parent);
    lv_obj_set_style_text_font(l, font, 0);
    lv_obj_set_style_text_color(l, lv_color_hex(color), 0);
    if (w > 0) lv_obj_set_width(l, w);
    return l;
}

void cal_set_text(lv_obj_t *l, const char *t)
{
    if (strcmp(lv_label_get_text(l), t)) lv_label_set_text(l, t);
}

void cal_set_label(lv_obj_t *l, const char *t, uint32_t color)
{
    cal_set_text(l, t);
    const lv_color_t c = lv_color_hex(color);
    if (!lv_color_eq(lv_obj_get_style_text_color(l, LV_PART_MAIN), c)) lv_obj_set_style_text_color(l, c, 0);
}

uint32_t cal_hash(uint32_t h, const void *data, size_t n)
{
    const uint8_t *p = data;
    for (size_t i = 0; i < n; i++) h = (h ^ p[i]) * FNV_PRIME;
    return h;
}
