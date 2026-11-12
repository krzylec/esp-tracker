// Night simulation: while night mode is on (ui_cfg_t.night_sim) no aircraft are requested. The last real reply is kept here and
// flown forward: position along the track at the ground speed, altitude with the vertical rate. A simulated aircraft that reaches
// the ground is dropped. After FLIGHTS_SIM_MAX_S the simulation is over, so old traffic never stays on the radar for hours; the
// flights task shows artificial traffic (demo.c) for the rest of the night.
// Simulated lists go through the normal publish path (filters, trails, selection), marked as `sim` in the snapshot.
// Everything here runs on the flights task.
#include <string.h>
#include "flights_internal.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"

static const char *TAG = "flights";

#define VS_LIMIT_FPM 6000   // vertical rates beyond this are sensor noise
#define CLIMB_TOP_FT 38000  // a climb levels off here (typical cruise) instead of running on for the whole simulation

static aircraft_t *s_base;  // the last real reply (unfiltered), PSRAM; kept while the option is on
static aircraft_t *s_work;  // scratch copy that is advanced and published; exists only while a simulation runs
static bool s_have_base;    // an empty reply is a base too (an empty sky is simulated as an empty sky)
static int s_base_n;
static int64_t s_base_us;
static double s_clat, s_clon;
static int s_radius;

static void free_work(void)
{
    heap_caps_free(s_work);
    s_work = NULL;
}

void flights_sim_save(const aircraft_t *all, int n, double clat, double clon, int radius)
{
    free_work();  // real data again: no simulation is running
    if (!s_base) {
        s_base = heap_caps_malloc(FLIGHTS_MAX_PARSED * sizeof(aircraft_t), MALLOC_CAP_SPIRAM);
        if (!s_base) {
            ESP_LOGW(TAG, "no memory for the night simulation");
            s_have_base = false;
            return;
        }
    }
    if (n > FLIGHTS_MAX_PARSED) n = FLIGHTS_MAX_PARSED;
    memcpy(s_base, all, (size_t)n * sizeof(aircraft_t));
    s_base_n = n;
    s_base_us = esp_timer_get_time();
    s_clat = clat;
    s_clon = clon;
    s_radius = radius;
    s_have_base = true;
}

void flights_sim_release(void)
{
    free_work();
    heap_caps_free(s_base);
    s_base = NULL;
    s_base_n = 0;
    s_have_base = false;
}

bool flights_sim_has_base(void) { return s_have_base; }

static float base_age_s(void) { return (float)((esp_timer_get_time() - s_base_us) / 1000000.0); }

bool flights_sim_over(void) { return s_have_base && base_age_s() >= FLIGHTS_SIM_MAX_S; }

static void advance(aircraft_t *a, float dt)
{
    if (a->on_ground || a->gs_kn <= FLIGHTS_MOVE_MIN_KN) return;
    flights_dest_point(a->lat, a->lon, a->track, a->gs_kn / 3600.0 * dt, &a->lat, &a->lon);
    flights_rel_pos(s_clat, s_clon, a->lat, a->lon, &a->dist_nm, &a->brg);
}

// False when the aircraft has reached the ground and leaves the picture.
static bool climb(aircraft_t *a, float dt)
{
    if (a->on_ground || a->alt_ft < 0 || !a->vs_fpm) return true;
    int vs = a->vs_fpm;
    if (vs > VS_LIMIT_FPM) vs = VS_LIMIT_FPM;
    if (vs < -VS_LIMIT_FPM) vs = -VS_LIMIT_FPM;
    float alt = a->alt_ft + vs * dt / 60.0f;
    if (alt <= 0) return false;
    if (vs > 0) {  // an aircraft already above the top keeps its altitude
        const float top = a->alt_ft > CLIMB_TOP_FT ? (float)a->alt_ft : (float)CLIMB_TOP_FT;
        if (alt > top) alt = top;
    }
    a->alt_ft = (int)alt;
    return true;
}

static int clamp_step(int step_s)
{
    if (step_s < FLIGHTS_SIM_STEP_MIN_S) return FLIGHTS_SIM_STEP_MIN_S;
    return step_s > FLIGHTS_SIM_STEP_MAX_S ? FLIGHTS_SIM_STEP_MAX_S : step_s;
}

int flights_sim_step(int step_s)
{
    step_s = clamp_step(step_s);
    if (!s_have_base || flights_sim_over()) {
        free_work();
        return step_s;
    }
    const float dt = base_age_s();
    if (!s_work) {
        s_work = heap_caps_malloc(FLIGHTS_MAX_PARSED * sizeof(aircraft_t), MALLOC_CAP_SPIRAM);
        if (!s_work) {
            ESP_LOGW(TAG, "no memory for the night simulation step");
            return step_s;
        }
    }
    int m = 0;
    for (int i = 0; i < s_base_n; i++) {
        aircraft_t *a = &s_work[m];
        *a = s_base[i];
        if (!climb(a, dt)) continue;
        advance(a, dt);
        m++;
    }
    flights_publish_sim(s_work, m, s_clat, s_clon, s_radius, (int)dt);
    flights_set_status(true, "Night sim %d min", (int)(dt / 60));
    return step_s;
}
