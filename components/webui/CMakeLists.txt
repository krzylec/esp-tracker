idf_component_register(SRCS "webui.c" "webui_jobs.c" "snapshot.c" "history.c" "ota_core.c" "ota_online.c" INCLUDE_DIRS "include"
                       REQUIRES weather pcmon freertos lwip alarm calfeed notify homeassistant lvgl__lvgl waveshare__esp32_s3_touch_amoled_1_75 settings wifi_mgr gps flights maptiles vectormap esp_http_server esp_https_server esp_wifi json esp_timer
                                power sound orient launcher apps bootguard timesync esp_system esp_app_format app_update esp_partition mbedtls heap esp_http_client esp-tls
                       EMBED_TXTFILES "${PROJECT_DIR}/web/index.html" "certs/server_cert.pem" "certs/server_key.pem")
