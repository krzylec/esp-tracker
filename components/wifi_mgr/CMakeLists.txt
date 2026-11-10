idf_component_register(SRCS "wifi_mgr.c" "dns_server.c" INCLUDE_DIRS "include"
                       REQUIRES settings nvs_flash esp_wifi esp_netif esp_event esp_timer lwip mdns)
