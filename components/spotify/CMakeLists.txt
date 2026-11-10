idf_component_register(SRCS "spotify.c" INCLUDE_DIRS "include"
                       REQUIRES settings wifi_mgr esp_http_client esp_timer json heap mbedtls esp-tls nvs_flash
                                espressif__esp_new_jpeg)
