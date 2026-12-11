// Analog clock on the radar. The tick (once a second) owns the state; the render only draws it.
#include <string.h>
#include "esp_timer.h"
#include "analog_face.h"
#include "flights_analog.h"

#define INDEX_INSET 6  // keeps the indices inside the radar's edge ring (a 3 px burn-in drift is already part of the ring radius)
#define PCT_MAX 200

typedef struct {
    bool on;
    int h, m, s;
    uint8_t style;
    uint8_t pct;
    bool seconds;
} state_t;
static state_t s_a;

// First failing condition wins; the reason strings are the ones aface_stats_radar documents.
static const char *off_reason(const struct tm *tm, const ui_cfg_t *u, int size, bool night_off, bool canvas)
{
    if (size == 0) return "size off";
    if (night_off) return "night";
    if (!tm) return "no time";
    if (u->radar_clock_kind == RADAR_CLOCK_DIGITAL) return "digital only";
    if (!canvas) return "no canvas";
    return NULL;
}

bool flights_analog_update(const struct tm *tm, const ui_cfg_t *u, int size, bool night_off, bool canvas, int pct)
{
    const char *why = off_reason(tm, u, size, night_off, canvas);
    aface_stats_radar(why == NULL, why ? why : "shown");
    if (why) {
        const bool was_on = s_a.on;
        memset(&s_a, 0, sizeof(s_a));
        return was_on;
    }
    const state_t n = {.on = true, .h = tm->tm_hour, .m = tm->tm_min, .s = u->show_seconds ? tm->tm_sec : 0,
                           .style = u->analog_style, .pct = (uint8_t)(pct < 1 ? 1 : pct > PCT_MAX ? PCT_MAX : pct),
                           .seconds = u->show_seconds};
    const bool changed = !s_a.on || n.h != s_a.h || n.m != s_a.m || n.s != s_a.s || n.style != s_a.style || n.pct != s_a.pct ||
                         n.seconds != s_a.seconds;
    s_a = n;
    return changed;
}

bool flights_analog_on(void) { return s_a.on; }

// brightness is part of the key: the dial is baked with s_a.pct, which the tick may update after face_pct() already changed
uint32_t flights_analog_key(void) { return s_a.on ? 1u + s_a.style + ((uint32_t)s_a.pct << 8) : 0; }

static aface_t face(int cx, int cy, int rpx, bool skip_cardinals)
{
    return (aface_t){.cx = cx, .cy = cy, .r = rpx - INDEX_INSET, .style = s_a.style, .pct = s_a.pct, .seconds = s_a.seconds,
                     .skip_cardinals = skip_cardinals};
}

void flights_analog_dial(lv_layer_t *layer, int cx, int cy, int rpx, bool compass_shown)
{
    if (!s_a.on) return;
    const aface_t f = face(cx, cy, rpx, compass_shown);
    aface_draw_dial(layer, &f);
}

int flights_analog_hands(lv_layer_t *layer, int cx, int cy, int rpx, lv_area_t *boxes, int max_boxes)
{
    if (!s_a.on) return 0;
    const aface_t f = face(cx, cy, rpx, false);
    const int64_t t0 = esp_timer_get_time();
    const int n = aface_draw_hands(layer, &f, s_a.h, s_a.m, s_a.s, boxes, max_boxes);
    aface_stats_note_draw((uint32_t)(esp_timer_get_time() - t0));
    return n;
}

void flights_analog_reset(void)
{
    memset(&s_a, 0, sizeof(s_a));
}
