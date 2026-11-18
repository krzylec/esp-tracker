// Radar color themes. A theme is plain data (0xRRGGBB): to add one, append an entry to THEMES below (nothing else changes; the
// settings page, the web panel and the NVS blob only store the index). Keep Classic at index 0: it is the default look.
// Field order: see vm_theme_t in vectormap.h. Screen is AMOLED, so every theme keeps the background black.
#include <stddef.h>
#include "vectormap.h"

static const vm_theme_t THEMES[] = {
    // Palette rules (all themes): lines are tonal steps of one hue, water is always blue-ish (tinted to the theme), built-up areas and
    // airports are the two warm/contrast accents, and the aircraft stops walk one smooth hue path from low to high instead of jumping.
    {.name = "Classic",  // slate + teal, a muted blue for water, soft peach for towns, aircraft teal -> green -> lime -> amber -> orange -> pink
     .coast = 0x5db4d8, .border = 0x4d6680, .admin = 0x2c3b4c, .river = 0x3b82d6, .lake = 0x4a90e2, .lake_fill = 0x14376e,
     .road = 0x4a5360, .urban = 0xd9904a, .urban_fill = 0x6a4220, .runway = 0xe8ecf0, .runway_edge = 0x586470,
     .city = {0xe2e8ee, 0xc4ccd6, 0x9aa4b0, 0x7f8996}, .airport = 0xe8b85a, .label = 0xcfd6de, .label_apt = 0xe0b862,
     .ring = 0x2c343e, .axis = 0x1e242b, .ring_text = 0x5c6672, .north = 0xc8d0d8, .wedge = 0x2fb98a, .beam = 0x7de8c0,
     .own = 0xffffff, .dash = 0x5f7a6a,
     .plane = {0x2dd4bf, 0x4ade80, 0xa3e635, 0xfacc15, 0xfb923c, 0xf472b6}},
    {.name = "Vaporwave",
     .coast = 0xff71ce, .border = 0x01cdfe, .admin = 0x5b3fa0, .river = 0x3a6cff, .lake = 0x4a7cff, .lake_fill = 0x1a2a90,
     .road = 0x6b3a7a, .urban = 0xffb347, .urban_fill = 0x7a5420, .runway = 0xfffb96, .runway_edge = 0x8a6f9a,
     .city = {0xfffb96, 0x05ffa1, 0x01cdfe, 0xb967ff}, .airport = 0x05ffa1, .label = 0xffd6f2, .label_apt = 0x05ffa1,
     .ring = 0x4a2a78, .axis = 0x2a1850, .ring_text = 0x9b6fd0, .north = 0xff71ce, .wedge = 0xff71ce, .beam = 0xffd0f0,
     .own = 0xfffb96, .dash = 0xb967ff,
     .plane = {0x05ffa1, 0x01cdfe, 0xb967ff, 0xff71ce, 0xff9ae0, 0xfffb96}},
    {.name = "Phosphor",
     .coast = 0x33ff66, .border = 0x1fa84a, .admin = 0x146a30, .river = 0x2a8a9a, .lake = 0x30a0a8, .lake_fill = 0x0c3a44,
     .road = 0x14602c, .urban = 0x8cf0a0, .urban_fill = 0x1a5a2c, .runway = 0xccffd8, .runway_edge = 0x2a7a44,
     .city = {0x9dffb8, 0x6fe090, 0x48b870, 0x2f8a50}, .airport = 0xc8ff4d, .label = 0xa8ffc0, .label_apt = 0xc8ff4d,
     .ring = 0x1a4a2a, .axis = 0x10301a, .ring_text = 0x3a8a58, .north = 0x7dffa0, .wedge = 0x22cc55, .beam = 0xaaffc8,
     .own = 0xffffff, .dash = 0x4d8a3a,
     .plane = {0x1fa84a, 0x33ff66, 0x9dffb8, 0xc8ff4d, 0xeaff9a, 0xffffff}},
    {.name = "Amber",
     .coast = 0xffb030, .border = 0xb87818, .admin = 0x6a4410, .river = 0x3f7fa8, .lake = 0x4a8cb8, .lake_fill = 0x143a58,
     .road = 0x5a3c10, .urban = 0xe05a30, .urban_fill = 0x70280e, .runway = 0xfff0c0, .runway_edge = 0x806020,
     .city = {0xffe0a0, 0xe8c070, 0xc09850, 0x906f38}, .airport = 0xff8a30, .label = 0xffd890, .label_apt = 0xff9a40,
     .ring = 0x4a3410, .axis = 0x2c200a, .ring_text = 0x9a7430, .north = 0xffd070, .wedge = 0xd08a1a, .beam = 0xffe0a0,
     .own = 0xffffff, .dash = 0x9a7a30,
     .plane = {0xb87818, 0xffb030, 0xffd070, 0xff8a30, 0xffe0a0, 0xfff0c0}},
    {.name = "Ice",
     .coast = 0x8fe8ff, .border = 0x5a8aa8, .admin = 0x34566c, .river = 0x3a70e0, .lake = 0x4a80f0, .lake_fill = 0x143a90,
     .road = 0x3a5668, .urban = 0xffc878, .urban_fill = 0x7a5c30, .runway = 0xf0fcff, .runway_edge = 0x5a7a8a,
     .city = {0xf0fcff, 0xd0ecf8, 0xa8cce0, 0x88aac0}, .airport = 0x9fffe0, .label = 0xd8f2ff, .label_apt = 0x9fffe0,
     .ring = 0x2c4a5e, .axis = 0x1c3040, .ring_text = 0x6a8ea4, .north = 0xe8fbff, .wedge = 0x4ac8f0, .beam = 0xd0f4ff,
     .own = 0xffffff, .dash = 0x6aa0b0,
     .plane = {0x4aa0d0, 0x6ac0e8, 0x8fe8ff, 0x9fffe0, 0xd0f4ff, 0xffffff}},
    {.name = "Mono",
     .coast = 0xe8e8e8, .border = 0x8a8a8a, .admin = 0x505050, .river = 0x5a7ab0, .lake = 0x6a8ac0, .lake_fill = 0x1a2a48,
     .road = 0x484848, .urban = 0xb4b4b4, .urban_fill = 0x505050, .runway = 0xffffff, .runway_edge = 0x707070,
     .city = {0xffffff, 0xd0d0d0, 0xa0a0a0, 0x808080}, .airport = 0xffffff, .label = 0xe0e0e0, .label_apt = 0xffffff,
     .ring = 0x3a3a3a, .axis = 0x262626, .ring_text = 0x707070, .north = 0xf0f0f0, .wedge = 0xc0c0c0, .beam = 0xffffff,
     .own = 0xffffff, .dash = 0x808080,
     .plane = {0x808080, 0xa0a0a0, 0xc0c0c0, 0xd8d8d8, 0xeeeeee, 0xffffff}},
    {.name = "Sunset",
     .coast = 0xff7a59, .border = 0xc0507a, .admin = 0x6a3060, .river = 0x4a7ae0, .lake = 0x5a8af0, .lake_fill = 0x16308a,
     .road = 0x6a3a3a, .urban = 0xffb070, .urban_fill = 0x6a4020, .runway = 0xffe8b0, .runway_edge = 0x8a5a4a,
     .city = {0xffe0b0, 0xffb88a, 0xd88aa0, 0xa070a0}, .airport = 0xffd23f, .label = 0xffd6c0, .label_apt = 0xffd23f,
     .ring = 0x4a2438, .axis = 0x2e1624, .ring_text = 0xa0607a, .north = 0xffa080, .wedge = 0xff5e7a, .beam = 0xffc0b0,
     .own = 0xffffff, .dash = 0xc06a8a,
     .plane = {0xffd23f, 0xffb347, 0xff7a59, 0xff5e7a, 0xc0507a, 0xa070d0}},
};

_Static_assert(sizeof(THEMES) / sizeof(THEMES[0]) <= 255, "flight_cfg_t.theme is a uint8_t index");

int vm_theme_count(void) { return (int)(sizeof(THEMES) / sizeof(THEMES[0])); }

const vm_theme_t *vm_theme_get(int i)
{
    if (i < 0 || i >= vm_theme_count()) i = 0;
    return &THEMES[i];
}

static const char *const LAYER_NAMES[VM_L_COUNT] = {"Coastlines", "Country borders", "Regions", "Rivers", "Lakes",
                                                    "Roads", "Runways", "Cities", "Airports"};

const char *vm_layer_name(int i) { return i >= 0 && i < VM_L_COUNT ? LAYER_NAMES[i] : NULL; }
