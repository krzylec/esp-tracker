#pragma once
#include <stdbool.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum { POWER_STANDBY = 0, POWER_CHARGING = 1, POWER_DISCHARGING = 2 } power_state_t;

typedef struct {
    bool available;      // AXP2101 answered on I2C
    bool battery;        // a battery is connected
    bool vbus;           // USB power present
    int percent;         // 0..100, -1 if unknown / no battery
    int mv;              // battery voltage in mV, 0 if unknown
    power_state_t state;
} power_status_t;

/** Starts the AXP2101 monitor task (battery gauge + ADC). Requires the BSP I2C bus. */
esp_err_t power_start(void);
void power_get(power_status_t *out);

#ifdef __cplusplus
}
#endif
