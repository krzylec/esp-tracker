// Flights: aircraft colors. Altitude and speed map onto the six-stop palette of the radar theme with smooth blending,
// so every theme colors the traffic in its own hues (Classic keeps the green-to-cyan look).
#include <math.h>
#include "flights_view.h"

#define COLOR_EMERGENCY 0xff4d4d
#define COLOR_GROUND 0x808890
#define COLOR_BELOW_SEA 0xb0b8c0
#define ALT_TOP_FT 40000.0f   // the top stop of the palette
#define SPEED_LOW_KN 80.0f    // the bottom and top stops of the speed scale
#define SPEED_HIGH_KN 520.0f

static uint32_t blend(uint32_t a, uint32_t b, float u)
{
    uint32_t out = 0;
    for (int shift = 16; shift >= 0; shift -= 8) {
        const float ca = (float)((a >> shift) & 0xff), cb = (float)((b >> shift) & 0xff);
        out |= (uint32_t)(ca + (cb - ca) * u + 0.5f) << shift;
    }
    return out;
}

// t = 0 is the first stop, t = 1 the last; in between the neighbours are blended
static uint32_t palette_at(const uint32_t *stops, float t)
{
    if (t <= 0.0f) return stops[0];
    if (t >= 1.0f) return stops[VM_PLANE_STOPS - 1];
    const float f = t * (VM_PLANE_STOPS - 1);
    const int i = (int)f;
    return blend(stops[i], stops[i + 1], f - (float)i);
}

uint32_t flights_aircraft_color(const vm_theme_t *th, int mode, const aircraft_t *a)
{
    if (a->flags & FLIGHT_F_EMERGENCY) return COLOR_EMERGENCY;
    if (mode == COLOR_SINGLE) return th->plane[0];
    if (mode == COLOR_SPEED) return palette_at(th->plane, (a->gs_kn - SPEED_LOW_KN) / (SPEED_HIGH_KN - SPEED_LOW_KN));
    if (a->on_ground) return COLOR_GROUND;
    if (a->alt_ft < 0) return COLOR_BELOW_SEA;
    return palette_at(th->plane, sqrtf((float)a->alt_ft / ALT_TOP_FT));  // square root: most traffic is low, so the low range gets more hues
}
