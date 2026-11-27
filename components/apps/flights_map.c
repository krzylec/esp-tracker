// Flights radar: the map part of the static layer (which map is shown, repaint key, raster + vector paint).
#include "flights_map.h"
#include "maptiles.h"
#include "lvgl.h"
#include "esp_log.h"

// what each map kind paints; BOTH puts the lines on the photo and leaves the area fills out so they do not tint it
static const uint8_t KIND_VIEW[] = {
    [MAPK_STREETS] = MV_VECTOR,  // removed kind, sanitize turns it into VECTOR
    [MAPK_TILES] = MV_TILES,
    [MAPK_VECTOR] = MV_VECTOR,
    [MAPK_BOTH] = MV_TILES | MV_VECTOR | MV_NOFILL,
};

int flights_map_view(const flight_cfg_t *cfg, bool in_saver)
{
    if (cfg->map_mode == MAP_OFF) return 0;
    const unsigned kind = in_saver ? cfg->saver_map_kind : cfg->map_kind;
    int bits = kind < sizeof(KIND_VIEW) ? KIND_VIEW[kind] : MV_VECTOR;
    if (!in_saver) return bits;
    // the screensaver shows the photo only with MAP_ALWAYS; BOTH without it falls back to the vector map
    if ((bits & MV_TILES) && cfg->map_mode != MAP_ALWAYS) bits &= MV_VECTOR;
    if (!(bits & MV_VECTOR)) return bits;
    // dim vector items, each switchable (lines, airports, cities); none selected = no vector map
    int sv = 0;
    if (cfg->map_saver || cfg->map_mode == MAP_ALWAYS) sv |= MV_SLINES;
    if (cfg->saver_airports) sv |= MV_SAPT;
    if (cfg->saver_cities) sv |= MV_SCITY;
    return sv ? (bits | MV_DIM | sv) : (bits & MV_TILES);
}

void flights_map_apply_brightness(const radar_look_t *lk)
{
    maptiles_set_brightness(*lk->map_bright);
}

uint64_t flights_map_key(uint64_t key, int mv, const radar_look_t *lk, double center_lat, double center_lon)
{
    if (!mv) return key;  // the map depends on its kind and the view center (the raster basemap also on which tiles have arrived)
    // brightness change (either mode), kind and preset rebuild the layer
    key = key * 1000003u + 1 + mv + ((uint64_t)*lk->map_bright << 16) + ((uint64_t)*lk->map_kind << 24) + ((uint64_t)*lk->map_preset << 28);
    key = key * 1000003u + (uint32_t)(int32_t)(center_lat * 2000.0);
    key = key * 1000003u + (uint32_t)(int32_t)(center_lon * 2000.0);
    return key;
}

void flights_map_log(int mv, const radar_look_t *lk, bool saver)
{
    static uint64_t s_logged[2];
    uint64_t *last = &s_logged[saver ? 1 : 0];
    const uint64_t sig = (uint64_t)mv | ((uint64_t)*lk->line_bright << 8) | ((uint64_t)*lk->line_width << 16) | ((uint64_t)*lk->map_bright << 20) |
                         ((uint64_t)*lk->map_layers << 28) | ((uint64_t)*lk->map_kind << 44) | ((uint64_t)*lk->map_preset << 48);
    if (sig == *last) return;
    *last = sig;
    ESP_LOGI("radar", "%s map: kind %d, preset %d, view 0x%x, line brightness %d%%, width %d, layers 0x%x, tile brightness %d%%",
             saver ? "saver" : "awake", *lk->map_kind, *lk->map_preset, mv, *lk->line_bright, *lk->line_width, (unsigned)*lk->map_layers,
             *lk->map_bright);
}

// the vectormap flags of the screensaver look: dim, with each item switchable; awake draws everything at full strength (0)
static unsigned vector_flags(int mv)
{
    const unsigned fill = (mv & MV_NOFILL) ? VM_F_NOFILL : 0u;
    if (!(mv & MV_DIM)) return fill;
    return fill | VM_F_DIM | ((mv & MV_SLINES) ? VM_F_LINES : 0) | ((mv & MV_SAPT) ? VM_F_AIRPORTS : 0) | ((mv & MV_SCITY) ? VM_F_CITIES : 0);
}

int flights_map_paint(int mv, uint16_t *dst, int size, int r_px, double lat, double lon, float px_per_nm, int view_nm, int max_labels,
                      vm_label_t *vl, bool *tiles_complete, uint32_t *tiles_try_ms)
{
    int nvl = 0;
    if (mv & MV_TILES) {
        maptiles_render(dst, size, size / 2, size / 2, r_px, lat, lon, px_per_nm, tiles_complete);
        *tiles_try_ms = lv_tick_get();
    }
    if (mv & MV_VECTOR)
        nvl = vectormap_render(dst, size, size / 2, size / 2, r_px, lat, lon, px_per_nm, view_nm, vector_flags(mv), vl, max_labels);
    return nvl;
}
