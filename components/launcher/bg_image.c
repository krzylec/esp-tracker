// Background pictures: slot manager. One LVGL image object sits at the very bottom of the radar or the home screen. Its picture is
// read from flash and decoded by a short-lived task (internal-RAM stack: it reads flash), then handed to the LVGL thread, which
// only draws it. A GIF is advanced by an LVGL timer, one frame per tick (decoding one frame of <= 240x240 takes a few ms), at a
// capped rate: BG_GIF_FPS_AWAKE / BG_GIF_FPS_SAVER. Only one picture is in memory at a time (the one on the screen). A frame
// refreshes only the rectangle it changed.
//
// The radar canvas above the picture: over a PNG it blends additively through LVGL; over a GIF the CPU composes the radar with the
// frame (bg_comp.c) into one opaque image that LVGL only copies, which is much cheaper than blending the canvas per refresh.
//
// Memory: PNG up to 868 KB (ARGB8888, 466x466; 434 KB when opaque), GIF canvas up to 115 KB (240x240) + the file (<= 1 MB) + 24 KB
// decoder state + 115 KB radar composite, all PSRAM. Internal RAM: the loader task stack (10 KB) only while it runs.
#include <stdio.h>
#include <string.h>
#include "bg_internal.h"
#include "launcher_internal.h"
#include "bsp/esp-bsp.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "bg_image";

#define BG_GIF_FPS_AWAKE 15
#define BG_GIF_FPS_SAVER 8
#define GIF_POLL_MS 8         // the previous frame is not on the glass yet: look again this soon
#define GIF_PENDING_MAX_US 1000000  // a refresh that never reports ready must not freeze the animation
#define GIF_RESYNC_US 2000000 // a tick this late (screen off, stalled system) restarts the schedule instead of counting drops
#define GIF_STAT_MS 2000      // diagnostics window
#define GIF_LOG_MS 10000      // one log line per this much playing time
#define GIF_MAX_FAILS 3       // consecutive frame errors before the animation stops
#define LOAD_STACK 10240
#define LOAD_PRIO 2
#define RETRY_MS 1500         // the flash partition is mounted a little after the home screen is built
#define RETRY_MAX 20

typedef enum { ST_NONE, ST_LOADING, ST_READY, ST_FAILED } state_t;

typedef struct {
    uint32_t gen;                // the request this result answers
    int slot;
    bool ok, retry;              // retry: the storage is not mounted yet
    bool missing;                // the slot is on but has no file: nothing to show, not an error
    bg_kind_t kind;
    char err[BG_ERR_LEN];
    lv_image_dsc_t dsc;          // PNG pixels (owned until installed)
    bg_gif_t *gif;               // GIF (owned until installed)
    uint16_t w, h, frames;
    uint32_t bytes, ms;
} load_t;

typedef struct {
    bool known;                  // checked at least once since boot
    bool ok;
    char err[BG_ERR_LEN];
    uint16_t w, h, frames;
} slot_stat_t;

// what is on the screen (LVGL thread only, except `busy`)
static struct {
    lv_obj_t *scr, *obj, *over;
    bg_scene_t scene;
    bool saver;
    int slot;                    // slot being loaded / shown, -1 = none
    state_t state;
    uint32_t gen;                // bumped whenever the content is dropped: late loader results are stale
    volatile bool busy;          // a loader task is running
    bool reload_pending;         // start the loader again when the running one is done
    lv_image_dsc_t dsc;
    bg_gif_t *gif;
    lv_timer_t *timer;
    uint8_t gif_fail;
    bool blend_on;               // the overlay blends additively (and must not be taken for a cover of the picture)
    uint8_t opa;                 // the picture's dimming (image opa)
    // GIF pacing: frames are due on a fixed grid (due_us), the refresh events tell when a frame has reached the glass
    lv_display_t *disp;          // refresh events are tracked while set
    bool pending;                // a frame was invalidated and its refresh has not finished
    int64_t pend_us, refr_t0_us, due_us;
    struct {
        int64_t t0_us;           // start of the diagnostics window
        uint32_t frames, refr_n, log_ms;
        int64_t decode_us, refr_us, interval_us, comp_us, area_px;
    } win;
    int retries;
} s = {.slot = -1};

static slot_stat_t s_stat[BG_SLOTS];
static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;
static volatile uint32_t s_loads, s_fail, s_rejected;
// GIF diagnostics of the last window (written by the LVGL thread, read by the HTTP handler: single words)
static volatile uint32_t s_fps_x10, s_target_x10, s_decode_ms, s_frame_ms, s_refr_ms, s_dropped;
static volatile uint32_t s_area_px, s_comp_us, s_radar_comp_us;
// how the radar canvas meets the picture, see bg_diag_t::radar_composite
typedef enum { RC_NONE, RC_ADDITIVE, RC_PRECOMPOSED } rc_mode_t;
static const char *const RC_NAME[] = {[RC_NONE] = "none", [RC_ADDITIVE] = "additive", [RC_PRECOMPOSED] = "precomposed"};
static volatile rc_mode_t s_rc_mode;
static lv_timer_t *s_retry;

static void reconcile(bool force);

// ---------- status ----------
static void stat_set(int slot, bool ok, const char *err, uint16_t w, uint16_t h, uint16_t frames)
{
    portENTER_CRITICAL(&s_mux);
    slot_stat_t *t = &s_stat[slot];
    t->known = true;
    t->ok = ok;
    strlcpy(t->err, ok ? "" : err, sizeof(t->err));
    t->w = w;
    t->h = h;
    t->frames = frames;
    portEXIT_CRITICAL(&s_mux);
}

static void stat_clear(int slot)
{
    portENTER_CRITICAL(&s_mux);
    memset(&s_stat[slot], 0, sizeof(s_stat[slot]));
    portEXIT_CRITICAL(&s_mux);
}

static const char *kind_name(bg_kind_t k) { return k == BG_KIND_PNG ? "png" : k == BG_KIND_GIF ? "gif" : ""; }

void bg_image_info(int slot, bg_info_t *o)
{
    memset(o, 0, sizeof(*o));
    o->kind = "";
    o->ok = true;
    if (slot < 0 || slot >= BG_SLOTS) return;
    size_t bytes = 0;
    const bg_kind_t k = bg_store_find(slot, &bytes);
    if (k == BG_KIND_NONE) return;
    o->present = true;
    o->kind = kind_name(k);
    o->bytes = (uint32_t)bytes;
    slot_stat_t t;
    portENTER_CRITICAL(&s_mux);
    t = s_stat[slot];
    portEXIT_CRITICAL(&s_mux);
    if (t.known) {
        o->ok = t.ok;
        strlcpy(o->err, t.err, sizeof(o->err));
        o->w = t.w;
        o->h = t.h;
        o->frames = t.frames;
        return;
    }
    uint8_t hdr[BG_HDR_LEN];  // not loaded since boot: the size is in the file header, the frame count is not known yet
    char e[BG_ERR_LEN];
    uint16_t w = 0, h = 0;
    if (bg_store_peek(slot, hdr) && (k == BG_KIND_PNG ? bg_png_check_header(hdr, &w, &h, e) : bg_gif_check_header(hdr, &w, &h, e))) {
        o->w = w;
        o->h = h;
    }
    o->frames = k == BG_KIND_PNG ? 1 : 0;
}

void bg_image_quota(bg_quota_t *o) { bg_store_usage(o); }

void bg_image_diag(bg_diag_t *o)
{
    o->loads = s_loads;
    o->decode_fail = s_fail;
    o->rejected = s_rejected;
    o->gif_fps_x10 = s_fps_x10;
    o->gif_target_fps_x10 = s_target_x10;
    o->gif_decode_ms = s_decode_ms;
    o->gif_frame_ms = s_frame_ms;
    o->gif_refr_ms = s_refr_ms;
    o->gif_dropped = s_dropped;
    o->radar_composite = RC_NAME[s_rc_mode];
    o->gif_area_px = s_area_px;
    o->gif_comp_us = s_comp_us;
    o->radar_comp_us = s_radar_comp_us;
    o->active_slot = (int8_t)(s.state == ST_READY ? s.slot : -1);
}

// A finished load or upload check: log it and keep it for the status.
static void record(const load_t *r, bool upload)
{
    if (r->retry || r->missing) return;
    if (r->ok) {
        stat_set(r->slot, true, "", r->w, r->h, r->frames);
        ESP_LOGI(TAG, "slot %d: %s %ux%u, %u bytes, %u frame(s), %s %u ms", r->slot, kind_name(r->kind), r->w, r->h, (unsigned)r->bytes,
                 r->frames, upload ? "checked in" : "decoded in", (unsigned)r->ms);
        if (!upload) s_loads++;
        return;
    }
    stat_set(r->slot, false, r->err, 0, 0, 0);
    ESP_LOGW(TAG, "slot %d: %s: %s", r->slot, upload ? "upload rejected" : "load failed", r->err);
    if (upload) s_rejected++; else s_fail++;
}

// ---------- loading (worker side) ----------
static void free_load(load_t *r)
{
    if (r->gif) bg_gif_free(r->gif);
    else if (r->dsc.data) heap_caps_free((void *)r->dsc.data);
    heap_caps_free(r);
}

// Reads and decodes the slot's file into `r`. Runs in a task with an internal stack (it reads flash).
static void run_load(load_t *r)
{
    const int64_t t0 = esp_timer_get_time();
    if (!bg_store_ready()) {
        r->retry = true;
        snprintf(r->err, sizeof(r->err), "flash storage is not mounted yet");
        return;
    }
    uint8_t *data = NULL;
    size_t len = 0;
    const esp_err_t e = bg_store_read(r->slot, &r->kind, &data, &len, r->err);
    if (e != ESP_OK) {
        r->missing = e == ESP_ERR_NOT_FOUND;
        return;
    }
    r->bytes = (uint32_t)len;
    if (r->kind == BG_KIND_PNG) {
        r->ok = bg_png_decode(data, len, &r->dsc, r->err);
        heap_caps_free(data);
        r->frames = 1;
    } else {
        r->gif = bg_gif_open(data, len, r->err);  // owns `data` on success
        r->ok = r->gif != NULL;
        if (!r->ok) heap_caps_free(data);
    }
    if (r->ok) {
        const lv_image_dsc_t *d = r->gif ? bg_gif_canvas(r->gif) : &r->dsc;
        r->w = (uint16_t)d->header.w;
        r->h = (uint16_t)d->header.h;
        if (r->gif) r->frames = bg_gif_frames(r->gif);
    }
    r->ms = (uint32_t)((esp_timer_get_time() - t0) / 1000);
}

static void deliver_cb(void *arg);

static void load_task(void *arg)
{
    load_t *r = arg;
    run_load(r);
    bool queued = false;
    if (bsp_display_lock(-1) == ESP_OK) {
        queued = lv_async_call(deliver_cb, r) == LV_RESULT_OK;
        bsp_display_unlock();
    }
    if (!queued) {  // the LVGL thread cannot be reached: drop the result
        free_load(r);
        s.busy = false;
    }
    vTaskDelete(NULL);
}

// ---------- display side (LVGL thread) ----------
// Without a composite (PNG pictures) the overlay (radar canvas) blends additively through the IMAGE's own blend mode: LVGL then
// draws it straight into the strip being rendered. A style blend mode would instead send the whole object through a temporary
// layer (allocate, draw, blend, free) for every 8-line strip of every refresh, which costs more than the picture itself. The cover
// check must say "not covering" meanwhile: the canvas is opaque RGB565, so LVGL would otherwise skip drawing the picture under it.
static void over_cover_cb(lv_event_t *e)
{
    if (s.blend_on) lv_event_set_cover_res(e, LV_COVER_RES_NOT_COVER);
}

static void set_overlay_blend(bool on)
{
    s.blend_on = on;
    if (s.over) lv_image_set_blend_mode(s.over, on ? LV_BLEND_MODE_ADDITIVE : LV_BLEND_MODE_NORMAL);
}

// Decides how the radar canvas meets the picture on the screen: a GIF gets the CPU composite (the canvas then stays a plain opaque
// image under it), everything else, or a GIF the composite cannot be made for, the additive blend of the canvas.
static void overlay_update(void)
{
    const bool shown = s.state == ST_READY && s.over;
    const bool comp = shown && s.gif && bg_comp_open(lv_obj_get_parent(s.over), s.obj, s.over, bg_gif_canvas(s.gif), s.opa);
    if (!comp) bg_comp_close();
    set_overlay_blend(shown && !comp);
    s_rc_mode = comp ? RC_PRECOMPOSED : shown ? RC_ADDITIVE : RC_NONE;
}

static uint32_t min_period_ms(void) { return 1000u / (s.saver ? BG_GIF_FPS_SAVER : BG_GIF_FPS_AWAKE); }

static void free_content(void)
{
    if (s.gif) bg_gif_free(s.gif);
    else if (s.dsc.data) heap_caps_free((void *)s.dsc.data);
    s.gif = NULL;
    memset(&s.dsc, 0, sizeof(s.dsc));
}

// Refresh events of the display: they tell when the frame reached the glass and how long a refresh (render + flush) takes.
static void refr_event_cb(lv_event_t *e)
{
    const int64_t now = esp_timer_get_time();
    if (lv_event_get_code(e) == LV_EVENT_REFR_START) {
        s.refr_t0_us = now;
        return;
    }
    s.pending = false;
    if (s.refr_t0_us) {
        s.win.refr_us += now - s.refr_t0_us;
        s.win.refr_n++;
        s.refr_t0_us = 0;
    }
}

static void gif_stats_clear(void)
{
    memset(&s.win, 0, sizeof(s.win));
    s_fps_x10 = s_target_x10 = s_decode_ms = s_frame_ms = s_refr_ms = 0;  // s_dropped counts since boot
    s_area_px = s_comp_us = s_radar_comp_us = 0;
}

// One more frame shown: closes the diagnostics window every GIF_STAT_MS (published in the status) and logs about every GIF_LOG_MS.
// `comp_us`: composite time of this frame, `area_px`: the area it refreshes.
static void gif_stats_frame(int64_t now_us, int64_t decode_us, int64_t interval_us, int64_t comp_us, uint32_t area_px)
{
    if (!s.win.t0_us) s.win.t0_us = now_us;
    s.win.frames++;
    s.win.decode_us += decode_us;
    s.win.interval_us += interval_us;
    s.win.comp_us += comp_us;
    s.win.area_px += area_px;
    const int64_t el = now_us - s.win.t0_us;
    if (el < GIF_STAT_MS * 1000LL) return;
    const int64_t n = s.win.frames;
    s_fps_x10 = (uint32_t)(n * 10000000LL / el);
    s_target_x10 = (uint32_t)(n * 10000000LL / s.win.interval_us);
    s_frame_ms = (uint32_t)(el / 1000 / n);
    s_decode_ms = (uint32_t)(s.win.decode_us / 1000 / n);
    s_refr_ms = s.win.refr_n ? (uint32_t)(s.win.refr_us / 1000 / s.win.refr_n) : 0;
    s_area_px = (uint32_t)(s.win.area_px / n);
    s_comp_us = (uint32_t)(s.win.comp_us / n);
    uint32_t radar_calls, radar_us;
    bg_comp_take_radar_stats(&radar_calls, &radar_us);
    s_radar_comp_us = radar_calls ? radar_us / radar_calls : 0;
    s.win.log_ms += (uint32_t)(el / 1000);
    const bool log_now = s.win.log_ms >= GIF_LOG_MS;
    if (log_now)
        ESP_LOGI(TAG, "slot %d GIF: %u.%u fps (target %u.%u), frame %u ms, decode %u ms, refresh %u ms, dropped %u; radar %s, area %u px, "
                 "frame composite %u us, radar composite %u us x%u", s.slot,
                 (unsigned)(s_fps_x10 / 10), (unsigned)(s_fps_x10 % 10), (unsigned)(s_target_x10 / 10), (unsigned)(s_target_x10 % 10),
                 (unsigned)s_frame_ms, (unsigned)s_decode_ms, (unsigned)s_refr_ms, (unsigned)s_dropped, RC_NAME[s_rc_mode],
                 (unsigned)s_area_px, (unsigned)s_comp_us, (unsigned)s_radar_comp_us, (unsigned)radar_calls);
    const uint32_t log_ms = log_now ? 0 : s.win.log_ms;
    memset(&s.win, 0, sizeof(s.win));
    s.win.log_ms = log_ms;
}

// Stops the GIF timer and the refresh tracking.
static void gif_stop(void)
{
    if (s.timer) {
        lv_timer_delete(s.timer);
        s.timer = NULL;
    }
    if (s.disp) {
        lv_display_remove_event_cb_with_user_data(s.disp, refr_event_cb, NULL);
        s.disp = NULL;
    }
    s.pending = false;
    s.refr_t0_us = 0;
    gif_stats_clear();
}

// Drops the picture (and the GIF timer); the object stays, hidden. Results of a running loader become stale.
static void unload(void)
{
    s.gen++;
    gif_stop();
    if (s.obj) {
        lv_image_set_src(s.obj, NULL);
        lv_obj_add_flag(s.obj, LV_OBJ_FLAG_HIDDEN);
    }
    free_content();
    s.slot = -1;
    s.state = ST_NONE;
    s.reload_pending = false;
    overlay_update();  // nothing shown: the composite goes, the canvas is plain again
}

// Shows a decoded frame: composes the radar with it (GIF under the radar canvas) and refreshes the rectangle the frame changed.
// Returns the composite time in microseconds.
static int64_t gif_show(const lv_area_t *da)
{
    int64_t comp_us = 0;
    if (bg_comp_active()) {
        const int64_t t0 = esp_timer_get_time();
        bg_comp_gif_changed(da);
        comp_us = esp_timer_get_time() - t0;
    }
    lv_area_t o;
    lv_obj_get_coords(s.obj, &o);  // with the layout shifts (fit offset, drift)
    const lv_area_t a = {o.x1 + da->x1, o.y1 + da->y1, o.x1 + da->x2, o.y1 + da->y2};
    lv_obj_invalidate_area(s.obj, &a);  // LVGL draws the topmost object covering it: the composite, or the canvas blended over the GIF
    return comp_us;
}

// One frame per grid slot (due_us + n * interval, interval = the slower of the mode's cap and the frame's own delay). The timer
// is set to the next slot counted from this tick's start, so decoding time is inside the period, not added to it. A frame that
// overruns its slot costs the slots it used (counted as dropped) and the grid moves on: no catching up in a burst. While the
// previous frame has not finished refreshing nothing is decoded, so frames never pile up behind a slow flush.
static void gif_tick(lv_timer_t *t)
{
    if (s.state != ST_READY || !s.gif || !s.obj) {
        lv_timer_pause(t);
        return;
    }
    if (lv_screen_active() != s.scr || pixel_clean_active()) {  // not on the glass: keep the frame, do not decode
        s.due_us = 0;
        return;
    }
    const int64_t now = esp_timer_get_time();
    if (s.pending && now - s.pend_us < GIF_PENDING_MAX_US) {
        lv_timer_set_period(t, GIF_POLL_MS);
        return;
    }
    if (s.due_us == 0 || now - s.due_us > GIF_RESYNC_US) s.due_us = now;
    uint32_t delay = 0;
    if (!bg_gif_next(s.gif, &delay)) {
        s_fail++;
        if (++s.gif_fail >= GIF_MAX_FAILS) {
            ESP_LOGW(TAG, "slot %d: GIF playback stopped after %d decode errors", s.slot, GIF_MAX_FAILS);
            stat_set(s.slot, false, "GIF frame decode failed", s.dsc.header.w, s.dsc.header.h, bg_gif_frames(s.gif));
            lv_timer_pause(t);
        } else {
            lv_timer_set_period(t, min_period_ms());
        }
        return;
    }
    const int64_t decoded = esp_timer_get_time();
    s.gif_fail = 0;
    lv_area_t da;
    int64_t comp_us = 0;
    uint32_t area_px = 0;
    if (bg_gif_take_dirty(s.gif, &da)) {  // a frame that changed nothing starts no refresh to wait for
        comp_us = gif_show(&da);
        area_px = (uint32_t)((da.x2 - da.x1 + 1) * (da.y2 - da.y1 + 1));
        s.pending = s.disp != NULL;
        s.pend_us = esp_timer_get_time();
    }
    const int64_t done = esp_timer_get_time();
    const uint32_t min_ms = min_period_ms();
    const int64_t interval = (int64_t)(delay > min_ms ? delay : min_ms) * 1000;
    const int64_t extra = (done - s.due_us) / interval;  // whole slots this frame used up besides its own
    if (extra > 0) s_dropped += (uint32_t)extra;
    s.due_us += (extra + 1) * interval;
    const int64_t wait_ms = (s.due_us - now + 999) / 1000;
    lv_timer_set_period(t, wait_ms < 1 ? 1 : (uint32_t)wait_ms);
    gif_stats_frame(done, decoded - now, interval, comp_us, area_px);
}

static void install(load_t *r)
{
    if (r->gif) {
        s.gif = r->gif;
        r->gif = NULL;
        s.dsc = *bg_gif_canvas(s.gif);
    } else {
        s.dsc = r->dsc;
        r->dsc.data = NULL;
    }
    lv_image_set_src(s.obj, &s.dsc);
    lv_obj_set_size(s.obj, s.dsc.header.w, s.dsc.header.h);
    lv_obj_align(s.obj, LV_ALIGN_CENTER, 0, 0);
    lv_obj_remove_flag(s.obj, LV_OBJ_FLAG_HIDDEN);
    s.state = ST_READY;
    lv_obj_update_layout(s.obj);  // the composite and the frame areas read the coordinates
    overlay_update();
    if (s.gif) {
        s.gif_fail = 0;
        s.due_us = 0;
        gif_stats_clear();
        lv_display_t *d = lv_obj_get_display(s.obj);
        if (lv_display_add_event_cb(d, refr_event_cb, LV_EVENT_REFR_START, NULL) &&
            lv_display_add_event_cb(d, refr_event_cb, LV_EVENT_REFR_READY, NULL)) {
            s.disp = d;
        } else {  // without the events a frame cannot be told from a pending one: pace by time only
            lv_display_remove_event_cb_with_user_data(d, refr_event_cb, NULL);
            ESP_LOGW(TAG, "refresh events not available: GIF paced by time only");
        }
        s.timer = lv_timer_create(gif_tick, min_period_ms(), NULL);
    }
}

static void retry_cb(lv_timer_t *t)
{
    s_retry = NULL;  // one-shot: LVGL deletes it after this call
    reconcile(true);
}

static void start_load(int slot)
{
    load_t *r = heap_caps_calloc(1, sizeof(*r), MALLOC_CAP_SPIRAM);
    if (!r) {
        s.state = ST_FAILED;
        s_fail++;
        stat_set(slot, false, "out of memory", 0, 0, 0);
        ESP_LOGW(TAG, "slot %d: load failed: out of memory", slot);
        return;
    }
    r->gen = s.gen;
    r->slot = slot;
    s.busy = true;
    if (xTaskCreate(load_task, "bgload", LOAD_STACK, r, LOAD_PRIO, NULL) != pdPASS) {
        s.busy = false;
        heap_caps_free(r);
        s.state = ST_FAILED;
        s_fail++;
        stat_set(slot, false, "cannot start the loader task (internal RAM low)", 0, 0, 0);
        ESP_LOGW(TAG, "slot %d: load failed: no internal RAM for the loader task", slot);
    }
}

static void deliver_cb(void *arg)
{
    load_t *r = arg;
    s.busy = false;
    record(r, false);
    const bool current = s.obj && r->gen == s.gen && s.state == ST_LOADING && r->slot == s.slot;
    if (current && r->ok) {
        install(r);
    } else if (current) {
        s.state = ST_FAILED;
        if (r->retry && s.retries < RETRY_MAX && !s_retry) {  // storage not mounted yet: ask again shortly
            s.retries++;
            s_retry = lv_timer_create(retry_cb, RETRY_MS, NULL);
            if (s_retry) lv_timer_set_repeat_count(s_retry, 1);
        }
    }
    free_load(r);
    if (s.reload_pending && s.obj) {  // the request changed while the loader ran
        s.reload_pending = false;
        if (s.state == ST_LOADING) start_load(s.slot);
    }
}

// Decides what the slot of the current scene and state should show: nothing (off), the loaded picture (only dim / saver rate
// updated) or a new load (`force`, or another slot).
static void reconcile(bool force)
{
    if (!s.obj) return;
    ui_cfg_t u;
    uicfg_get(&u);
    const int slot = (int)s.scene * 2 + (s.saver ? 1 : 0);
    if (!((u.bg_on >> slot) & 1)) {
        if (s.state != ST_NONE) unload();
        return;
    }
    s.opa = (uint8_t)(u.bg_dim[slot] * 255 / 100);
    lv_obj_set_style_image_opa(s.obj, s.opa, 0);
    bg_comp_set_dim(s.opa);  // the composite carries the dimming itself
    if (!force && s.slot == slot && s.state != ST_NONE) {
        if (s.timer) {  // the saver changes the rate: start the slot grid again
            s.due_us = 0;
            lv_timer_set_period(s.timer, min_period_ms());
        }
        return;
    }
    unload();
    if (force) s.retries = 0;
    s.slot = slot;
    s.state = ST_LOADING;
    if (s.busy) s.reload_pending = true;  // one loader at a time: it starts when the running one is done
    else start_load(slot);
}

// ---------- objects ----------
static void obj_deleted_cb(lv_event_t *e)
{
    if (lv_event_get_target(e) != s.obj) return;
    s.obj = NULL;  // the object is going away: touch only our own state
    s.scr = NULL;
    gif_stop();
    s.gen++;
    free_content();
    s.slot = -1;
    s.state = ST_NONE;
    s.reload_pending = false;
    bg_comp_detach();  // its image dies with the screen; the GIF pixels are gone now
    set_overlay_blend(false);
    s_rc_mode = RC_NONE;
}

static void over_deleted_cb(lv_event_t *e)
{
    if (lv_event_get_target(e) != s.over) return;
    s.over = NULL;
    bg_comp_detach();  // the canvas pixels go with it
}

static void drop_instance(void)
{
    unload();
    if (s.obj) lv_obj_delete(s.obj);  // obj_deleted_cb clears s.obj
    s.obj = NULL;
    s.over = NULL;
    s.scr = NULL;
}

void bg_image_show(lv_obj_t *scr, bg_scene_t scene)
{
    drop_instance();
    s.scr = scr;
    s.scene = scene;
    s.obj = lv_image_create(scr);
    lv_obj_remove_flag(s.obj, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(s.obj, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_to_index(s.obj, 0);  // under everything else on the screen
    lv_obj_add_event_cb(s.obj, obj_deleted_cb, LV_EVENT_DELETE, NULL);
    reconcile(true);
}

void bg_image_release(void)
{
    drop_instance();
}

void bg_image_overlay(lv_obj_t *over)
{
    if (over && !lv_obj_has_class(over, &lv_image_class)) {
        ESP_LOGE(TAG, "overlay is not an image object: the picture will not show through it");
        over = NULL;
    }
    s.over = over;
    if (over) {
        lv_obj_add_event_cb(over, over_deleted_cb, LV_EVENT_DELETE, NULL);
        lv_obj_add_event_cb(over, over_cover_cb, LV_EVENT_COVER_CHECK, NULL);
    }
    overlay_update();
}

void bg_image_overlay_changed(const lv_area_t *rect)
{
    bg_comp_canvas_changed(rect);
}

void bg_image_set_saver(bool saver)
{
    s.saver = saver;
    reconcile(false);
}

static void changed_cb(void *arg) { reconcile(arg != NULL); }

void bg_image_changed(bool files)
{
    if (bsp_display_lock(-1) != ESP_OK) {
        ESP_LOGW(TAG, "picture change not applied: display lock failed");
        return;
    }
    const lv_result_t res = lv_async_call(changed_cb, files ? (void *)1 : NULL);
    bsp_display_unlock();
    if (res != LV_RESULT_OK) ESP_LOGW(TAG, "picture change not applied: lv_async_call failed (it shows after the next reconcile)");
}

void bg_image_remove(int slot)
{
    if (slot < 0 || slot >= BG_SLOTS) return;
    bg_store_remove(slot);
    stat_clear(slot);
    ESP_LOGI(TAG, "slot %d: picture deleted", slot);
    bg_image_changed(true);
}

// The decode runs on the HTTP server task (8 KB stack): record how deep it went, once, to tell whether that stack is big enough.
static void log_upload_stack_once(void)
{
    static bool logged;
    if (logged) return;
    logged = true;
    ESP_LOGI(TAG, "upload decode ran on task \"%s\", stack never used: %u bytes", pcTaskGetName(NULL), (unsigned)uxTaskGetStackHighWaterMark(NULL));
}

// ---------- upload end: the same decode the loader does, so a file that is kept is a file that shows ----------
bool bg_upload_end(bg_upload_t *u, bg_info_t *info, char err[BG_ERR_LEN])
{
    int slot = 0;
    bg_kind_t kind = BG_KIND_NONE;
    if (!bg_store_upload_close(u, &slot, &kind, err)) {
        bg_upload_abort(u);
        s_rejected++;
        ESP_LOGW(TAG, "upload rejected: %s", err);
        bg_image_changed(true);  // the old picture of the slot is gone
        return false;
    }
    bg_store_upload_free(u);
    load_t *r = heap_caps_calloc(1, sizeof(*r), MALLOC_CAP_SPIRAM);
    if (!r) {
        bg_store_remove(slot);
        snprintf(err, BG_ERR_LEN, "out of memory");
        s_rejected++;
        bg_image_changed(true);
        return false;
    }
    r->slot = slot;
    run_load(r);
    log_upload_stack_once();
    record(r, true);
    const bool ok = r->ok;
    if (!ok) {
        bg_store_remove(slot);  // a picture that does not decode must not stay
        strlcpy(err, r->err, BG_ERR_LEN);
    }
    free_load(r);
    bg_image_changed(true);
    if (ok) bg_image_info(slot, info);
    return ok;
}
