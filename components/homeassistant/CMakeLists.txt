idf_component_register(SRCS "ha.c" INCLUDE_DIRS "include"
                       REQUIRES nvs_flash esp_http_client json esp_timer heap i18n)
