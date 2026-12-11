// Calendar app: month grid (Monday first). A fixed set of 6 x 7 cells is built once and refilled for every
// month, so changing months allocates nothing. Under each day one dot per feed source that has an event that day.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "calendar_internal.h"
#include "esp_heap_caps.h"
#include "ui_theme.h"

#define COLS 7
#define ROWS 6
#define CELLS (COLS * ROWS)
#define CELL_W 40
#define CELL_H 38
#define BLOCK_W (COLS * CELL_W)
#define GRID_X ((466 - BLOCK_W) / 2)
#define HEAD_Y 74
#define GRID_Y 92
#define ROOT_H (GRID_Y + ROWS * CELL_H)
#define NUM_SIZE 26
#define DOT_SIZE 6
#define DOT_STEP 5                                  // horizontal distance of a dot from the centre line, per slot
#define WEEKEND_FIRST_COL 5
#define MASK_COVERED 0x80                           // the cell's day lies inside the synced range; low bits = sources with events

typedef struct {
    lv_obj_t *cell, *num, *lbl, *dot[CAL_SRC_COUNT];
    cal_date_t date;
} cell_t;

static struct {
    lv_obj_t *root;
    cell_t *cell;                                   // PSRAM
    cal_day_cb_t on_day;
    uint32_t sig;
    bool sig_valid;
} s;

static void cell_click_cb(lv_event_t *e)
{
    const int i = (int)(intptr_t)lv_event_get_user_data(e);
    if (cal_swipe_recent() || i < 0 || i >= CELLS || !s.on_day) return;
    s.on_day(s.cell[i].date);
}

static void make_cell(cell_t *c, int i)
{
    c->cell = cal_plain_obj(s.root, CELL_W, CELL_H);
    lv_obj_set_pos(c->cell, GRID_X + (i % COLS) * CELL_W, GRID_Y + (i / COLS) * CELL_H);
    lv_obj_add_flag(c->cell, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_style_bg_color(c->cell, lv_color_hex(UI_COL_BORDER), LV_STATE_PRESSED);
    lv_obj_set_style_bg_opa(c->cell, LV_OPA_COVER, LV_STATE_PRESSED);
    lv_obj_add_event_cb(c->cell, cell_click_cb, LV_EVENT_CLICKED, (void *)(intptr_t)i);

    c->num = cal_plain_obj(c->cell, NUM_SIZE, NUM_SIZE);
    lv_obj_align(c->num, LV_ALIGN_TOP_MID, 0, 1);
    lv_obj_set_style_radius(c->num, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(c->num, lv_color_hex(UI_COL_PHOSPHOR), 0);
    c->lbl = cal_label(c->num, UI_FONT_S, UI_COL_TEXT, 0);
    lv_obj_center(c->lbl);

    for (int j = 0; j < CAL_SRC_COUNT; j++) {
        lv_obj_t *dot = cal_plain_obj(c->cell, DOT_SIZE, DOT_SIZE);
        lv_obj_set_style_radius(dot, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_bg_color(dot, lv_color_hex(cal_src_color((uint8_t)j)), 0);
        lv_obj_set_style_bg_opa(dot, LV_OPA_COVER, 0);
        lv_obj_align(dot, LV_ALIGN_BOTTOM_MID, (j * 2 - (CAL_SRC_COUNT - 1)) * DOT_STEP, -1);
        lv_obj_add_flag(dot, LV_OBJ_FLAG_HIDDEN);
        c->dot[j] = dot;
    }
}

bool cal_month_create(lv_obj_t *parent, cal_day_cb_t on_day)
{
    s.cell = heap_caps_calloc(CELLS, sizeof(*s.cell), MALLOC_CAP_SPIRAM);
    if (!s.cell) return false;
    s.on_day = on_day;
    s.sig_valid = false;
    s.root = cal_plain_obj(parent, 466, ROOT_H);
    lv_obj_set_pos(s.root, 0, 0);
    for (int i = 0; i < COLS; i++) {
        lv_obj_t *l = cal_label(s.root, UI_FONT_S, UI_COL_DIM, CELL_W);
        char b[8];   // Polish letters take two bytes
        snprintf(b, sizeof(b), i18n_is_pl() ? "%s" : "%.2s", cal_weekday_short(i));
        lv_label_set_text(l, b);
        lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_set_pos(l, GRID_X + i * CELL_W, HEAD_Y);
    }
    for (int i = 0; i < CELLS; i++) make_cell(&s.cell[i], i);
    lv_obj_add_flag(s.root, LV_OBJ_FLAG_HIDDEN);
    return true;
}

// Per cell: low bits = sources that have an event overlapping the day, MASK_COVERED = the day is inside the synced range.
static void fill_masks(const cal_data_t *d, const int64_t *starts, uint8_t *mask)
{
    for (int i = 0; i < CELLS; i++) mask[i] = cal_data_covers(d, starts[i], starts[i + 1]) ? MASK_COVERED : 0;
    for (int k = 0; k < d->n; k++) {
        const cal_event_view_t *e = &d->ev[k];
        if (e->start >= starts[CELLS]) break;   // sorted by start: nothing later reaches the grid
        for (int i = 0; i < CELLS; i++)
            if (cal_ev_overlaps(e, starts[i], starts[i + 1])) mask[i] |= (uint8_t)(1u << e->src);
    }
}

static void paint_cell(cell_t *c, int cur_mon, bool today, uint8_t mask)
{
    const bool in_month = c->date.mon == cur_mon;
    const int col = (int)(c - s.cell) % COLS;
    char b[8];
    snprintf(b, sizeof(b), "%d", c->date.day);
    const uint32_t color = today ? UI_COL_BG : !in_month ? UI_COL_DIM : col >= WEEKEND_FIRST_COL ? UI_COL_MUTED : UI_COL_TEXT;
    cal_set_label(c->lbl, b, color);
    lv_obj_set_style_bg_opa(c->num, today ? LV_OPA_COVER : LV_OPA_TRANSP, 0);
    for (int j = 0; j < CAL_SRC_COUNT; j++) {
        if ((mask & MASK_COVERED) && ((mask >> j) & 1)) lv_obj_remove_flag(c->dot[j], LV_OBJ_FLAG_HIDDEN);
        else lv_obj_add_flag(c->dot[j], LV_OBJ_FLAG_HIDDEN);
        lv_obj_set_style_bg_opa(c->dot[j], in_month ? LV_OPA_COVER : LV_OPA_40, 0);
    }
}

void cal_month_show(cal_date_t month, const cal_data_t *d)
{
    if (!s.cell) return;
    const cal_date_t first = {.year = month.year, .mon = month.mon, .day = 1};
    cal_date_t cur = cal_date_add_days(first, -cal_weekday_mon(first));
    int64_t starts[CELLS + 1];
    uint8_t mask[CELLS];
    for (int i = 0; i <= CELLS; i++) {
        if (i < CELLS) s.cell[i].date = cur;
        starts[i] = cal_date_start(cur);
        cur = cal_date_add_days(cur, 1);
    }
    fill_masks(d, starts, mask);
    const cal_date_t today = cal_date_from_tm(&d->now_tm);
    uint32_t sig = cal_hash(CAL_HASH_SEED, &first, sizeof(first));
    sig = cal_hash(sig, &today, sizeof(today));
    sig = cal_hash(sig, mask, sizeof(mask));
    if (s.sig_valid && sig == s.sig) return;
    s.sig = sig;
    s.sig_valid = true;
    for (int i = 0; i < CELLS; i++) paint_cell(&s.cell[i], month.mon, cal_date_eq(s.cell[i].date, today), mask[i]);
}

void cal_month_set_hidden(bool hidden)
{
    if (!s.root) return;
    if (hidden) lv_obj_add_flag(s.root, LV_OBJ_FLAG_HIDDEN);
    else lv_obj_remove_flag(s.root, LV_OBJ_FLAG_HIDDEN);
}

void cal_month_destroy(void)
{
    free(s.cell);   // heap_caps_calloc memory is released by free()
    memset(&s, 0, sizeof(s));
}
