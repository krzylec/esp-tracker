#include "flights_icons.h"
#include <math.h>
#include "esp_heap_caps.h"

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define SPR FI_SPR
#define SPR_C FI_SPR_C
#define HEADINGS FI_HEADINGS
#define HEAVY_SCALE 1.2f
#define FI_SCALE_MAX 2.0f           // keeps the widest silhouette inside the mask
#define BOOST_STEPS 4               // the boost is quantized to this many steps above 1.0 (each step costs a re-rasterization)
#define BOOST_HYST 0.2f             // step units the wanted boost must pass the next step by before the cache changes
#define HELI_RADIUS 10.0f           // rotor disc reach, icon units
#define MASK_SOLID 255
#define MASK_ROTOR 120

// Pointer table [kind][heavy][heading] in PSRAM (4.6 KB: not worth internal RAM); the masks are filled lazily for the current size
// and boost step. FI_MASKS_MAX bounds the cache at about 1.96 MB: only the fine (5 degree) headings can come near it.
#define FI_MASKS_MAX 850
static uint8_t *(*s_spr)[2][HEADINGS];
static int s_mask_n;
static int s_size_idx = -1;
static int s_boost_step = -1;
static int s_spr_budget;

typedef struct {
    const float (*tri)[6];  // triangles in icon units, nose up: x0,y0,x1,y1,x2,y2
    uint8_t n;
    bool rotor;             // plus a body circle and a rotor ring (helicopter)
} shape_t;

static const float T_AIRLINER[][6] = {
    {0, -11, -1.9f, 7, 1.9f, 7},                       // fuselage
    {-0.5f, -1, -10.5f, 6, -0.5f, 3.5f},               // wings
    {0.5f, -1, 10.5f, 6, 0.5f, 3.5f},
    {-0.5f, 5.5f, -4.8f, 10, -0.5f, 8.2f},             // tail plane
    {0.5f, 5.5f, 4.8f, 10, 0.5f, 8.2f},
};
static const float T_LIGHT[][6] = {
    {0, -9, -1.7f, 6.5f, 1.7f, 6.5f},
    {-0.5f, -3.5f, -9, -1.2f, -0.5f, 0.8f},
    {0.5f, -3.5f, 9, -1.2f, 0.5f, 0.8f},
    {-0.5f, 4.5f, -3.8f, 6.8f, -0.5f, 6.5f},
    {0.5f, 4.5f, 3.8f, 6.8f, 0.5f, 6.5f},
};
static const float T_HELI[][6] = {{-0.8f, 3, 0.8f, 3, 0, 11}};  // tail boom
static const float T_VEHICLE[][6] = {{-3, -3, 3, -3, 3, 3}, {-3, -3, 3, 3, -3, 3}};
static const float T_UNKNOWN[][6] = {{0, -8, -5, 6, 5, 6}};
static const float T_JET[][6] = {  // slim body, swept wings, small tail
    {0, -10, -1.5f, 7, 1.5f, 7},
    {-0.5f, -1.5f, -7.5f, 5, -0.5f, 3},
    {0.5f, -1.5f, 7.5f, 5, 0.5f, 3},
    {-0.4f, 5.5f, -3.5f, 9, -0.4f, 7.5f},
    {0.4f, 5.5f, 3.5f, 9, 0.4f, 7.5f},
};
static const float T_FIGHTER[][6] = {  // delta wing
    {0, -11, -1.4f, 8, 1.4f, 8},
    {-0.5f, -3, -7.5f, 8, -0.5f, 6},
    {0.5f, -3, 7.5f, 8, 0.5f, 6},
    {-0.4f, 6, -3, 10, -0.4f, 9},
    {0.4f, 6, 3, 10, 0.4f, 9},
};
static const float T_GLIDER[][6] = {  // long straight wings
    {0, -6, -1, 8, 1, 8},
    {-0.4f, -2.5f, -11.5f, -1.2f, -0.4f, 0.5f},
    {0.4f, -2.5f, 11.5f, -1.2f, 0.4f, 0.5f},
    {-0.4f, 6, -3.5f, 8.2f, -0.4f, 8},
    {0.4f, 6, 3.5f, 8.2f, 0.4f, 8},
};

#define SHAPE(t, r) {t, (uint8_t)(sizeof(t) / sizeof((t)[0])), r}
static const shape_t SHAPES[K_KINDS] = {
    [K_AIRLINER] = SHAPE(T_AIRLINER, false), [K_LIGHT] = SHAPE(T_LIGHT, false),     [K_HELI] = SHAPE(T_HELI, true),
    [K_VEHICLE] = SHAPE(T_VEHICLE, false),   [K_UNKNOWN] = SHAPE(T_UNKNOWN, false), [K_JET] = SHAPE(T_JET, false),
    [K_FIGHTER] = SHAPE(T_FIGHTER, false),   [K_GLIDER] = SHAPE(T_GLIDER, false),
};

static const fi_kind_t KIND_OF_CATEGORY[AC_CAT_COUNT] = {
    [AC_CAT_UNKNOWN] = K_UNKNOWN, [AC_CAT_AIRLINER] = K_AIRLINER, [AC_CAT_LIGHT] = K_LIGHT,   [AC_CAT_HELI] = K_HELI,
    [AC_CAT_JET] = K_JET,         [AC_CAT_MIL] = K_FIGHTER,       [AC_CAT_GLIDER] = K_GLIDER, [AC_CAT_VEHICLE] = K_VEHICLE,
};

fi_kind_t fi_kind_of(const aircraft_t *a)
{
    return a->category < AC_CAT_COUNT ? KIND_OF_CATEGORY[a->category] : K_UNKNOWN;
}

float fi_boost_for_count(int visible)
{
    if (visible <= FI_COUNT_FEW) return FI_BOOST_MAX;
    if (visible >= FI_COUNT_MANY) return 1.0f;
    return FI_BOOST_MAX - (FI_BOOST_MAX - 1.0f) * (float)(visible - FI_COUNT_FEW) / (float)(FI_COUNT_MANY - FI_COUNT_FEW);
}

static void cache_flush(void)
{
    if (!s_spr) return;
    for (int k = 0; k < K_KINDS; k++)
        for (int h = 0; h < 2; h++)
            for (int i = 0; i < HEADINGS; i++) {
                heap_caps_free(s_spr[k][h][i]);
                s_spr[k][h][i] = NULL;
            }
    s_mask_n = 0;
}

void fi_frame_begin(int budget, int size_idx, float boost)
{
    s_spr_budget = budget;
    if (!s_spr) s_spr = heap_caps_calloc(K_KINDS, sizeof(*s_spr), MALLOC_CAP_SPIRAM);  // NULL: icons stay dots
    if (size_idx < 0 || size_idx >= FI_SIZES) size_idx = 1;
    const float want = (boost - 1.0f) * BOOST_STEPS / (FI_BOOST_MAX - 1.0f);
    int step = s_boost_step;
    if (step < 0 || fabsf(want - (float)step) > 0.5f + BOOST_HYST) step = (int)lroundf(want < 0 ? 0 : want);
    if (step > BOOST_STEPS) step = BOOST_STEPS;
    if (size_idx != s_size_idx || step != s_boost_step) {
        cache_flush();
        s_size_idx = size_idx;
        s_boost_step = step;
    }
}

static float scale_of(bool heavy)
{
    static const float base[FI_SIZES] = {0.8f, 1.0f, 1.3f};
    const float boost = 1.0f + (FI_BOOST_MAX - 1.0f) * (float)s_boost_step / BOOST_STEPS;
    const float k = base[s_size_idx] * (heavy ? HEAVY_SCALE : 1.0f) * boost;
    return k > FI_SCALE_MAX ? FI_SCALE_MAX : k;
}

static bool in_tri(float px, float py, const float *t)
{
    float d1 = (px - t[2]) * (t[1] - t[3]) - (t[0] - t[2]) * (py - t[3]);
    float d2 = (px - t[4]) * (t[3] - t[5]) - (t[2] - t[4]) * (py - t[5]);
    float d3 = (px - t[0]) * (t[5] - t[1]) - (t[4] - t[0]) * (py - t[1]);
    bool neg = d1 < 0 || d2 < 0 || d3 < 0, pos = d1 > 0 || d2 > 0 || d3 > 0;
    return !(neg && pos);
}

const uint8_t *fi_sprite_get(fi_kind_t kind, bool heavy, int hb)
{
    if (kind >= K_KINDS || hb < 0 || hb >= HEADINGS || s_size_idx < 0 || !s_spr) return NULL;
    uint8_t **slot = &s_spr[kind][heavy ? 1 : 0][hb];
    if (*slot) return *slot;
    if (s_spr_budget <= 0 || s_mask_n >= FI_MASKS_MAX) return NULL;
    s_spr_budget--;
    uint8_t *m = heap_caps_calloc(SPR * SPR, 1, MALLOC_CAP_SPIRAM);
    if (!m) return NULL;
    s_mask_n++;
    const shape_t *sh = &SHAPES[kind];
    const float (*tris)[6] = sh->tri;
    const int nt = sh->n;
    const float k = scale_of(heavy);
    const float h = hb * (2.0f * (float)M_PI / HEADINGS);
    const float c = cosf(h), sn = sinf(h);
    // bounding box of the silhouette in sprite pixels: rotate the triangle vertices forward (the loop below uses the inverse)
    float bx0 = SPR, by0 = SPR, bx1 = 0, by1 = 0;
    for (int t = 0; t < nt; t++)
        for (int v = 0; v < 3; v++) {
            float ix = tris[t][2 * v], iy = tris[t][2 * v + 1];
            float fx = SPR_C + k * (ix * c - iy * sn), fy = SPR_C + k * (ix * sn + iy * c);
            if (fx < bx0) bx0 = fx;
            if (fx > bx1) bx1 = fx;
            if (fy < by0) by0 = fy;
            if (fy > by1) by1 = fy;
        }
    if (sh->rotor) {  // body and rotor disc are circles
        if (SPR_C - HELI_RADIUS * k < bx0) bx0 = SPR_C - HELI_RADIUS * k;
        if (SPR_C + HELI_RADIUS * k > bx1) bx1 = SPR_C + HELI_RADIUS * k;
        if (SPR_C - HELI_RADIUS * k < by0) by0 = SPR_C - HELI_RADIUS * k;
        if (SPR_C + HELI_RADIUS * k > by1) by1 = SPR_C + HELI_RADIUS * k;
    }
    int xa = (int)floorf(bx0) - 1, xb = (int)ceilf(bx1) + 1, ya = (int)floorf(by0) - 1, yb = (int)ceilf(by1) + 1;
    if (xa < 0) xa = 0;
    if (ya < 0) ya = 0;
    if (xb > SPR - 1) xb = SPR - 1;
    if (yb > SPR - 1) yb = SPR - 1;
    for (int y = ya; y <= yb; y++) {
        for (int x = xa; x <= xb; x++) {
            int acc = 0;
            for (int j = 0; j < 4; j++) {  // 2x2 supersampling
                float u = (x + ((j & 1) + 0.5f) * 0.5f - SPR_C) / k;
                float v = (y + ((j >> 1) + 0.5f) * 0.5f - SPR_C) / k;
                float px = u * c + v * sn, py = -u * sn + v * c;  // inverse rotation into icon space
                int val = 0;
                for (int t = 0; t < nt; t++)
                    if (in_tri(px, py, tris[t])) { val = MASK_SOLID; break; }
                if (sh->rotor && val < MASK_SOLID) {
                    float r = hypotf(px, py);
                    if (r <= 4.0f) val = MASK_SOLID;
                    else if (fabsf(r - 9.0f) < 0.8f) val = MASK_ROTOR;
                }
                acc += val;
            }
            m[y * SPR + x] = (uint8_t)(acc / 4);
        }
    }
    *slot = m;
    return m;
}
