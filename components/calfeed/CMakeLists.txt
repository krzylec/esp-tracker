idf_component_register(SRCS "calfeed.c" "fetch.c" "ics.c" "ics_time.c" "fold.c" INCLUDE_DIRS "include"
                       REQUIRES nvs_flash esp_http_client esp-tls esp_timer heap timesync settings wifi_mgr notify)
