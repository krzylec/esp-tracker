// Aviation-styled analog clock face: pure LVGL draw API, no objects, no heap, no draw state (see analog_face.h).
#include "analog_face.h"
#include "ui_theme.h"
#include "i18n.h"
#include <math.h>
#include <string.h>
#include "esp_log.h"

static const char *TAG = "aface";

#define DEG2RAD 0.01745329252f
#define BOX_PAD 2      // anti-alias margin around every part [px]
#define PM 1000.0f     // style table values are per-mille of the dial radius
#define FONT_BIG_MIN_R 150

typedef struct {
    float s, c;  // sin/cos of the hand angle (0 deg = 12 o'clock, clockwise)
} dir_t;

typedef struct {
    int len, w, tail;  // per-mille of r: tip distance, width, tail distance behind the hub
    uint32_t color;
} hand_t;

typedef struct style_s style_t;
typedef void (*hand_fn_t)(lv_layer_t *l, const aface_t *f, const hand_t *h, const style_t *st, dir_t d, lv_area_t *box);
typedef void (*dial_extra_fn_t)(lv_layer_t *l, const aface_t *f);

struct style_s {
    // dial
    bool minute_marks;  // 60 marks; false = hour indices only
    int mark_len, mark_w;  // minute mark
    int idx_len, idx_w;    // hour index
    int card_len, card_w;  // index at 12/3/6/9
    uint32_t mark_col, idx_col;
    dial_extra_fn_t extra;
    // hands: hour, minute, second
    hand_t hand[3];
    hand_fn_t hm_draw, sec_draw;
    uint32_t lume;  // inlay colour of the sword hands
    // hub: disc, optional ring and centre dot (0 = absent)
    int hub_r, ring_w, dot_r;
    uint32_t hub_col, ring_col, dot_col;
};

static void dial_cockpit_extra(lv_layer_t *l, const aface_t *f);
static void draw_baton(lv_layer_t *l, const aface_t *f, const hand_t *h, const style_t *st, dir_t d, lv_area_t *box);
static void draw_sword(lv_layer_t *l, const aface_t *f, const hand_t *h, const style_t *st, dir_t d, lv_area_t *box);
static void draw_needle(lv_layer_t *l, const aface_t *f, const hand_t *h, const style_t *st, dir_t d, lv_area_t *box);

enum { HAND_HOUR, HAND_MIN, HAND_SEC };

#define SWEEP_TRAIL_DEG 4    // length of the fading wedge behind the beam
#define SWEEP_SLICES 4       // overlapping slices that make the gradient
#define SWEEP_SLICE_OPA 45   // opacity of one slice (of 255); the beam end of the wedge is about 60 % after blending
#define SWEEP_INSET 20       // the sweep is this much shorter than the indices (per-mille of r)

// Simple keeps the Clock app's old look: ticks 22/12 px at r=205, hands 0.54r/0.80r/0.85r wide 8/5/2 px.
static const style_t STYLES[AFACE_STYLE_COUNT] = {
    [AFACE_SIMPLE] = {
        .minute_marks = false, .idx_len = 59, .idx_w = 15, .card_len = 107, .card_w = 24,
        .idx_col = 0x9aa0a6, .mark_col = 0x9aa0a6,
        .hand = {{540, 39, 0, 0xffffff}, {800, 24, 0, 0xe8eaed}, {850, 10, 120, 0xff6b6b}},
        .hm_draw = draw_baton, .sec_draw = draw_baton,
        .hub_r = 34, .hub_col = 0xff6b6b,
    },
    [AFACE_PILOT] = {
        .minute_marks = true, .mark_len = 45, .mark_w = 10,
        .idx_len = 150, .idx_w = 44, .card_len = 150, .card_w = 44,
        .idx_col = 0xf2f2f2, .mark_col = 0xb8bcc2,
        .hand = {{520, 80, 70, 0xf2f2f2}, {800, 56, 70, 0xf2f2f2}, {860, 10, 150, 0xff6a1f}},
        .hm_draw = draw_sword, .sec_draw = draw_baton, .lume = 0xc8f5a0,
        .hub_r = 50, .hub_col = 0xf2f2f2, .dot_r = 20, .dot_col = 0x3a3f48,
    },
    [AFACE_COCKPIT] = {
        .minute_marks = true, .mark_len = 40, .mark_w = 8,
        .idx_len = 90, .idx_w = 20, .card_len = 90, .card_w = 20,
        .idx_col = 0xf2f2f2, .mark_col = 0xa8adb4, .extra = dial_cockpit_extra,
        .hand = {{500, 24, 60, 0xffffff}, {780, 16, 60, 0xffffff}, {850, 7, 220, 0xff9f43}},
        .hm_draw = draw_needle, .sec_draw = draw_needle,
        .hub_r = 55, .ring_w = 12, .hub_col = 0x808890, .ring_col = 0xff9f43,
    },
    [AFACE_DIVER] = {
        .minute_marks = true, .mark_len = 24, .mark_w = 9,
        .idx_len = 130, .idx_w = 30, .card_len = 190, .card_w = 56,
        .idx_col = 0x62ffd5, .mark_col = 0x238a76,
        .hand = {{520, 78, 62, 0xf2f2f2}, {800, 60, 62, 0xf2f2f2}, {870, 9, 180, 0xff6538}},
        .hm_draw = draw_sword, .sec_draw = draw_baton, .lume = 0x62ffd5,
        .hub_r = 46, .hub_col = 0xf2f2f2, .dot_r = 14, .dot_col = 0x0b5548,
    },
    [AFACE_RAILWAY] = {
        .minute_marks = true, .mark_len = 30, .mark_w = 8,
        .idx_len = 160, .idx_w = 48, .card_len = 160, .card_w = 48,
        .idx_col = 0xf0e68c, .mark_col = 0xb8a840,
        .hand = {{500, 60, 50, 0xf0e68c}, {780, 40, 50, 0xf0e68c}, {860, 12, 140, 0xffd700}},
        .hm_draw = draw_sword, .sec_draw = draw_baton, .lume = 0xfff8dc,
        .hub_r = 48, .hub_col = 0xf0e68c, .dot_r = 16, .dot_col = 0x8b7d1a,
    },
    [AFACE_MILITARY] = {
        .minute_marks = true, .mark_len = 20, .mark_w = 6,
        .idx_len = 110, .idx_w = 24, .card_len = 110, .card_w = 24,
        .idx_col = 0x8f9b7a, .mark_col = 0x6b7a5a,
        .hand = {{480, 20, 40, 0x8f9b7a}, {760, 14, 40, 0x8f9b7a}, {840, 6, 160, 0x6b8e23}},
        .hm_draw = draw_baton, .sec_draw = draw_baton,
        .hub_r = 40, .hub_col = 0x6b7a5a, .dot_r = 10, .dot_col = 0x3a4528,
    },
    [AFACE_MINIMAL] = {
        .minute_marks = false, .idx_len = 20, .idx_w = 4, .card_len = 30, .card_w = 6,
        .idx_col = 0x555555, .mark_col = 0x555555,
        .hand = {{300, 10, 20, 0x777777}, {500, 8, 20, 0x777777}, {880, 3, 0, 0x888888}},
        .hm_draw = draw_baton, .sec_draw = draw_baton,
        .hub_r = 10, .hub_col = 0x444444,
    },
};

static const char *const STYLE_NAMES[AFACE_STYLE_COUNT] = {"Simple", "Pilot", "Cockpit", "Diver", "Railway", "Military", "Minimal"};

static const style_t *style_of(const aface_t *f) { return &STYLES[f->style < AFACE_STYLE_COUNT ? f->style : AFACE_SIMPLE]; }

static lv_color_t dim(uint32_t hex, uint8_t pct) {
    uint32_t r = ((hex >> 16) & 0xff) * pct / 100, g = ((hex >> 8) & 0xff) * pct / 100, b = (hex & 0xff) * pct / 100;
    return lv_color_make(r > 255 ? 255 : r, g > 255 ? 255 : g, b > 255 ? 255 : b);
}

static int scaled(const aface_t *f, int per_mille) {
    int v = (int)lroundf((float)f->r * (float)per_mille / PM);
    return v < 1 ? 1 : v;
}

static dir_t dir_of(float deg) {
    float a = deg * DEG2RAD;
    return (dir_t){sinf(a), cosf(a)};
}

// Point at distance d along the direction and o across it (positive o = clockwise side).
static lv_point_precise_t at(const aface_t *f, dir_t dr, float d, float o) {
    return (lv_point_precise_t){(lv_value_precise_t)lroundf((float)f->cx + dr.s * d + dr.c * o),
                                (lv_value_precise_t)lroundf((float)f->cy - dr.c * d + dr.s * o)};
}

static void box_add(lv_area_t *b, lv_point_precise_t p, int pad) {
    int x = (int)p.x, y = (int)p.y;
    if (x - pad < b->x1) b->x1 = x - pad;
    if (x + pad > b->x2) b->x2 = x + pad;
    if (y - pad < b->y1) b->y1 = y - pad;
    if (y + pad > b->y2) b->y2 = y + pad;
}

// Bounding box of a strip from d0 to d1 with half width hw around the hand axis.
static void box_strip(lv_area_t *b, const aface_t *f, dir_t dr, float d0, float d1, float hw) {
    b->x1 = b->y1 = INT32_MAX;
    b->x2 = b->y2 = INT32_MIN;
    int pad = BOX_PAD + 1;
    box_add(b, at(f, dr, d0, -hw), pad);
    box_add(b, at(f, dr, d0, hw), pad);
    box_add(b, at(f, dr, d1, -hw), pad);
    box_add(b, at(f, dr, d1, hw), pad);
}

static void line(lv_layer_t *l, lv_point_precise_t a, lv_point_precise_t b, int w, lv_color_t c, bool round) {
    if (!l) return;  // measure-only pass (aface_draw_hands with a NULL layer)
    lv_draw_line_dsc_t d;
    lv_draw_line_dsc_init(&d);
    d.p1 = a;
    d.p2 = b;
    d.width = w < 1 ? 1 : w;
    d.color = c;
    d.round_start = d.round_end = round;
    lv_draw_line(l, &d);
}

static void tri(lv_layer_t *l, lv_point_precise_t a, lv_point_precise_t b, lv_point_precise_t c, lv_color_t col) {
    if (!l) return;
    lv_draw_triangle_dsc_t d;
    lv_draw_triangle_dsc_init(&d);
    d.p[0] = a;
    d.p[1] = b;
    d.p[2] = c;
    d.color = col;
    lv_draw_triangle(l, &d);
}

// Arc with width == radius is a filled disc; ring_w < radius gives a ring.
static void arc_ring(lv_layer_t *l, int cx, int cy, int rad, int w, lv_color_t c) {
    if (!l) return;
    lv_draw_arc_dsc_t d;
    lv_draw_arc_dsc_init(&d);
    d.center = (lv_point_t){cx, cy};
    d.radius = (uint16_t)rad;
    d.width = w;
    d.start_angle = 0;
    d.end_angle = 360;
    d.color = c;
    lv_draw_arc(l, &d);
}

static void disc(lv_layer_t *l, int cx, int cy, int rad, lv_color_t c) { arc_ring(l, cx, cy, rad, rad, c); }

// ---------------------------------------------------------------- dial

static void radial_mark(lv_layer_t *l, const aface_t *f, dir_t dr, int len_pm, int w_pm, uint32_t col) {
    float r = (float)f->r;
    line(l, at(f, dr, r - (float)scaled(f, len_pm), 0), at(f, dr, r, 0), scaled(f, w_pm), dim(col, f->pct), false);
}

static void dial_cockpit_extra(lv_layer_t *l, const aface_t *f) {
    if (f->skip_cardinals) return;
    static const char *const NUM[4] = {"12", "3", "6", "9"};
    const lv_font_t *font = f->r >= FONT_BIG_MIN_R ? UI_FONT_L : UI_FONT_M;
    int lh = lv_font_get_line_height(font);
    float rad = (float)f->r - (float)scaled(f, STYLES[AFACE_COCKPIT].card_len) - (float)scaled(f, 40) - (float)lh * 0.7f;
    for (int i = 0; i < 4; i++) {
        lv_point_precise_t p = at(f, dir_of((float)i * 90.0f), rad, 0);
        lv_area_t a = {(int)p.x - lh, (int)p.y - lh / 2, (int)p.x + lh, (int)p.y + lh / 2};
        lv_draw_label_dsc_t d;
        lv_draw_label_dsc_init(&d);
        d.text = NUM[i];  // static string: no text_local copy needed
        d.font = font;
        d.color = dim(0xf2f2f2, f->pct);
        d.align = LV_TEXT_ALIGN_CENTER;
        lv_draw_label(l, &d, &a);
    }
}

void aface_draw_dial(lv_layer_t *layer, const aface_t *f) {
    const style_t *st = style_of(f);
    for (int i = 0; i < 60; i++) {
        bool hour = i % 5 == 0, card = i % 15 == 0;
        dir_t dr = dir_of((float)i * 6.0f);
        if (hour) {
            if ((card && f->skip_cardinals) || (f->hide & AFACE_HIDE_INDICES)) continue;
            if (card) radial_mark(layer, f, dr, st->card_len, st->card_w, st->idx_col);
            else radial_mark(layer, f, dr, st->idx_len, st->idx_w, st->idx_col);
        } else if (st->minute_marks && !(f->hide & AFACE_HIDE_MARKS)) {
            radial_mark(layer, f, dr, st->mark_len, st->mark_w, st->mark_col);
        }
    }
    if (st->extra && !(f->hide & AFACE_HIDE_TOP)) st->extra(layer, f);
}

// ---------------------------------------------------------------- hands

static void draw_baton(lv_layer_t *l, const aface_t *f, const hand_t *h, const style_t *st, dir_t d, lv_area_t *box) {
    (void)st;
    float len = (float)scaled(f, h->len), tail = (float)scaled(f, h->tail);
    int w = scaled(f, h->w);
    line(l, at(f, d, -tail, 0), at(f, d, len, 0), w, dim(h->color, f->pct), true);
    box_strip(box, f, d, -tail - (float)w, len + (float)w, (float)w);
}

// Pointed blade: wide shoulder at 30% of the length, short pointed tail; lume strip along the middle of the blade.
static void draw_sword(lv_layer_t *l, const aface_t *f, const hand_t *h, const style_t *st, dir_t d, lv_area_t *box) {
    float len = (float)scaled(f, h->len), tail = (float)scaled(f, h->tail), hw = (float)scaled(f, h->w) * 0.5f;
    float sh = len * 0.3f;  // shoulder distance
    lv_color_t body = dim(h->color, f->pct), lume = dim(st->lume, f->pct);
    tri(l, at(f, d, len, 0), at(f, d, sh, -hw), at(f, d, sh, hw), body);
    tri(l, at(f, d, sh, -hw), at(f, d, sh, hw), at(f, d, -tail * 0.5f, hw * 0.6f), body);
    tri(l, at(f, d, sh, -hw), at(f, d, -tail * 0.5f, hw * 0.6f), at(f, d, -tail * 0.5f, -hw * 0.6f), body);
    tri(l, at(f, d, -tail * 0.5f, -hw * 0.6f), at(f, d, -tail * 0.5f, hw * 0.6f), at(f, d, -tail, 0), body);
    float lw = hw * 0.8f;  // inlay half width
    tri(l, at(f, d, len * 0.88f, 0), at(f, d, sh, -lw * 0.5f), at(f, d, sh, lw * 0.5f), lume);
    line(l, at(f, d, sh, 0), at(f, d, len * 0.12f, 0), (int)(lw * 0.9f), lume, false);
    box_strip(box, f, d, -tail, len, hw);
}

// Narrow shaft ending in a triangular tip, short rounded counter-tail.
static void draw_needle(lv_layer_t *l, const aface_t *f, const hand_t *h, const style_t *st, dir_t d, lv_area_t *box) {
    (void)st;
    float len = (float)scaled(f, h->len), tail = (float)scaled(f, h->tail);
    int w = scaled(f, h->w);
    float neck = len * 0.8f, hw = (float)w * 0.9f;
    lv_color_t c = dim(h->color, f->pct);
    line(l, at(f, d, -tail, 0), at(f, d, neck, 0), w, c, true);
    tri(l, at(f, d, len, 0), at(f, d, neck, -hw), at(f, d, neck, hw), c);
    box_strip(box, f, d, -tail - (float)w, len, hw + (float)w);
}

// Radar sweep in place of the second hand: a beam with a fading wedge behind it. The slices overlap (each one spans from the
// beam back to its own trail length), so the opacities add up to a smooth gradient without seams between slices.
static void arc_sector(lv_layer_t *l, const aface_t *f, int rad, float from_deg, float to_deg, lv_color_t c, lv_opa_t opa) {
    if (!l) return;
    lv_draw_arc_dsc_t d;
    lv_draw_arc_dsc_init(&d);
    d.center = (lv_point_t){f->cx, f->cy};
    d.radius = (uint16_t)rad;
    d.width = rad;  // width == radius fills the sector
    d.start_angle = (lv_value_precise_t)lroundf(fmodf(from_deg + 360.0f, 360.0f));
    d.end_angle = (lv_value_precise_t)lroundf(fmodf(to_deg + 360.0f, 360.0f));
    d.color = c;
    d.opa = opa;
    if (d.start_angle == d.end_angle) return;
    lv_draw_arc(l, &d);
}

static void draw_sweep(lv_layer_t *l, const aface_t *f, const hand_t *h, float deg, lv_area_t *box) {
    const int rad = f->r - scaled(f, SWEEP_INSET);
    const lv_color_t col = dim(h->color, f->pct);
    // our angles start at 12 o'clock, LVGL's arc angles at 3 o'clock
    for (int i = 1; i <= SWEEP_SLICES; i++) {
        float span = (float)SWEEP_TRAIL_DEG * (float)i / (float)SWEEP_SLICES;
        arc_sector(l, f, rad, deg - 90.0f - span, deg - 90.0f, col, SWEEP_SLICE_OPA);
    }
    const dir_t d = dir_of(deg);
    line(l, at(f, d, 0, 0), at(f, d, (float)rad, 0), scaled(f, h->w), col, true);
    // bounding box of the wedge: centre, both ends of the arc and every 12/3/6/9 point the wedge passes
    box->x1 = box->y1 = INT32_MAX;
    box->x2 = box->y2 = INT32_MIN;
    const int pad = BOX_PAD + 1;
    box_add(box, at(f, d, 0, 0), pad);
    box_add(box, at(f, d, (float)rad, 0), pad);
    box_add(box, at(f, dir_of(deg - (float)SWEEP_TRAIL_DEG), (float)rad, 0), pad);
    for (int k = 0; k < 4; k++) {
        float back = fmodf(deg - (float)k * 90.0f + 360.0f, 360.0f);  // how far the beam is past this cardinal point
        if (back <= (float)SWEEP_TRAIL_DEG) box_add(box, at(f, dir_of((float)k * 90.0f), (float)rad, 0), pad);
    }
}

static void hub_draw(lv_layer_t *l, const aface_t *f, const style_t *st, lv_area_t *box) {
    int r = scaled(f, st->hub_r);
    disc(l, f->cx, f->cy, r, dim(st->hub_col, f->pct));
    if (st->ring_w) arc_ring(l, f->cx, f->cy, r, scaled(f, st->ring_w), dim(st->ring_col, f->pct));
    if (st->dot_r) disc(l, f->cx, f->cy, scaled(f, st->dot_r), dim(st->dot_col, f->pct));
    int e = r + BOX_PAD;
    *box = (lv_area_t){f->cx - e, f->cy - e, f->cx + e, f->cy + e};
}

int aface_draw_hands(lv_layer_t *layer, const aface_t *f, int h, int m, int s, lv_area_t *boxes, int max_boxes) {
    const style_t *st = style_of(f);
    float ang[3] = {((float)(h % 12) + (float)m / 60.0f) * 30.0f, ((float)m + (float)s / 60.0f) * 6.0f, (float)s * 6.0f};
    int n = 0;
    lv_area_t box;
    if (f->seconds && f->sec_radar) {  // drawn first: the hour and minute hands stay on top of the wedge
        draw_sweep(layer, f, &st->hand[HAND_SEC], ang[HAND_SEC] + f->sec_frac * 6.0f, &box);
        if (boxes && n < max_boxes) boxes[n++] = box;
    }
    for (int i = HAND_HOUR; i <= HAND_SEC; i++) {
        if (i == HAND_SEC && (!f->seconds || f->sec_radar)) continue;
        (i == HAND_SEC ? st->sec_draw : st->hm_draw)(layer, f, &st->hand[i], st, dir_of(ang[i]), &box);
        if (boxes && n < max_boxes) boxes[n++] = box;
    }
    hub_draw(layer, f, st, &box);
    if (boxes && n < max_boxes) boxes[n++] = box;
    return n;
}

const char *aface_style_name(int style) { return STYLE_NAMES[style >= 0 && style < AFACE_STYLE_COUNT ? style : AFACE_SIMPLE]; }

static const char *const STYLE_LABELS[AFACE_STYLE_COUNT][LANG_COUNT] = {
    I18N_PAIR("Simple", "Prosty"), I18N_PAIR("Pilot", "Pilot"), I18N_PAIR("Cockpit", "Kokpit"),
    I18N_PAIR("Diver", "Nurek"), I18N_PAIR("Railway", "Kolejowy"), I18N_PAIR("Military", "Militarny"),
    I18N_PAIR("Minimal", "Minimalny")};

const char *aface_style_label(int style) { return i18n_pick(STYLE_LABELS[style >= 0 && style < AFACE_STYLE_COUNT ? style : AFACE_SIMPLE]); }

// ---------------------------------------------------------------- stats

#define AVG_WEIGHT 64
static struct {
    bool radar_on;
    const char *radar_reason;
    uint32_t n, avg, max;
} s_stats = {.radar_reason = "not started"};

void aface_stats_radar(bool on, const char *reason) {
    const char *old = s_stats.radar_reason;
    bool changed = on != s_stats.radar_on || (old != reason && (!old || !reason || strcmp(old, reason) != 0));
    s_stats.radar_on = on;
    s_stats.radar_reason = reason;
    if (changed) ESP_LOGI(TAG, "radar analog clock %s (%s)", on ? "on" : "off", reason ? reason : "-");
}

void aface_stats_note_draw(uint32_t us) {
    if (s_stats.n == 0) s_stats.avg = us;
    else s_stats.avg = (uint32_t)((int64_t)s_stats.avg + ((int64_t)us - (int64_t)s_stats.avg) / AVG_WEIGHT);
    if (us > s_stats.max) s_stats.max = us;
    s_stats.n++;
}

void aface_stats_get(aface_stats_t *out) {
    out->radar_on = s_stats.radar_on;
    out->radar_reason = s_stats.radar_reason;
    out->hands_n = s_stats.n;
    out->hands_us_avg = s_stats.avg;
    out->hands_us_max = s_stats.max;
}
