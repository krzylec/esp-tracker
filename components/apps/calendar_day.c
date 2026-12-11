// Calendar app: the agenda of one day. All-day entries first, then the timed events with a "now" line on today; finished
// events are dimmed. The list is rebuilt only when what it shows changes; a tap on a row opens the event sheet.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "calendar_internal.h"
#include "esp_heap_caps.h"
#include "ui_theme.h"

#define LIST_W 320
#define LIST_X ((466 - LIST_W) / 2)
#define LIST_Y 76                // the chord of the glass is 344 px wide here
#define LIST_H 246
#define LIST_PAD_BOTTOM 8
#define ROW_H 40
#define ROW_GAP 4
#define MARK_H 20
#define MARK_LABEL_W 96
#define TIME_W 66
#define BAR_X (TIME_W + 4)
#define BAR_W 3
#define TEXT_X (TIME_W + 14)
#define LINE1_Y 3
#define LINE2_Y 21
#define ROWS_MAX 24
#define INFO_W 260
#define INFO_Y (LIST_Y + 80)
#define LINES_ABOVE_NOW 2        // rows kept above the "now" line when the list jumps to it

static struct {
    lv_obj_t *list, *info, *marker;
    cal_event_view_t *rows;      // PSRAM copies behind the tap handlers (the shared snapshot is refreshed meanwhile)
    int nrows;
    cal_event_cb_t on_event;
    uint32_t sig;
    bool sig_valid;
} s;

static void row_click_cb(lv_event_t *e)
{
    const int i = (int)(intptr_t)lv_event_get_user_data(e);
    if (cal_swipe_recent() || i < 0 || i >= s.nrows || !s.on_event) return;
    s.on_event(&s.rows[i]);
}

bool cal_day_create(lv_obj_t *parent, cal_event_cb_t on_event)
{
    s.rows = heap_caps_calloc(ROWS_MAX, sizeof(*s.rows), MALLOC_CAP_SPIRAM);
    if (!s.rows) return false;
    s.on_event = on_event;
    s.sig_valid = false;
    s.list = lv_obj_create(parent);
    lv_obj_set_size(s.list, LIST_W, LIST_H);
    lv_obj_set_pos(s.list, LIST_X, LIST_Y);
    lv_obj_set_style_bg_opa(s.list, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(s.list, 0, 0);
    lv_obj_set_style_radius(s.list, 0, 0);
    lv_obj_set_style_pad_all(s.list, 0, 0);
    lv_obj_set_style_pad_bottom(s.list, LIST_PAD_BOTTOM, 0);
    lv_obj_set_style_pad_row(s.list, ROW_GAP, 0);
    lv_obj_set_scrollbar_mode(s.list, LV_SCROLLBAR_MODE_OFF);
    lv_obj_set_scroll_dir(s.list, LV_DIR_VER);
    lv_obj_set_flex_flow(s.list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(s.list, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
    lv_obj_add_flag(s.list, LV_OBJ_FLAG_HIDDEN);

    s.info = cal_label(parent, UI_FONT_S, UI_COL_MUTED, INFO_W);
    lv_obj_set_style_text_align(s.info, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_long_mode(s.info, LV_LABEL_LONG_WRAP);
    lv_label_set_text(s.info, "");
    lv_obj_align(s.info, LV_ALIGN_TOP_MID, 0, INFO_Y);
    lv_obj_add_flag(s.info, LV_OBJ_FLAG_HIDDEN);
    return true;
}

// ---------- which events ----------
// Indices of the events that overlap [from, to): all-day entries first, then timed ones. `total` counts all of them.
static int pick_events(const cal_data_t *d, int64_t from, int64_t to, int *idx, int max, int *total)
{
    int n = 0, tot = 0;
    for (int pass = 0; pass < 2; pass++) {
        for (int k = 0; k < d->n; k++) {
            const cal_event_view_t *e = &d->ev[k];
            if (e->start >= to) break;   // sorted by start
            if (e->all_day == (pass == 1) || !cal_ev_overlaps(e, from, to)) continue;
            tot++;
            if (n < max) idx[n++] = k;
        }
    }
    *total = tot;
    return n;
}

// Row before which the "now" line goes (n = after the last one); -1 when the day has no timed event.
static int marker_pos(const cal_data_t *d, const int *idx, int n)
{
    int pos = -1;
    for (int i = 0; i < n; i++) {
        const cal_event_view_t *e = &d->ev[idx[i]];
        if (e->all_day) continue;
        if (e->start > d->now) return i;
        pos = n;
    }
    return pos;
}

static uint32_t day_sig(const cal_data_t *d, cal_date_t day, const int *idx, int n, int total, int mark, const char *empty)
{
    uint32_t h = cal_hash(CAL_HASH_SEED, &day, sizeof(day));
    h = cal_hash(h, &d->h24, sizeof(d->h24));
    h = cal_hash(h, &total, sizeof(total));
    h = cal_hash(h, &mark, sizeof(mark));
    if (mark >= 0) {   // the "now" line shows the time
        const int64_t minute = d->now / 60;
        h = cal_hash(h, &minute, sizeof(minute));
    }
    for (int i = 0; i < n; i++) {
        const cal_event_view_t *e = &d->ev[idx[i]];
        const int st = (int)cal_ev_state(e, d->now);
        h = cal_hash(h, &e->start, sizeof(e->start));
        h = cal_hash(h, &e->end, sizeof(e->end));
        h = cal_hash(h, &e->src, sizeof(e->src));
        h = cal_hash(h, &e->all_day, sizeof(e->all_day));
        h = cal_hash(h, &st, sizeof(st));
        h = cal_hash(h, e->title, strlen(e->title));
        h = cal_hash(h, e->location, strlen(e->location));
    }
    return n == 0 ? cal_hash(h, empty, strlen(empty)) : h;
}

// ---------- widgets ----------
static void put_label(lv_obj_t *row, int x, int y, int w, uint32_t col, const char *text)
{
    lv_obj_t *l = cal_label(row, UI_FONT_S, col, w);
    lv_obj_set_height(l, lv_font_get_line_height(UI_FONT_S));
    lv_label_set_long_mode(l, LV_LABEL_LONG_DOT);
    lv_label_set_text(l, text);
    lv_obj_set_pos(l, x, y);
}

static void add_row(const cal_event_view_t *e, int idx, cal_ev_state_t st, bool h24)
{
    const bool finished = st == CAL_EV_FINISHED;
    const uint32_t main_col = finished ? UI_COL_DIM : st == CAL_EV_RUNNING ? UI_COL_PHOSPHOR : UI_COL_TEXT;
    const uint32_t sub_col = finished ? UI_COL_DIM : UI_COL_MUTED;
    char t1[24] = "", t2[16] = "", sub[CALUI_TEXT] = "";
    if (e->all_day) strlcpy(t1, TR("All day", "Cały dzień"), sizeof(t1));
    else {
        cal_fmt_time(t1, sizeof(t1), e->start, h24);
        if (e->end > e->start) cal_fmt_time(t2, sizeof(t2), e->end, h24);
    }
    if (e->location[0]) strlcpy(sub, e->location, sizeof(sub));
    else if (!e->all_day) cal_fmt_length(e, sub, sizeof(sub));
    else if (e->end - e->start > CALUI_DAY_S + CALUI_DAY_S / 2) cal_fmt_length(e, sub, sizeof(sub));   // several days; the first line says "All day"

    lv_obj_t *row = cal_plain_obj(s.list, LIST_W, ROW_H);
    lv_obj_add_flag(row, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_style_bg_color(row, lv_color_hex(UI_COL_BORDER), LV_STATE_PRESSED);
    lv_obj_set_style_bg_opa(row, LV_OPA_COVER, LV_STATE_PRESSED);
    lv_obj_add_event_cb(row, row_click_cb, LV_EVENT_CLICKED, (void *)(intptr_t)idx);
    put_label(row, 0, LINE1_Y, TIME_W, main_col, t1);
    put_label(row, 0, LINE2_Y, TIME_W, sub_col, t2);
    lv_obj_t *bar = cal_plain_obj(row, BAR_W, ROW_H - 2 * LINE1_Y);
    lv_obj_set_pos(bar, BAR_X, LINE1_Y);
    lv_obj_set_style_bg_color(bar, lv_color_hex(cal_src_color(e->src)), 0);
    lv_obj_set_style_bg_opa(bar, finished ? LV_OPA_40 : LV_OPA_COVER, 0);
    put_label(row, TEXT_X, LINE1_Y, LIST_W - TEXT_X, main_col, e->title);
    put_label(row, TEXT_X, LINE2_Y, LIST_W - TEXT_X, sub_col, sub);
}

static lv_obj_t *add_marker(const cal_data_t *d)
{
    char hm[16], t[24];
    cal_fmt_time(hm, sizeof(hm), d->now, d->h24);
    snprintf(t, sizeof(t), TR("NOW %s", "TERAZ %s"), hm);
    lv_obj_t *row = cal_plain_obj(s.list, LIST_W, MARK_H);
    put_label(row, 0, 1, MARK_LABEL_W, UI_COL_PHOSPHOR, t);
    lv_obj_t *line = cal_plain_obj(row, LIST_W - MARK_LABEL_W - 8, 2);
    lv_obj_set_pos(line, MARK_LABEL_W + 8, MARK_H / 2 - 1);
    lv_obj_set_style_bg_color(line, lv_color_hex(UI_COL_PHOSPHOR), 0);
    lv_obj_set_style_bg_opa(line, LV_OPA_COVER, 0);
    return row;
}

static void rebuild(const cal_data_t *d, const int *idx, int n, int total, int mark)
{
    lv_obj_clean(s.list);
    s.marker = NULL;
    s.nrows = n;
    for (int i = 0; i < n; i++) {
        if (i == mark) s.marker = add_marker(d);
        s.rows[i] = d->ev[idx[i]];
        add_row(&s.rows[i], i, cal_ev_state(&s.rows[i], d->now), d->h24);
    }
    if (mark == n) s.marker = add_marker(d);
    if (total > n) {
        char more[24];
        snprintf(more, sizeof(more), TR("+%d more", "+%d więcej"), total - n);
        put_label(s.list, 0, 0, LIST_W, UI_COL_MUTED, more);
    }
}

// Scrolls to `y`, kept inside the content (lv_obj_scroll_to_y does not clamp).
static void scroll_clamped(int32_t y)
{
    lv_obj_scroll_to_y(s.list, 0, LV_ANIM_OFF);
    lv_obj_update_layout(s.list);
    const int32_t max_y = lv_obj_get_scroll_bottom(s.list);
    if (y > max_y) y = max_y;
    lv_obj_scroll_to_y(s.list, y < 0 ? 0 : y, LV_ANIM_OFF);
}

static void scroll_home(void)
{
    lv_obj_update_layout(s.list);   // the marker's position is only known after the layout pass
    scroll_clamped(s.marker ? lv_obj_get_y(s.marker) - LINES_ABOVE_NOW * (ROW_H + ROW_GAP) : 0);
}

void cal_day_show(cal_date_t day, const cal_data_t *d, const char *empty_text, bool reset_scroll)
{
    if (!s.list) return;
    if (!empty_text) empty_text = "";
    int idx[ROWS_MAX], total;
    const int n = pick_events(d, cal_date_start(day), cal_date_start(cal_date_add_days(day, 1)), idx, ROWS_MAX, &total);
    const int mark = cal_date_eq(day, cal_date_from_tm(&d->now_tm)) ? marker_pos(d, idx, n) : -1;
    const uint32_t sig = day_sig(d, day, idx, n, total, mark, empty_text);
    if (n == 0) {
        cal_set_text(s.info, empty_text);
        lv_obj_remove_flag(s.info, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(s.list, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_add_flag(s.info, LV_OBJ_FLAG_HIDDEN);
        lv_obj_remove_flag(s.list, LV_OBJ_FLAG_HIDDEN);
    }
    if (s.sig_valid && sig == s.sig) {
        if (reset_scroll && n > 0) scroll_home();
        return;
    }
    s.sig = sig;
    s.sig_valid = true;
    if (n == 0) { lv_obj_clean(s.list); s.marker = NULL; s.nrows = 0; return; }
    const int32_t keep_y = lv_obj_get_scroll_y(s.list);
    rebuild(d, idx, n, total, mark);
    if (reset_scroll) scroll_home();
    else scroll_clamped(keep_y);
}

void cal_day_set_hidden(bool hidden)
{
    if (!s.list) return;
    if (hidden) {
        lv_obj_add_flag(s.list, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(s.info, LV_OBJ_FLAG_HIDDEN);
        s.sig_valid = false;   // the next show decides again which of the two to display
    }
}

void cal_day_destroy(void)
{
    free(s.rows);   // heap_caps_calloc memory is released by free()
    memset(&s, 0, sizeof(s));
}
