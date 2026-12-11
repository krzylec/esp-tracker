idf_component_register(SRCS "meteo.c" "meteo_cfg.c" "fetch.c" "parse.c" "wmo.c" INCLUDE_DIRS "include"
                       REQUIRES nvs_flash esp_http_client esp-tls json esp_timer heap gps notify timesync settings wifi_mgr)
