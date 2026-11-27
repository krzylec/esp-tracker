idf_component_register(SRCS "flights.c" "flights_map_cfg.c" "fetch.c" "wide.c" "sim.c" "demo.c" "category.c" "route.c"
                       INCLUDE_DIRS "include"
                       REQUIRES settings timesync vectormap gps wifi_mgr nvs_flash esp_http_client esp_timer json heap mbedtls esp-tls)
