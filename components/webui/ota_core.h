#pragma once
// Internal to the webui component: checked write of a firmware image into the next OTA slot. Used by the manual upload
// (POST /api/ota) and by the online update (ota_online.c); neither the transport nor the signature check lives here.
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"
#include "esp_ota_ops.h"
#include "esp_app_format.h"

#define OTA_IMAGE_MIN_BYTES 100000  // anything smaller cannot be this firmware
#define OTA_YIELD_BYTES (64 * 1024)

typedef enum { OTA_FAIL_NONE, OTA_FAIL_SHORT, OTA_FAIL_END, OTA_FAIL_BOOT } ota_fail_stage_t;

typedef struct {
    esp_ota_handle_t h;  // 0 once ended or aborted
    const esp_partition_t *part;
    size_t size;  // declared image size
    size_t got;
    size_t hlen;
    bool checked;  // header seen and accepted
    uint8_t hdr[sizeof(esp_image_header_t) + sizeof(esp_image_segment_header_t) + sizeof(esp_app_desc_t)];
    char version[sizeof(((esp_app_desc_t *)0)->version)];  // from the image's app descriptor, valid once checked
    ota_fail_stage_t fail;  // set by ota_core_finish
} ota_ctx_t;

/** Picks the next slot and opens it for sequential writes. ESP_ERR_INVALID_SIZE when no slot or size outside
 *  OTA_IMAGE_MIN_BYTES..slot size; otherwise the esp_ota_begin error. */
esp_err_t ota_core_begin(ota_ctx_t *c, size_t image_size);
/** Writes n bytes. Checks the header (ESP_ERR_INVALID_ARG = not an ESP Tracker image) and refuses more than the declared size
 *  (ESP_ERR_INVALID_SIZE). Yields now and then so the idle task feeds its watchdog. The caller aborts on any error. */
esp_err_t ota_core_feed(ota_ctx_t *c, const uint8_t *buf, size_t n);
/** esp_ota_end, then esp_ota_set_boot_partition only when set_boot. On failure c->fail tells which step. The handle is consumed. */
esp_err_t ota_core_finish(ota_ctx_t *c, bool set_boot);
/** Switches boot to the written slot (after the online flow verified the signature). Sets c->fail on failure. */
esp_err_t ota_core_set_boot(ota_ctx_t *c);
/** Drops the half-written slot; safe after finish or when called twice. */
void ota_core_abort(ota_ctx_t *c);
