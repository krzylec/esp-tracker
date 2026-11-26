#include <string.h>
#include "webui_priv.h"
#include "calfeed.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "esp_heap_caps.h"
#include "esp_log.h"

static const char *TAG = "webui";

#define CAL_TEST_TIMEOUT_MS 25000  // two sources at up to 15 s each
#define JOB_STACK_BYTES 6144       // PSRAM: none of the jobs writes flash
#define JOB_PRIO 2
#define JOB_CORE 0
#define HA_ERR_LEN 96

static const char *const JOB_NAME[JOB_KINDS] = {"cal test", "wifi scan", "ha search"};

static StaticSemaphore_t s_mx_buf;
static SemaphoreHandle_t s_mx;
static struct {
    job_state_t state;
    esp_err_t result;
} s_job[JOB_KINDS];

static wifi_scan_entry_t s_wifi[WEBUI_WIFI_SCAN_MAX];
static int s_wifi_n;
static ha_fav_t *s_ha;  // PSRAM, allocated by the first search and kept (owned by this file for the life of the program)
static int s_ha_n;
static char s_ha_err[HA_ERR_LEN];

esp_err_t webui_jobs_init(void)
{
    s_mx = xSemaphoreCreateMutexStatic(&s_mx_buf);
    return s_mx ? ESP_OK : ESP_ERR_NO_MEM;
}

static esp_err_t run_wifi_scan(void)
{
    wifi_scan_entry_t tmp[WEBUI_WIFI_SCAN_MAX];
    const int n = wifi_mgr_scan(tmp, WEBUI_WIFI_SCAN_MAX);
    xSemaphoreTake(s_mx, portMAX_DELAY);
    memcpy(s_wifi, tmp, sizeof(tmp[0]) * (size_t)n);
    s_wifi_n = n;
    xSemaphoreGive(s_mx);
    return ESP_OK;
}

static esp_err_t run_ha_search(void)
{
    char err[HA_ERR_LEN] = "";
    const int n = ha_discover(s_ha, WEBUI_HA_LIST_MAX, err, sizeof(err));
    xSemaphoreTake(s_mx, portMAX_DELAY);
    s_ha_n = n;
    strlcpy(s_ha_err, err, sizeof(s_ha_err));
    xSemaphoreGive(s_mx);
    if (n < 0) ESP_LOGW(TAG, "Home Assistant search failed: %s", err);
    return n >= 0 ? ESP_OK : ESP_FAIL;
}

static void job_task(void *arg)
{
    const job_kind_t k = (job_kind_t)(intptr_t)arg;
    esp_err_t r = ESP_FAIL;
    switch (k) {
    case JOB_CAL_TEST: r = calfeed_test(CAL_TEST_TIMEOUT_MS); break;
    case JOB_WIFI_SCAN: r = run_wifi_scan(); break;
    case JOB_HA_LIST: r = run_ha_search(); break;
    default: break;
    }
    xSemaphoreTake(s_mx, portMAX_DELAY);
    s_job[k].result = r;
    s_job[k].state = JOB_DONE;
    xSemaphoreGive(s_mx);
    if (r == ESP_OK) ESP_LOGI(TAG, "job %s done", JOB_NAME[k]);
    else ESP_LOGW(TAG, "job %s failed: %s", JOB_NAME[k], esp_err_to_name(r));
    vTaskDeleteWithCaps(NULL);
}

esp_err_t webui_job_start(job_kind_t k)
{
    if (k < 0 || k >= JOB_KINDS || !s_mx) return ESP_ERR_INVALID_ARG;
    xSemaphoreTake(s_mx, portMAX_DELAY);
    if (s_job[k].state == JOB_RUNNING) {
        xSemaphoreGive(s_mx);
        return ESP_OK;
    }
    if (k == JOB_HA_LIST && !s_ha) s_ha = heap_caps_malloc(sizeof(ha_fav_t) * WEBUI_HA_LIST_MAX, MALLOC_CAP_SPIRAM);  // under the lock: two servers call this
    if (k == JOB_HA_LIST && !s_ha) {
        xSemaphoreGive(s_mx);
        return ESP_ERR_NO_MEM;
    }
    s_job[k].state = JOB_RUNNING;
    s_job[k].result = ESP_OK;
    xSemaphoreGive(s_mx);
    if (xTaskCreatePinnedToCoreWithCaps(job_task, "webjob", JOB_STACK_BYTES, (void *)(intptr_t)k, JOB_PRIO, NULL, JOB_CORE, MALLOC_CAP_SPIRAM) != pdPASS) {
        xSemaphoreTake(s_mx, portMAX_DELAY);
        s_job[k].state = JOB_IDLE;
        xSemaphoreGive(s_mx);
        ESP_LOGW(TAG, "job %s: no memory for its task", JOB_NAME[k]);
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

job_state_t webui_job_state(job_kind_t k, esp_err_t *result)
{
    if (k < 0 || k >= JOB_KINDS || !s_mx) return JOB_IDLE;
    xSemaphoreTake(s_mx, portMAX_DELAY);
    const job_state_t st = s_job[k].state;
    if (result) *result = s_job[k].result;
    xSemaphoreGive(s_mx);
    return st;
}

int webui_job_wifi_results(wifi_scan_entry_t *out, int max)
{
    xSemaphoreTake(s_mx, portMAX_DELAY);
    int n = s_job[JOB_WIFI_SCAN].state == JOB_DONE ? s_wifi_n : 0;
    if (n > max) n = max;
    memcpy(out, s_wifi, sizeof(out[0]) * (size_t)n);
    xSemaphoreGive(s_mx);
    return n;
}

int webui_job_ha_results(ha_fav_t *out, int max, char *err, size_t err_len)
{
    int n = -1;
    xSemaphoreTake(s_mx, portMAX_DELAY);
    if (s_job[JOB_HA_LIST].state != JOB_DONE) {
        strlcpy(err, "No result yet", err_len);
    } else if (s_ha_n < 0) {
        strlcpy(err, s_ha_err[0] ? s_ha_err : "Search failed", err_len);
    } else {
        n = s_ha_n < max ? s_ha_n : max;
        memcpy(out, s_ha, sizeof(out[0]) * (size_t)n);
        err[0] = 0;
    }
    xSemaphoreGive(s_mx);
    return n;
}
