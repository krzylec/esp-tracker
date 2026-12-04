#include <string.h>
#include "ota_core.h"
#include "webui_priv.h"
#include "esp_app_desc.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static volatile int s_busy;
static struct {
    esp_err_t last_result;
    int64_t last_ms;
} s_diag;

bool ota_busy_acquire(void) { return !__atomic_exchange_n(&s_busy, 1, __ATOMIC_ACQ_REL); }
void ota_busy_release(void) { __atomic_store_n(&s_busy, 0, __ATOMIC_RELEASE); }

void ota_note(esp_err_t r)
{
    s_diag.last_result = r;
    s_diag.last_ms = esp_timer_get_time() / 1000;
}

void ota_diag_get(esp_err_t *result, int64_t *ms)
{
    *result = s_diag.last_result;
    *ms = s_diag.last_ms;
}

esp_err_t ota_core_begin(ota_ctx_t *c, size_t image_size)
{
    memset(c, 0, sizeof(*c));
    c->part = esp_ota_get_next_update_partition(NULL);
    if (!c->part || image_size < OTA_IMAGE_MIN_BYTES || image_size > c->part->size) return ESP_ERR_INVALID_SIZE;
    c->size = image_size;
    // erase sector by sector while writing: erasing the whole ~4.7 MB up front kept core 0 busy for seconds (IDLE0 task watchdog)
    return esp_ota_begin(c->part, OTA_WITH_SEQUENTIAL_WRITES, &c->h);
}

// Verify this is an ESP Tracker image before writing much; the header may arrive split over several chunks.
static esp_err_t check_header(ota_ctx_t *c, const uint8_t *buf, size_t n)
{
    size_t take = sizeof(c->hdr) - c->hlen < n ? sizeof(c->hdr) - c->hlen : n;
    memcpy(c->hdr + c->hlen, buf, take);
    c->hlen += take;
    if (c->hlen < sizeof(c->hdr)) return ESP_OK;
    const esp_app_desc_t *d = (const esp_app_desc_t *)(c->hdr + sizeof(esp_image_header_t) + sizeof(esp_image_segment_header_t));
    if (c->hdr[0] != ESP_IMAGE_HEADER_MAGIC || d->magic_word != ESP_APP_DESC_MAGIC_WORD ||
        strncmp(d->project_name, esp_app_get_description()->project_name, sizeof(d->project_name)) != 0)
        return ESP_ERR_INVALID_ARG;
    strlcpy(c->version, d->version, sizeof(c->version));
    c->checked = true;
    return ESP_OK;
}

esp_err_t ota_core_feed(ota_ctx_t *c, const uint8_t *buf, size_t n)
{
    if (c->got + n > c->size) return ESP_ERR_INVALID_SIZE;
    if (!c->checked) {
        esp_err_t e = check_header(c, buf, n);
        if (e != ESP_OK) return e;
    }
    esp_err_t we = esp_ota_write(c->h, buf, n);
    if (we != ESP_OK) return we;
    // a fast source never blocks in recv: give core 0's idle task a tick now and then (task watchdog)
    if ((c->got / OTA_YIELD_BYTES) != ((c->got + n) / OTA_YIELD_BYTES)) vTaskDelay(1);
    c->got += n;
    return ESP_OK;
}

esp_err_t ota_core_set_boot(ota_ctx_t *c)
{
    esp_err_t er = esp_ota_set_boot_partition(c->part);
    if (er != ESP_OK) c->fail = OTA_FAIL_BOOT;
    return er;
}

esp_err_t ota_core_finish(ota_ctx_t *c, bool set_boot)
{
    if (!c->checked) {
        ota_core_abort(c);
        c->fail = OTA_FAIL_SHORT;
        return ESP_ERR_INVALID_SIZE;
    }
    esp_err_t er = esp_ota_end(c->h);
    c->h = 0;  // esp_ota_end frees the handle whatever it returns
    if (er != ESP_OK) {
        c->fail = OTA_FAIL_END;
        return er;
    }
    return set_boot ? ota_core_set_boot(c) : ESP_OK;
}

void ota_core_abort(ota_ctx_t *c)
{
    if (c->h) esp_ota_abort(c->h);
    c->h = 0;
}
