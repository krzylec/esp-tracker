idf_component_register(SRCS "webui.c" "webui_jobs.c" "webui_radio.c" "snapshot.c" "webui_touch.c" "history.c" "ota_core.c" "ota_online.c" "tls_identity.c" INCLUDE_DIRS "include"
                       REQUIRES radio weather pcmon freertos lwip alarm calfeed notify homeassistant lvgl__lvgl waveshare__esp32_s3_touch_amoled_1_75 settings wifi_mgr gps flights meteo maptiles vectormap esp_http_server esp_https_server esp_wifi json esp_timer
                                power sound orient launcher apps bootguard timesync esp_system esp_app_format app_update esp_partition mbedtls heap esp_http_client esp-tls
                       EMBED_TXTFILES "${PROJECT_DIR}/web/index.html")
