idf_component_register(SRCS "apps.c" "tilt_app.c" "calc_app.c" "flights_app.c" "flights_icons.c" "qr_util.c" "setup_app.c" "settings_app.c" "settings_rows.c" "settings_pages.c" "settings_wifi.c" "home_app.c" "pc_app.c" "clock_app.c" "calendar_app.c"
                       INCLUDE_DIRS "include" "."
                       REQUIRES alarm calfeed pcmon homeassistant weather sound settings maptiles vectormap power launcher flights gps imu nvs_flash esp_driver_gpio wifi_mgr timesync orient lvgl__lvgl heap esp_system esp_app_format)
