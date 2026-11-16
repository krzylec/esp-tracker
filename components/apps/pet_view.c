#include "pet_view.h"
#include <string.h>
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "pet_sprites.h"

static const char *TAG = "pet_view";

#define PET_ZOOM 6                       // chunky pixels: 32 px art -> 192 px on screen
#define PET_SHOWN_PX (PET_PX * PET_ZOOM)
#define PET_FALLBACK_SCALE (256 * PET_ZOOM)  // LVGL scaling, used only when the two PSRAM buffers could not be allocated
#define BUF_ALIGN 64
#define TURN_MS 150               // squash to a sliver, swap the mirrored frame, grow back
#define TURN_MIN_PCT 12           // width at the middle of the turn
#define FAST_FADE_MAX_MS 200      // fades up to this long need the fast tick, longer ones are slow enough for the mid tick
#define TRIGO_ONE 32768           // lv_trigo_sin() range
#define BREATH_LEVELS 2           // the breathing sine is quantised to 2 * 2 + 1 levels: fewer redraws, still reads as a slow bob

// Why pre-expanded buffers: LVGL's transform path costs about 0.8 us per destination pixel (about 30 ms for one 192x192 sprite, twice during a
// crossfade). The sprite is expanded by nearest neighbour into a screen-size ARGB8888 buffer only when its frame or direction changes, and
// then drawn unscaled (a plain blit with opacity). Two buffers: the old frame stays in one while the new one fades in from the other.
typedef struct {
    lv_image_dsc_t dsc;   // the whole expanded sprite
    lv_image_dsc_t view;  // the same pixels cropped to the tight box (stride kept): what the image widgets show
    uint8_t *pix;
    int key;  // frame * 2 + mirrored, what the buffer holds (-1 = nothing)
} slot_t;

static slot_t s_slot[2];
static bool s_fast;     // buffers exist: unscaled drawing; false = old scaled path (no mirroring)
static int s_cur;       // slot the front layer shows
static lv_obj_t *s_front, *s_back;
static int s_cy, s_x, s_y, s_key = -1;  // key = frame * 2 + mirrored, what the front layer shows
static int s_bx0, s_by0, s_bx1, s_by1;  // tight box of the opaque art pixels over all frames and both facings (art px, end exclusive)
static bool s_fading, s_turning, s_turn_swapped;
static uint32_t s_fade_t, s_fade_dur, s_turn_t, s_fades, s_fills;
static lv_opa_t s_front_opa = LV_OPA_COVER, s_back_opa = LV_OPA_COVER;

// ---- buffers ----

static void free_slots(void)
{
    for (int i = 0; i < 2; i++) {
        heap_caps_free(s_slot[i].pix);
        memset(&s_slot[i], 0, sizeof(s_slot[i]));
    }
    s_fast = false;
}

// Allocated on the first app open and kept for the session (the widgets may still be on screen while the app closes, so freeing in
// pet_view_destroy() could leave an image pointing at freed memory). A failure leaves the scaled fallback.
static bool alloc_slots(void)
{
    if (s_fast) return true;
    const uint32_t stride = lv_draw_buf_width_to_stride(PET_SHOWN_PX, LV_COLOR_FORMAT_ARGB8888);
    const size_t size = (size_t)stride * PET_SHOWN_PX;
    for (int i = 0; i < 2; i++) {
        s_slot[i].pix = heap_caps_aligned_calloc(BUF_ALIGN, 1, size, MALLOC_CAP_SPIRAM);
        if (!s_slot[i].pix) {
            ESP_LOGW(TAG, "no PSRAM for the 2 x %u byte sprite buffers (psram_free=%u, largest=%u): scaled fallback, no mirroring", (unsigned)size,
                     (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM), (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM));
            free_slots();
            return false;
        }
        lv_image_dsc_t *d = &s_slot[i].dsc;
        d->header.magic = LV_IMAGE_HEADER_MAGIC;
        d->header.cf = LV_COLOR_FORMAT_ARGB8888;
        d->header.w = PET_SHOWN_PX;
        d->header.h = PET_SHOWN_PX;
        d->header.stride = stride;
        d->data_size = (uint32_t)size;
        d->data = s_slot[i].pix;
        s_slot[i].key = -1;
    }
    s_fast = true;
    return true;
}

// Nearest-neighbour x6 expansion of the 32x32 frame into slot `n`, mirrored while expanding for a pet facing left. One expanded row is
// built, the other five rows of the group are copies of it.
static bool fill_slot(int n, pet_frame_t frame, bool left)
{
    const lv_image_dsc_t *src = pet_frame_img(frame);
    if (!src) return false;
    slot_t *sl = &s_slot[n];
    const uint32_t stride = sl->dsc.header.stride;
    for (int y = 0; y < PET_PX; y++) {
        const lv_color32_t *srow = (const lv_color32_t *)(src->data + (size_t)y * src->header.stride);
        uint8_t *drow = sl->pix + (size_t)y * PET_ZOOM * stride;
        lv_color32_t *d = (lv_color32_t *)drow;
        for (int x = 0; x < PET_PX; x++) {
            const lv_color32_t c = srow[left ? PET_PX - 1 - x : x];
            for (int k = 0; k < PET_ZOOM; k++) *d++ = c;
        }
        for (int k = 1; k < PET_ZOOM; k++) memcpy(drow + (size_t)k * stride, drow, PET_SHOWN_PX * sizeof(lv_color32_t));
    }
    sl->key = frame * 2 + (left ? 1 : 0);
    s_fills++;
    return true;
}

// ---- tight box ----

// Why: a 32x32 frame has wide transparent margins, and every pixel of the widget is invalidated (and re-rendered and flushed) when the
// sprite moves. The box is the union over every frame of the skin in both facings, so it is symmetric around the sprite centre (the squash
// pivots there) and one box fits all frames.
static void compute_box(void)
{
    int x0 = PET_PX, y0 = PET_PX, x1 = 0, y1 = 0;
    for (int f = 0; f < PET_F_COUNT; f++) {
        const lv_image_dsc_t *img = pet_frame_img((pet_frame_t)f);
        if (!img) continue;
        for (int y = 0; y < PET_PX; y++) {
            const lv_color32_t *row = (const lv_color32_t *)(img->data + (size_t)y * img->header.stride);
            for (int x = 0; x < PET_PX; x++) {
                if (row[x].alpha == 0) continue;
                if (x < x0) x0 = x;
                if (x + 1 > x1) x1 = x + 1;
                if (y < y0) y0 = y;
                if (y + 1 > y1) y1 = y + 1;
            }
        }
    }
    if (x1 <= x0 || y1 <= y0) { x0 = y0 = 0; x1 = y1 = PET_PX; }  // nothing opaque: keep the whole frame rather than a zero-size widget
    s_bx0 = x0 < PET_PX - x1 ? x0 : PET_PX - x1;
    s_bx1 = PET_PX - s_bx0;
    s_by0 = y0;
    s_by1 = y1;
}

// Points the cropped descriptor of slot `i` at the box inside its expanded buffer.
static void set_view(slot_t *sl)
{
    const uint32_t stride = sl->dsc.header.stride;
    const size_t off = (size_t)s_by0 * PET_ZOOM * stride + (size_t)s_bx0 * PET_ZOOM * sizeof(lv_color32_t);
    sl->view = sl->dsc;
    sl->view.header.w = (uint32_t)((s_bx1 - s_bx0) * PET_ZOOM);
    sl->view.header.h = (uint32_t)((s_by1 - s_by0) * PET_ZOOM);
    sl->view.data = sl->pix + off;
    sl->view.data_size = sl->dsc.data_size - (uint32_t)off;
}

// ---- layers ----

static lv_obj_t *mk_layer(lv_obj_t *parent)
{
    lv_obj_t *i = lv_image_create(parent);
    if (s_fast) {
        lv_image_set_src(i, &s_slot[0].view);
    } else {
        lv_image_set_src(i, pet_frame_img(PET_F_IDLE_A));
        lv_image_set_scale(i, PET_FALLBACK_SCALE);
    }
    lv_image_set_antialias(i, false);
    lv_obj_remove_flag(i, LV_OBJ_FLAG_CLICKABLE);
    return i;
}

void pet_view_create(lv_obj_t *parent, int cy)
{
    alloc_slots();  // failure is logged there
    compute_box();
    for (int i = 0; i < 2; i++) {
        s_slot[i].key = -1;  // a new skin or an old frame must not be taken for the current content
        if (s_fast) set_view(&s_slot[i]);
    }
    ESP_LOGI(TAG, "sprite box %dx%d art px (%dx%d on screen) of %d", s_bx1 - s_bx0, s_by1 - s_by0, (s_bx1 - s_bx0) * PET_ZOOM,
             (s_by1 - s_by0) * PET_ZOOM, PET_PX);
    s_cur = 0;
    s_back = mk_layer(parent);
    lv_obj_add_flag(s_back, LV_OBJ_FLAG_HIDDEN);
    s_front = mk_layer(parent);
    s_cy = cy;
    s_x = s_y = -1;
    s_key = -1;
    s_fading = s_turning = s_turn_swapped = false;
    s_front_opa = s_back_opa = LV_OPA_COVER;
}

void pet_view_destroy(void)
{
    s_front = s_back = NULL;
    s_key = -1;
}

uint32_t pet_view_take_fades(void)
{
    const uint32_t n = s_fades;
    s_fades = 0;
    return n;
}

uint32_t pet_view_take_fills(void)
{
    const uint32_t n = s_fills;
    s_fills = 0;
    return n;
}

static void set_opa(lv_obj_t *o, lv_opa_t *shown, lv_opa_t v)
{
    if (*shown == v) return;
    *shown = v;
    lv_obj_set_style_opa(o, v, 0);
}

// Shows the pose's frame on the front layer. other_slot = into the idle buffer (the back layer keeps the old one, for a crossfade);
// otherwise the current buffer is refilled in place (nothing else shows it). A frame a buffer already holds is not expanded again.
static void show_frame(const pet_pose_t *p, bool other_slot)
{
    if (!s_fast) {
        lv_image_set_src(s_front, pet_frame_img(p->frame));
        return;
    }
    const int n = other_slot ? 1 - s_cur : s_cur;
    const int key = p->frame * 2 + (p->left ? 1 : 0);
    if (s_slot[n].key != key && !fill_slot(n, p->frame, p->left)) return;
    s_cur = n;
    lv_image_set_src(s_front, &s_slot[n].view);
    lv_obj_invalidate(s_front);  // same source pointer after an in-place refill: make sure the new pixels are drawn
}

static int breath_offset(const pet_pose_t *p)
{
    if (!p->breath_px || !p->breath_ms) return 0;
    const int32_t sn = lv_trigo_sin((int16_t)(p->phase_ms % p->breath_ms * 360 / p->breath_ms));
    const int32_t half = TRIGO_ONE / 2;
    const int32_t lvl = (sn * BREATH_LEVELS + (sn >= 0 ? half : -half)) / TRIGO_ONE;  // -2..2
    const int32_t v = -(int32_t)p->breath_px * lvl;                                   // up first
    return (int)((v + (v >= 0 ? BREATH_LEVELS / 2 : -BREATH_LEVELS / 2)) / BREATH_LEVELS);
}

// Top-left of the image widgets: the sprite square around (s_x, s_y), plus the tight box offset inside it (the scaled fallback keeps its
// 32 px layout box).
static int widget_x(void) { return s_x - (s_fast ? PET_SHOWN_PX : PET_PX) / 2 + (s_fast ? s_bx0 * PET_ZOOM : 0); }
static int widget_y(void) { return s_y - (s_fast ? PET_SHOWN_PX : PET_PX) / 2 + (s_fast ? s_by0 * PET_ZOOM : 0); }

// Both layers always share the position so a fade never shows a ghost offset.
static void place(const pet_pose_t *p)
{
    const int y = s_cy + p->dy + breath_offset(p);
    if (p->x == s_x && y == s_y) return;
    s_x = p->x;
    s_y = y;
    lv_obj_set_pos(s_front, widget_x(), widget_y());
    if (s_fading) lv_obj_set_pos(s_back, widget_x(), widget_y());  // hidden otherwise: begin_fade() syncs it
}

static void end_fade(void)
{
    s_fading = false;
    set_opa(s_front, &s_front_opa, LV_OPA_COVER);
    lv_obj_add_flag(s_back, LV_OBJ_FLAG_HIDDEN);
}

// The old frame stays underneath at full strength while the new one fades in on top, so there is never a dip in coverage.
static void begin_fade(const pet_pose_t *p, int key)
{
    lv_image_set_src(s_back, lv_image_get_src(s_front));
    lv_obj_set_pos(s_back, widget_x(), widget_y());  // it did not follow the moves while hidden
    s_back_opa = LV_OPA_COVER;
    lv_obj_set_style_opa(s_back, LV_OPA_COVER, 0);
    lv_obj_remove_flag(s_back, LV_OBJ_FLAG_HIDDEN);
    show_frame(p, true);
    set_opa(s_front, &s_front_opa, LV_OPA_TRANSP);
    s_key = key;
    s_fade_t = 0;
    s_fade_dur = p->fade_ms;
    s_fading = true;
    s_fades++;
}

static uint32_t fade_period(void) { return s_fade_dur <= FAST_FADE_MAX_MS ? PET_TICK_FAST_MS : PET_TICK_MID_MS; }

static uint32_t step_fade(uint32_t dt)
{
    s_fade_t += dt;
    if (s_fade_t >= s_fade_dur) { end_fade(); return 0; }
    const int u = (int)(s_fade_t * 1024 / s_fade_dur);
    const int e = u * u / 1024 * (3 * 1024 - 2 * u) / 1024;  // smoothstep
    const lv_opa_t f = (lv_opa_t)(e * 255 / 1024);
    set_opa(s_front, &s_front_opa, f);
    // the old frame lingers until the new one is mostly there, then leaves: transparent corners of the new frame do not pop
    set_opa(s_back, &s_back_opa, f < 128 ? LV_OPA_COVER : (lv_opa_t)(255 - (f - 128) * 2));
    return fade_period();
}

static void begin_turn(void)
{
    if (s_fading) end_fade();
    s_turning = true;
    s_turn_swapped = false;
    s_turn_t = 0;
    s_fades++;
}

// The squash is the only use of LVGL scaling left (a horizontal sliver for 150 ms; a cheaper effect would not hide the mirror switch).
static void set_width_pct(int pct)
{
    lv_image_set_scale_x(s_front, (s_fast ? 256 : PET_FALLBACK_SCALE) * pct / 100);
}

static uint32_t step_turn(const pet_pose_t *p, uint32_t dt)
{
    s_turn_t += dt;
    if (s_turn_t >= TURN_MS) {
        s_turning = false;
        set_width_pct(100);
        show_frame(p, false);
        s_key = p->frame * 2 + (p->left ? 1 : 0);
        return 0;
    }
    const int u = (int)(s_turn_t * 1024 / TURN_MS);
    if (u >= 512 && !s_turn_swapped) {  // narrowest point: swap to the latest frame and direction
        show_frame(p, false);
        s_key = p->frame * 2 + (p->left ? 1 : 0);
        s_turn_swapped = true;
    }
    const int d = u < 512 ? 1024 - 2 * u : 2 * u - 1024;  // 1024 at the ends, 0 in the middle
    set_width_pct(TURN_MIN_PCT + (100 - TURN_MIN_PCT) * d / 1024);
    return PET_TICK_FAST_MS;
}

static bool walk_frame(int frame) { return frame >= PET_F_WALK_0 && frame < PET_F_WALK_0 + PET_WALK_FRAMES; }

uint32_t pet_view_update(const pet_pose_t *p, uint32_t dt_ms)
{
    if (!s_front) return 0;
    const int key = p->frame * 2 + (p->left ? 1 : 0);
    if (s_key < 0) {
        show_frame(p, false);
        s_key = key;
    } else if (key != s_key && !s_turning) {
        if (p->fade_ms == 0 || (((key ^ s_key) & 1) == 0 && walk_frame(s_key >> 1) && walk_frame(p->frame))) {
            // saver (calm, no tween) or two leg frames of the same walk: a hard cut. A crossfade there would keep two layers (and an opacity
            // change per tick) alive for the whole walk without being noticeable on 4 frames of a loop.
            if (s_fading) end_fade();
            show_frame(p, false);
            s_key = key;
        } else if ((key & 1) != (s_key & 1)) {
            begin_turn();
        } else {
            begin_fade(p, key);
        }
    }
    uint32_t need = 0;
    if (s_turning) need = step_turn(p, dt_ms);
    else if (s_fading) need = step_fade(dt_ms);
    place(p);
    return need;
}
