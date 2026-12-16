// Weather on the radar: the widget object (state, placement, visibility) and the wind arrow on the edge ring.
// The content of the widget (layout, scale, drawing) lives in flights_meteo_draw.c.
//
// Placement of the widget (one object: the strip row):
//   * normally in the lower part of the glass, WXW_DY below the screen center: that row is free of the compass letters (S sits
//     on the vertical axis), the vertical ring labels (x >= center + 7), the analog dial indices (they live in the outer 15 % of the
//     radius) and of the top / center clock and its meeting chip;
//   * the bottom digital clock (and the chip above it) occupies that row, so the widget moves to the mirrored upper part;
//   * the user may pick the position (meteo_cfg_t.widget_pos): AUTO is the rule above, TOP / BOTTOM fix the row, UNDER_DATE hangs the
//     strip right below the clock block and is clamped to the round glass;
//   * the bouncing clock may drift over the widget: it is a moving overlay by design and the widget is small.
#include <math.h>
#include <string.h>
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "flights_meteo.h"
#include "flights_meteo_priv.h"
#include "i18n.h"
#include "meteo.h"

#define TAG "radar"

#define PCT_MAX 200
#define UNDER_CLOCK_GAP 4  // UNDER_DATE: px between the clock block and the strip
#define RING_GAP 3         // ring arrow: base distance inside the edge ring
#define RING_LEN 12
#define RING_HALF_W 5
#define RING_STEP_DEG 10   // the wind direction is shown (and keyed) in 10 degree steps
#define RING_STEPS (360 / RING_STEP_DEG)

typedef struct {
    bool show, stale;
    int dy;           // center of the object above (-) / below (+) the screen center
    uint8_t mode;     // METEO_WIDGET_*
    int pct;
    uint32_t gen;
} view_t;

static lv_obj_t *s_obj;
static meteo_data_t *s_data;   // snapshot buffer (~1 KB, PSRAM)
static view_t s_v;             // what the object draws now
static bool s_loaded;          // s_data_gen is valid
static uint32_t s_data_gen;
static bool s_pl;              // the language the texts were built in
static uint32_t s_build;       // counts layout rebuilds: the object repaints and re-places itself when it moves
static bool s_have;            // the snapshot is usable (weather on, data valid)
static int s_ring;             // 0 = no arrow, otherwise direction step + 1
static bool s_clock_vis;       // the radar published the bottom edge of its digital clock block
static int s_clock_bottom_dy;  // that edge, px below the screen center

static void draw_cb(lv_event_t *e)
{
    lv_area_t a;
    lv_obj_get_coords(lv_event_get_target_obj(e), &a);
    wxw_draw(lv_event_get_layer(e), &a, s_v.stale, s_v.pct);
}

// New snapshot or config: meteo_generation() moves on both, so this runs at most every refresh period
static void load_data(const meteo_cfg_t *c)
{
    const uint32_t gen = meteo_generation();
    const bool pl = i18n_is_pl();   // the line texts carry the UI language: rebuild when it changes
    if (s_loaded && gen == s_data_gen && pl == s_pl) return;
    s_pl = pl;
    s_build++;
    s_loaded = true;
    s_data_gen = gen;
    s_have = c->enabled && s_data && meteo_get(s_data) && s_data->valid;
    if (s_have) wxw_build(s_data, c);
}

static const char *hide_reason(const meteo_cfg_t *c, bool in_saver, bool hidden)
{
    if (!c->enabled) return "weather off";
    if (c->radar_widget == METEO_WIDGET_OFF) return "widget off";
    if (!s_have) return "no data";
    if (wxw_empty()) return "nothing chosen or no data for it";
    if (hidden) return "list view or night";
    if (in_saver && !c->radar_widget_saver) return "not in the screensaver";
    return NULL;
}

static bool view_same(const view_t *a, const view_t *b)
{
    return a->show == b->show && a->stale == b->stale && a->mode == b->mode && a->pct == b->pct &&
           a->dy == b->dy && a->gen == b->gen;
}

// Object size follows the layout; the center sits at dy from the screen center.
static void place_obj(int dy)
{
    lv_obj_set_size(s_obj, wxw_width(), wxw_height());
    lv_obj_align(s_obj, LV_ALIGN_CENTER, 0, dy);
}

void flights_meteo_set_clock_block(bool visible, int bottom_dy)
{
    s_clock_vis = visible;
    s_clock_bottom_dy = bottom_dy;
}

// Row center for the chosen position. UNDER_DATE hangs below the real bottom edge of the clock block (the radar publishes it) and is
// limited by the round glass. With no fixed-position digital clock, or with the clock at the bottom (no room under it), it acts as AUTO.
static int pick_dy(uint8_t pos, bool clock_bottom)
{
    switch (pos) {
    case METEO_WPOS_TOP: return -WXW_DY;
    case METEO_WPOS_BOTTOM: return WXW_DY;
    case METEO_WPOS_UNDER_DATE:
        if (s_clock_vis && !clock_bottom) {
            // never above the clock block (dy >= want); the glass only allows |dy| <= lim. Both cannot hold: act as AUTO
            const int want = s_clock_bottom_dy + UNDER_CLOCK_GAP + wxw_height() / 2, lim = wxw_dy_limit();
            const int dy = want < -lim ? -lim : want;
            if (dy <= lim) return dy;
        }
        break;
    default: break;
    }
    return clock_bottom ? -WXW_DY : WXW_DY;
}

static void apply_view(const view_t *n, const char *why)
{
    if (view_same(&s_v, n)) return;
    if (s_v.show != n->show || (n->show && s_v.mode != n->mode))
        ESP_LOGI(TAG, "weather widget %s (mode %u%s%s)", n->show ? "shown" : "hidden", (unsigned)n->mode, why ? ", " : "", why ? why : "");
    s_v = *n;
    if (n->show) {
        place_obj(n->dy);
        lv_obj_remove_flag(s_obj, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_add_flag(s_obj, LV_OBJ_FLAG_HIDDEN);
    }
    lv_obj_invalidate(s_obj);
}

static bool update_ring(const meteo_cfg_t *c)
{
    const bool on = c->enabled && c->wind_ring && s_have && s_data->now.wind_dir < 360;
    const int r = on ? ((s_data->now.wind_dir + RING_STEP_DEG / 2) / RING_STEP_DEG) % RING_STEPS + 1 : 0;
    if (r == s_ring) return false;
    if ((r != 0) != (s_ring != 0)) {
        const char *why = r ? "wind data available" : !c->enabled ? "weather off" : !c->wind_ring ? "ring option off"
                                                       : !s_have ? "no valid data" : "wind direction unknown";
        ESP_LOGI(TAG, "wind arrow on the ring: %s (%s)", r ? "shown" : "hidden", why);
    } else {
        ESP_LOGD(TAG, "wind arrow on the ring: direction step %d", r - 1);
    }
    s_ring = r;
    return true;
}

// radar face brightness x the widget slider
static int bright_pct(int face_pct, int widget_pct)
{
    const int v = face_pct * widget_pct / 100;
    return v < 1 ? 1 : v > PCT_MAX ? PCT_MAX : v;
}

bool flights_meteo_tick(bool in_saver, int pct, bool hidden, bool clock_bottom)
{
    if (!s_obj) return false;
    meteo_cfg_t c;
    meteo_cfg_get(&c);
    load_data(&c);
    const char *why = hide_reason(&c, in_saver, hidden);
    const view_t n = {.show = why == NULL, .stale = s_have && meteo_is_stale(s_data), .dy = pick_dy(c.widget_pos, clock_bottom), .mode = c.radar_widget,
                      .pct = bright_pct(pct, c.widget_bright), .gen = s_build};
    apply_view(&n, why);
    return update_ring(&c);
}

uint32_t flights_meteo_key(void) { return (uint32_t)s_ring; }

void flights_meteo_draw_ring(lv_layer_t *layer, int cx, int cy, int rpx, int pct)
{
    if (!s_ring) return;
    const float a = (float)((s_ring - 1) * RING_STEP_DEG) * (float)M_PI / 180.0f;
    const float ux = sinf(a), uy = -cosf(a);  // from the center to the side the wind comes from
    const float bx = cx + ux * (rpx - RING_GAP), by = cy + uy * (rpx - RING_GAP);
    const float tx = cx + ux * (rpx - RING_GAP - RING_LEN), ty = cy + uy * (rpx - RING_GAP - RING_LEN);
    const lv_point_t p[3] = {{(int32_t)lroundf(tx), (int32_t)lroundf(ty)},
                             {(int32_t)lroundf(bx - uy * RING_HALF_W), (int32_t)lroundf(by + ux * RING_HALF_W)},
                             {(int32_t)lroundf(bx + uy * RING_HALF_W), (int32_t)lroundf(by - ux * RING_HALF_W)}};
    wxw_tri(layer, p, 0, 0, wxw_scale_rgb(WXW_RGB_WIND, pct));  // tip inward: the wind blows toward the center
}

void flights_meteo_create(lv_obj_t *scr)
{
    memset(&s_v, 0, sizeof(s_v));
    s_loaded = false;
    s_have = false;
    s_ring = 0;
    if (!s_data) {
        s_data = heap_caps_malloc(sizeof(*s_data), MALLOC_CAP_SPIRAM);
        if (!s_data) ESP_LOGW(TAG, "weather widget: no memory for the snapshot, it stays off");
    }
    s_obj = lv_obj_create(scr);
    lv_obj_remove_style_all(s_obj);
    lv_obj_set_size(s_obj, 1, 1);   // sized by place_obj() once there is a layout
    lv_obj_remove_flag(s_obj, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);  // never blocks touches on the radar
    lv_obj_add_flag(s_obj, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_event_cb(s_obj, draw_cb, LV_EVENT_DRAW_MAIN, NULL);
}

void flights_meteo_destroy(void)
{
    s_obj = NULL;  // dies with the screen
    s_have = false;
    s_ring = 0;
    s_clock_vis = false;
    heap_caps_free(s_data);
    s_data = NULL;
}
