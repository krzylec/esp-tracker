idf_component_register(SRCS "flights.c" "fetch.c" "wide.c" INCLUDE_DIRS "include"
                       REQUIRES settings vectormap gps wifi_mgr nvs_flash esp_http_client esp_timer json heap mbedtls esp-tls)
