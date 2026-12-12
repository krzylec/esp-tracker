#pragma once
// Aviation-styled analog clock face drawn with the LVGL draw API into any layer (an object's draw event or a canvas layer).
// No LVGL objects and no drawing state: the Clock app and the radar each own their layer and call these once per redraw.
// The style values are stored in NVS (ui_cfg_t.analog_style): append only.
#include <stdbool.h>
#include <stdint.h>
#include "lvgl.h"

typedef enum {
    AFACE_SIMPLE = 0,   // straight batons, plain tick marks
    AFACE_PILOT = 1,    // Flieger: sword hands with lume inlay, bold indices, plain orange second hand
    AFACE_COCKPIT = 2,  // instrument gauge: 60 minute marks, 12/3/6/9 numerals, narrow pointed white hands, orange second hand
    AFACE_DIVER = 3,    // luminous dive-watch hands and indices, subtle minute marks, orange second hand
    AFACE_RAILWAY = 4,  // railway station clock: bold hour indices, thick hands, yellow accent
    AFACE_MILITARY = 5, // military field watch: matte olive/green, simple hands, subtle marks
    AFACE_MINIMAL = 6,  // minimal: only hour dots, single second hand, least ink
    AFACE_STYLE_COUNT
} aface_style_t;

#define AFACE_MAX_BOXES 4  // hour, minute, second hand, hub

// Dial parts a user can leave out (aface_t.hide). Stored in NVS (ui_cfg_t.analog_hide, ANALOG_HIDE_*): keep the values.
#define AFACE_HIDE_MARKS 0x01    // minute marks
#define AFACE_HIDE_INDICES 0x02  // hour indices, 12/3/6/9 included
#define AFACE_HIDE_TOP 0x04      // style extras: the Cockpit numerals

typedef struct {
    int cx, cy;           // dial center in layer coordinates
    int r;                // outer radius of the indices [px]
    uint8_t style;        // aface_style_t; out of range draws AFACE_SIMPLE
    uint8_t pct;          // brightness of every colour, % (1..200, 100 = as designed)
    bool seconds;         // draw the second hand
    bool sec_radar;       // the second hand is a radar sweep (one turn per 60 s) instead of a hand
    float sec_frac;       // fraction of the current second (0..1): the sweep moves smoothly, the hand ticks
    bool skip_cardinals;  // leave out the 12/3/6/9 indices (the radar's N/E/S/W letters stand there)
    uint8_t hide;         // AFACE_HIDE_* parts left out
} aface_t;

/** Indices / numerals: the static part, drawn once into a cached layer. */
void aface_draw_dial(lv_layer_t *layer, const aface_t *f);

/** Hands and hub for h:m:s (h 0..23). Writes the bounding box of each drawn part into boxes (layer coordinates, inclusive,
 *  padded for anti-aliasing) when boxes is not NULL; returns the number written (at most max_boxes, AFACE_MAX_BOXES is enough).
 *  layer NULL = measure only: nothing is drawn, only the boxes are filled (lets a caller invalidate just the hand areas). */
int aface_draw_hands(lv_layer_t *layer, const aface_t *f, int h, int m, int s, lv_area_t *boxes, int max_boxes);

/** Display name of a style ("Simple", "Pilot", "Cockpit", "Diver"); "Simple" when out of range. */
const char *aface_style_name(int style);
/** Style name in the UI language, for the device settings (aface_style_name stays English for /api/diag). */
const char *aface_style_label(int style);

/** Diagnostics for /api/diag: the radar reports whether its analog clock is shown, why not, and how long drawing the hands takes. */
typedef struct {
    bool radar_on;
    const char *radar_reason;  // static string: "shown", "digital only", "size off", "night", "no time", "no canvas"
    uint32_t hands_n;          // hand draws measured since boot
    uint32_t hands_us_avg;     // running average over the last ~64 draws [us]
    uint32_t hands_us_max;     // maximum since boot [us]
} aface_stats_t;

void aface_stats_radar(bool on, const char *reason);  // logs I on every change of on/reason
void aface_stats_note_draw(uint32_t us);
void aface_stats_get(aface_stats_t *out);
