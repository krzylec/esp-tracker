// Debug aid: GET /api/screenshot returns the current LVGL screen as an uncompressed 24-bit BMP (logical, unrotated, without the
// top layer). The snapshot lives in PSRAM; internal RAM is only used for one BMP row.
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "esp_http_server.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "lvgl.h"
#include "bsp/esp-bsp.h"

static const char *TAG = "snapshot";

static void put32(uint8_t *p, uint32_t v) { p[0] = v; p[1] = v >> 8; p[2] = v >> 16; p[3] = v >> 24; }

esp_err_t snapshot_send(httpd_req_t *req)
{
    const lv_color_format_t cf = LV_COLOR_FORMAT_RGB565;
    if (bsp_display_lock(5000) != ESP_OK) return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "display busy");

    lv_obj_t *scr = lv_screen_active();
    const int w = lv_obj_get_width(scr), h = lv_obj_get_height(scr);
    const uint32_t stride = lv_draw_buf_width_to_stride(w, cf);
    const size_t size = (size_t)stride * h;
    uint8_t *mem = heap_caps_aligned_alloc(64, size, MALLOC_CAP_SPIRAM);
    if (!mem) {
        bsp_display_unlock();
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "no memory");
    }
    lv_draw_buf_t buf;
    lv_draw_buf_init(&buf, w, h, cf, stride, mem, size);
    lv_result_t r = lv_snapshot_take_to_draw_buf(scr, cf, &buf);
    bsp_display_unlock();  // the pixels are copied out below without the lock
    if (r != LV_RESULT_OK) {
        heap_caps_free(mem);
        ESP_LOGW(TAG, "snapshot failed");
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "snapshot failed");
    }

    const uint32_t row_bytes = ((uint32_t)w * 3 + 3) & ~3u;
    uint8_t hdr[54] = {'B', 'M'};
    put32(hdr + 2, 54 + row_bytes * h);
    put32(hdr + 10, 54);
    put32(hdr + 14, 40);
    put32(hdr + 18, w);
    put32(hdr + 22, h);  // positive height: rows are stored bottom-up
    hdr[26] = 1;
    hdr[28] = 24;
    put32(hdr + 34, row_bytes * h);
    httpd_resp_set_type(req, "image/bmp");
    esp_err_t e = httpd_resp_send_chunk(req, (const char *)hdr, sizeof(hdr));

    uint8_t *row = malloc(row_bytes);  // one row only (about 1.4 KB)
    if (!row) e = ESP_ERR_NO_MEM;
    for (int y = h - 1; e == ESP_OK && y >= 0; y--) {
        const uint16_t *src = (const uint16_t *)(mem + (size_t)y * stride);
        uint8_t *d = row;
        for (int x = 0; x < w; x++) {
            uint16_t c = src[x];
            uint8_t r5 = c >> 11, g6 = (c >> 5) & 63, b5 = c & 31;
            *d++ = (b5 << 3) | (b5 >> 2);
            *d++ = (g6 << 2) | (g6 >> 4);
            *d++ = (r5 << 3) | (r5 >> 2);
        }
        while ((uint32_t)(d - row) < row_bytes) *d++ = 0;
        e = httpd_resp_send_chunk(req, (const char *)row, row_bytes);
    }
    free(row);
    heap_caps_free(mem);
    if (e == ESP_OK) httpd_resp_send_chunk(req, NULL, 0);
    return e;
}
