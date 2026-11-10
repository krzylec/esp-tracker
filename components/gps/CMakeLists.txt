idf_component_register(SRCS "gps.c" INCLUDE_DIRS "include"
                       REQUIRES settings esp_driver_uart esp_driver_i2c esp_timer nvs_flash
                                waveshare__esp32_s3_touch_amoled_1_75)
