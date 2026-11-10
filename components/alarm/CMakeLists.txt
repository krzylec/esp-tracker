idf_component_register(SRCS "alarm.c" INCLUDE_DIRS "include"
                       REQUIRES settings timesync sound nvs_flash esp_timer waveshare__esp32_s3_touch_amoled_1_75 lvgl__lvgl)
