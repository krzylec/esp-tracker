idf_component_register(SRCS "maptiles.c" "maptiles_store.c" "maptiles_fetch.c" "maptiles_render.c" INCLUDE_DIRS "include"
                       REQUIRES flights esp_rom gps esp_http_client esp-tls spiffs esp_timer heap espressif__libpng)
