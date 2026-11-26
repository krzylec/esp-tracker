idf_component_register(SRCS "orient.c" INCLUDE_DIRS "include"
                       REQUIRES imu settings lvgl__lvgl nvs_flash waveshare__esp32_s3_touch_amoled_1_75)
