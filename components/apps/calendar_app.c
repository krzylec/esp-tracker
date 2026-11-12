// Calendar: today's and tomorrow's meetings from components/calfeed (read-only list, refreshed every 10 s).
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "apps_internal.h"
#include "calfeed.h"
#include "esp_heap_caps.h"
#include "settings.h"
#include "timesync.h"
#include "ui_geom.h"
#include "ui_theme.h"

#define REFRESH_MS 10000
#define FETCH_MAX 48            // read from calfeed; finished events of today are dropped first when more than ROWS_MAX remain
#define ROWS_MAX 24
#define TITLE_Y 24
#define TITLE_W 236             // fits the chord of the round glass at the title row
#define SYNC_Y 52
#define LIST_Y 76
#define LIST_W 320
#define LIST_H (466 - LIST_Y)
#define LIST_PAD_BOTTOM 130     // lets the last row scroll above the curved bottom edge
#define ROW_H 26
#define ROW_GAP 6
#define DOT_SIZE 8
#define TIME_W 72
#define INFO_W 280
#define IN_PROGRESS_S 3600      // events carry no end time: the latest one that started within this time counts as running
#define SEC_PER_DAY 86400
#define COL_FINISHED UI_COL_MUTED
#define COL_GOOGLE 0x4dd0ff
#define COL_OUTLOOK 0xffa030

static const uint32_t SRC_COLOR[CAL_SRC_COUNT] = {COL_GOOGLE, COL_OUTLOOK};

static lv_timer_t *s_timer;
static lv_obj_t *s_list, *s_sync, *s_info;
static cal_event_view_t *s_ev;       // PSRAM, FETCH_MAX entries
static uint32_t s_sig;               // signature of what is shown: the list is rebuilt only when it changes
static bool s_sig_valid;

static void set_text(lv_obj_t *l, const char *t)
{
    if (strcmp(lv_label_get_text(l), t)) lv_label_set_text(l, t);
}

static uint32_t fnv(uint32_t h, const void *data, size_t n)
{
    const uint8_t *p = data;
    for (size_t i = 0; i < n; i++) h = (h ^ p[i]) * 16777619u;
    return h;
}

static void fmt_time(char *b, size_t n, const struct tm *tm, bool h24)
{
    if (h24) { strftime(b, n, "%H:%M", tm); return; }
    char t[12];
    strftime(t, sizeof(t), "%I:%M %p", tm);
    snprintf(b, n, "%s", t[0] == '0' ? t + 1 : t);
}

static void style_label(lv_obj_t *l, uint32_t col)
{
    lv_obj_set_style_text_font(l, UI_FONT_S, 0);
    lv_obj_set_style_text_color(l, lv_color_hex(col), 0);
}

static void add_heading(const char *text)
{
    lv_obj_t *l = lv_label_create(s_list);
    style_label(l, UI_COL_PHOSPHOR);
    lv_obj_set_style_text_letter_space(l, UI_HEAD_SPACE, 0);
    lv_obj_set_width(l, LIST_W);
    lv_label_set_long_mode(l, LV_LABEL_LONG_DOT);
    lv_obj_set_height(l, lv_font_get_line_height(UI_FONT_S));
    ui_theme_set_upper(l, text);
}

static void add_event(const cal_event_view_t *e, const char *tm_text, uint32_t col, bool finished)
{
    lv_obj_t *row = lv_obj_create(s_list);
    lv_obj_set_size(row, LIST_W, ROW_H);
    lv_obj_set_style_bg_opa(row, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(row, 0, 0);
    lv_obj_set_style_pad_all(row, 0, 0);
    lv_obj_set_style_pad_column(row, 8, 0);
    lv_obj_remove_flag(row, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

    lv_obj_t *dot = lv_obj_create(row);   // source marker
    lv_obj_set_size(dot, DOT_SIZE, DOT_SIZE);
    lv_obj_set_style_radius(dot, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_border_width(dot, 0, 0);
    lv_obj_set_style_bg_color(dot, lv_color_hex(SRC_COLOR[e->src < CAL_SRC_COUNT ? e->src : 0]), 0);
    lv_obj_set_style_bg_opa(dot, finished ? LV_OPA_40 : LV_OPA_COVER, 0);
    lv_obj_remove_flag(dot, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);

    lv_obj_t *t = lv_label_create(row);
    style_label(t, col);
    lv_obj_set_width(t, TIME_W);
    lv_label_set_text(t, tm_text);

    lv_obj_t *n = lv_label_create(row);
    style_label(n, col);
    lv_obj_set_width(n, LIST_W - DOT_SIZE - TIME_W - 16);
    lv_obj_set_height(n, lv_font_get_line_height(UI_FONT_S));
    lv_label_set_long_mode(n, LV_LABEL_LONG_DOT);
    lv_label_set_text(n, e->title);   // already ASCII-folded
}

static void show_info(const char *text)
{
    set_text(s_info, text);
    lv_obj_remove_flag(s_info, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(s_list, LV_OBJ_FLAG_HIDDEN);
}

static bool same_day(const struct tm *a, const struct tm *b)
{
    return a->tm_year == b->tm_year && a->tm_yday == b->tm_yday;
}

// Why there is nothing to list: sync off, no URL, a sync error, waiting or an empty calendar.
static const char *empty_reason(const calfeed_status_t *st)
{
    cal_cfg_t cfg;
    calfeed_get(&cfg);
    if (!st->enabled) return "Calendar sync is off. Turn it on in Settings > Calendar.";
    if (st->last_error[0]) return st->last_error;
    if (!cfg.url[0][0] && !cfg.url[1][0]) return "No calendar URL set. Add it in Settings > Calendar.";
    if (!st->last_sync) return "Waiting for the first sync...";
    return "No meetings today or tomorrow";
}

static void refresh(lv_timer_t *t)
{
    (void)t;
    struct tm now_tm, tomorrow_tm;
    const time_t now = time(NULL);
    calfeed_status_t st;
    calfeed_status(&st);
    if (!timesync_get(&now_tm)) { show_info("Waiting for the time..."); s_sig_valid = false; return; }
    const time_t next_day = now + SEC_PER_DAY;
    localtime_r(&next_day, &tomorrow_tm);

    ui_cfg_t u;
    uicfg_get(&u);
    const bool h24 = u.clock_24h;

    int n = calfeed_events(s_ev, FETCH_MAX);
    int first = 0;
    while (n - first > ROWS_MAX && s_ev[first].start < now) first++;   // keep the upcoming ones when the day is full
    int rows = 0, running = -1, next = -1;
    cal_event_view_t *ev = s_ev + first;
    for (int i = 0; i < n - first && rows < ROWS_MAX; i++) {
        struct tm et;
        const time_t es = (time_t)ev[i].start;
        localtime_r(&es, &et);
        if (!same_day(&et, &now_tm) && !same_day(&et, &tomorrow_tm)) break;   // sorted: nothing relevant follows
        calfeed_fold_ascii(ev[i].title);
        if (ev[i].start <= now) { if (now - ev[i].start < IN_PROGRESS_S) running = i; }
        else if (next < 0) next = i;
        rows++;
    }
    const int hl = running >= 0 ? running : next;

    char sync[32] = "Not synced yet";
    if (st.last_sync) {
        struct tm sl;
        const time_t ls = (time_t)st.last_sync;
        char hm[16];
        localtime_r(&ls, &sl);
        fmt_time(hm, sizeof(hm), &sl, h24);
        snprintf(sync, sizeof(sync), "Synced %s", hm);
    }
    set_text(s_sync, sync);

    if (rows == 0) {
        show_info(empty_reason(&st));
        s_sig_valid = false;
        return;
    }

    uint32_t sig = 2166136261u;
    sig = fnv(sig, &h24, sizeof(h24));
    sig = fnv(sig, &hl, sizeof(hl));
    sig = fnv(sig, &now_tm.tm_yday, sizeof(now_tm.tm_yday));
    for (int i = 0; i < rows; i++) {
        const bool finished = ev[i].start <= now && i != hl;
        sig = fnv(sig, &ev[i].start, sizeof(ev[i].start));
        sig = fnv(sig, ev[i].title, strlen(ev[i].title));
        sig = fnv(sig, &ev[i].src, sizeof(ev[i].src));
        sig = fnv(sig, &finished, sizeof(finished));
    }
    lv_obj_add_flag(s_info, LV_OBJ_FLAG_HIDDEN);
    lv_obj_remove_flag(s_list, LV_OBJ_FLAG_HIDDEN);
    if (s_sig_valid && sig == s_sig) return;
    s_sig = sig;
    s_sig_valid = true;

    const int32_t keep_y = lv_obj_get_scroll_y(s_list);
    lv_obj_clean(s_list);
    int last_day = -1;   // 0 = today, 1 = tomorrow
    for (int i = 0; i < rows; i++) {
        struct tm et;
        const time_t es = (time_t)ev[i].start;
        localtime_r(&es, &et);
        const int day = same_day(&et, &now_tm) ? 0 : 1;
        if (day != last_day) {
            add_heading(day == 0 ? "Today" : "Tomorrow");
            last_day = day;
        }
        char tx[16];
        fmt_time(tx, sizeof(tx), &et, h24);
        const bool finished = ev[i].start <= now && i != hl;
        add_event(&ev[i], tx, i == hl ? UI_COL_PHOSPHOR : finished ? COL_FINISHED : UI_COL_TEXT, finished);
    }
    lv_obj_update_layout(s_list);
    lv_obj_scroll_to_y(s_list, keep_y, LV_ANIM_OFF);
}

static void calendar_create(lv_obj_t *scr)
{
    s_sig_valid = false;
    lv_obj_t *title = lv_label_create(scr);
    ui_theme_heading(title, "", UI_FONT_M);
    lv_label_set_long_mode(title, LV_LABEL_LONG_DOT);
    lv_obj_set_width(title, TITLE_W);
    lv_obj_set_style_text_align(title, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, TITLE_Y);
    ui_theme_set_upper(title, "[ Calendar ]");

    s_sync = lv_label_create(scr);
    style_label(s_sync, UI_COL_MUTED);
    lv_obj_set_style_text_align(s_sync, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_width(s_sync, ui_chord_w(SYNC_Y + 8, 12));
    lv_label_set_text(s_sync, "");
    lv_obj_align(s_sync, LV_ALIGN_TOP_MID, 0, SYNC_Y);

    s_list = lv_obj_create(scr);
    lv_obj_set_size(s_list, LIST_W, LIST_H);
    lv_obj_align(s_list, LV_ALIGN_TOP_MID, 0, LIST_Y);
    lv_obj_set_style_bg_opa(s_list, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(s_list, 0, 0);
    lv_obj_set_style_pad_top(s_list, 4, 0);
    lv_obj_set_style_pad_bottom(s_list, LIST_PAD_BOTTOM, 0);
    lv_obj_set_style_pad_left(s_list, 0, 0);
    lv_obj_set_style_pad_right(s_list, 0, 0);
    lv_obj_set_style_pad_row(s_list, ROW_GAP, 0);
    lv_obj_set_scrollbar_mode(s_list, LV_SCROLLBAR_MODE_OFF);
    lv_obj_set_scroll_dir(s_list, LV_DIR_VER);
    lv_obj_set_flex_flow(s_list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(s_list, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);

    s_info = lv_label_create(scr);
    style_label(s_info, UI_COL_MUTED);
    lv_obj_set_style_text_align(s_info, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_width(s_info, INFO_W);
    lv_label_set_long_mode(s_info, LV_LABEL_LONG_WRAP);
    lv_label_set_text(s_info, "");
    lv_obj_align(s_info, LV_ALIGN_CENTER, 0, 0);
    lv_obj_add_flag(s_info, LV_OBJ_FLAG_HIDDEN);

    s_ev = heap_caps_malloc(FETCH_MAX * sizeof(*s_ev), MALLOC_CAP_SPIRAM);
    if (!s_ev) {
        show_info("Out of memory");
        return;
    }
    s_timer = lv_timer_create(refresh, REFRESH_MS, NULL);
    refresh(s_timer);
}

static void calendar_destroy(void)
{
    if (s_timer) { lv_timer_delete(s_timer); s_timer = NULL; }
    free(s_ev);   // heap_caps_malloc memory is released by free()
    s_ev = NULL;
    s_list = s_sync = s_info = NULL;
}

const app_t APP_CALENDAR = {.name = "Calendar", .icon = LV_SYMBOL_LIST, .color = 0x3b82f6, .create = calendar_create, .destroy = calendar_destroy};
