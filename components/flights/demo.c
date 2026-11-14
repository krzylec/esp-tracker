// Artificial traffic. Used when the user asks for it (settings_t.flights_demo) and when there is nothing real to show: no Wi-Fi,
// and the rest of a night without requests once the simulation from the last real data has run out.
// Every aircraft flies a straight line through the picture in real time, at exactly the speed and track it reports, so the radar's
// own dead reckoning between two lists lands where the next list puts it: the motion is smooth. An aircraft that leaves the
// picture comes back in from the edge as a new one (new address and callsign), so no trail is drawn across the screen.
// Everything here runs on the flights task.
#include <math.h>
#include <stdio.h>
#include <string.h>
#include "flights_internal.h"
#include "esp_heap_caps.h"
#include "esp_random.h"
#include "esp_timer.h"

#define EDGE_FRAC 1.08f     // aircraft enter and leave just outside the outer ring
#define AIM_FRAC 0.75f      // every path passes through this inner part of the picture
#define PARK_MIN_FRAC 0.1f  // a parked one (ground vehicle) sits between these fractions of the radius from the center
#define PARK_MAX_FRAC 0.4f
#define GAP_RESET_S 30.0f   // not stepped for this long (another source was shown meanwhile): start a fresh picture
#define HEX_BASE 0x48A000u
#define HEX_MASK 0xFFFu

typedef struct {
    const char *airline;  // callsign prefix; a flight number is added
    const char *type, *reg, *cat;  // reg: registration prefix; two letters are added
    int alt_ft, gs_kn;
    // shown only when the user switched the demo on (the first aircraft of each kind): the special looks of the radar
    int vs_fpm;
    uint8_t flags;
    const char *squawk;
} demo_kind_t;

static const demo_kind_t KINDS[] = {
    {"LOT", "B738", "SP-L", "A3", 36000, 440, 0, 0, ""},
    {"RYR", "B738", "EI-D", "A3", 38000, 450, 0, 0, ""},
    {"DLH", "A320", "D-AI", "A3", 24000, 410, 0, FLIGHT_F_EMERGENCY, "7700"},
    {"WZZ", "A21N", "HA-L", "A3", 12000, 320, 1800, 0, ""},
    {"BAW", "B789", "G-ZB", "A5", 41000, 490, 0, 0, ""},
    {"KLM", "E190", "PH-E", "A3", 8500, 280, 0, 0, ""},
    {"EZY", "A319", "G-EZ", "A3", 31000, 430, 0, 0, ""},
    {"UAE", "B77W", "A6-E", "A5", 37000, 500, 0, 0, ""},
    {"SAS", "A320", "SE-R", "A3", 5200, 240, -900, 0, ""},
    {"LOT", "DH8D", "SP-E", "A2", 3200, 190, 0, 0, ""},
    {"AUA", "E195", "OE-L", "A3", 19000, 380, 0, 0, ""},
    {"TVF", "B738", "F-GZ", "A3", 28000, 420, 0, FLIGHT_F_MILITARY, ""},
    {"N", "C172", "N", "A1", 2500, 105, 0, 0, ""},
    {"FIN", "A333", "OH-L", "A5", 39000, 470, 0, 0, ""},
    {"HEMS", "EC35", "SP-H", "A7", 1800, 110, 0, 0, ""},
    {"EJA", "C56X", "OK-", "A2", 41000, 430, 0, 0, ""},
    {"PLF", "F16", "", "A6", 18000, 480, 0, 0, ""},
    {"SZD", "GLID", "SP-", "B1", 5500, 60, 0, 0, ""},
    {"TWR", "", "", "C2", 0, 5, 0, 0, ""},
};
#define NKINDS ((int)(sizeof(KINDS) / sizeof(KINDS[0])))

typedef struct {
    float x, y;        // nm east / north of the radar center
    float track_rad;   // direction of flight
    uint16_t serial;   // changes on every entry: the address of this aircraft
    uint16_t number;   // flight number
    char letters[3];   // end of the registration
} demo_ac_t;

static demo_ac_t *s_ac;    // PSRAM, FLIGHT_DEMO_MAX entries
static aircraft_t *s_out;  // the list handed to flights_publish (it reorders it), rebuilt on every step
static int s_n;            // aircraft flying now
static int s_radius;       // radius the picture was laid out for
static int64_t s_last_us;
static uint16_t s_serial;

static const char *const STATUS[] = {
    [FLIGHT_DEMO_OFF] = "", [FLIGHT_DEMO_SETTING] = "Demo data", [FLIGHT_DEMO_NO_WIFI] = "Demo: no Wi-Fi",
    [FLIGHT_DEMO_NIGHT] = "Demo: night, no requests"};

static float frand(void) { return (float)(esp_random() >> 8) / 16777216.0f; }  // 0 <= x < 1

static bool moves(const demo_kind_t *k) { return k->gs_kn > FLIGHTS_MOVE_MIN_KN; }

// Puts an aircraft on a new straight path through the picture: on the edge, or (`anywhere`, the first picture) at a random point
// of the path so the radar starts filled.
static void enter(demo_ac_t *d, const demo_kind_t *k, float radius, bool anywhere)
{
    d->serial = ++s_serial;
    d->number = (uint16_t)(100 + esp_random() % 900);
    d->letters[0] = (char)('A' + esp_random() % 26);
    d->letters[1] = (char)('A' + esp_random() % 26);
    d->letters[2] = 0;
    const float a = 2.0f * (float)M_PI * frand();
    if (!moves(k)) {
        const float r = radius * (PARK_MIN_FRAC + (PARK_MAX_FRAC - PARK_MIN_FRAC) * frand());
        d->x = r * sinf(a);
        d->y = r * cosf(a);
        d->track_rad = 0;
        return;
    }
    // the path goes through a random point of the inner picture in a random direction
    const float r = radius * AIM_FRAC * sqrtf(frand()), edge = radius * EDGE_FRAC;
    const float tx = r * sinf(a), ty = r * cosf(a);
    d->track_rad = 2.0f * (float)M_PI * frand();
    const float ux = sinf(d->track_rad), uy = cosf(d->track_rad);
    const float along = tx * ux + ty * uy;                           // of the aim point, measured along the path
    const float half = sqrtf(along * along + edge * edge - r * r);  // half of the chord the path cuts out of the edge circle
    const float back = along + half - (anywhere ? 2.0f * half * frand() : 0.0f);  // from the aim point back to the start
    d->x = tx - ux * back;
    d->y = ty - uy * back;
}

// Moves the aircraft `dt` seconds on. False when it has left the picture.
static bool fly(demo_ac_t *d, const demo_kind_t *k, float dt, float radius)
{
    if (!moves(k)) return true;
    const float ux = sinf(d->track_rad), uy = cosf(d->track_rad), step = k->gs_kn / 3600.0f * dt;
    d->x += ux * step;
    d->y += uy * step;
    const float edge = radius * EDGE_FRAC;
    return d->x * d->x + d->y * d->y <= edge * edge || d->x * ux + d->y * uy <= 0;  // outside and heading away: gone
}

static void fill(aircraft_t *p, const demo_ac_t *d, const demo_kind_t *k, double clat, double clon, bool special)
{
    memset(p, 0, sizeof(*p));
    snprintf(p->hex, sizeof(p->hex), "%06X", (unsigned)(HEX_BASE + (d->serial & HEX_MASK)));
    snprintf(p->callsign, sizeof(p->callsign), "%s%u", k->airline, (unsigned)d->number);
    strlcpy(p->type, k->type, sizeof(p->type));
    if (k->reg[0]) snprintf(p->reg, sizeof(p->reg), "%s%s", k->reg, d->letters);
    strlcpy(p->cat, k->cat, sizeof(p->cat));
    p->lat = clat + d->y / 60.0;
    p->lon = clon + d->x / (60.0 * cos(clat * M_PI / 180.0));
    p->alt_ft = k->alt_ft;
    p->on_ground = k->alt_ft == 0;
    p->gs_kn = (float)k->gs_kn;
    p->track = d->track_rad * 180.0f / (float)M_PI;
    p->dist_nm = hypotf(d->x, d->y);
    const float brg = atan2f(d->x, d->y) * 180.0f / (float)M_PI;
    p->brg = brg < 0 ? brg + 360.0f : brg;
    if (special) {
        p->vs_fpm = k->vs_fpm;
        p->flags = k->flags;
        strlcpy(p->squawk, k->squawk, sizeof(p->squawk));
    }
    p->category = flights_classify(p->cat, p->type, p->flags);
}

static bool buffers_ready(void)
{
    if (s_ac && s_out) return true;
    s_ac = heap_caps_malloc(FLIGHT_DEMO_MAX * sizeof(*s_ac), MALLOC_CAP_SPIRAM);
    s_out = heap_caps_malloc(FLIGHT_DEMO_MAX * sizeof(*s_out), MALLOC_CAP_SPIRAM);
    if (s_ac && s_out) return true;
    heap_caps_free(s_ac);
    heap_caps_free(s_out);
    s_ac = NULL;
    s_out = NULL;
    return false;
}

void flights_demo_step(double clat, double clon, int radius, int count, uint8_t reason)
{
    if (reason <= FLIGHT_DEMO_OFF || reason > FLIGHT_DEMO_NIGHT) return;
    if (!buffers_ready()) { flights_set_status(false, "Out of memory"); return; }
    if (count < FLIGHT_DEMO_MIN) count = FLIGHT_DEMO_MIN;
    if (count > FLIGHT_DEMO_MAX) count = FLIGHT_DEMO_MAX;
    const int64_t now = esp_timer_get_time();
    float dt = (float)((now - s_last_us) / 1000000.0);
    if (radius != s_radius || dt > GAP_RESET_S) s_n = 0;  // a new picture; every aircraft is placed below
    s_radius = radius;
    s_last_us = now;
    const bool showcase = reason == FLIGHT_DEMO_SETTING;
    for (int i = 0; i < count; i++) {
        const demo_kind_t *k = &KINDS[i % NKINDS];
        demo_ac_t *d = &s_ac[i];
        if (i >= s_n) enter(d, k, (float)radius, true);
        else if (!fly(d, k, dt, (float)radius)) enter(d, k, (float)radius, false);
        fill(&s_out[i], d, k, clat, clon, showcase && i < NKINDS);
    }
    s_n = count;
    flights_publish(s_out, count, clat, clon, radius, reason);
    flights_set_status(true, "%s", STATUS[reason]);
}
