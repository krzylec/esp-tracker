// Tile download and conversion, and the tile task.
//
// Tiles come from a standard 256 px PNG or JPEG tile server (Esri by default) and are stored in a compact format of exactly
// 32 KB, so file size, flash quota and the tile cap do not depend on the source:
//  - gray sources ("night map", format v3/v4): 256x256 pixels at 4 bits (two pixels per byte, even pixel in the low nibble). The
//    16 levels hold contrast-stretched, gamma-corrected strength: land is dark, water/forest are a faint fill, and thin streets,
//    outlines and labels are bright (a local high-pass term keeps them visible);
//  - satellite imagery (style MAPSTYLE_ESRI_IMAGERY): 128x128 RGB565, little endian, a 2x2 box average of the photo.
// Loading a stored tile is a 32 KB flash read with no decoding.
//
// OpenStreetMap tile usage policy (https://operations.osmfoundation.org/policies/tiles/): identify the app with a User-Agent,
// cache tiles, keep concurrency low and never bulk download. This module fetches one tile at a time, only for the visible
// area or the one-time prefetch of the user's own location, and never downloads a stored tile again.
#include <math.h>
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
#include "png.h"
#include "rom/tjpgd.h"  // ESP32-S3 ROM TJpgDec: no internal-RAM allocations (work area and output live in PSRAM)

static const char *TAG = "maptiles";

#define USER_AGENT "esp-tracker/1.0 (personal flight radar display)"
#define FOLLOW_FIRST_US (15 * 1000000LL)    // first location check after the start (Wi-Fi is up by then)
#define FOLLOW_PERIOD_US (60 * 1000000LL)   // cheap check, no network when nothing changed
#define IDLE_CLOSE_US (8 * 1000000LL)       // close the keep-alive connection after this much quiet
#define FAIL_BACKOFF_US (8 * 1000000LL)
#define FAIL_LOG_EVERY 20                   // repeated identical failures are logged once per this many

// ---------- tile image -> stored tile ----------
typedef uint8_t *(*conv_fn)(const uint8_t *rgb, bool invert);  // RGB888 256x256 -> PSRAM buffer of MT_PACKED bytes

static uint8_t s_gamma[256];  // strength 0..255 -> level 0..15
static void gamma_init(void)
{
    if (s_gamma[255]) return;
    for (int i = 0; i < 256; i++) s_gamma[i] = (uint8_t)(15.0f * powf(i / 255.0f, 0.6f) + 0.5f);
}

#define PHOTO_BASE 14       // photo gray map: base strength added to the brightness share
#define PHOTO_NOISE 7       // local contrast below this is JPEG texture, not a road or shore
#define PHOTO_BRIGHT_GAIN 3 // bright detail (roads, roofs) counts triple, dark detail double

// RGB -> packed 4-bit levels. strength = faint fill + 4 x |local high-pass| (a small noise floor is dropped first, so JPEG noise
// does not turn into texture while thin roads and outlines get bright). Light source (invert): the fill is the inverted
// luminance above the land level. Dark source: the fill is the luminance above the (dark) land level itself (water is a bit
// darker, built-up areas a bit lighter); roads come from the high-pass.
typedef int (*strength_fn)(int lum, int hp, bool invert);  // lum 0..255, hp = lum minus the 3x3 mean (signed); returns 0..255

// map sources (roads and outlines are thin and bright/dark against flat land)
static int strength_map(int lum, int hp, bool invert)
{
    int fill;
    if (invert) {
        const int inv = 255 - lum;
        fill = inv > 15 ? ((inv - 15) * 3) >> 3 : 0;
    } else {
        fill = lum > 40 ? ((lum - 40) * 3) >> 3 : 0;
    }
    int edge = hp < 0 ? -hp : hp;
    edge = edge > 2 ? edge - 2 : 0;
    const int st = fill + 4 * edge;
    return st > 255 ? 255 : st;
}

// satellite photo as a gray map: a base from the brightness (water stays dark, built-up and bare ground lighter) plus the signed local
// contrast, so roads, field edges and shores stand out; a photo has no text, so no names come with it
static int strength_photo(int lum, int hp, bool invert)
{
    (void)invert;
    int detail = 0;
    if (hp > PHOTO_NOISE) detail = PHOTO_BRIGHT_GAIN * (hp - PHOTO_NOISE);
    else if (hp < -PHOTO_NOISE) detail = 2 * (hp + PHOTO_NOISE);
    int st = PHOTO_BASE + lum / 3 + detail;
    if (st < 0) st = 0;
    return st > 255 ? 255 : st;
}

static uint8_t *pack_gray(const uint8_t *rgb, bool invert, strength_fn strength)
{
    uint8_t *lum = heap_caps_malloc(MT_TILE * MT_TILE, MALLOC_CAP_SPIRAM);
    uint8_t *out = heap_caps_malloc(MT_PACKED, MALLOC_CAP_SPIRAM);
    if (!lum || !out) {
        heap_caps_free(lum);
        heap_caps_free(out);
        return NULL;
    }
    gamma_init();
    for (int i = 0; i < MT_TILE * MT_TILE; i++) {
        const uint8_t *p = rgb + i * 3;
        lum[i] = (uint8_t)((p[0] * 77 + p[1] * 150 + p[2] * 29) >> 8);
    }
    for (int y = 0; y < MT_TILE; y++) {
        const int ym = y ? y - 1 : 0, yp = y < MT_TILE - 1 ? y + 1 : MT_TILE - 1;
        const uint8_t *r0 = lum + ym * MT_TILE, *r1 = lum + y * MT_TILE, *r2 = lum + yp * MT_TILE;
        for (int x = 0; x < MT_TILE; x++) {
            const int xm = x ? x - 1 : 0, xp = x < MT_TILE - 1 ? x + 1 : MT_TILE - 1;
            const int sum = r0[xm] + r0[x] + r0[xp] + r1[xm] + r1[x] + r1[xp] + r2[xm] + r2[x] + r2[xp];
            const int hp = r1[x] - ((sum * 57) >> 9);
            const uint8_t q = s_gamma[strength(r1[x], hp, invert)];
            uint8_t *o = &out[(y * MT_TILE + x) >> 1];
            if (x & 1) *o = (uint8_t)((*o & 0x0F) | (q << 4));
            else *o = q;  // even pixel in the low nibble (the odd pixel is added next)
        }
    }
    heap_caps_free(lum);
    return out;
}

static uint8_t *rgb_to_packed(const uint8_t *rgb, bool invert) { return pack_gray(rgb, invert, strength_map); }
static uint8_t *rgb_to_photo_gray(const uint8_t *rgb, bool invert) { return pack_gray(rgb, invert, strength_photo); }

// RGB -> 128x128 RGB565: each stored pixel is the average of a 2x2 block of the photo
static uint8_t *rgb_to_color(const uint8_t *rgb, bool invert)
{
    (void)invert;  // photos are never inverted
    uint16_t *out = heap_caps_malloc(MT_PACKED, MALLOC_CAP_SPIRAM);
    if (!out) return NULL;
    const size_t row = (size_t)MT_TILE * 3;
    for (int y = 0; y < MT_COLOR_DIM; y++) {
        for (int x = 0; x < MT_COLOR_DIM; x++) {
            const uint8_t *a = rgb + (size_t)(2 * y) * row + (size_t)(2 * x) * 3, *b = a + row;
            const int r = (a[0] + a[3] + b[0] + b[3] + 2) >> 2;
            const int g = (a[1] + a[4] + b[1] + b[4] + 2) >> 2;
            const int bl = (a[2] + a[5] + b[2] + b[5] + 2) >> 2;
            out[y * MT_COLOR_DIM + x] = (uint16_t)(((r >> 3) << 11) | ((g >> 2) << 5) | (bl >> 3));
        }
    }
    return (uint8_t *)out;
}

static uint8_t *decode_png(const uint8_t *data, size_t len, conv_fn conv, bool invert)
{
    png_image img;
    memset(&img, 0, sizeof(img));
    img.version = PNG_IMAGE_VERSION;
    if (!png_image_begin_read_from_memory(&img, data, len)) return NULL;
    if (img.width != MT_TILE || img.height != MT_TILE) { png_image_free(&img); return NULL; }
    img.format = PNG_FORMAT_RGB;
    uint8_t *rgb = heap_caps_malloc(PNG_IMAGE_SIZE(img), MALLOC_CAP_SPIRAM);
    if (!rgb || !png_image_finish_read(&img, NULL, rgb, 0, NULL)) {
        heap_caps_free(rgb);
        png_image_free(&img);
        return NULL;
    }
    png_image_free(&img);
    uint8_t *out = conv(rgb, invert);
    heap_caps_free(rgb);
    return out;
}

// Esri tiles are JPEG: the ROM TJpgDec decoder. Its work area and the RGB888 output are PSRAM buffers, so decoding takes no
// internal RAM (the esp_new_jpeg decoder allocated its tables from internal heap, which starved Wi-Fi and the web server).
typedef struct { const uint8_t *data; size_t len, pos; uint8_t *rgb; } jctx_t;

static UINT jd_in(JDEC *jd, BYTE *buf, UINT n)
{
    jctx_t *c = (jctx_t *)jd->device;
    size_t left = c->len - c->pos;
    if (n > left) n = (UINT)left;
    if (buf) memcpy(buf, c->data + c->pos, n);
    c->pos += n;
    return n;
}

static UINT jd_out(JDEC *jd, void *bitmap, JRECT *rect)
{
    jctx_t *c = (jctx_t *)jd->device;
    const uint8_t *src = (const uint8_t *)bitmap;
    const int w = rect->right - rect->left + 1;
    for (int y = rect->top; y <= rect->bottom && y < MT_TILE; y++) {
        memcpy(c->rgb + ((size_t)y * MT_TILE + rect->left) * 3, src, (size_t)w * 3);
        src += (size_t)w * 3;
    }
    return 1;
}

#define JPG_POOL 16384
static uint8_t *decode_jpeg(const uint8_t *data, size_t len, conv_fn conv, bool invert)
{
    uint8_t *pool = heap_caps_malloc(JPG_POOL, MALLOC_CAP_SPIRAM);
    uint8_t *rgb = heap_caps_malloc((size_t)MT_TILE * MT_TILE * 3, MALLOC_CAP_SPIRAM);
    uint8_t *out = NULL;
    if (pool && rgb) {
        JDEC jd;
        jctx_t ctx = {data, len, 0, rgb};
        if (jd_prepare(&jd, jd_in, pool, JPG_POOL, &ctx) == JDR_OK && jd.width == MT_TILE && jd.height == MT_TILE &&
            jd_decomp(&jd, jd_out, 0) == JDR_OK)
            out = conv(rgb, invert);
    }
    heap_caps_free(rgb);
    heap_caps_free(pool);
    return out;
}

// the server sends PNG or JPEG: look at the first bytes
static uint8_t *decode_tile(const uint8_t *data, size_t len, bool color, bool invert, bool photo_gray)
{
    const conv_fn conv = color ? rgb_to_color : photo_gray ? rgb_to_photo_gray : rgb_to_packed;
    if (len > 4 && data[0] == 0xFF && data[1] == 0xD8) return decode_jpeg(data, len, conv, invert);
    return decode_png(data, len, conv, invert);
}

// ---------- download ----------
typedef struct { uint8_t *buf; size_t len; bool overflow; } body_t;

static esp_http_client_handle_t s_client;
static body_t s_body;
static int64_t s_last_net_us;

static esp_err_t http_event(esp_http_client_event_t *e)
{
    body_t *b = e->user_data;
    if (e->event_id == HTTP_EVENT_ON_DATA && b) {
        if (b->len + e->data_len > MT_MAX_DL) { b->overflow = true; return ESP_OK; }
        memcpy(b->buf + b->len, e->data, e->data_len);
        b->len += e->data_len;
    }
    return ESP_OK;
}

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
    char url[200];
    mt_build_url(url, sizeof(url), r);
    s_body = (body_t){buf, 0, false};
    s_last_net_us = esp_timer_get_time();
    if (!s_client) {
        // a TLS handshake briefly needs internal RAM: do not start one while the heap is fragmented (give Wi-Fi/httpd a moment)
        for (int i = 0; i < 10 && heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT) < 9000; i++) vTaskDelay(pdMS_TO_TICKS(100));
        esp_http_client_config_t cfg = {.url = url, .timeout_ms = 10000, .crt_bundle_attach = esp_crt_bundle_attach,
                                        .event_handler = http_event, .user_data = &s_body, .user_agent = USER_AGENT,
                                        .keep_alive_enable = true};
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
    *err = esp_http_client_perform(s_client);
    *http = esp_http_client_get_status_code(s_client);
    if (*err != ESP_OK || *http != 200 || s_body.overflow) {
        const char *why = *err != ESP_OK ? "transport error" : s_body.overflow ? "response too large" : "HTTP status";
        esp_http_client_cleanup(s_client);
        s_client = NULL;
        return why;
    }
    *len = s_body.len;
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

// Returns the tile (PSRAM, caller frees or hands it to the cache) from flash, or downloaded and stored; NULL otherwise (res says
// why). allow_net = false serves the flash cache only.
uint8_t *mt_fetch_tile(const mt_req_t *r, uint8_t *netbuf, bool allow_net, mt_fetch_res_t *res)
{
    *res = (mt_fetch_res_t){.st = MT_FETCH_RETRY, .err = ESP_OK, .sig = mt_cur_sig()};
    if (g_mt_sig_wipe) return NULL;  // the old cache is about to be wiped
    uint8_t *g = mt_store_read(r);
    if (g) { res->st = MT_FETCH_FLASH; return g; }
    if (!allow_net || !netbuf) { res->st = MT_FETCH_ABSENT; return NULL; }
    if (esp_timer_get_time() < g_mt_fail_until_us) return NULL;  // back-off: try again later
    size_t n = 0;
    const char *why = download(r, netbuf, &n, &res->http, &res->err);
    if (why) return fetch_failed(r, res, why);
    g = decode_tile(netbuf, n, mt_cur_color(), mt_cur_invert(), mt_cur_photo_gray());
    if (!g) return fetch_failed(r, res, "decode failed");
    if (res->sig != mt_cur_sig() || g_mt_sig_wipe) {  // the source was switched while this tile was downloading: it belongs to the old one
        heap_caps_free(g);
        res->st = MT_FETCH_RETRY;
        return NULL;
    }
    mt_store_write(r, g);
    static int s_dec_count;
    if (++s_dec_count % 10 == 0)
        ESP_LOGI(TAG, "tile %d decoded, internal free %u largest %u", s_dec_count,
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
    res->st = MT_FETCH_NET;
    return g;
}

// ---------- task ----------
// A tile the radar asked for: from flash, or from the network until the map was downloaded completely.
static void serve_request(const mt_req_t *r, uint8_t *netbuf)
{
    mt_fetch_res_t res;
    uint8_t *g = mt_fetch_tile(r, netbuf, !g_mt_offline, &res);
    if (g && res.sig == mt_cur_sig() && !g_mt_sig_wipe) {
        mt_cache_insert(r, g);
    } else {
        heap_caps_free(g);  // the source changed while the tile was loading
        if (res.st == MT_FETCH_ABSENT) mt_absent_add(r);
    }
    ESP_LOGD(TAG, "tile %d/%d/%d: status %d", r->z, r->x, r->y, (int)res.st);
    mt_pending_remove(r);
    vTaskDelay(pdMS_TO_TICKS(30));  // let Wi-Fi and the web server breathe between tiles
}

static void tile_task(void *arg)
{
    uint8_t *netbuf = heap_caps_malloc(MT_MAX_DL, MALLOC_CAP_SPIRAM);
    if (!netbuf) ESP_LOGE(TAG, "no download buffer: tiles come from the flash cache only");
    int64_t next_follow_us = esp_timer_get_time() + FOLLOW_FIRST_US;
    for (;;) {
        mt_handle_wipe();
        if (esp_timer_get_time() >= next_follow_us) {
            next_follow_us = esp_timer_get_time() + FOLLOW_PERIOD_US;
            maptiles_follow_location();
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
    return xTaskCreatePinnedToCore(tile_task, "tiles", 12288, NULL, 3, NULL, 0) == pdPASS ? ESP_OK : ESP_ERR_NO_MEM;
}
