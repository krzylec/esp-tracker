#pragma once
#include <stdbool.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define ORIENT_MODE_AUTO 4  // modes 0..3 = fixed rotation of 0/90/180/270 degrees clockwise

typedef struct {
    int mode;           // 0..3 fixed, 4 auto
    int applied_deg;    // rotation currently shown on the glass
    bool calibrated;    // auto-rotation poses stored
    bool have_pose_a;   // first calibration pose captured, waiting for the second
} orient_status_t;

/** Loads the auto-rotation calibration and starts the auto-rotation task. Requires display and IMU. */
esp_err_t orient_start(int mode);
/** Applies a rotation mode (0..3 fixed, 4 auto). Safe from any thread. */
void orient_set_mode(int mode);
void orient_get(orient_status_t *out);
/**
 * Auto-rotation calibration, two steps: pose 'A' = board upright in its normal orientation,
 * pose 'B' = board turned 90 degrees clockwise (right edge down). Hold still while it samples.
 */
esp_err_t orient_capture_pose(char pose);

#ifdef __cplusplus
}
#endif
