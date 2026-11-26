// QMI8658 6-axis IMU: accelerometer only (enough for tilt control).
#include <string.h>
#include "imu.h"
#include "driver/i2c_master.h"
#include "bsp/esp-bsp.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"

static const char *TAG = "imu";

#define REG_WHO_AM_I 0x00
#define REG_CTRL1 0x02
#define REG_CTRL2 0x03
#define REG_CTRL7 0x08
#define REG_AX_L 0x35
#define ACC_LSB_PER_G 8192.0f  // +-4 g range
#define IMU_ERR_LIMIT 100      // consecutive failed reads (about a second) before the IMU counts as gone
#define IMU_RETRY_MS 500       // poll period while it is gone

static i2c_master_dev_handle_t s_dev;
static SemaphoreHandle_t s_mx;
static float s_acc[3];
static bool s_ok;

static bool write_reg(uint8_t reg, uint8_t val)
{
    uint8_t b[2] = {reg, val};
    return i2c_master_transmit(s_dev, b, 2, 100) == ESP_OK;
}

static bool read_regs(uint8_t reg, uint8_t *buf, size_t n)
{
    return i2c_master_transmit_receive(s_dev, &reg, 1, buf, n, 100) == ESP_OK;
}

static bool probe_and_init(void)
{
    i2c_master_bus_handle_t bus = bsp_i2c_get_handle();
    if (!bus) return false;
    for (uint8_t addr = 0x6A; addr <= 0x6B; addr++) {
        if (i2c_master_probe(bus, addr, 100) != ESP_OK) continue;
        i2c_device_config_t cfg = {.dev_addr_length = I2C_ADDR_BIT_LEN_7, .device_address = addr, .scl_speed_hz = 400000};
        if (i2c_master_bus_add_device(bus, &cfg, &s_dev) != ESP_OK) return false;
        uint8_t id = 0;
        if (!read_regs(REG_WHO_AM_I, &id, 1) || id != 0x05) {
            ESP_LOGW(TAG, "unexpected WHO_AM_I 0x%02X at 0x%02X", id, addr);
            return false;
        }
        bool ok = write_reg(REG_CTRL1, 0x40)    // address auto-increment
                  && write_reg(REG_CTRL2, 0x15) // accel +-4 g, 125 Hz
                  && write_reg(REG_CTRL7, 0x01); // enable accelerometer
        ESP_LOGI(TAG, "QMI8658 at 0x%02X, init %s", addr, ok ? "ok" : "failed");
        return ok;
    }
    return false;
}

static void imu_task(void *arg)
{
    float f[3] = {0, 0, 0};
    bool first = true;
    uint32_t errors = 0;  // consecutive failed reads
    for (;;) {
        uint8_t b[6];
        if (!read_regs(REG_AX_L, b, 6)) {
            if (++errors == IMU_ERR_LIMIT) {
                xSemaphoreTake(s_mx, portMAX_DELAY);
                s_ok = false;  // consumers stop trusting the last tilt value
                xSemaphoreGive(s_mx);
                ESP_LOGW(TAG, "%d failed I2C reads in a row: IMU marked unavailable until it answers again", IMU_ERR_LIMIT);
            }
            if (errors >= IMU_ERR_LIMIT) { vTaskDelay(pdMS_TO_TICKS(IMU_RETRY_MS)); continue; }  // a dead sensor is not polled at 100 Hz
        } else {
            if (errors >= IMU_ERR_LIMIT) { ESP_LOGI(TAG, "IMU answers again"); first = true; }
            errors = 0;
            float v[3] = {(int16_t)(b[0] | b[1] << 8) / ACC_LSB_PER_G, (int16_t)(b[2] | b[3] << 8) / ACC_LSB_PER_G,
                          (int16_t)(b[4] | b[5] << 8) / ACC_LSB_PER_G};
            for (int i = 0; i < 3; i++) f[i] = first ? v[i] : f[i] + 0.35f * (v[i] - f[i]);  // light low-pass
            first = false;
            xSemaphoreTake(s_mx, portMAX_DELAY);
            memcpy(s_acc, f, sizeof(f));
            s_ok = true;
            xSemaphoreGive(s_mx);
        }
        vTaskDelay(pdMS_TO_TICKS(10));
    }
}

bool imu_get_accel(float out[3])
{
    if (!s_mx) return false;  // imu_start failed or was not called
    xSemaphoreTake(s_mx, portMAX_DELAY);
    memcpy(out, s_acc, sizeof(s_acc));
    bool ok = s_ok;
    xSemaphoreGive(s_mx);
    return ok;
}

esp_err_t imu_start(void)
{
    s_mx = xSemaphoreCreateMutex();
    if (!s_mx) { ESP_LOGE(TAG, "no memory for the mutex"); return ESP_ERR_NO_MEM; }
    if (!probe_and_init()) {
        ESP_LOGW(TAG, "IMU not available");
        if (s_dev) { i2c_master_bus_rm_device(s_dev); s_dev = NULL; }
        vSemaphoreDelete(s_mx);
        s_mx = NULL;
        return ESP_ERR_NOT_FOUND;
    }
    if (xTaskCreate(imu_task, "imu", 3072, NULL, 5, NULL) != pdPASS) {
        ESP_LOGE(TAG, "no memory for the task");
        i2c_master_bus_rm_device(s_dev);
        s_dev = NULL;
        vSemaphoreDelete(s_mx);
        s_mx = NULL;
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}
