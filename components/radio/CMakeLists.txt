idf_component_register(SRCS "radio.c" "radio_cfg.c" "radio_net.c" "radio_dec.c" INCLUDE_DIRS "include" "."
                       REQUIRES sound settings esp_http_client esp_ringbuf nvs_flash esp_codec_dev heap esp_timer
                       PRIV_REQUIRES chmorgan__esp-libhelix-mp3)
