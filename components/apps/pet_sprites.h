// Pet app sprites (const I4 images in flash). Pet frames are 32x32, icons 16x16.
#pragma once
#include "lvgl.h"

typedef enum {
    PET_F_IDLE_A, PET_F_IDLE_B, PET_F_BLINK,
    PET_F_EAT_A, PET_F_EAT_B,
    PET_F_HAPPY_A, PET_F_HAPPY_B,
    PET_F_HUNGRY_A, PET_F_HUNGRY_B,
    PET_F_SLEEP_A, PET_F_SLEEP_B,
    PET_F_COUNT
} pet_frame_t;

// The first three food icons follow the pet_state_feed() food index: onigiri, fish, mochi.
typedef enum {
    PET_I_HEART, PET_I_SPARK, PET_I_ZZ,
    PET_I_ONIGIRI, PET_I_FISH, PET_I_MOCHI,
    PET_I_PLANT, PET_I_LAMP,
    PET_I_COUNT
} pet_icon_t;

// Valid after pet_sprites_load() (ARGB8888 copies in PSRAM); NULL before or after pet_sprites_free().
extern const lv_image_dsc_t *pet_frames[PET_F_COUNT];
extern const lv_image_dsc_t *pet_icons[PET_I_COUNT];
bool pet_sprites_load(void);
void pet_sprites_free(void);
