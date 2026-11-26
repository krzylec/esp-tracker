// AXP2101 power-management chip: battery level, charge state, USB presence (read-only telemetry).
#include <string.h>
#include "power.h"
#include "driver/i2c_master.h"
#include "bsp/esp-bsp.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"

static const char *TAG = "power";

#define AXP_ADDR 0x34
#define REG_STATUS1 0x00        // bit5 VBUS good, bit3 battery present
#define REG_STATUS2 0x01        // bits 7:5 charge direction (1 charging, 2 discharging, 0 standby)
#define REG_GAUGE_CTRL 0x18     // bit3 enables the fuel gauge
#define REG_ADC_CTRL 0x30       // bit0 enables battery voltage measurement
#define REG_VBAT_H 0x34         // 5 high bits
#define REG_VBAT_L 0x35
#define REG_BAT_PERCENT 0xA4

static i2c_master_dev_handle_t s_dev;
static SemaphoreHandle_t s_mx;
static power_status_t s_st;

static bool rd(uint8_t reg, uint8_t *v)
{
    return i2c_master_transmit_receive(s_dev, &reg, 1, v, 1, 100) == ESP_OK;
}

static bool wr(uint8_t reg, uint8_t v)
{
    uint8_t b[2] = {reg, v};
    return i2c_master_transmit(s_dev, b, 2, 100) == ESP_OK;
}

static bool set_bit(uint8_t reg, int bit)
{
    uint8_t v;
    return rd(reg, &v) && ((v & (1 << bit)) || wr(reg, v | (1 << bit)));
}

static void power_task(void *arg)
{
    for (;;) {
        power_status_t p = {.available = true, .percent = -1};
        uint8_t s1, s2;
        if (rd(REG_STATUS1, &s1) && rd(REG_STATUS2, &s2)) {
            p.battery = s1 & (1 << 3);
            p.vbus = (s1 & (1 << 5)) != 0;
            p.state = (power_state_t)(s2 >> 5);
            if (p.state > POWER_DISCHARGING) p.state = POWER_STANDBY;
            if (p.battery) {
                uint8_t pc, h, l;
                if (rd(REG_BAT_PERCENT, &pc) && pc <= 100) p.percent = pc;
                if (rd(REG_VBAT_H, &h) && rd(REG_VBAT_L, &l)) p.mv = ((h & 0x1F) << 8) | l;
            }
        } else {
            p.available = false;
        }
        xSemaphoreTake(s_mx, portMAX_DELAY);
        s_st = p;
        xSemaphoreGive(s_mx);
        vTaskDelay(pdMS_TO_TICKS(5000));
    }
}

void power_get(power_status_t *out)
{
    if (!s_mx) {  // asked before power_start() (the home screen is built first): nothing measured yet
        memset(out, 0, sizeof(*out));
        out->percent = -1;
        return;
    }
    xSemaphoreTake(s_mx, portMAX_DELAY);
    *out = s_st;
    xSemaphoreGive(s_mx);
}

esp_err_t power_start(void)
{
    s_mx = xSemaphoreCreateMutex();
    if (!s_mx) {
        ESP_LOGE(TAG, "mutex allocation failed: no battery telemetry");
        return ESP_ERR_NO_MEM;
    }
    memset(&s_st, 0, sizeof(s_st));
    s_st.percent = -1;
    i2c_master_bus_handle_t bus = bsp_i2c_get_handle();
    if (!bus || i2c_master_probe(bus, AXP_ADDR, 100) != ESP_OK) {
        ESP_LOGW(TAG, "AXP2101 not found");
        return ESP_ERR_NOT_FOUND;
    }
    i2c_device_config_t cfg = {.dev_addr_length = I2C_ADDR_BIT_LEN_7, .device_address = AXP_ADDR, .scl_speed_hz = 400000};
    esp_err_t err = i2c_master_bus_add_device(bus, &cfg, &s_dev);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "cannot add the AXP2101 to the I2C bus: %s", esp_err_to_name(err));
        s_dev = NULL;
        return err;
    }
    if (!set_bit(REG_ADC_CTRL, 0)) ESP_LOGW(TAG, "could not enable the battery ADC");   // battery voltage ADC on
    if (!set_bit(REG_GAUGE_CTRL, 3)) ESP_LOGW(TAG, "could not enable the fuel gauge");  // fuel gauge on
    if (xTaskCreate(power_task, "power", 3072, NULL, 3, NULL) != pdPASS) {
        ESP_LOGE(TAG, "task creation failed: no battery telemetry");
        i2c_master_bus_rm_device(s_dev);
        s_dev = NULL;
        return ESP_ERR_NO_MEM;
    }
    ESP_LOGI(TAG, "AXP2101 monitor started");
    return ESP_OK;
}
