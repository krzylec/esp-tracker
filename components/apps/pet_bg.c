// Pet background engine. The layers come from the generated table (pet_bgs_gen.c) as palette + packed pixels; LVGL cannot draw scaled I4
// here (LV_BIN_DECODER_RAM_LOAD is off), so the current day/night variant of every layer is expanded once into PSRAM: layer 0 as RGB565
// (opaque, no alpha blending, half the memory), the others as ARGB8888. Internal RAM is not used.
//
// Drawing: the display renders in two small strips and flushes each at once, so many scaled layers under the moving pet showed as a sweeping
// line. The back layers are therefore composed (pet_bg_comp.c) into ONE opaque screen-size RGB565 image that LVGL blits unscaled; they are
// recomposed only when a layer's integer offset changes. Front layers are sparse, so their images are cropped to the visible box and strips
// that miss the box cost nothing. Without PSRAM for the composite the back layers stay separate scaled widgets (the old, slower path).
//
// Motion costs frames, so it is built to cost nothing when nothing happens: one timer exists only while motion is on and the app is not the
// screensaver; it wakes slowly while the board is still. A second timer (paused when idle) runs the time-sliced composite passes.
#include "pet_bg.h"
#include <math.h>
#include <stdio.h>
#include <string.h>
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "imu.h"
#include "orient.h"
#include "misc/cache/instance/lv_image_cache.h"
#include "pet_bg_comp.h"
#include "pet_bgs.h"
#include "pet_props.h"

static const char *TAG = "pet_bg";

#define BG_ZOOM PET_COMP_ZOOM                       // art px -> screen px
#define BG_SCALE (256 * BG_ZOOM)
#define BG_SHOWN_PX (PET_BG_PX * BG_ZOOM)           // 492: wider than the 466 screen so parallax never shows an edge
#define BG_VISUAL_X0 (-13)                          // left/top edge of the scaled art on the screen at rest
#define COMP_SLICE_US 6000                          // one composite slice holds the LVGL thread at most about this long
#define COMP_SLICE_MS 10                            // pause between slices: other timers and the flush run in between
#define COMP_MIN_GAP_MS 125                         // at most 8 composite passes per second while tilting

#define PAR_MAX_PX 12                               // max parallax shift of a depth-100 layer (13 px margin per side)
#define TILT_FULL_G 0.35f                           // deviation from the rest pose that gives the full shift (about 20 degrees)
#define TILT_DEADBAND_G 0.03f                       // below this the board counts as still (sensor noise)
#define TAU_BASE_MS 8000.0f                         // rest pose follows the board slowly: a monitor-mount tilt becomes the new centre
#define TAU_SMOOTH_MS 120.0f                        // low-pass on the shift
#define SETTLED_PX 0.3f                             // filtered shift below this and no target: the tilt part is idle
#define ACTIVE_MS 83                                // about 12 Hz while the board moves
#define IDLE_MS 250                                 // still board: only drift and a tilt check, almost no work
#define BUSY_HOLD_MS 1500                           // stay fast this long after the last movement
#define DT_MAX_MS 1000
#define PAR_SIGN (-1)                               // layers shift against the tilt; flip here if it feels inverted on the board

typedef struct { int8_t m[4]; } rot_map_t;
// Screen shift axes from the sensor axes for the applied rotation (0, 90, 180, 270 degrees): sx = m0*ax + m1*ay, sy = m2*ax + m3*ay.
static const rot_map_t ROT_MAP[4] = {{{1, 0, 0, 1}}, {{0, 1, -1, 0}}, {{-1, 0, 0, -1}}, {{0, -1, 1, 0}}};

typedef struct { int x0, y0, w, h; } rect_t;

typedef struct {
    int bg;
    bool loaded, night, active;
    const pet_bg_def_t *def;
    const lv_image_dsc_t *img[PET_BG_MAX_LAYERS];
    rect_t box[PET_BG_MAX_LAYERS];                  // part of the 164 px art that img[] holds (front layers are cropped, the rest full)
    rect_t vbox[PET_BG_MAX_LAYERS];                 // art pixels that are not transparent: the only part of a layer that can change the composite
    lv_obj_t *obj[PET_BG_MAX_LAYERS][2];            // [1] = second copy of a drifting layer (tiles the wrap-around)
    pet_comp_t comp;                                // composite buffer: allocated once, kept until reboot like the layer data
    lv_obj_t *comp_obj;
    bool comp_use;                                  // back layers are shown through comp_obj (this app session)
    bool props;                                     // room props (pet_props.c) are part of the composite
    bool lamp;                                      // lamp state of the baked props (icon variant, glow)
    bool comp_dirty;                                // an offset changed since the last pass started (dirty is then not empty)
    pet_comp_rect_t dirty;                          // screen area to recompose by the next pass
    bool comp_partial;                              // the running pass covers `dirty` only, not the whole picture
    uint32_t comp_start_ms, comp_pass_us;
    lv_timer_t *comp_timer;
    int par_x[PET_BG_MAX_LAYERS], par_y[PET_BG_MAX_LAYERS], drift_px[PET_BG_MAX_LAYERS];
    uint32_t bytes;
    lv_timer_t *timer;
    uint32_t period, last_ms, busy_ms;              // busy_ms: tick of the last tilt movement (valid while busy_set)
    int64_t age_ms;                                 // active time, for the drift position
    bool busy_set, have_base;
    float base[2], filt[2];
    pet_bg_perf_t perf;
} bg_t;

static bg_t s;

int pet_bg_count(void) { return pet_bg_table_count; }

const char *pet_bg_name(int index)
{
    return (index >= 0 && index < pet_bg_table_count) ? pet_bg_table[index].name : "";
}

// ---- image data ----

static void free_img(const lv_image_dsc_t *d)
{
    if (!d) return;
    heap_caps_free((void *)d->data);
    heap_caps_free((void *)d);
}

static void free_imgs(const lv_image_dsc_t **imgs, int n)
{
    for (int i = 0; i < n; i++) {
        free_img(imgs[i]);
        imgs[i] = NULL;
    }
}

static uint16_t rgb565(lv_color32_t c)
{
    return (uint16_t)(((c.red >> 3) << 11) | ((c.green >> 2) << 5) | (c.blue >> 3));
}

// Palette index of one pixel of the packed layer data.
static inline uint8_t pixel_index(const uint8_t *px, int bpp, uint32_t x, uint32_t y)
{
    if (bpp == 8) return px[y * PET_BG_PX + x];
    const uint8_t b = px[y * (PET_BG_PX / 2) + x / 2];
    return (x & 1) ? (b & 0x0f) : (b >> 4);
}

// Smallest box holding every pixel that is not fully transparent (1x1 at the origin for an empty layer: a widget needs some size).
static rect_t visible_box(const lv_color32_t *pal, const uint8_t *px, int bpp)
{
    bool visible[256];
    const int colors = bpp == 8 ? 256 : 16;
    for (int i = 0; i < colors; i++) visible[i] = pal[i].alpha != 0;
    int x0 = PET_BG_PX, y0 = PET_BG_PX, x1 = -1, y1 = -1;
    for (int y = 0; y < PET_BG_PX; y++) {
        for (int x = 0; x < PET_BG_PX; x++) {
            if (!visible[pixel_index(px, bpp, (uint32_t)x, (uint32_t)y)]) continue;
            if (x < x0) x0 = x;
            if (x > x1) x1 = x;
            if (y < y0) y0 = y;
            if (y > y1) y1 = y;
        }
    }
    if (x1 < 0) return (rect_t){0, 0, 1, 1};
    return (rect_t){x0, y0, x1 - x0 + 1, y1 - y0 + 1};
}

// Variant v (0 day, 1 night) of a layer as an LVGL image in PSRAM. opaque = RGB565 instead of ARGB8888; crop = only the visible box
// (reported in *box) instead of the whole 164 px square. *vis is always the box of the non-transparent pixels (the whole square for an
// opaque layer).
static const lv_image_dsc_t *expand_layer(const pet_bg_layer_t *l, int v, bool opaque, bool crop, rect_t *box, rect_t *vis)
{
    const int bpp = l->bpp[v];
    const lv_color32_t *pal = (const lv_color32_t *)l->data[v];
    const uint8_t *px = l->data[v] + (bpp == 8 ? 256 : 16) * sizeof(lv_color32_t);
    const rect_t full = {0, 0, PET_BG_PX, PET_BG_PX};
    const rect_t vb = opaque ? full : visible_box(pal, px, bpp);
    const rect_t r = crop ? vb : full;
    const uint32_t unit = opaque ? sizeof(uint16_t) : sizeof(lv_color32_t);
    const size_t bytes = (size_t)r.w * r.h * unit;
    lv_image_dsc_t *d = heap_caps_calloc(1, sizeof(*d), MALLOC_CAP_SPIRAM);
    void *out = heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM);
    if (!d || !out) {
        heap_caps_free(d);
        heap_caps_free(out);
        return NULL;
    }
    for (int y = 0; y < r.h; y++) {
        for (int x = 0; x < r.w; x++) {
            const lv_color32_t c = pal[pixel_index(px, bpp, (uint32_t)(r.x0 + x), (uint32_t)(r.y0 + y))];
            if (opaque) ((uint16_t *)out)[y * r.w + x] = rgb565(c);
            else ((lv_color32_t *)out)[y * r.w + x] = c;
        }
    }
    d->header.magic = LV_IMAGE_HEADER_MAGIC;
    d->header.cf = opaque ? LV_COLOR_FORMAT_RGB565 : LV_COLOR_FORMAT_ARGB8888;
    d->header.w = (uint32_t)r.w;
    d->header.h = (uint32_t)r.h;
    d->header.stride = (uint32_t)r.w * unit;
    d->data_size = (uint32_t)bytes;
    d->data = out;
    *box = r;
    *vis = vb;
    return d;
}

// All layers of one variant, or nothing (everything allocated so far is freed on failure).
static bool expand_all(const pet_bg_def_t *def, bool night, const lv_image_dsc_t **imgs, rect_t *boxes, rect_t *vboxes, uint32_t *bytes)
{
    *bytes = 0;
    memset(imgs, 0, sizeof(imgs[0]) * PET_BG_MAX_LAYERS);
    for (int i = 0; i < def->layer_count; i++) {
        const bool front = def->layers[i].front != 0;
        if (!(imgs[i] = expand_layer(&def->layers[i], night ? 1 : 0, i == 0 && !front, front, &boxes[i], &vboxes[i]))) {
            free_imgs(imgs, PET_BG_MAX_LAYERS);
            return false;
        }
        *bytes += imgs[i]->data_size;
    }
    return true;
}

bool pet_bg_load(uint8_t bg, bool night)
{
    if (pet_bg_table_count <= 0) return false;
    if (bg >= pet_bg_table_count) bg = 0;
    if (s.loaded && s.bg == bg && s.night == night) return true;
    const pet_bg_def_t *def = &pet_bg_table[bg];
    const lv_image_dsc_t *fresh[PET_BG_MAX_LAYERS];
    rect_t boxes[PET_BG_MAX_LAYERS], vboxes[PET_BG_MAX_LAYERS];
    uint32_t bytes;
    if (!expand_all(def, night, fresh, boxes, vboxes, &bytes)) {
        ESP_LOGE(TAG, "out of PSRAM while expanding background '%s' (psram_free=%u)", def->name,
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
        return false;
    }
    const bool had = s.loaded;
    s.comp.running = false;  // a stale pass would read the images freed below
    free_imgs(s.img, PET_BG_MAX_LAYERS);
    if (had) lv_image_cache_drop(NULL);  // a new image may reuse an address the cache still knows (cache size is 0 here, cheap)
    memcpy(s.img, fresh, sizeof(fresh));
    memcpy(s.box, boxes, sizeof(boxes));
    memcpy(s.vbox, vboxes, sizeof(vboxes));
    if (!s.comp.pix) pet_comp_init(&s.comp);  // failure is logged there; the widgets then use the per-layer path
    s.bg = bg;
    s.night = night;
    s.def = def;
    s.bytes = bytes;
    s.loaded = true;
    memset(s.obj, 0, sizeof(s.obj));
    ESP_LOGI(TAG, "background '%s' (%s) expanded: %d layers, %u bytes PSRAM + %u composite, psram_free=%u", def->name, night ? "night" : "day",
             def->layer_count, (unsigned)bytes, (unsigned)s.comp.dsc.data_size, (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
    return true;
}

bool pet_bg_window_shown(void) { return s.loaded && s.comp_use && s.props && s.def->window; }

// ---- widgets ----

// Screen position of the scaled art's top-left corner for layer i (the full 164 px square; a crop adds its own offset).
static int visual_x(int i) { return BG_VISUAL_X0 + s.par_x[i] + s.drift_px[i]; }
static int visual_y(int i) { return BG_VISUAL_X0 + s.par_y[i]; }

// A back layer shown through the composite has no widget of its own.
static bool comp_layer(int i) { return s.comp_use && s.def->layers[i].front == 0; }
static bool layer_live(int i) { return s.obj[i][0] || comp_layer(i); }

static void place_layer(int i)
{
    // A scaled image keeps its unscaled layout box, centred under the scaled art: (ZOOM - 1) / 2 of its size sticks out on each side.
    const int x = visual_x(i) + BG_ZOOM * s.box[i].x0 + (BG_ZOOM - 1) * s.box[i].w / 2;
    const int y = visual_y(i) + BG_ZOOM * s.box[i].y0 + (BG_ZOOM - 1) * s.box[i].h / 2;
    lv_obj_set_pos(s.obj[i][0], x, y);
    if (s.obj[i][1]) lv_obj_set_pos(s.obj[i][1], x - BG_SHOWN_PX, y);  // the copy to the left fills the gap the drift opens
}

static lv_obj_t *make_image(lv_obj_t *parent, const lv_image_dsc_t *src)
{
    lv_obj_t *o = lv_image_create(parent);
    if (!o) return NULL;
    lv_image_set_src(o, src);
    lv_image_set_scale(o, BG_SCALE);
    lv_image_set_antialias(o, false);
    lv_obj_remove_flag(o, LV_OBJ_FLAG_CLICKABLE);  // touches must reach the pet and the lamp
    return o;
}

// ---- composite ----

static bool rect_empty(const pet_comp_rect_t *r) { return r->x1 <= r->x0 || r->y1 <= r->y0; }

static pet_comp_rect_t rect_clip(pet_comp_rect_t r)
{
    if (r.x0 < 0) r.x0 = 0;
    if (r.y0 < 0) r.y0 = 0;
    if (r.x1 > PET_COMP_SIDE) r.x1 = PET_COMP_SIDE;
    if (r.y1 > PET_COMP_SIDE) r.y1 = PET_COMP_SIDE;
    return r;
}

static void rect_merge(pet_comp_rect_t *acc, pet_comp_rect_t r)
{
    r = rect_clip(r);
    if (rect_empty(&r)) return;
    if (rect_empty(acc)) { *acc = r; return; }
    if (r.x0 < acc->x0) acc->x0 = r.x0;
    if (r.y0 < acc->y0) acc->y0 = r.y0;
    if (r.x1 > acc->x1) acc->x1 = r.x1;
    if (r.y1 > acc->y1) acc->y1 = r.y1;
}

// Screen area that layer i covers when its art square sits at (vx, vy): its non-transparent box, both tiles of a drifting layer.
static void layer_cover(int i, int vx, int vy, pet_comp_rect_t *acc)
{
    const rect_t *b = &s.vbox[i];
    const int x = vx + BG_ZOOM * b->x0, y = vy + BG_ZOOM * b->y0;
    const pet_comp_rect_t r = {x, y, x + BG_ZOOM * b->w, y + BG_ZOOM * b->h};
    rect_merge(acc, r);
    if (s.def->layers[i].drift != 0) rect_merge(acc, (pet_comp_rect_t){r.x0 - BG_SHOWN_PX, r.y0, r.x1 - BG_SHOWN_PX, r.y1});
}

// Starts a pass over `area` (the whole picture for a full pass).
static void comp_begin(bool full)
{
    pet_comp_t *c = &s.comp;
    c->n = 0;
    for (int i = 0; i < s.def->layer_count; i++) {
        if (!comp_layer(i)) continue;
        c->entry[c->n++] = (pet_comp_entry_t){s.img[i], visual_x(i), visual_y(i), BG_ZOOM};
        if (s.def->layers[i].drift != 0) c->entry[c->n++] = (pet_comp_entry_t){s.img[i], visual_x(i) - BG_SHOWN_PX, visual_y(i), BG_ZOOM};
    }
    if (s.props) c->n += pet_props_fill(&c->entry[c->n], s.lamp, s.def->window != 0);  // above the layers, never moved by parallax
    s.comp_partial = !full;
    pet_comp_begin(c, full ? pet_comp_full_rect() : s.dirty);
    s.dirty = (pet_comp_rect_t){0, 0, 0, 0};
    s.comp_dirty = false;
    s.comp_start_ms = lv_tick_get();
    s.comp_pass_us = 0;
}

// Only the recomposed rectangle is redrawn: a drifting cloud band must not repaint the whole screen.
static void invalidate_area(const pet_comp_rect_t *r)
{
    lv_area_t a;
    lv_obj_get_coords(s.comp_obj, &a);  // the layer sits at the container origin; coordinates stay correct if that ever changes
    a.x2 = a.x1 + r->x1 - 1;
    a.y2 = a.y1 + r->y1 - 1;
    a.x1 += r->x0;
    a.y1 += r->y0;
    lv_obj_invalidate_area(s.comp_obj, &a);
}

static void comp_slice(uint32_t budget_us)
{
    const int64_t t0 = esp_timer_get_time();
    const bool done = pet_comp_run(&s.comp, budget_us);
    const uint32_t us = (uint32_t)(esp_timer_get_time() - t0);
    s.comp_pass_us += us;
    if (us > s.perf.comp_slice_max) s.perf.comp_slice_max = us;
    if (!done) return;
    if (!s.comp_partial) {
        lv_obj_invalidate(s.comp_obj);
    } else if (!rect_empty(&s.comp.area)) {
        invalidate_area(&s.comp.area);
        s.perf.comp_rects++;
        s.perf.comp_rect_px_sum += (uint32_t)((s.comp.area.x1 - s.comp.area.x0) * (s.comp.area.y1 - s.comp.area.y0));
    }
    s.perf.comps++;
    s.perf.comp_us_sum += s.comp_pass_us;
    if (s.comp_pass_us > s.perf.comp_us_max) s.perf.comp_us_max = s.comp_pass_us;
}

// A whole pass at once, for the moments that are not animated (build, day/night swap, back to the static scene).
static void comp_sync(void)
{
    comp_begin(true);
    comp_slice(UINT32_MAX);
}

static void comp_tick(lv_timer_t *t)
{
    if (s.comp.running) comp_slice(COMP_SLICE_US);  // not running: a synchronous pass already finished it
    if (!s.comp.running) lv_timer_pause(t);
}

// Called from the motion timer: starts the next pass when an offset changed (rate-capped) and the slice timer is not busy.
static void comp_poll(void)
{
    if (s.comp.running || !s.comp_dirty || lv_tick_elaps(s.comp_start_ms) < COMP_MIN_GAP_MS) return;
    if (!s.comp_timer) {  // no slice timer (creation failed): compose in one go rather than freeze the sky
        comp_sync();
        return;
    }
    comp_begin(false);
    lv_timer_resume(s.comp_timer);
}

static bool build_comp(lv_obj_t *parent)
{
    if (!s.comp.pix) return false;
    lv_obj_t *o = lv_image_create(parent);
    if (!o) return false;
    lv_image_set_src(o, &s.comp.dsc);
    lv_obj_remove_flag(o, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_pos(o, 0, 0);
    s.comp_obj = o;
    s.comp_use = true;
    s.props = pet_props_init();  // failure is logged there: the room stays without rug, lamp and window
    pet_props_render_window(s.night);
    comp_sync();
    return true;
}

// Toggling the lamp swaps the lamp icon and the glow: only their rectangle is recomposed. A pass that is still in flight is cancelled
// by the new one, so its area (or the whole picture) is taken over.
void pet_bg_set_lamp(bool on)
{
    if (s.lamp == on) return;
    s.lamp = on;
    if (!s.comp_use || !s.props) return;
    const bool full = s.comp.running && !s.comp_partial;
    if (s.comp.running) rect_merge(&s.dirty, s.comp.area);
    rect_merge(&s.dirty, pet_props_lamp_rect());
    comp_begin(full);
    comp_slice(UINT32_MAX);
}

void pet_bg_build(lv_obj_t *parent, bool front)
{
    if (!s.loaded) return;
    if (!front) {
        memset(s.par_x, 0, sizeof(s.par_x));  // a fresh scene starts at rest
        memset(s.par_y, 0, sizeof(s.par_y));
        memset(s.drift_px, 0, sizeof(s.drift_px));
        if (build_comp(parent)) return;
        ESP_LOGW(TAG, "no composite image, back layers drawn one by one");
    }
    for (int i = 0; i < s.def->layer_count; i++) {
        const pet_bg_layer_t *l = &s.def->layers[i];
        if ((l->front != 0) != front) continue;
        s.obj[i][0] = make_image(parent, s.img[i]);
        if (l->drift != 0) s.obj[i][1] = make_image(parent, s.img[i]);
        if (!s.obj[i][0] || (l->drift != 0 && !s.obj[i][1])) {
            ESP_LOGW(TAG, "layer %d: widget creation failed", i);
            if (s.obj[i][0]) lv_obj_delete(s.obj[i][0]);
            if (s.obj[i][1]) lv_obj_delete(s.obj[i][1]);
            s.obj[i][0] = s.obj[i][1] = NULL;
            continue;
        }
        s.par_x[i] = s.par_y[i] = s.drift_px[i] = 0;
        place_layer(i);
    }
}

void pet_bg_set_night(bool night)
{
    if (!s.loaded || s.night == night) return;
    const lv_image_dsc_t *fresh[PET_BG_MAX_LAYERS];
    rect_t boxes[PET_BG_MAX_LAYERS], vboxes[PET_BG_MAX_LAYERS];
    uint32_t bytes;
    if (!expand_all(s.def, night, fresh, boxes, vboxes, &bytes)) {
        ESP_LOGW(TAG, "day/night swap of '%s' failed: out of PSRAM (psram_free=%u), keeping the current look", s.def->name,
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
        return;
    }
    for (int i = 0; i < s.def->layer_count; i++) {
        for (int k = 0; k < 2; k++) {
            if (s.obj[i][k]) lv_image_set_src(s.obj[i][k], fresh[i]);
        }
    }
    lv_image_cache_drop(NULL);
    free_imgs(s.img, PET_BG_MAX_LAYERS);  // no widget references the old images any more
    memcpy(s.img, fresh, sizeof(fresh));
    memcpy(s.box, boxes, sizeof(boxes));  // the visible box of a front layer can differ between day and night
    memcpy(s.vbox, vboxes, sizeof(vboxes));
    for (int i = 0; i < s.def->layer_count; i++) {
        if (s.obj[i][0]) place_layer(i);
    }
    if (s.props) pet_props_render_window(night);  // the window's sky and sun/moon follow the schedule
    if (s.comp_use) comp_sync();  // restarts a pass that was in flight: its entries pointed at the freed images
    s.bytes = bytes;
    s.night = night;
    ESP_LOGI(TAG, "'%s' switched to %s", s.def->name, night ? "night" : "day");
}

// ---- motion ----

// Moves the tilt filter one step. Returns true while the board moves or the shift still settles.
static bool update_tilt(uint32_t dt)
{
    float a[3];
    if (!imu_get_accel(a)) return false;  // no sensor: the scene stays centred (drift still works)
    orient_status_t o;
    orient_get(&o);
    const int8_t *m = ROT_MAP[(o.applied_deg / 90) & 3].m;
    const float sensor[2] = {PAR_SIGN * (m[0] * a[0] + m[1] * a[1]), PAR_SIGN * (m[2] * a[0] + m[3] * a[1])};
    const float k_base = dt / (dt + TAU_BASE_MS), k_smooth = dt / (dt + TAU_SMOOTH_MS);
    bool busy = false;
    for (int ax = 0; ax < 2; ax++) {
        if (!s.have_base) s.base[ax] = sensor[ax];
        else s.base[ax] += k_base * (sensor[ax] - s.base[ax]);
        float dev = sensor[ax] - s.base[ax];
        if (fabsf(dev) < TILT_DEADBAND_G) dev = 0;
        else dev -= copysignf(TILT_DEADBAND_G, dev);
        float target = dev * (PAR_MAX_PX / TILT_FULL_G);
        if (target > PAR_MAX_PX) target = PAR_MAX_PX;
        if (target < -PAR_MAX_PX) target = -PAR_MAX_PX;
        s.filt[ax] += k_smooth * (target - s.filt[ax]);
        if (target != 0 || fabsf(s.filt[ax]) > SETTLED_PX) busy = true;
    }
    s.have_base = true;
    return busy;
}

// Drift in whole art pixels (3 screen px): the position changes only when the integer art offset does, so a slow cloud layer
// recomposes every few seconds instead of on every screen pixel. Not accumulated per tick: no rounding loss.
static int drift_position(int16_t drift_art_per_min)
{
    const int64_t art = (int64_t)drift_art_per_min * s.age_ms / 60000;
    return (int)((((art % PET_BG_PX) + PET_BG_PX) % PET_BG_PX) * BG_ZOOM);
}

static void update_layers(void)
{
    for (int i = 0; i < s.def->layer_count; i++) {
        if (!layer_live(i)) continue;
        const pet_bg_layer_t *l = &s.def->layers[i];
        const int nx = (int)lrintf(s.filt[0] * l->depth / 100.0f), ny = (int)lrintf(s.filt[1] * l->depth / 100.0f);
        const int nd = l->drift ? drift_position(l->drift) : 0;
        if (nx == s.par_x[i] && ny == s.par_y[i] && nd == s.drift_px[i]) continue;
        const int old_vx = visual_x(i), old_vy = visual_y(i);
        s.par_x[i] = nx;
        s.par_y[i] = ny;
        s.drift_px[i] = nd;
        if (comp_layer(i)) {
            // Old and new cover of the layer: only these rows/columns can look different. Picked up by comp_poll(), never composed here.
            layer_cover(i, old_vx, old_vy, &s.dirty);
            layer_cover(i, visual_x(i), visual_y(i), &s.dirty);
            s.comp_dirty = !rect_empty(&s.dirty);
        } else {
            place_layer(i);
            s.perf.updates++;
        }
    }
}

static void bg_tick(lv_timer_t *t)
{
    (void)t;
    const int64_t t0 = esp_timer_get_time();
    const uint32_t now = lv_tick_get();
    uint32_t dt = lv_tick_elaps(s.last_ms);
    s.last_ms = now;
    if (dt > DT_MAX_MS) dt = DT_MAX_MS;
    s.age_ms += dt;
    s.perf.wakeups++;
    if (update_tilt(dt)) {
        s.busy_ms = now;
        s.busy_set = true;
    }
    update_layers();
    if (s.comp_use) comp_poll();
    const uint32_t want = (s.busy_set && lv_tick_elaps(s.busy_ms) < BUSY_HOLD_MS) ? ACTIVE_MS : IDLE_MS;
    if (want != s.period) {
        lv_timer_set_period(s.timer, want);
        s.period = want;
    }
    const uint32_t us = (uint32_t)(esp_timer_get_time() - t0);
    s.perf.us_sum += us;
    if (us > s.perf.us_max) s.perf.us_max = us;
}

static bool has_motion(void)
{
    for (int i = 0; s.loaded && i < s.def->layer_count; i++) {
        if (layer_live(i) && (s.def->layers[i].depth > 0 || s.def->layers[i].drift != 0)) return true;
    }
    return false;
}

// Static composition: offsets back to 0 (one move per displaced widget layer, one composite pass for the back layers).
static void reset_offsets(void)
{
    for (int i = 0; s.loaded && i < s.def->layer_count; i++) {
        if (!layer_live(i) || (!s.par_x[i] && !s.par_y[i] && !s.drift_px[i])) continue;
        s.par_x[i] = s.par_y[i] = s.drift_px[i] = 0;
        if (comp_layer(i)) s.comp_dirty = true;
        else place_layer(i);
    }
    if (s.comp_use && (s.comp_dirty || s.comp.running)) comp_sync();
}

static void stop_timers(void)
{
    if (s.timer) {
        lv_timer_delete(s.timer);
        s.timer = NULL;
    }
    if (s.comp_timer) {
        lv_timer_delete(s.comp_timer);
        s.comp_timer = NULL;
    }
}

void pet_bg_set_active(bool active)
{
    if (active == s.active) return;
    s.active = active;
    if (active && has_motion()) {
        s.age_ms = 0;
        s.have_base = false;
        s.busy_set = false;
        s.filt[0] = s.filt[1] = 0;
        s.last_ms = lv_tick_get();
        s.period = IDLE_MS;
        s.timer = lv_timer_create(bg_tick, IDLE_MS, NULL);
        if (!s.timer) ESP_LOGW(TAG, "motion timer creation failed, background stays still");
        if (s.timer && s.comp_use) {
            s.comp_timer = lv_timer_create(comp_tick, COMP_SLICE_MS, NULL);
            if (s.comp_timer) lv_timer_pause(s.comp_timer);  // runs only while a pass is in flight
            else ESP_LOGW(TAG, "composite slice timer creation failed, passes run in one go");
        }
    } else if (!active) {
        stop_timers();
        reset_offsets();
    }
}

void pet_bg_close(void)
{
    stop_timers();
    s.comp.running = false;
    s.comp_obj = NULL;
    s.comp_use = false;
    s.props = false;
    s.comp_dirty = false;
    s.dirty = (pet_comp_rect_t){0, 0, 0, 0};
    s.active = false;
    memset(s.obj, 0, sizeof(s.obj));
    memset(s.par_x, 0, sizeof(s.par_x));
    memset(s.par_y, 0, sizeof(s.par_y));
    memset(s.drift_px, 0, sizeof(s.drift_px));
}

void pet_bg_perf_take(pet_bg_perf_t *out)
{
    if (!out) return;
    *out = s.perf;
    memset(&s.perf, 0, sizeof(s.perf));
}

int pet_bg_diag(char *buf, size_t n)
{
    if (!buf || n == 0) return 0;
    int len = snprintf(buf, n, "\"bg_rt\":{\"loaded\":%d,\"layers\":%d,\"bytes\":%u,\"comp_bytes\":%u,\"comp_use\":%d,\"props\":%d,\"night\":%d,\"motion_running\":%d,\"period_ms\":%u}",
                       s.loaded, s.loaded ? s.def->layer_count : 0, (unsigned)s.bytes, (unsigned)s.comp.dsc.data_size, s.comp_use, s.props, s.night,
                       s.timer != NULL, (unsigned)s.period);
    if (len < 0) { buf[0] = 0; return 0; }
    return len >= (int)n ? (int)n - 1 : len;
}
