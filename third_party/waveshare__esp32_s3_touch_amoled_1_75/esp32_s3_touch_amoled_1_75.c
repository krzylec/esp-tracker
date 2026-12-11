#include <stdio.h>
#include "esp_timer.h"
#include "esp_heap_caps.h"
#include "esp_lcd_panel_ops.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_io_additions.h"

#include "esp_err.h"
#include "esp_log.h"
#include "esp_check.h"
#include "esp_vfs_fat.h"
#include "esp_spiffs.h"
#include "driver/gpio.h"
#include "driver/ledc.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "esp_lcd_co5300.h"
#include "esp_lcd_touch_cst9217.h"

#include "esp_codec_dev_defaults.h"
#include "bsp/esp32_s3_touch_amoled_1_75.h"
#include "bsp_err_check.h"
#include "bsp_touch_reader.h"
#include "esp_lv_adapter.h"
#include "bsp/display.h"
#include "bsp/touch.h"

static const char *TAG = "ESP32-S3-Touch-AMOLED-1.75";

static i2c_master_bus_handle_t i2c_handle = NULL; // I2C Handle
static bool i2c_initialized = false;
static esp_io_expander_handle_t io_expander = NULL; // IO expander tca9554 handle
static lv_indev_t *disp_indev = NULL;
sdmmc_card_t *bsp_sdcard = NULL; // Global uSD card handler
static esp_lcd_touch_handle_t tp = NULL;
static esp_lcd_panel_handle_t panel_handle = NULL; // LCD panel handle
#define BSP_LCD_COL_GAP 6  // first visible column of the CO5300 RAM (see the CASET in the init sequence)
#define BSP_LCD_GAP_MAX 14  // 480-line RAM - 466 visible
static esp_lcd_panel_io_handle_t io_handle = NULL;
uint8_t brightness;
static i2s_chan_handle_t i2s_tx_chan = NULL;
static i2s_chan_handle_t i2s_rx_chan = NULL;
static const audio_codec_data_if_t *i2s_data_if = NULL; /* Codec data interface */

#define BSP_ES7210_CODEC_ADDR ES7210_CODEC_DEFAULT_ADDR
#define BSP_I2S_GPIO_CFG       \
    {                          \
        .mclk = BSP_I2S_MCLK,  \
        .bclk = BSP_I2S_SCLK,  \
        .ws = BSP_I2S_LCLK,    \
        .dout = BSP_I2S_DOUT,  \
        .din = BSP_I2S_DSIN,   \
        .invert_flags = {      \
            .mclk_inv = false, \
            .bclk_inv = false, \
            .ws_inv = false,   \
        },                     \
    }

static const co5300_lcd_init_cmd_t lcd_init_cmds[] = {
    {0xFE, (uint8_t[]){0x20}, 1, 0},
    {0x19, (uint8_t[]){0x10}, 1, 0},
    {0x1C, (uint8_t[]){0xA0}, 1, 0},

    {0xFE, (uint8_t[]){0x00}, 1, 0},
    {0xC4, (uint8_t[]){0x80}, 1, 0},
    {0x3A, (uint8_t[]){0x55}, 1, 0},
    {0x35, (uint8_t[]){0x00}, 1, 0},
    {0x53, (uint8_t[]){0x20}, 1, 0},
    {0x51, (uint8_t[]){0xFF}, 1, 0},
    {0x63, (uint8_t[]){0xFF}, 1, 0},
    {0x2A, (uint8_t[]){0x00, 0x06, 0x01, 0xD7}, 4, 0},
    {0x2B, (uint8_t[]){0x00, 0x00, 0x01, 0xD1}, 4, 600},
    {0x11, NULL, 0, 600},
    {0x29, NULL, 0, 0},
};

#define BSP_I2S_DUPLEX_MONO_CFG(_sample_rate)                                                         \
    {                                                                                                 \
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(_sample_rate),                                          \
        .slot_cfg = I2S_STD_PHILIP_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_MONO), \
        .gpio_cfg = BSP_I2S_GPIO_CFG,                                                                 \
    }

/**************************************************************************************************
 *
 * I2C Function
 *
 **************************************************************************************************/
esp_err_t bsp_i2c_init(void)
{
    /* I2C was initialized before */
    if (i2c_initialized)
    {
        return ESP_OK;
    }

    i2c_master_bus_config_t i2c_bus_conf = {
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .sda_io_num = BSP_I2C_SDA,
        .scl_io_num = BSP_I2C_SCL,
        .i2c_port = BSP_I2C_NUM,
    };
    BSP_ERROR_CHECK_RETURN_ERR(i2c_new_master_bus(&i2c_bus_conf, &i2c_handle));

    i2c_initialized = true;

    return ESP_OK;
}

esp_err_t bsp_i2c_deinit(void)
{
    BSP_ERROR_CHECK_RETURN_ERR(i2c_del_master_bus(i2c_handle));
    i2c_initialized = false;
    return ESP_OK;
}

i2c_master_bus_handle_t bsp_i2c_get_handle(void)
{
    bsp_i2c_init();
    return i2c_handle;
}

esp_err_t bsp_spiffs_mount(void)
{
    esp_vfs_spiffs_conf_t conf = {
        .base_path = CONFIG_BSP_SPIFFS_MOUNT_POINT,
        .partition_label = CONFIG_BSP_SPIFFS_PARTITION_LABEL,
        .max_files = CONFIG_BSP_SPIFFS_MAX_FILES,
#ifdef CONFIG_BSP_SPIFFS_FORMAT_ON_MOUNT_FAIL
        .format_if_mount_failed = true,
#else
        .format_if_mount_failed = false,
#endif
    };

    esp_err_t ret_val = esp_vfs_spiffs_register(&conf);

    BSP_ERROR_CHECK_RETURN_ERR(ret_val);

    size_t total = 0, used = 0;
    ret_val = esp_spiffs_info(conf.partition_label, &total, &used);
    if (ret_val != ESP_OK)
    {
        ESP_LOGE(TAG, "Failed to get SPIFFS partition information (%s)", esp_err_to_name(ret_val));
    }
    else
    {
        ESP_LOGI(TAG, "Partition size: total: %d, used: %d", total, used);
    }

    return ret_val;
}

esp_err_t bsp_spiffs_unmount(void)
{
    return esp_vfs_spiffs_unregister(CONFIG_BSP_SPIFFS_PARTITION_LABEL);
}

esp_err_t bsp_sdcard_mount(void)
{
    const esp_vfs_fat_sdmmc_mount_config_t mount_config = {
#ifdef CONFIG_BSP_SD_FORMAT_ON_MOUNT_FAIL
        .format_if_mount_failed = true,
#else
        .format_if_mount_failed = false,
#endif
        .max_files = 5,
        .allocation_unit_size = 16 * 1024};

    const sdmmc_host_t host = SDMMC_HOST_DEFAULT();
    const sdmmc_slot_config_t slot_config = {
        .clk = BSP_SD_CLK,
        .cmd = BSP_SD_CMD,
        .d0 = BSP_SD_D0,
        .d1 = GPIO_NUM_NC,
        .d2 = GPIO_NUM_NC,
        .d3 = GPIO_NUM_NC,
        .d4 = GPIO_NUM_NC,
        .d5 = GPIO_NUM_NC,
        .d6 = GPIO_NUM_NC,
        .d7 = GPIO_NUM_NC,
        .cd = SDMMC_SLOT_NO_CD,
        .wp = SDMMC_SLOT_NO_WP,
        .width = 1,
        .flags = 0,
    };

#if !CONFIG_FATFS_LONG_FILENAMES
    ESP_LOGW(TAG, "Warning: Long filenames on SD card are disabled in menuconfig!");
#endif

    return esp_vfs_fat_sdmmc_mount(BSP_SD_MOUNT_POINT, &host, &slot_config, &mount_config, &bsp_sdcard);
}

esp_err_t bsp_sdcard_unmount(void)
{
    return esp_vfs_fat_sdcard_unmount(BSP_SD_MOUNT_POINT, bsp_sdcard);
}

/**************************************************************************************************
 *
 * I2S Audio Function
 *
 **************************************************************************************************/
esp_err_t bsp_audio_init(const i2s_std_config_t *i2s_config)
{
    esp_err_t ret = ESP_FAIL;
    if (i2s_tx_chan && i2s_rx_chan) {
        /* Audio was initialized before */
        return ESP_OK;
    }

    /* Setup I2S peripheral */
    i2s_chan_config_t chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(CONFIG_BSP_I2S_NUM, I2S_ROLE_MASTER);
    chan_cfg.auto_clear = true; // Auto clear the legacy data in the DMA buffer
    BSP_ERROR_CHECK_RETURN_ERR(i2s_new_channel(&chan_cfg, &i2s_tx_chan, &i2s_rx_chan));

    /* Setup I2S channels */
    const i2s_std_config_t std_cfg_default = BSP_I2S_DUPLEX_MONO_CFG(22050);
    const i2s_std_config_t *p_i2s_cfg = &std_cfg_default;
    if (i2s_config != NULL) {
        p_i2s_cfg = i2s_config;
    }

    if (i2s_tx_chan != NULL) {
        ESP_GOTO_ON_ERROR(i2s_channel_init_std_mode(i2s_tx_chan, p_i2s_cfg), err, TAG, "I2S channel initialization failed");
        ESP_GOTO_ON_ERROR(i2s_channel_enable(i2s_tx_chan), err, TAG, "I2S enabling failed");
    }
    if (i2s_rx_chan != NULL) {
        ESP_GOTO_ON_ERROR(i2s_channel_init_std_mode(i2s_rx_chan, p_i2s_cfg), err, TAG, "I2S channel initialization failed");
        ESP_GOTO_ON_ERROR(i2s_channel_enable(i2s_rx_chan), err, TAG, "I2S enabling failed");
    }

    audio_codec_i2s_cfg_t i2s_cfg = {
        .port = CONFIG_BSP_I2S_NUM,
        .rx_handle = i2s_rx_chan,
        .tx_handle = i2s_tx_chan,
    };
    i2s_data_if = audio_codec_new_i2s_data(&i2s_cfg);
    BSP_NULL_CHECK_GOTO(i2s_data_if, err);

    return ESP_OK;

err:
    if (i2s_tx_chan) {
        i2s_del_channel(i2s_tx_chan);
    }
    if (i2s_rx_chan) {
        i2s_del_channel(i2s_rx_chan);
    }

    return ret;
}

esp_codec_dev_handle_t bsp_audio_codec_speaker_init(void)
{
    if (i2s_data_if == NULL) {
        /* Initilize I2C */
        BSP_ERROR_CHECK_RETURN_NULL(bsp_i2c_init());
        /* Configure I2S peripheral and Power Amplifier */
        BSP_ERROR_CHECK_RETURN_NULL(bsp_audio_init(NULL));
    }
    assert(i2s_data_if);

    const audio_codec_gpio_if_t *gpio_if = audio_codec_new_gpio();

    audio_codec_i2c_cfg_t i2c_cfg = {
        .port = BSP_I2C_NUM,
        .addr = ES8311_CODEC_DEFAULT_ADDR,
        .bus_handle = i2c_handle,
    };
    const audio_codec_ctrl_if_t *i2c_ctrl_if = audio_codec_new_i2c_ctrl(&i2c_cfg);
    BSP_NULL_CHECK(i2c_ctrl_if, NULL);

    esp_codec_dev_hw_gain_t gain = {
        .pa_voltage = 5.0,
        .codec_dac_voltage = 3.3,
    };

    es8311_codec_cfg_t es8311_cfg = {
        .ctrl_if = i2c_ctrl_if,
        .gpio_if = gpio_if,
        .codec_mode = ESP_CODEC_DEV_WORK_MODE_DAC,
        .pa_pin = BSP_POWER_AMP_IO,
        .pa_reverted = false,
        .master_mode = false,
        .use_mclk = true,
        .digital_mic = false,
        .invert_mclk = false,
        .invert_sclk = false,
        .hw_gain = gain,
    };
    const audio_codec_if_t *es8311_dev = es8311_codec_new(&es8311_cfg);
    BSP_NULL_CHECK(es8311_dev, NULL);

    esp_codec_dev_cfg_t codec_dev_cfg = {
        .dev_type = ESP_CODEC_DEV_TYPE_OUT,
        .codec_if = es8311_dev,
        .data_if = i2s_data_if,
    };
    return esp_codec_dev_new(&codec_dev_cfg);
}

esp_codec_dev_handle_t bsp_audio_codec_microphone_init(void)
{
    if (i2s_data_if == NULL) {
        /* Initilize I2C */
        BSP_ERROR_CHECK_RETURN_NULL(bsp_i2c_init());
        /* Configure I2S peripheral and Power Amplifier */
        BSP_ERROR_CHECK_RETURN_NULL(bsp_audio_init(NULL));
    }
    assert(i2s_data_if);

    audio_codec_i2c_cfg_t i2c_cfg = {
        .port = BSP_I2C_NUM,
        .addr = BSP_ES7210_CODEC_ADDR,
        .bus_handle = i2c_handle,
    };
    const audio_codec_ctrl_if_t *i2c_ctrl_if = audio_codec_new_i2c_ctrl(&i2c_cfg);
    BSP_NULL_CHECK(i2c_ctrl_if, NULL);

    es7210_codec_cfg_t es7210_cfg = {
        .ctrl_if = i2c_ctrl_if,
    };
    const audio_codec_if_t *es7210_dev = es7210_codec_new(&es7210_cfg);
    BSP_NULL_CHECK(es7210_dev, NULL);

    esp_codec_dev_cfg_t codec_es7210_dev_cfg = {
        .dev_type = ESP_CODEC_DEV_TYPE_IN,
        .codec_if = es7210_dev,
        .data_if = i2s_data_if,
    };
    return esp_codec_dev_new(&codec_es7210_dev_cfg);
}

#define LCD_CMD_BITS (8)
#define LCD_PARAM_BITS (8)
#define LCD_LEDC_CH (CONFIG_BSP_DISPLAY_BRIGHTNESS_LEDC_CH)
#define LVGL_TICK_PERIOD_MS (CONFIG_BSP_DISPLAY_LVGL_TICK)
#define LVGL_MAX_SLEEP_MS (CONFIG_BSP_DISPLAY_LVGL_MAX_SLEEP)
#define BRIGHTNESS_LOCK_TIMEOUT_MS 200

esp_err_t bsp_display_brightness_init(void)
{
    return bsp_display_brightness_set(100);
}

esp_err_t bsp_display_brightness_set(int brightness_percent)
{
    if (panel_handle == NULL)
    {
        ESP_LOGE(TAG, "Panel handle is not initialized");
        return ESP_ERR_INVALID_STATE;
    }

    if (brightness_percent < 0 || brightness_percent > 100)
    {
        ESP_LOGE(TAG, "Invalid brightness percentage. Should be between 0 and 100.");
        return ESP_ERR_INVALID_ARG;
    }

    const uint8_t new_brightness = (uint8_t)(brightness_percent * 255 / 100);

    uint32_t lcd_cmd = 0x51;
    lcd_cmd &= 0xff;
    lcd_cmd <<= 8;
    lcd_cmd |= 0x02 << 24;
    uint8_t param = new_brightness;
    // local patch: the panel IO is not thread-safe. A command sent from app_main while the LVGL task flushes the first frame right after
    // boot left the SPI transfer waiting forever (white screen, no Wi-Fi). A flush runs synchronously under the adapter lock, so holding
    // it here keeps the two apart; the lock is recursive (LVGL-thread callers are fine) and fails harmlessly before the adapter exists.
    // The wait is bounded (an unbounded one could hang a web request or the launcher): on a timeout nothing is sent and the caller retries.
    const esp_err_t lock_err = esp_lv_adapter_lock(BRIGHTNESS_LOCK_TIMEOUT_MS);
    if (lock_err == ESP_ERR_TIMEOUT)
    {
        ESP_LOGW(TAG, "brightness %d%%: display lock timeout after %d ms, retry later", brightness_percent, BRIGHTNESS_LOCK_TIMEOUT_MS);
        return ESP_ERR_TIMEOUT;
    }
    const esp_err_t err = esp_lcd_panel_io_tx_param(io_handle, lcd_cmd, &param, 1);
    if (lock_err == ESP_OK) esp_lv_adapter_unlock();

    if (err != ESP_OK)
    {
        ESP_LOGW(TAG, "brightness %d%%: panel command failed: %s", brightness_percent, esp_err_to_name(err));
        return err;
    }
    brightness = new_brightness;
    return ESP_OK;
}

int bsp_display_brightness_get(void)
{
    if (panel_handle == NULL)
    {
        ESP_LOGE(TAG, "Panel handle is not initialized");
        return -1;
    }

    return brightness * 100 / 255;
}

esp_err_t bsp_display_backlight_off(void)
{
    ESP_LOGI(TAG, "Backlight off");
    return bsp_display_brightness_set(0);
}

esp_err_t bsp_display_backlight_on(void)
{
    ESP_LOGI(TAG, "Backlight on");
    return bsp_display_brightness_set(100);
}
#if LVGL_VERSION_MAJOR >= 9
static void rounder_event_cb(lv_event_t *e)
{
    lv_area_t *area = (lv_area_t *)lv_event_get_param(e);
    uint16_t x1 = area->x1;
    uint16_t x2 = area->x2;

    uint16_t y1 = area->y1;
    uint16_t y2 = area->y2;

    // round the start of coordinate down to the nearest 2M number
    area->x1 = (x1 >> 1) << 1;
    area->y1 = (y1 >> 1) << 1;
    // round the end of coordinate up to the nearest 2N+1 number
    area->x2 = ((x2 >> 1) << 1) + 1;
    area->y2 = ((y2 >> 1) << 1) + 1;
}
#else
static void bsp_lvgl_rounder_cb(lv_disp_drv_t *disp_drv, lv_area_t *area)
{
    uint16_t x1 = area->x1;
    uint16_t x2 = area->x2;

    uint16_t y1 = area->y1;
    uint16_t y2 = area->y2;

    // round the start of coordinate down to the nearest 2M number
    area->x1 = (x1 >> 1) << 1;
    area->y1 = (y1 >> 1) << 1;
    // round the end of coordinate up to the nearest 2N+1 number
    area->x2 = ((x2 >> 1) << 1) + 1;
    area->y2 = ((y2 >> 1) << 1) + 1;
}
#endif
// Local addition: the CO5300 keeps its whole 480 x 480 RAM while powered, and LVGL only ever writes the 466 x 466 window at
// (6, 0). The 14 rows / columns outside it hold power-on noise. Since rotation is done in software the window never moves, so
// one clear at init is enough. Paint the whole RAM black through a (0, 0) window; the caller sets the final gap afterwards.
// The zero buffer is reused by every chunk, which is safe because all chunks carry the same data.
#define BSP_RAM_SIDE 480
#define BSP_RAM_CHUNK_LINES 2  // 1.9 KB of internal RAM: internal RAM is the scarce resource
static int s_ram_clears, s_ram_clear_ms, s_ram_clear_err;  // diagnostics, read by bsp_display_ram_clear_stats

static esp_err_t bsp_panel_ram_clear(void)
{
    static uint16_t zero[BSP_RAM_SIDE * BSP_RAM_CHUNK_LINES];  // internal RAM (.bss), DMA capable, all zero = black
    const int64_t t0 = esp_timer_get_time();
    esp_err_t err = esp_lcd_panel_set_gap(panel_handle, 0, 0);
    for (int y = 0; err == ESP_OK && y < BSP_RAM_SIDE; y += BSP_RAM_CHUNK_LINES) {
        err = esp_lcd_panel_draw_bitmap(panel_handle, 0, y, BSP_RAM_SIDE, y + BSP_RAM_CHUNK_LINES, zero);
    }
    const int ms = (int)((esp_timer_get_time() - t0) / 1000);
    s_ram_clears++;
    s_ram_clear_ms = ms;
    if (err != ESP_OK) s_ram_clear_err++;
    ESP_LOGI(TAG, "panel RAM cleared: %s, %d ms", esp_err_to_name(err), ms);
    return err;
}

void bsp_display_ram_clear_stats(int *count, int *last_ms, int *errors)
{
    if (count) *count = s_ram_clears;
    if (last_ms) *last_ms = s_ram_clear_ms;
    if (errors) *errors = s_ram_clear_err;
}

// Local addition: software rotation. The panel always runs in its stock orientation (MADCTL 0x00, window offset 6 / 0), so
// the window inside the 480 x 480 RAM never moves and no per-rotation offset is needed. LVGL renders in logical coordinates
// (lv_display_set_rotation) and each flushed chunk is rotated here into s_rot_buf before it goes to the panel.
// One buffer is enough: LVGL waits for the previous flush to finish (wait_for_flushing in lv_refr.c) before it calls the
// next one, and the adapter reports the flush ready only from the SPI done-ISR, so s_rot_buf is never overwritten in flight.
// The adapter has already byte-swapped the RGB565 pixels; moving whole 16-bit pixels keeps that.
// Mapping (LVGL lv_display_rotate_area, W = H = 466): LV_DISPLAY_ROTATION_270 -> phys (W-1-ly, lx), the same picture as the
// old hardware "90" (MADCTL MV|MX); LV_DISPLAY_ROTATION_90 -> phys (ly, H-1-lx), the old "270"; 180 -> (W-1-lx, H-1-ly).
static uint16_t *s_rot_buf;       // internal DMA RAM, as large as one LVGL draw buffer, allocated once at boot
static size_t s_rot_buf_px;
static int s_rot_degrees;         // clockwise picture rotation in force (0/90/180/270)
static uint32_t s_rot_flushes, s_rot_errors, s_rot_last_us, s_rot_max_us;  // diagnostics (bsp_display_rotation_stats)

static esp_err_t bsp_rot_draw_bitmap(lv_display_t *disp, esp_lcd_panel_handle_t panel, int x_start, int y_start, int x_end,
                                     int y_end, const void *color_map, void *user_ctx)
{
    (void)user_ctx;
    const lv_display_rotation_t rot = lv_display_get_rotation(disp);
    if (rot == LV_DISPLAY_ROTATION_0) {
        return esp_lcd_panel_draw_bitmap(panel, x_start, y_start, x_end, y_end, color_map);
    }
    const int32_t w = x_end - x_start, h = y_end - y_start;
    if (!s_rot_buf || w <= 0 || h <= 0 || (size_t)(w * h) > s_rot_buf_px) {
        s_rot_errors++;  // the adapter calls flush_ready itself on a non-OK return
        return ESP_ERR_INVALID_SIZE;
    }
    const int64_t t0 = esp_timer_get_time();
    const uint16_t *src = (const uint16_t *)color_map;
    uint16_t *dst = s_rot_buf;
    switch (rot) {
    case LV_DISPLAY_ROTATION_270:  // dst is h wide, w tall: dst(h-1-y, x)
        for (int32_t y = 0; y < h; y++) {
            const uint16_t *s = src + y * w;
            uint16_t *d = dst + (h - 1 - y);
            for (int32_t x = 0; x < w; x++) d[x * h] = s[x];
        }
        break;
    case LV_DISPLAY_ROTATION_90:  // dst is h wide, w tall: dst(y, w-1-x)
        for (int32_t y = 0; y < h; y++) {
            const uint16_t *s = src + y * w;
            uint16_t *d = dst + (w - 1) * h + y;
            for (int32_t x = 0; x < w; x++) d[-x * h] = s[x];
        }
        break;
    default:  // 180: the whole chunk reversed
        for (int32_t i = 0, n = w * h; i < n; i++) dst[n - 1 - i] = src[i];
        break;
    }
    lv_area_t a = {.x1 = x_start, .y1 = y_start, .x2 = x_end - 1, .y2 = y_end - 1};
    lv_display_rotate_area(disp, &a);  // logical -> physical; stays even-aligned because 466 is even
    const uint32_t us = (uint32_t)(esp_timer_get_time() - t0);
    s_rot_last_us = us;
    if (us > s_rot_max_us) s_rot_max_us = us;
    s_rot_flushes++;
    esp_err_t err = esp_lcd_panel_draw_bitmap(panel, a.x1, a.y1, a.x2 + 1, a.y2 + 1, dst);
    if (err != ESP_OK) s_rot_errors++;
    return err;
}

void bsp_display_rotation_stats(bsp_display_rotation_stats_t *out)
{
    if (!out) return;
    out->degrees = s_rot_degrees;
    out->buf_bytes = (uint32_t)(s_rot_buf_px * sizeof(uint16_t));
    out->flushes = s_rot_flushes;
    out->errors = s_rot_errors;
    out->last_us = s_rot_last_us;
    out->max_us = s_rot_max_us;
}

esp_err_t bsp_display_new(const bsp_display_config_t *config, esp_lcd_panel_handle_t *ret_panel, esp_lcd_panel_io_handle_t *ret_io)
{
    esp_err_t ret = ESP_OK;
    assert(config != NULL && config->max_transfer_sz > 0);

    ESP_LOGI(TAG, "Initialize SPI bus");
    const spi_bus_config_t buscfg = CO5300_PANEL_BUS_QSPI_CONFIG(BSP_LCD_PCLK,
                                                                 BSP_LCD_DATA0,
                                                                 BSP_LCD_DATA1,
                                                                 BSP_LCD_DATA2,
                                                                 BSP_LCD_DATA3,
                                                                 config->max_transfer_sz);
    ESP_ERROR_CHECK(spi_bus_initialize(BSP_LCD_SPI_NUM, &buscfg, SPI_DMA_CH_AUTO));

    esp_lcd_panel_io_spi_config_t io_config = CO5300_PANEL_IO_QSPI_CONFIG(BSP_LCD_CS, NULL, NULL);
    io_config.trans_queue_depth = CONFIG_BSP_LCD_TRANS_QUEUE_DEPTH;
    co5300_vendor_config_t vendor_config = {
        .init_cmds = lcd_init_cmds,
        .init_cmds_size = sizeof(lcd_init_cmds) / sizeof(lcd_init_cmds[0]),
        .flags = {
            .use_qspi_interface = 1,
        },
    };
    ESP_ERROR_CHECK(esp_lcd_new_panel_io_spi((esp_lcd_spi_bus_handle_t)BSP_LCD_SPI_NUM, &io_config, &io_handle));
    const esp_lcd_panel_dev_config_t panel_config = {
        .reset_gpio_num = BSP_LCD_RST,
        .rgb_ele_order = LCD_RGB_ELEMENT_ORDER_RGB,
        .bits_per_pixel = BSP_LCD_BITS_PER_PIXEL,
        .vendor_config = &vendor_config,
    };
    ESP_ERROR_CHECK(esp_lcd_new_panel_co5300(io_handle, &panel_config, &panel_handle));
    esp_lcd_panel_set_gap(panel_handle, BSP_LCD_COL_GAP, 0);
    esp_lcd_panel_reset(panel_handle);
    esp_lcd_panel_init(panel_handle);
    bsp_panel_ram_clear();  // before the panel is switched on: no power-on noise from the RAM
    esp_lcd_panel_set_gap(panel_handle, BSP_LCD_COL_GAP, 0);
    esp_lcd_panel_disp_on_off(panel_handle, true);

    if (ret_panel)
    {
        *ret_panel = panel_handle;
    }
    if (ret_io)
    {
        *ret_io = io_handle;
    }
    return ret;
}

esp_err_t bsp_touch_new(const bsp_display_cfg_t *cfg, esp_lcd_touch_handle_t *ret_touch)
{
    assert(cfg != NULL);
    /* Initilize I2C */
    BSP_ERROR_CHECK_RETURN_ERR(bsp_i2c_init());

    /* Initialize touch */
    const esp_lcd_touch_config_t tp_cfg = {
        .x_max = BSP_LCD_H_RES,
        .y_max = BSP_LCD_V_RES,
        .rst_gpio_num = BSP_LCD_TOUCH_RST, // Shared with LCD reset
        .int_gpio_num = BSP_LCD_TOUCH_INT,
        .levels = {
            .reset = 0,
            .interrupt = 0,
        },
        .flags = {
            .swap_xy = cfg->touch_flags.swap_xy,
            .mirror_x = cfg->touch_flags.mirror_x,
            .mirror_y = cfg->touch_flags.mirror_y,
        },
    };
    esp_lcd_panel_io_handle_t tp_io_handle = NULL;
    esp_lcd_panel_io_i2c_config_t tp_io_config = ESP_LCD_TOUCH_IO_I2C_CST9217_CONFIG();
    tp_io_config.scl_speed_hz = CONFIG_BSP_I2C_CLK_SPEED_HZ;
    ESP_RETURN_ON_ERROR(esp_lcd_new_panel_io_i2c(i2c_handle, &tp_io_config, &tp_io_handle), TAG, "");
    return esp_lcd_touch_new_i2c_cst9217(tp_io_handle, &tp_cfg, ret_touch);
}

/**************************************************************************************************
 *
 * IO Expander Function
 *
 **************************************************************************************************/
esp_io_expander_handle_t bsp_io_expander_init(void)
{
    BSP_ERROR_CHECK_RETURN_ERR(bsp_i2c_init());
    if (!io_expander)
    {
        BSP_ERROR_CHECK_RETURN_NULL(esp_io_expander_new_i2c_tca9554(i2c_handle, BSP_IO_EXPANDER_I2C_ADDRESS, &io_expander));
    }
    return io_expander;
}

static lv_display_t *bsp_display_lcd_init(const bsp_display_cfg_t *cfg)
{
    assert(cfg != NULL);
    const bsp_display_config_t disp_config = {
        .max_transfer_sz = BSP_LCD_H_RES * BSP_LCD_V_RES * BSP_LCD_BITS_PER_PIXEL / 8,
    };

    BSP_ERROR_CHECK_RETURN_NULL(bsp_display_new(&disp_config, &panel_handle, &io_handle));

    ESP_LOGD(TAG, "Add LCD screen");
    esp_lv_adapter_display_config_t disp_cfg = {
        .panel = panel_handle,
        .panel_io = io_handle,
        .profile = {
            .interface = ESP_LV_ADAPTER_PANEL_IF_OTHER,
            .rotation = cfg->rotation,
            .hor_res = BSP_LCD_H_RES,
            .ver_res = BSP_LCD_V_RES,
            .buffer_height = 8,   // local patch: two small draw buffers allocated ONCE at boot in internal DMA RAM (no per-flush bounce allocation)
            .use_psram = false,  // local patch: PSRAM draw buffers made the SPI driver malloc a bounce buffer for every flush; fragmentation then starved it
            .enable_ppa_accel = false,
            .require_double_buffer = true,
        },
        .tear_avoid_mode = cfg->tear_avoid_mode,
    };

    lv_display_t *disp = esp_lv_adapter_register_display(&disp_cfg);
    if (!disp)
    {
        return NULL;
    }

#if LVGL_VERSION_MAJOR >= 9
    lv_display_add_event_cb(disp, rounder_event_cb, LV_EVENT_INVALIDATE_AREA, NULL);
#else
    lv_disp_t *disp_v8 = (lv_disp_t *)disp;
    if (disp_v8 && disp_v8->driver)
    {
        disp_v8->driver->rounder_cb = bsp_lvgl_rounder_cb;
    }
#endif

#if LVGL_VERSION_MAJOR >= 9
    // local patch: software rotation (see bsp_rot_draw_bitmap). The rotation buffer matches one draw buffer and is taken once
    // here, in internal DMA RAM like the draw buffers, so a later rotation change never allocates. Without it rotation stays
    // at 0 (bsp_display_set_orientation refuses) instead of drawing a wrong picture.
    const uint32_t buf_size = lv_display_get_draw_buf_size(disp);  // bytes of one draw buffer (buf_1)
    const size_t bytes = buf_size ? buf_size : (size_t)BSP_LCD_H_RES * 8 * sizeof(uint16_t);
    s_rot_buf = heap_caps_malloc(bytes, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
    if (s_rot_buf) {
        s_rot_buf_px = bytes / sizeof(uint16_t);
        const esp_lv_adapter_draw_bitmap_callbacks_t cbs = {.custom_draw_bitmap = bsp_rot_draw_bitmap};
        esp_err_t err = esp_lv_adapter_set_draw_bitmap_callbacks(disp, &cbs, NULL);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "rotation callback not registered: %s", esp_err_to_name(err));
            heap_caps_free(s_rot_buf);
            s_rot_buf = NULL;
            s_rot_buf_px = 0;
        }
    }
    ESP_LOGI(TAG, "software rotation buffer: %u B %s", (unsigned)bytes, s_rot_buf ? "ok" : "NOT available (rotation off)");
#endif

    return disp;
}

static lv_indev_t *bsp_display_indev_init(const bsp_display_cfg_t *cfg, lv_display_t *disp)
{
    assert(cfg != NULL);
    BSP_ERROR_CHECK_RETURN_NULL(bsp_touch_new(cfg, &tp));
    assert(tp);

    // local patch: own reader task instead of esp_lv_adapter_register_touch (short taps were lost, see touch_reader.c)
    return bsp_touch_reader_start(tp, disp);
}
/**********************************************************************************************************
 *
 * Display Function
 *
 **********************************************************************************************************/
lv_display_t *bsp_display_start(void)
{
    bsp_display_cfg_t cfg = {
        .lv_adapter_cfg = ESP_LV_ADAPTER_DEFAULT_CONFIG(),
        .rotation = ESP_LV_ADAPTER_ROTATE_0,
        .tear_avoid_mode = ESP_LV_ADAPTER_TEAR_AVOID_MODE_NONE,
        .touch_flags = {
            .swap_xy = 0,
            .mirror_x = 1,
            .mirror_y = 1}};
    // local patch: run the LVGL task on core 1 so a busy radar cannot starve Wi-Fi / lwip / httpd on core 0
    cfg.lv_adapter_cfg.task_core_id = 1;
    // local patch: the default 1 ms minimum pause is 0 ticks at CONFIG_FREERTOS_HZ=100, so under load (a frame longer than its
    // period) the LVGL task never blocked: IDLE1 starved (task watchdog) and so did every other task on core 1. One tick minimum.
    cfg.lv_adapter_cfg.task_min_delay_ms = 1000 / configTICK_RATE_HZ;
    return bsp_display_start_with_config(&cfg);
}


lv_display_t *bsp_display_start_with_config(bsp_display_cfg_t *cfg)
{
    lv_display_t *disp;

    assert(cfg != NULL);
    BSP_ERROR_CHECK_RETURN_NULL(esp_lv_adapter_init(&cfg->lv_adapter_cfg));

    BSP_NULL_CHECK(disp = bsp_display_lcd_init(cfg), NULL);

    BSP_NULL_CHECK(disp_indev = bsp_display_indev_init(cfg, disp), NULL);

    BSP_ERROR_CHECK_RETURN_NULL(bsp_display_brightness_init());

    ESP_ERROR_CHECK(esp_lv_adapter_start());

    return disp;
}

lv_indev_t *bsp_display_get_input_dev(void)
{
    return disp_indev;
}

// local patch: software rotation. The panel keeps MADCTL 0x00 and the stock window (BSP_LCD_COL_GAP, 0) at every rotation, so
// the 466 x 466 window never moves inside the 480 x 480 RAM: no per-rotation offset and no RAM clear on a change. (The old
// hardware path needed offsets measured on the board, 90: 4/6, 180: 12/14, 270: 0/10, plus a full RAM clear on every change,
// and still left stale strips at the glass edge.) LVGL renders in logical coordinates and bsp_rot_draw_bitmap rotates each
// flushed chunk. Call with the display lock held.
esp_err_t bsp_display_rotation_set(bsp_display_rotation_t rotation)
{
    static const lv_display_rotation_t LV_ROT[] = {
        [BSP_DISPLAY_ROTATE_0] = LV_DISPLAY_ROTATION_0,
        [BSP_DISPLAY_ROTATE_90] = LV_DISPLAY_ROTATION_270,  // the same picture as the old MADCTL MV|MX
        [BSP_DISPLAY_ROTATE_180] = LV_DISPLAY_ROTATION_180,
        [BSP_DISPLAY_ROTATE_270] = LV_DISPLAY_ROTATION_90,  // the same picture as the old MADCTL MV|MY
    };
    if ((unsigned)rotation >= sizeof(LV_ROT) / sizeof(LV_ROT[0])) {
        ESP_LOGE(TAG, "Invalid rotation value: %d", rotation);
        return ESP_ERR_INVALID_ARG;
    }
    lv_display_t *disp = lv_display_get_default();
    if (panel_handle == NULL || disp == NULL) {
        ESP_LOGE(TAG, "display not initialized");
        return ESP_ERR_INVALID_STATE;
    }
    if (rotation != BSP_DISPLAY_ROTATE_0 && s_rot_buf == NULL) {
        ESP_LOGE(TAG, "rotation %d refused: no software rotation buffer", (int)rotation * 90);
        return ESP_ERR_NO_MEM;
    }
    esp_lcd_panel_set_gap(panel_handle, BSP_LCD_COL_GAP, 0);  // stock window, also undoes a live /api/gap experiment
    lv_display_set_rotation(disp, LV_ROT[rotation]);          // invalidates the whole screen and relayouts (size is square)
    s_rot_degrees = (int)rotation * 90;
    ESP_LOGI(TAG, "display rotation %d deg (software, LVGL rotation %d)", s_rot_degrees, (int)LV_ROT[rotation]);
    return ESP_OK;
}

esp_err_t bsp_display_gap_set(int x, int y)
{
    ESP_RETURN_ON_FALSE(panel_handle, ESP_ERR_INVALID_STATE, TAG, "panel not initialized");
    ESP_RETURN_ON_FALSE(x >= 0 && x <= BSP_LCD_GAP_MAX && y >= 0 && y <= BSP_LCD_GAP_MAX, ESP_ERR_INVALID_ARG, TAG, "gap out of range");
    ESP_LOGI(TAG, "panel window offset x=%d y=%d", x, y);
    return esp_lcd_panel_set_gap(panel_handle, x, y);
}

/**
 * Local addition: rotate the picture (software, see bsp_display_rotation_set) and keep touch in step.
 * `degrees` is the clockwise rotation of the picture on the glass (0/90/180/270), the same meaning as before.
 * Touch keeps the rotation-0 flags (swap=0, mirror_x=1, mirror_y=1: the raw touch is rotated 180 degrees against the panel),
 * which give physical panel coordinates at every rotation; LVGL then maps the point to logical coordinates with the display
 * rotation (indev_pointer_proc -> lv_display_rotate_point in lv_indev.c). For LV_DISPLAY_ROTATION_270 that is (py, W-1-px)
 * and for LV_DISPLAY_ROTATION_90 (H-1-py, px): exactly what the old per-rotation flag table produced for 90 / 270.
 */
esp_err_t bsp_display_set_orientation(int degrees)
{
    const int i = ((degrees / 90) % 4 + 4) % 4;
    esp_err_t err = bsp_display_rotation_set((bsp_display_rotation_t)i);
    if (err != ESP_OK) return err;
    if (tp)
    {
        esp_lcd_touch_set_swap_xy(tp, false);
        esp_lcd_touch_set_mirror_x(tp, true);
        esp_lcd_touch_set_mirror_y(tp, true);
    }
    return ESP_OK;
}

esp_err_t bsp_display_lock(uint32_t timeout_ms)
{
    return esp_lv_adapter_lock(timeout_ms);
}

void bsp_display_unlock(void)
{
    esp_lv_adapter_unlock();
}
