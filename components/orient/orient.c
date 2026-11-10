// Screen rotation: fixed (0/90/180/270) or automatic from the accelerometer.
// Auto mode needs a one-time two-pose calibration so no assumption about the IMU mounting is made.
#include <math.h>
#include <string.h>
#include "orient.h"
#include "imu.h"
#include "bsp/esp-bsp.h"
#include "lvgl.h"
#include "nvs.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "orient";

#define HOLD_MS 1000     // a new orientation must be stable this long before the UI rotates
#define THRESH 0.75f     // cosine to a calibrated pose (about 41 degrees)

static volatile int s_mode;
static int s_applied = -1;
static bool s_cal, s_have_a;
static float s_a[3], s_b[3];  // unit vectors (sensor frame) of pose A and pose B

static float dot3(const float *x, const float *y) { return x[0] * y[0] + x[1] * y[1] + x[2] * y[2]; }

static void apply_deg(int deg)
{
    if (deg == s_applied) return;
    bsp_display_lock(-1);
    esp_err_t e = bsp_display_set_orientation(deg);
    if (e == ESP_OK) {
        s_applied = deg;
        lv_obj_invalidate(lv_screen_active());  // the panel scan direction changed: redraw everything
    }
    bsp_display_unlock();
    ESP_LOGI(TAG, "rotation %d deg: %s", deg, esp_err_to_name(e));
}

static void load_cal(void)
{
    nvs_handle_t h;
    float v[6];
    size_t len = sizeof(v);
    if (nvs_open("tracker", NVS_READONLY, &h) != ESP_OK) return;
    if (nvs_get_blob(h, "orient_cal", v, &len) == ESP_OK && len == sizeof(v)) {
        memcpy(s_a, v, sizeof(s_a));
        memcpy(s_b, v + 3, sizeof(s_b));
        s_cal = true;
    }
    nvs_close(h);
}

static void save_cal(void)
{
    nvs_handle_t h;
    float v[6];
    memcpy(v, s_a, sizeof(s_a));
    memcpy(v + 3, s_b, sizeof(s_b));
    if (nvs_open("tracker", NVS_READWRITE, &h) != ESP_OK) return;
    nvs_set_blob(h, "orient_cal", v, sizeof(v));
    nvs_commit(h);
    nvs_close(h);
}

static void orient_task(void *arg)
{
    int cand = -1;
    uint32_t since = 0;
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(250));
        if (s_mode != ORIENT_MODE_AUTO || !s_cal) continue;
        float a[3];
        if (!imu_get_accel(a)) continue;
        float n = sqrtf(dot3(a, a));
        if (n < 0.5f) continue;
        for (int i = 0; i < 3; i++) a[i] /= n;
        float ca = dot3(a, s_a), cb = dot3(a, s_b);
        int want = -1;  // rotation (clockwise degrees) that keeps the picture upright
        if (ca > THRESH) want = 0;            // board upright
        else if (cb > THRESH) want = 270;     // board turned 90 deg clockwise -> counter-rotate the picture
        else if (ca < -THRESH) want = 180;    // upside down
        else if (cb < -THRESH) want = 90;     // board turned 90 deg counter-clockwise
        if (want < 0) { cand = -1; continue; }  // flat or in between: keep the current rotation
        uint32_t now = xTaskGetTickCount() * portTICK_PERIOD_MS;
        if (want != cand) { cand = want; since = now; }
        else if (now - since >= HOLD_MS && want != s_applied) apply_deg(want);
    }
}

esp_err_t orient_capture_pose(char pose)
{
    float sum[3] = {0, 0, 0};
    int n = 0;
    for (int i = 0; i < 30; i++) {
        float a[3];
        if (imu_get_accel(a)) {
            for (int k = 0; k < 3; k++) sum[k] += a[k];
            n++;
        }
        vTaskDelay(pdMS_TO_TICKS(20));
    }
    if (n < 10) return ESP_ERR_NOT_FOUND;
    float len = sqrtf(dot3(sum, sum));
    if (len < 0.5f * n) return ESP_ERR_INVALID_RESPONSE;  // bad reading
    for (int k = 0; k < 3; k++) sum[k] /= len;
    if (pose == 'A') {
        memcpy(s_a, sum, sizeof(s_a));
        s_have_a = true;
        return ESP_OK;
    }
    if (pose == 'B' && s_have_a) {
        if (fabsf(dot3(sum, s_a)) > 0.5f) return ESP_ERR_INVALID_ARG;  // poses too similar: board was not turned
        memcpy(s_b, sum, sizeof(s_b));
        save_cal();
        s_cal = true;
        s_have_a = false;
        return ESP_OK;
    }
    return ESP_ERR_INVALID_STATE;
}

void orient_set_mode(int mode)
{
    if (mode < 0 || mode > ORIENT_MODE_AUTO) mode = 0;
    s_mode = mode;
    if (mode < ORIENT_MODE_AUTO) apply_deg(mode * 90);
    else if (!s_cal) apply_deg(0);
}

void orient_get(orient_status_t *out)
{
    out->mode = s_mode;
    out->applied_deg = s_applied < 0 ? 0 : s_applied;
    out->calibrated = s_cal;
    out->have_pose_a = s_have_a;
}

esp_err_t orient_start(int mode)
{
    load_cal();
    if (mode == 0 || (mode == ORIENT_MODE_AUTO && !s_cal)) {
        s_mode = mode;
        s_applied = 0;  // the panel starts unrotated: nothing to send
    } else {
        orient_set_mode(mode);
    }
    xTaskCreate(orient_task, "orient", 3072, NULL, 3, NULL);
    return ESP_OK;
}
