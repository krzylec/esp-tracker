// Pet app sprites of the selected skin: expanded to ARGB8888 in PSRAM (LVGL cannot draw scaled I4 here), right-facing only: pet_view.c mirrors while it expands a frame to screen size.
#pragma once
#include <stdbool.h>
#include "lvgl.h"
#include "pet_skins.h"

#define PET_PX 32
#define PET_ICON_PX 16

/** Loads the skin (index into the skin table). The previous skin is freed only after the new one is complete.
 *  Must run on the LVGL thread while no widget uses the old images (app open). Returns false on bad index or no PSRAM. */
bool pet_sprites_load(uint8_t skin);
/** 32x32 ARGB8888 image of a frame (facing right). NULL before a successful load. */
const lv_image_dsc_t *pet_frame_img(pet_frame_t f);
const lv_image_dsc_t *pet_icon_img(pet_icon_t i);
/** PSRAM bytes held by the loaded skin (diagnostics). */
uint32_t pet_sprites_bytes(void);
