// Tile download, decoding and the tile task.
//
// Tiles are Esri World Imagery JPEGs (256x256, no labels, no key). The flash cache stores each JPEG exactly as the server sent it
// (about 20 KB), so no quality is lost on the way and the cache is small. A tile that the radar needs is read from flash (or
// downloaded and stored) and decoded to RGB565 by the ROM TJpgDec in this tile task, never on the LVGL thread; the decoded tile
// goes to the RAM cache (maptiles.c) and the painters only read it. The prefetch stores JPEGs without decoding them.
//
// Tile usage: the app identifies itself with a User-Agent, fetches one tile at a time, only for the visible area or the one-time
// prefetch of the user's own location, and never downloads a stored tile again.
#include <stdio.h>
#include <string.h>
#include "maptiles.h"
#include "maptiles_internal.h"
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/task.h"
#include "rom/tjpgd.h"  // ESP32-S3 ROM TJpgDec: no internal-RAM allocations (work area and output live in PSRAM)

static const char *TAG = "maptiles";

#define TILE_URL_FMT "https://server.arcgisonline.com/ArcGIS/rest/services/World_Imagery/MapServer/tile/%d/%d/%d"  // z/y/x
#define USER_AGENT "esp-tracker/1.0 (personal flight radar display)"
#define FOLLOW_FIRST_US (15 * 1000000LL)    // first location check after the start (Wi-Fi is up by then)
#define FOLLOW_PERIOD_US (60 * 1000000LL)   // cheap check, no network when nothing changed
#define IDLE_CLOSE_US (8 * 1000000LL)       // close the keep-alive connection after this much quiet
#define FAIL_BACKOFF_US (8 * 1000000LL)
#define FAIL_LOG_EVERY 20                   // repeated identical failures are logged once per this many
#define TILE_TASK_STACK 12288               // internal RAM: the task writes tile files to flash
#define TILE_TASK_PRIO 3
#define NOMEM_PAUSE_MS 1000                 // between decode attempts while PSRAM is short

// ---------- JPEG -> RGB565 ----------
// The ROM decoder's work area and the RGB565 output are PSRAM buffers, so decoding takes no internal RAM (the esp_new_jpeg decoder
// allocated its tables from internal heap, which starved Wi-Fi and the web server). The output callback converts each MCU block
// from RGB888 straight into the tile, so there is no full-size RGB888 buffer.
#define JPG_POOL 16384
typedef struct { const uint8_t *data; size_t len, pos; uint16_t *px; } jctx_t;

static UINT jd_in(JDEC *jd, BYTE *buf, UINT n)
{
    jctx_t *c = (jctx_t *)jd->device;
    const size_t left = c->len - c->pos;
    if (n > left) n = (UINT)left;
    if (buf) memcpy(buf, c->data + c->pos, n);
    c->pos += n;
    return n;
}

static UINT jd_out(JDEC *jd, void *bitmap, JRECT *rect)
{
    jctx_t *c = (jctx_t *)jd->device;
    const uint8_t *src = (const uint8_t *)bitmap;
    if (rect->right >= MT_TILE || rect->bottom >= MT_TILE) return 0;  // aborts the decode
    const int w = rect->right - rect->left + 1;
    for (int y = rect->top; y <= rect->bottom; y++) {
        uint16_t *dst = c->px + (size_t)y * MT_TILE + rect->left;
        for (int x = 0; x < w; x++, src += 3) dst[x] = (uint16_t)(((src[0] >> 3) << 11) | ((src[1] >> 2) << 5) | (src[2] >> 3));
    }
    return 1;
}

static const char *jd_name(int e)
{
    static const char *const NAMES[] = {"ok", "interrupted", "input error", "pool too small", "stream buffer too small",
                                        "bad parameter", "damaged data", "unsupported format", "unsupported JPEG standard"};
    if (e == MT_DEC_NOMEM) return "no memory";
    return e >= 0 && e < (int)(sizeof(NAMES) / sizeof(NAMES[0])) ? NAMES[e] : "unknown";
}

// Reads the JPEG header into jd (pool = JPG_POOL bytes). Returns a JRESULT; the tile must be exactly MT_TILE square.
static int jpeg_open(JDEC *jd, jctx_t *ctx, void *pool)
{
    const JRESULT r = jd_prepare(jd, jd_in, pool, JPG_POOL, ctx);
    if (r != JDR_OK) return (int)r;
    return jd->width == MT_TILE && jd->height == MT_TILE ? (int)JDR_OK : (int)JDR_FMT2;
}

// Header-only check before a downloaded tile is stored. Returns 0 or the JRESULT / MT_DEC_NOMEM.
static int jpeg_check(const uint8_t *data, size_t len)
{
    void *pool = heap_caps_malloc(JPG_POOL, MALLOC_CAP_SPIRAM);
    if (!pool) return MT_DEC_NOMEM;
    JDEC jd;
    jctx_t ctx = {data, len, 0, NULL};
    const int r = jpeg_open(&jd, &ctx, pool);
    heap_caps_free(pool);
    return r;
}

// Full decode into a new PSRAM tile of MT_RGB_BYTES. Returns NULL on failure with *jres set.
static uint8_t *jpeg_decode(const uint8_t *data, size_t len, int *jres, int *ms)
{
    uint8_t *pool = heap_caps_malloc(JPG_POOL, MALLOC_CAP_SPIRAM);
    uint16_t *px = heap_caps_malloc(MT_RGB_BYTES, MALLOC_CAP_SPIRAM);
    if (!pool || !px) {
        heap_caps_free(pool);
        heap_caps_free(px);
        *jres = MT_DEC_NOMEM;
        return NULL;
    }
    const int64_t t0 = esp_timer_get_time();
    JDEC jd;
    jctx_t ctx = {data, len, 0, px};
    int r = jpeg_open(&jd, &ctx, pool);
    if (r == JDR_OK) r = (int)jd_decomp(&jd, jd_out, 0);
    *ms = (int)((esp_timer_get_time() - t0) / 1000);
    heap_caps_free(pool);
    *jres = r;
    if (r != JDR_OK) {
        heap_caps_free(px);
        return NULL;
    }
    return (uint8_t *)px;
}

// ---------- download ----------
static esp_http_client_handle_t s_client;
static int64_t s_last_net_us;
static TaskHandle_t s_task;

uint32_t maptiles_diag_stack_free(void) { return s_task ? (uint32_t)uxTaskGetStackHighWaterMark(s_task) : 0; }

void mt_client_close(const char *why)
{
    if (!s_client) return;
    esp_http_client_cleanup(s_client);  // returns the connection's internal memory
    s_client = NULL;
    ESP_LOGI(TAG, "http client closed (%s), internal free %u largest %u", why,
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
}

// One failed tile: a W with the reason. Identical consecutive failures (a dead network, a missing server tile) are logged once
// and then every FAIL_LOG_EVERY-th time, so a long prefetch cannot flood the log.
static void log_tile_fail(const mt_req_t *r, const char *why, int http, esp_err_t err)
{
    static char s_why[24];
    static int s_http;
    static esp_err_t s_err;
    static uint32_t s_repeat;
    if (!strcmp(s_why, why) && s_http == http && s_err == err) {
        if (++s_repeat % FAIL_LOG_EVERY) return;
    } else {
        strlcpy(s_why, why, sizeof(s_why));
        s_http = http;
        s_err = err;
        s_repeat = 0;
    }
    ESP_LOGW(TAG, "tile %d/%d/%d failed: %s (%s, HTTP %d)%s", r->z, r->x, r->y, why, esp_err_to_name(err), http,
             s_repeat ? " [repeated]" : "");
}

// Downloads one tile into buf. Returns NULL on success (*len set), else the reason.
static const char *download(const mt_req_t *r, uint8_t *buf, size_t *len, int *http, esp_err_t *err)
{
    char url[160];
    snprintf(url, sizeof(url), TILE_URL_FMT, r->z, r->y, r->x);
    s_last_net_us = esp_timer_get_time();
    if (!s_client) {
        // a TLS handshake briefly needs internal RAM: do not start one while the heap is fragmented (give Wi-Fi/httpd a moment)
        for (int i = 0; i < 10 && heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT) < 9000; i++) vTaskDelay(pdMS_TO_TICKS(100));
        esp_http_client_config_t cfg = {.url = url, .timeout_ms = 10000, .crt_bundle_attach = esp_crt_bundle_attach,
                                        .user_agent = USER_AGENT, .keep_alive_enable = true};
        s_client = esp_http_client_init(&cfg);
        if (!s_client) {
            *err = ESP_ERR_NO_MEM;
            return "http client init";
        }
    } else {
        *err = esp_http_client_set_url(s_client, url);  // same host: the TLS connection is reused
        if (*err != ESP_OK) {
            esp_http_client_cleanup(s_client);
            s_client = NULL;
            return "set url";
        }
    }
    // Headers first, then a bounded read: an oversized body is refused by its Content-Length (or at the limit) instead of being
    // received to the end and thrown away.
    const char *why = NULL;
    size_t total = 0;
    *err = esp_http_client_open(s_client, 0);
    if (*err != ESP_OK) {
        why = "transport error";
    } else {
        const int clen = esp_http_client_fetch_headers(s_client);  // < 0 error, 0 chunked / unknown
        *http = esp_http_client_get_status_code(s_client);
        if (clen < 0) { *err = ESP_FAIL; why = "transport error"; }
        else if (*http != 200) why = "HTTP status";
        else if (clen > MT_MAX_DL) why = "response too large";
        while (!why) {
            if (total >= MT_MAX_DL) { if (clen != (int)total) why = "response too large"; break; }
            const int n = esp_http_client_read(s_client, (char *)buf + total, (int)(MT_MAX_DL - total));
            if (n < 0) { *err = ESP_FAIL; why = "transport error"; break; }
            if (n == 0) {
                if (clen > 0 && (int)total < clen) { *err = ESP_ERR_INVALID_SIZE; why = "truncated reply"; }
                break;
            }
            total += (size_t)n;
        }
    }
    if (why) {
        esp_http_client_cleanup(s_client);  // an unread rest of the body would poison the kept-alive connection
        s_client = NULL;
        return why;
    }
    *len = total;
    return NULL;
}

static uint8_t *fetch_failed(const mt_req_t *r, mt_fetch_res_t *res, const char *why)
{
    res->st = MT_FETCH_FAILED;
    log_tile_fail(r, why, res->http, res->err);
    mt_stats_note_failure(res->http, res->err);
    g_mt_fail_until_us = esp_timer_get_time() + FAIL_BACKOFF_US;  // back off after a failure
    return NULL;
}

// A JPEG that does not decode (damaged download, a server error page, no memory). Always a W: it is rare and says why.
static uint8_t *decode_failed(const mt_req_t *r, mt_fetch_res_t *res, int jres, size_t len, const char *where)
{
    res->st = MT_FETCH_FAILED;
    res->err = jres == MT_DEC_NOMEM ? ESP_ERR_NO_MEM : ESP_ERR_INVALID_RESPONSE;
    mt_stats_note_decode(0, jres);
    mt_stats_note_failure(res->http, res->err);
    ESP_LOGW(TAG, "tile %d/%d/%d: JPEG %s failed: %s (code %d, %u bytes)", r->z, r->x, r->y, where, jd_name(jres), jres, (unsigned)len);
    g_mt_fail_until_us = esp_timer_get_time() + FAIL_BACKOFF_US;
    return NULL;
}

// Decodes the JPEG in netbuf; on success the result is the RGB565 tile.
static uint8_t *decode_tile(const mt_req_t *r, const uint8_t *netbuf, size_t n, mt_fetch_res_t *res, const char *where)
{
    int jres = 0, ms = 0;
    uint8_t *px = jpeg_decode(netbuf, n, &jres, &ms);
    if (!px) return decode_failed(r, res, jres, n, where);
    mt_stats_note_decode(ms, 0);
    return px;
}

// Returns the decoded tile (decode = true) from flash, or downloaded and stored; NULL otherwise (res says why). allow_net = false
// serves the flash cache only. A stored file that does not decode is removed and downloaded again when allowed.
uint8_t *mt_fetch_tile(const mt_req_t *r, uint8_t *netbuf, bool allow_net, bool decode, mt_fetch_res_t *res)
{
    *res = (mt_fetch_res_t){.st = MT_FETCH_RETRY, .err = ESP_OK};
    if (!netbuf) {  // the JPEG buffer is needed to read from flash as well
        res->st = MT_FETCH_ABSENT;
        return NULL;
    }
    size_t n = 0;
    if (mt_store_read(r, netbuf, MT_MAX_DL, &n)) {
        res->st = MT_FETCH_FLASH;
        res->stored = true;
        if (!decode) return NULL;
        uint8_t *px = decode_tile(r, netbuf, n, res, "decode (flash)");
        if (px) return px;
        if (res->err == ESP_ERR_NO_MEM) return NULL;  // not the file's fault: keep it
        mt_store_remove(r);  // corrupt file: drop it so it is fetched again
        g_mt_fail_until_us = 0;  // the failure above was the file's, not the network's
        ESP_LOGW(TAG, "tile %d/%d/%d: damaged cache file removed", r->z, r->x, r->y);
        res->st = MT_FETCH_RETRY;
    }
    if (!allow_net) { res->st = MT_FETCH_ABSENT; return NULL; }
    if (esp_timer_get_time() < g_mt_fail_until_us) return NULL;  // back-off: try again later
    const char *why = download(r, netbuf, &n, &res->http, &res->err);
    if (why) return fetch_failed(r, res, why);
    const int jres = jpeg_check(netbuf, n);  // never store something that cannot be decoded (an error page, a placeholder)
    if (jres != 0) return decode_failed(r, res, jres, n, "header");
    res->stored = mt_store_write(r, netbuf, n);
    res->st = MT_FETCH_NET;
    return decode ? decode_tile(r, netbuf, n, res, "decode (download)") : NULL;
}

// ---------- task ----------
// A tile the radar asked for: from flash, or from the network until the map was downloaded completely.
static void serve_request(const mt_req_t *r, uint8_t *netbuf)
{
    mt_fetch_res_t res;
    uint8_t *g = mt_fetch_tile(r, netbuf, !g_mt_offline, true, &res);
    if (g) mt_cache_insert(r, g);
    else if (res.st == MT_FETCH_ABSENT) mt_absent_add(r);
    // no PSRAM for the decode: the painter asks for the same tile on its next frame, so pause instead of retrying in a tight loop
    if (!g && res.err == ESP_ERR_NO_MEM) vTaskDelay(pdMS_TO_TICKS(NOMEM_PAUSE_MS));
    ESP_LOGD(TAG, "tile %d/%d/%d: status %d", r->z, r->x, r->y, (int)res.st);
    mt_pending_remove(r);
    vTaskDelay(pdMS_TO_TICKS(30));  // let Wi-Fi and the web server breathe between tiles
}

static void tile_task(void *arg)
{
    uint8_t *netbuf = NULL;
    uint32_t alloc_fails = 0;
    int64_t next_follow_us = esp_timer_get_time() + FOLLOW_FIRST_US;
    for (;;) {
        if (esp_timer_get_time() >= next_follow_us) {
            next_follow_us = esp_timer_get_time() + FOLLOW_PERIOD_US;
            maptiles_follow_location();
        }
        if (!netbuf) {  // retried every second: PSRAM may be short only for a while (e.g. while a wide weather overlay is painted)
            netbuf = heap_caps_malloc(MT_MAX_DL, MALLOC_CAP_SPIRAM);
            if (!netbuf) {
                if (alloc_fails++ % 60 == 0) ESP_LOGW(TAG, "no JPEG buffer (%u bytes, PSRAM free %u): map paused, retrying", (unsigned)MT_MAX_DL,
                                                      (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
                vTaskDelay(pdMS_TO_TICKS(1000));  // requests stay queued; the painter's own list keeps them pending
                continue;
            }
            if (alloc_fails) ESP_LOGI(TAG, "JPEG buffer allocated after %u failed attempts", (unsigned)alloc_fails);
            alloc_fails = 0;
        }
        const bool prefetching = mt_prefetch_active();
        mt_req_t r;
        if (xQueueReceive(g_mt_q, &r, pdMS_TO_TICKS(prefetching ? 50 : 1000)) == pdTRUE) {
            if (r.z >= 0) serve_request(&r, netbuf);  // z < 0 is the wake-up call after a prefetch was queued
        } else if (prefetching) {  // nothing is waiting for the screen: work off the prefetch list
            mt_prefetch_step(netbuf);
        } else if (s_client && esp_timer_get_time() - s_last_net_us > IDLE_CLOSE_US) {
            mt_client_close("idle");  // free the keep-alive connection
        }
    }
}

esp_err_t mt_fetch_start(void)
{
    // The stack must be in internal RAM: this task writes tile files to flash, and a flash write disables the cache, during
    // which a task running on a PSRAM stack cannot execute (assert in spi_flash_disable_interrupts_caches_and_other_cpu).
    return xTaskCreatePinnedToCore(tile_task, "tiles", TILE_TASK_STACK, NULL, TILE_TASK_PRIO, &s_task, 0) == pdPASS ? ESP_OK : ESP_ERR_NO_MEM;
}
