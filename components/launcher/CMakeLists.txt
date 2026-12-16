idf_component_register(SRCS "launcher.c" "menu.c" "pixel_clean.c" "ui_theme.c" "icons.c" "lv_mem_psram.c" "touch_inject.c"
                            "bg_image.c" "bg_store.c" "bg_png.c" "bg_gif.c" "bg_comp.c" "analog_face.c"
                            "fonts/ui_font_pl_14.c" "fonts/ui_font_pl_20.c" "fonts/ui_font_pl_28.c" "fonts/ui_font_pl_48.c"
                       INCLUDE_DIRS "include"
                       REQUIRES heap settings i18n power wifi_mgr timesync esp_timer lvgl__lvgl waveshare__esp32_s3_touch_amoled_1_75 esp_driver_gpio
                                spiffs espressif__libpng)

# LVGL calls lv_malloc_core & co. (lv_mem_psram.c): the symbols must be pulled in although liblvgl is linked after this library
foreach(sym lv_mem_init lv_mem_deinit lv_mem_add_pool lv_mem_remove_pool lv_malloc_core lv_realloc_core lv_free_core lv_mem_monitor_core lv_mem_test_core)
    target_link_libraries(${COMPONENT_LIB} INTERFACE "-Wl,--undefined=${sym}")
endforeach()
