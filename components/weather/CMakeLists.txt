idf_component_register(SRCS "weather.c" INCLUDE_DIRS "include"
                       REQUIRES esp_http_client esp-tls esp_timer heap json espressif__libpng)
