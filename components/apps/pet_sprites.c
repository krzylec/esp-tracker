// Pet sprite runtime: turns the compact I4 data of one skin (pet_skins_gen.c) into ARGB8888 images in PSRAM.
// The build has LV_BIN_DECODER_RAM_LOAD off, so LVGL cannot draw scaled I4 images; expanding once per skin (about 165 KB with
// the mirrored copies) is the price. Internal RAM is not used.
#include "pet_sprites.h"
#include <string.h>
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "misc/cache/instance/lv_image_cache.h"

static const char *TAG = "pet_sprites";

#define PALETTE_BYTES (16 * sizeof(lv_color32_t))

typedef struct {
    const lv_image_dsc_t *frames[2][PET_F_COUNT];  // [0] facing right (as drawn), [1] mirrored
    const lv_image_dsc_t *icons[PET_I_COUNT];
    uint32_t bytes;
} sprite_set_t;

static sprite_set_t s_set;
static int s_skin = -1;

int pet_skin_count(void) { return pet_skin_table_count; }

const char *pet_skin_name(int index)
{
    return (index >= 0 && index < pet_skin_table_count) ? pet_skin_table[index].name : "";
}

static void free_img(const lv_image_dsc_t *d)
{
    if (!d) return;
    heap_caps_free((void *)d->data);
    heap_caps_free((void *)d);
}

static void free_set(sprite_set_t *s)
{
    for (int m = 0; m < 2; m++) {
        for (int i = 0; i < PET_F_COUNT; i++) free_img(s->frames[m][i]);
    }
    for (int i = 0; i < PET_I_COUNT; i++) free_img(s->icons[i]);
    memset(s, 0, sizeof(*s));
}

// px: packed I4 rows (w/2 bytes each, high nibble first), pal: 16 BGRA entries. flip mirrors horizontally.
static const lv_image_dsc_t *expand(const uint8_t *pal_bytes, const uint8_t *px, uint32_t w, uint32_t h, bool flip)
{
    const lv_color32_t *pal = (const lv_color32_t *)pal_bytes;
    const size_t bytes = (size_t)w * h * sizeof(lv_color32_t);
    lv_image_dsc_t *d = heap_caps_calloc(1, sizeof(*d), MALLOC_CAP_SPIRAM);
    lv_color32_t *out = heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM);
    if (!d || !out) {
        heap_caps_free(d);
        heap_caps_free(out);
        return NULL;
    }
    for (uint32_t y = 0; y < h; y++) {
        const uint8_t *row = px + y * (w / 2);
        for (uint32_t x = 0; x < w; x++) {
            const uint8_t b = row[x / 2];
            out[y * w + (flip ? w - 1 - x : x)] = pal[(x & 1) ? (b & 0x0f) : (b >> 4)];
        }
    }
    d->header.magic = LV_IMAGE_HEADER_MAGIC;
    d->header.cf = LV_COLOR_FORMAT_ARGB8888;
    d->header.w = w;
    d->header.h = h;
    d->header.stride = w * sizeof(lv_color32_t);
    d->data_size = bytes;
    d->data = (const uint8_t *)out;
    return d;
}

static bool build_set(const pet_skin_t *sk, sprite_set_t *s)
{
    memset(s, 0, sizeof(*s));
    for (int m = 0; m < 2; m++) {
        for (int i = 0; i < PET_F_COUNT; i++) {
            if (!(s->frames[m][i] = expand(sk->palette, sk->frames[i], PET_PX, PET_PX, m == 1))) return false;
            s->bytes += s->frames[m][i]->data_size;
        }
    }
    for (int i = 0; i < PET_I_COUNT; i++) {
        if (!(s->icons[i] = expand(sk->icons[i], sk->icons[i] + PALETTE_BYTES, PET_ICON_PX, PET_ICON_PX, false))) return false;
        s->bytes += s->icons[i]->data_size;
    }
    return true;
}

bool pet_sprites_load(uint8_t skin)
{
    if (skin >= pet_skin_table_count) skin = 0;
    if (pet_skin_table_count <= 0) return false;
    if (s_skin == skin) return true;
    sprite_set_t fresh;
    if (!build_set(&pet_skin_table[skin], &fresh)) {
        ESP_LOGE(TAG, "out of PSRAM while expanding skin '%s' (psram_free=%u)", pet_skin_table[skin].name,
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
        free_set(&fresh);
        return false;
    }
    const bool switched = s_skin >= 0;
    free_set(&s_set);
    if (switched) lv_image_cache_drop(NULL);  // a new image may reuse an address the cache still knows from the old skin (cache is size 0 here, cheap)
    s_set = fresh;
    s_skin = skin;
    ESP_LOGI(TAG, "skin '%s' expanded: %u bytes PSRAM, psram_free=%u", pet_skin_table[skin].name, (unsigned)s_set.bytes,
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
    return true;
}

const lv_image_dsc_t *pet_frame_img(pet_frame_t f, bool left)
{
    return ((unsigned)f < PET_F_COUNT) ? s_set.frames[left ? 1 : 0][f] : NULL;
}

const lv_image_dsc_t *pet_icon_img(pet_icon_t i)
{
    return ((unsigned)i < PET_I_COUNT) ? s_set.icons[i] : NULL;
}

uint32_t pet_sprites_bytes(void) { return s_set.bytes; }
