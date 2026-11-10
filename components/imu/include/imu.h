#pragma once
#include <stdbool.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/** Starts the QMI8658 accelerometer task (I2C, 100 Hz). Requires the BSP I2C bus to be initialized. */
esp_err_t imu_start(void);
/** Latest low-pass filtered acceleration in g, sensor axes. Returns false if the IMU is not available. */
bool imu_get_accel(float out[3]);

#ifdef __cplusplus
}
#endif
