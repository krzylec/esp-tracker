// Calendar app: full-screen sheet with the details of one event (title, time range, length, place, notes, source).
// Built once and hidden; showing it only fills the labels. A tap anywhere or the Close button hides it.
#include <stdio.h>
#include <string.h>
#include "calendar_internal.h"
#include "ui_theme.h"

#define SCREEN_W 466
#define CONTENT_W 320
#define CHIP_Y 44
#define CHIP_W 60
#define CHIP_H 4
#define SRC_Y 54
#define TITLE_Y 80
#define TITLE_W 300
#define TITLE_LINES 3
#define WHEN_Y 156
#define LINE_H 34                // two lines of the small font
#define LEN_Y 194
#define PLACE_Y 220
#define NOTE_Y 262
#define NOTE_H 68                // four lines of the small font
#define CLOSE_Y 388
#define CLOSE_W 110
#define CLOSE_H 34

static struct {
    lv_obj_t *root, *chip, *src, *title, *when, *len, *place, *note;
} s;

static void close_cb(lv_event_t *e)
{
    (void)e;
    cal_detail_hide();
}

static lv_obj_t *text_box(int y, const lv_font_t *font, uint32_t col, int w, int h)
{
    lv_obj_t *l = cal_label(s.root, font, col, w);
    lv_obj_set_height(l, h);
    lv_label_set_long_mode(l, LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(l, LV_ALIGN_TOP_MID, 0, y);
    return l;
}

void cal_detail_create(lv_obj_t *parent)
{
    s.root = cal_plain_obj(parent, SCREEN_W, SCREEN_W);
    lv_obj_set_pos(s.root, 0, 0);
    lv_obj_set_style_bg_color(s.root, lv_color_hex(UI_COL_BG), 0);
    lv_obj_set_style_bg_opa(s.root, LV_OPA_COVER, 0);
    lv_obj_add_flag(s.root, LV_OBJ_FLAG_CLICKABLE);   // swallows the touches meant for the views below
    lv_obj_add_event_cb(s.root, close_cb, LV_EVENT_CLICKED, NULL);

    s.chip = cal_plain_obj(s.root, CHIP_W, CHIP_H);
    lv_obj_align(s.chip, LV_ALIGN_TOP_MID, 0, CHIP_Y);
    lv_obj_set_style_bg_opa(s.chip, LV_OPA_COVER, 0);
    s.src = text_box(SRC_Y, UI_FONT_S, UI_COL_MUTED, 200, lv_font_get_line_height(UI_FONT_S));
    s.title = text_box(TITLE_Y, UI_FONT_M, UI_COL_PHOSPHOR, TITLE_W, TITLE_LINES * lv_font_get_line_height(UI_FONT_M));
    s.when = text_box(WHEN_Y, UI_FONT_S, UI_COL_TEXT, CONTENT_W, LINE_H);
    s.len = text_box(LEN_Y, UI_FONT_S, UI_COL_MUTED, CONTENT_W, lv_font_get_line_height(UI_FONT_S));
    s.place = text_box(PLACE_Y, UI_FONT_S, UI_COL_TEXT, CONTENT_W, LINE_H);
    s.note = text_box(NOTE_Y, UI_FONT_S, UI_COL_MUTED, CONTENT_W, NOTE_H);

    lv_obj_t *btn = lv_button_create(s.root);
    lv_obj_set_size(btn, CLOSE_W, CLOSE_H);
    lv_obj_align(btn, LV_ALIGN_TOP_MID, 0, CLOSE_Y);
    ui_theme_button(btn, TR("Close", "Zamknij"), false);
    lv_obj_add_event_cb(btn, close_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_add_flag(s.root, LV_OBJ_FLAG_HIDDEN);
}

// "Fri 14 Nov, 10:30 - 11:15", "Fri 14 Nov 22:00 - Sat 15 Nov 02:00", "Fri 14 Nov, all day", "Fri 14 Nov - Sun 16 Nov".
static void fmt_when(const cal_event_view_t *e, bool h24, char *b, size_t n)
{
    char d1[24], d2[24], t1[16], t2[16];
    cal_fmt_date(d1, sizeof(d1), e->start);
    if (e->all_day) {
        cal_fmt_date(d2, sizeof(d2), e->end - 1);   // the end is the midnight after the last day
        if (e->end - e->start > CALUI_DAY_S + CALUI_DAY_S / 2) snprintf(b, n, "%s - %s", d1, d2);
        else snprintf(b, n, TR("%s, all day", "%s, cały dzień"), d1);
        return;
    }
    cal_fmt_time(t1, sizeof(t1), e->start, h24);
    if (e->end <= e->start) { snprintf(b, n, "%s, %s", d1, t1); return; }
    cal_fmt_date(d2, sizeof(d2), e->end);
    cal_fmt_time(t2, sizeof(t2), e->end, h24);
    char tmp[64];  // bounded by the precisions, then copied (the destination size is only known at run time)
    if (strcmp(d1, d2) == 0) snprintf(tmp, sizeof(tmp), "%.12s, %.8s - %.8s", d1, t1, t2);
    else snprintf(tmp, sizeof(tmp), "%.12s %.8s - %.12s %.8s", d1, t1, d2, t2);
    strlcpy(b, tmp, n);
}

// Length plus where the event stands now: "45 min  -  in 25 min".
static void fmt_length_state(const cal_event_view_t *e, const cal_data_t *d, char *b, size_t n)
{
    char len[24], st[32];
    cal_fmt_length(e, len, sizeof(len));
    const cal_ev_state_t state = cal_ev_state(e, d->now);
    if (state == CAL_EV_RUNNING) snprintf(st, sizeof(st), "%s", TR("in progress", "trwa"));
    else if (state == CAL_EV_FINISHED) snprintf(st, sizeof(st), "%s", TR("finished", "zakończone"));
    else if (e->start - d->now < 60) snprintf(st, sizeof(st), "%s", TR("starting now", "zaczyna się teraz"));
    else {
        char dur[24];
        cal_fmt_duration(dur, sizeof(dur), e->start - d->now);
        snprintf(st, sizeof(st), TR("in %s", "za %s"), dur);
    }
    if (len[0]) snprintf(b, n, "%s  -  %s", len, st);
    else snprintf(b, n, "%s", st);
}

void cal_detail_show(const cal_event_view_t *e, const cal_data_t *d)
{
    if (!s.root) return;
    char b[CALUI_TEXT + 16];
    lv_obj_set_style_bg_color(s.chip, lv_color_hex(cal_src_color(e->src)), 0);
    snprintf(b, sizeof(b), TR("%s calendar", "Kalendarz %s"), cal_src_name(e->src));
    cal_set_text(s.src, b);
    cal_set_text(s.title, e->title[0] ? e->title : TR("(no title)", "(bez tytułu)"));
    fmt_when(e, d->h24, b, sizeof(b));
    cal_set_text(s.when, b);
    fmt_length_state(e, d, b, sizeof(b));
    cal_set_text(s.len, b);
    snprintf(b, sizeof(b), TR("Where: %s", "Miejsce: %s"), e->location);
    cal_set_text(s.place, e->location[0] ? b : "");
    cal_set_text(s.note, e->description);
    lv_obj_remove_flag(s.root, LV_OBJ_FLAG_HIDDEN);
}

void cal_detail_hide(void)
{
    if (s.root) lv_obj_add_flag(s.root, LV_OBJ_FLAG_HIDDEN);
}

bool cal_detail_visible(void)
{
    return s.root && !lv_obj_has_flag(s.root, LV_OBJ_FLAG_HIDDEN);
}

void cal_detail_destroy(void)
{
    memset(&s, 0, sizeof(s));
}
