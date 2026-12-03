// Wide radar views (more than the 250 nm the point feeds serve). The view is covered by a set of sample points (center + one or two
// rings); every call fetches ONE point (250 nm around it) and merges the reply into a pool of aircraft, so the request rate stays
// the same as for a normal view. The first round goes quickly to fill the screen. Pool entries remember when they were fetched;
// older ones are dead-reckoned to now along their track and dropped after a while. The pool is then published like a normal
// reply, and the spread selection in flights.c picks the shown aircraft over the whole disk.
#include <string.h>
#include <math.h>
#include "flights_internal.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"

static const char *TAG = "flights";

#define POOL_MAX 1000          // aircraft kept from all sample points (PSRAM, ~180 KB, allocated while a wide view is shown)
#define FILL_WAIT_S 3          // pause between the requests of the first round
#define TTL_MIN_S 120          // pool entries live for 1.5 rounds, within these bounds
#define TTL_MAX_S 900
#define RECENTER_NM 2.0f       // the center moved farther than this (GPS): start over
#define MOVE_MIN_KN 20.0f      // slower aircraft are not dead-reckoned (taxiing, hovering)

typedef struct {
    aircraft_t a;
    int64_t t_us;   // when its sample point was fetched
    uint8_t point;  // sample point index
} pooled_t;

typedef struct {
    float frac;     // ring radius as a fraction of the view radius
    int count;      // points on the ring
    float offset;   // bearing of the first point, degrees
} ring_t;

// Sample points: 250 nm circles around them must cover the view. Up to 600 nm one ring of six at 0.6 R does it; beyond, two rings.
static const ring_t RINGS_MID[] = {{0.0f, 1, 0}, {0.6f, 6, 0}};
static const ring_t RINGS_FAR[] = {{0.0f, 1, 0}, {0.45f, 6, 0}, {0.8f, 12, 15}};
#define MID_MAX_NM 600

static pooled_t *s_pool;
static int s_pool_n;
static double s_clat, s_clon;
static int s_view;
static int s_next;         // sample point fetched next
static bool s_first_round; // the pool is still being filled

static const ring_t *rings_for(int view_nm, int *nrings)
{
    if (view_nm <= MID_MAX_NM) { *nrings = sizeof(RINGS_MID) / sizeof(RINGS_MID[0]); return RINGS_MID; }
    *nrings = sizeof(RINGS_FAR) / sizeof(RINGS_FAR[0]);
    return RINGS_FAR;
}

static int point_count(int view_nm)
{
    int nr, n = 0;
    const ring_t *r = rings_for(view_nm, &nr);
    for (int i = 0; i < nr; i++) n += r[i].count;
    return n;
}

static void point_pos(int k, double clat, double clon, int view_nm, double *lat, double *lon)
{
    int nr;
    const ring_t *r = rings_for(view_nm, &nr);
    for (int i = 0; i < nr; i++) {
        if (k < r[i].count) {
            if (r[i].frac <= 0) { *lat = clat; *lon = clon; return; }
            flights_dest_point(clat, clon, r[i].offset + 360.0 * k / r[i].count, r[i].frac * view_nm, lat, lon);
            return;
        }
        k -= r[i].count;
    }
    *lat = clat;
    *lon = clon;
}

void flights_wide_reset(void)
{
    heap_caps_free(s_pool);
    s_pool = NULL;
    s_pool_n = 0;
    s_view = 0;
}

// new view or a moved center: forget the pool and fetch the round again
static bool ensure_geometry(double clat, double clon, int view_nm)
{
    if (!s_pool) {
        s_pool = heap_caps_malloc(POOL_MAX * sizeof(pooled_t), MALLOC_CAP_SPIRAM);
        if (!s_pool) return false;
        s_view = 0;
    }
    float moved = 0, brg;
    if (s_view) flights_rel_pos(s_clat, s_clon, clat, clon, &moved, &brg);
    if (s_view != view_nm || moved > RECENTER_NM) {
        s_clat = clat;
        s_clon = clon;
        s_view = view_nm;
        s_pool_n = 0;
        s_next = 0;
        s_first_round = true;
    }
    return true;
}

static int pool_find(const char *hex)
{
    for (int i = 0; i < s_pool_n; i++)
        if (!strcmp(s_pool[i].a.hex, hex)) return i;
    return -1;
}

static void pool_remove(int i) { s_pool[i] = s_pool[--s_pool_n]; }

// replaces what point k contributed before; an aircraft seen from two points keeps the newest copy
static void pool_merge(int k, const aircraft_t *list, int n, int per_point, int64_t now)
{
    for (int i = s_pool_n - 1; i >= 0; i--)
        if (s_pool[i].point == k) pool_remove(i);
    int added = 0;
    for (int j = 0; j < n && added < per_point; j++) {
        int i = pool_find(list[j].hex);
        if (i < 0) {
            if (s_pool_n >= POOL_MAX) break;
            i = s_pool_n++;
        }
        s_pool[i] = (pooled_t){.a = list[j], .t_us = now, .point = (uint8_t)k};
        added++;
    }
}

static void pool_expire(int64_t now, int ttl_s)
{
    for (int i = s_pool_n - 1; i >= 0; i--)
        if (now - s_pool[i].t_us > (int64_t)ttl_s * 1000000) pool_remove(i);
}

// pool -> list for flights_publish: positions moved to now, dist/brg from the center, only what is inside the view
static int pool_snapshot(aircraft_t *out, int64_t now)
{
    int m = 0;
    for (int i = 0; i < s_pool_n; i++) {
        aircraft_t a = s_pool[i].a;
        const double age_s = (now - s_pool[i].t_us) / 1e6;
        if (!a.on_ground && a.gs_kn > MOVE_MIN_KN && age_s > 0)
            flights_dest_point(a.lat, a.lon, a.track, a.gs_kn * age_s / 3600.0, &a.lat, &a.lon);
        flights_rel_pos(s_clat, s_clon, a.lat, a.lon, &a.dist_nm, &a.brg);
        if (a.dist_nm > s_view) continue;
        out[m++] = a;
    }
    return m;
}

int flights_wide_cycle(double clat, double clon, int view_nm, const flight_cfg_t *c, int refresh_s)
{
    if (!ensure_geometry(clat, clon, view_nm)) {
        flights_set_status(false, "Out of memory");
        return refresh_s;
    }
    const int npts = point_count(view_nm);
    const int k = s_next;
    s_next = (s_next + 1) % npts;
    double plat, plon;
    point_pos(k, clat, clon, view_nm, &plat, &plon);

    aircraft_t *buf = heap_caps_malloc((size_t)(FLIGHTS_MAX_PARSED > POOL_MAX ? FLIGHTS_MAX_PARSED : POOL_MAX) * sizeof(aircraft_t),
                                       MALLOC_CAP_SPIRAM);
    if (!buf) {
        flights_set_status(false, "Out of memory");
        return refresh_s;
    }
    const int n = flights_fetch(plat, plon, FLIGHTS_FETCH_MAX_NM, clat, clon, view_nm, c, buf, FLIGHTS_MAX_PARSED);
    const int64_t now = esp_timer_get_time();
    if (n >= 0) pool_merge(k, buf, n, POOL_MAX / npts, now);
    int ttl = refresh_s * npts * 3 / 2;
    ttl = ttl < TTL_MIN_S ? TTL_MIN_S : ttl > TTL_MAX_S ? TTL_MAX_S : ttl;
    pool_expire(now, ttl);

    int m = 0;
    if (n >= 0) {  // a failed sample must not refresh the data age (publishing does), or "No data" would never show
        m = pool_snapshot(buf, now);
        if (flights_publish(buf, m, s_clat, s_clon, view_nm, FLIGHT_DEMO_OFF))  // a failed publish keeps its own error status
            flights_set_status(true, "Live: %d aircraft, area %d/%d", m, k + 1, npts);
    }
    heap_caps_free(buf);
    ESP_LOGD(TAG, "wide: point %d/%d got %d, pool %d, in view %d", k + 1, npts, n, s_pool_n, m);

    const bool filling = s_first_round;
    if (s_next == 0) s_first_round = false;
    return filling ? FILL_WAIT_S : refresh_s;
}
