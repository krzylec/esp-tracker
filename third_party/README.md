# third_party

`waveshare__esp32_s3_touch_amoled_1_75` is a local copy of `waveshare/esp32_s3_touch_amoled_1_75` (Component Registry) with one patch:
`buffer_height` 50 -> 12 in `esp32_s3_touch_amoled_1_75.c`. Wi-Fi leaves internal RAM fragmented, and the
SPI driver needs a DMA bounce buffer (one flush chunk) in internal RAM; 50 rows (46 KB) failed, 12 rows (11 KB) fit (20 rows no longer did once more firmware features were added).
It is wired in through `override_path` in `main/idf_component.yml`.

Second patch: `bsp_display_set_orientation(degrees)` (picture rotation + touch) at the end of
`esp32_s3_touch_amoled_1_75.c`, declared in `include/bsp/esp32_s3_touch_amoled_1_75.h`.

Third patch: `bsp_display_start()` pins the LVGL task to core 1 (`task_core_id = 1`) so heavy drawing cannot starve Wi-Fi on core 0.

Update (firmware 0.21.1): `buffer_height` 12 -> 8 and `use_psram` true -> false in the same file. With PSRAM draw buffers the SPI panel driver allocated an internal bounce buffer for every flush; after some hours internal RAM was fragmented (largest block fell below one chunk) and the display and web server stalled. Now both draw buffers (2 x 8 rows, about 15 KB) are allocated once at boot in internal DMA RAM, so no per-flush allocation remains.

Update (firmware 0.39.5): do NOT raise `buffer_height` above 8. 16 rows (tried in 0.39.3-0.39.4, to cut the screen scan line) booted fine after an OTA update but hung 3 of 3 times after a hardware reset or power-up: the LVGL task never released the display lock, `launcher_start` waited in `bsp_display_lock`, the screen stayed white and Wi-Fi never started. 8 rows booted 3 of 3. Always test a display change with a hardware reset (`tools_monitor.py` or unplugging USB), not only with OTA.

Update (firmware 0.41.0): `bsp_display_brightness_set()` takes the LVGL adapter lock around the SPI command. Without it, the call from `app_main` right after `bsp_display_start()` could run while the LVGL task flushed the first frame; the panel IO is not thread-safe, the SPI transfer then never finished and the boot stayed on a white screen (the boot guard recorded `app_main` blocked in `panel_io_spi_tx_param`). This was the intermittent hang after a reset, not the draw buffer size.

Update (rotation prototype, branch claude/elastic-dirac-b27544): rotation is done in software. The panel always stays at
MADCTL 0x00 with the stock window offset (6, 0); `bsp_display_rotation_set` only calls `lv_display_set_rotation`, and
`bsp_rot_draw_bitmap` (registered with `esp_lv_adapter_set_draw_bitmap_callbacks`) rotates every flushed chunk into one extra
buffer (one draw buffer in size, about 7.5 KB of internal DMA RAM, allocated once at boot). Touch keeps the rotation-0 flags;
LVGL maps the point with the display rotation. This replaces the MADCTL table with offsets measured per rotation and the full
480 x 480 RAM clear on every rotation change (the clear now runs once at init). Diagnostics: `display_rotation` in /api/diag.
