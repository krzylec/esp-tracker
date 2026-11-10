// Local addition: touch reader task + LVGL input device (see touch_reader.c for why it replaces the adapter's reader).
#pragma once
#include "esp_lcd_touch.h"
#include "lvgl.h"

/** Starts the reader for `tp` and creates the LVGL pointer device on `disp`. Returns NULL on failure. */
lv_indev_t *bsp_touch_reader_start(esp_lcd_touch_handle_t tp, lv_display_t *disp);
