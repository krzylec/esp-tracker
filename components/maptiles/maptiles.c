// Map tiles for the radar background.
//
// Tiles come from a standard 256 px PNG tile server (OpenStreetMap by default), but are stored in a compact "night map"
// format (v3): 256x256 pixels at 4 bits each (32 KB per tile, two pixels per byte, even pixel in the low nibble). The 16
// levels hold contrast-stretched, gamma-corrected strength: land is dark, water/forest are a faint fill, and thin streets,
// outlines and labels are bright (a local high-pass term keeps them visible). Tiles are cached as files in flash, so a place
// that was ever shown (or prefetched once with maptiles_prefetch) never needs the network again, and loading a tile is a
// 32 KB flash read with no PNG decoding. The radar paints them dimmed and tinted through a 16-entry lookup table.
//
// OpenStreetMap tile usage policy (https://operations.osmfoundation.org/policies/tiles/): identify the app with a User-Agent,
// cache tiles, keep concurrency low and never bulk download. This module fetches one tile at a time, only for the visible
// area or the small one-time prefetch of the user's own location, and never downloads a stored tile again.
#include <dirent.h>
#include <math.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include "maptiles.h"
#include "gps.h"
#include "esp_http_client.h"
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_spiffs.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "freertos/queue.h"
#include "png.h"
#include "rom/tjpgd.h"  // ESP32-S3 ROM TJpgDec: no internal-RAM allocations (work area and output live in PSRAM)
#include "flights.h"

static const char *TAG = "maptiles";

#define TILE 256            // tile size on the server and in the world coordinates
#define PACKED (TILE * TILE / 2)  // stored tile: 256x256 at 4 bits per pixel = 32 KB
#define RAM_TILES 40        // 40 x 32 KB = 1.3 MB of PSRAM
#define MAX_PENDING 8
#define MAX_PNG (96 * 1024)
#define PREFETCH_MAX 90     // the flash cache holds about 105 tiles of 32 KB (partition "storage", about 3.9 MB)
#define MIN_FREE_BYTES (PACKED + PACKED / 8 + 3 * 4096)  // SPIFFS needs free blocks to write and garbage collect
// Tile sources (map_style in the flights config). Esri Canvas tiles carry no labels (the radar draws city names itself) and need
// no key; they are JPEG. Zoom 16 is the deepest level they have. A non-empty custom URL (map_url) overrides the style.
#define OSM_URL "https://tile.openstreetmap.org/{z}/{x}/{y}.png"
static const char *const STYLE_URL[3] = {
    "https://server.arcgisonline.com/ArcGIS/rest/services/Canvas/World_Dark_Gray_Base/MapServer/tile/{z}/{y}/{x}",
    "https://server.arcgisonline.com/ArcGIS/rest/services/Canvas/World_Light_Gray_Base/MapServer/tile/{z}/{y}/{x}",
    OSM_URL,
};
#define USER_AGENT "esp-tracker/1.0 (personal flight radar display)"
#define FORMAT_MARKER "/tiles/format4"
#define STYLE_FILE "/tiles/style"   // one character: which tile source the cached tiles came from

typedef struct { int z, x, y; uint8_t *g; uint32_t used; } ent_t;
typedef struct { int z, x, y; } req_t;

static ent_t s_ent[RAM_TILES];
static req_t s_pending[MAX_PENDING];
static int s_npending;
static SemaphoreHandle_t s_mx;
static QueueHandle_t s_q;
static volatile uint32_t s_gen;
static uint32_t s_clock;
static char s_tmpl[128] = "";         // custom URL template (empty = use the style's)
static int s_style;                   // map_style: 0 Esri dark gray, 1 Esri light gray, 2 OpenStreetMap
static char s_cache_sig;              // source of the tiles in the flash cache ('0'..'2', 'c' = custom URL), 0 = unknown
static volatile bool s_sig_wipe;      // the source changed: the tile task wipes the flash cache before doing anything else
static char cur_sig(void) { return s_tmpl[0] ? 'c' : (char)('0' + s_style); }
// light sources (and unknown custom ones) are inverted into the night look; the dark gray source already is dark
static bool cur_invert(void) { return s_tmpl[0] || s_style != 0; }
static int64_t s_fail_until_us;
static bool s_ready;
static volatile bool s_cache_full;   // the flash cache has no room for another tile (prefetch stops, on-demand tiles stay in RAM)
static volatile bool s_pre_wipe;     // the next prefetch is for a new place: clear the cache first
static double s_pre_lat, s_pre_lon;
static bool s_pre_have;

static req_t s_pre[PREFETCH_MAX];        // one-time prefetch list, worked off by the tile task when it is idle
static volatile int s_pre_n, s_pre_done;

// ---------- RAM cache (call with s_mx held) ----------
static const uint8_t *cache_find(int z, int x, int y)
{
    for (int i = 0; i < RAM_TILES; i++)
        if (s_ent[i].g && s_ent[i].z == z && s_ent[i].x == x && s_ent[i].y == y) {
            s_ent[i].used = ++s_clock;
            return s_ent[i].g;
        }
    return NULL;
}

static bool is_pending(int z, int x, int y)
{
    for (int i = 0; i < s_npending; i++)
        if (s_pending[i].z == z && s_pending[i].x == x && s_pending[i].y == y) return true;
    return false;
}

static const uint8_t *tile_get(int z, int x, int y)
{
    const uint8_t *p = cache_find(z, x, y);
    if (p || !s_ready) return p;
    if (!is_pending(z, x, y) && s_npending < MAX_PENDING) {
        req_t r = {z, x, y};
        s_pending[s_npending++] = r;
        xQueueSend(s_q, &r, 0);
    }
    return NULL;
}

static void pending_remove(const req_t *r)
{
    xSemaphoreTake(s_mx, portMAX_DELAY);
    for (int i = 0; i < s_npending; i++)
        if (s_pending[i].z == r->z && s_pending[i].x == r->x && s_pending[i].y == r->y) {
            s_pending[i] = s_pending[--s_npending];
            break;
        }
    xSemaphoreGive(s_mx);
}

// ---------- tile image -> 256x256 4-bit night map ----------
static uint8_t s_gamma[256];  // strength 0..255 -> level 0..15
static void gamma_init(void)
{
    if (s_gamma[255]) return;
    for (int i = 0; i < 256; i++) s_gamma[i] = (uint8_t)(15.0f * powf(i / 255.0f, 0.6f) + 0.5f);
}

// RGB (TILE x TILE x 3) -> packed 4-bit levels. strength = faint fill + 3 x |local high-pass|, so thin roads and outlines stay
// bright. Light source (invert): the fill is the inverted luminance above the land level. Dark source: the fill is the luminance
// above the (dark) land level itself (water is a bit darker, built-up areas a bit lighter); roads come from the high-pass.
static uint8_t *rgb_to_packed(const uint8_t *rgb, bool invert)
{
    uint8_t *lum = heap_caps_malloc(TILE * TILE, MALLOC_CAP_SPIRAM);
    uint8_t *out = heap_caps_malloc(PACKED, MALLOC_CAP_SPIRAM);
    if (!lum || !out) {
        heap_caps_free(lum);
        heap_caps_free(out);
        return NULL;
    }
    gamma_init();
    for (int i = 0; i < TILE * TILE; i++) {
        const uint8_t *p = rgb + i * 3;
        lum[i] = (uint8_t)((p[0] * 77 + p[1] * 150 + p[2] * 29) >> 8);
    }
    for (int y = 0; y < TILE; y++) {
        const int ym = y ? y - 1 : 0, yp = y < TILE - 1 ? y + 1 : TILE - 1;
        const uint8_t *r0 = lum + ym * TILE, *r1 = lum + y * TILE, *r2 = lum + yp * TILE;
        for (int x = 0; x < TILE; x++) {
            const int xm = x ? x - 1 : 0, xp = x < TILE - 1 ? x + 1 : TILE - 1;
            const int sum = r0[xm] + r0[x] + r0[xp] + r1[xm] + r1[x] + r1[xp] + r2[xm] + r2[x] + r2[xp];
            const int hp = r1[x] - ((sum * 57) >> 9);
            int fill;
            if (invert) {
                const int inv = 255 - r1[x];
                fill = inv > 15 ? ((inv - 15) * 3) >> 3 : 0;
            } else {
                fill = r1[x] > 40 ? ((r1[x] - 40) * 3) >> 3 : 0;
            }
            int st = fill + 3 * (hp < 0 ? -hp : hp);
            if (st > 255) st = 255;
            const uint8_t q = s_gamma[st];
            uint8_t *o = &out[(y * TILE + x) >> 1];
            if (x & 1) *o = (uint8_t)((*o & 0x0F) | (q << 4));
            else *o = q;  // even pixel in the low nibble (the odd pixel is added next)
        }
    }
    heap_caps_free(lum);
    return out;
}

static uint8_t *decode_png(const uint8_t *data, size_t len, bool invert)
{
    png_image img;
    memset(&img, 0, sizeof(img));
    img.version = PNG_IMAGE_VERSION;
    if (!png_image_begin_read_from_memory(&img, data, len)) return NULL;
    if (img.width != TILE || img.height != TILE) { png_image_free(&img); return NULL; }
    img.format = PNG_FORMAT_RGB;
    uint8_t *rgb = heap_caps_malloc(PNG_IMAGE_SIZE(img), MALLOC_CAP_SPIRAM);
    if (!rgb || !png_image_finish_read(&img, NULL, rgb, 0, NULL)) {
        heap_caps_free(rgb);
        png_image_free(&img);
        return NULL;
    }
    png_image_free(&img);
    uint8_t *out = rgb_to_packed(rgb, invert);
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
    for (int y = rect->top; y <= rect->bottom && y < TILE; y++) {
        memcpy(c->rgb + ((size_t)y * TILE + rect->left) * 3, src, (size_t)w * 3);
        src += (size_t)w * 3;
    }
    return 1;
}

#define JPG_POOL 16384
static uint8_t *decode_jpeg(const uint8_t *data, size_t len, bool invert)
{
    uint8_t *pool = heap_caps_malloc(JPG_POOL, MALLOC_CAP_SPIRAM);
    uint8_t *rgb = heap_caps_malloc((size_t)TILE * TILE * 3, MALLOC_CAP_SPIRAM);
    uint8_t *out = NULL;
    if (pool && rgb) {
        JDEC jd;
        jctx_t ctx = {data, len, 0, rgb};
        if (jd_prepare(&jd, jd_in, pool, JPG_POOL, &ctx) == JDR_OK && jd.width == TILE && jd.height == TILE &&
            jd_decomp(&jd, jd_out, 0) == JDR_OK)
            out = rgb_to_packed(rgb, invert);
    }
    heap_caps_free(rgb);
    heap_caps_free(pool);
    return out;
}

// the server sends PNG or JPEG: look at the first bytes
static uint8_t *decode_tile(const uint8_t *data, size_t len, bool invert)
{
    if (len > 4 && data[0] == 0xFF && data[1] == 0xD8) return decode_jpeg(data, len, invert);
    return decode_png(data, len, invert);
}

// ---------- files (flash cache) ----------
static void tile_path(char *p, size_t n, const req_t *r) { snprintf(p, n, "/tiles/g%d_%d_%d", r->z, r->x, r->y); }

static bool file_exists(const req_t *r)
{
    char path[40];
    tile_path(path, sizeof(path), r);
    FILE *f = fopen(path, "rb");
    if (f) fclose(f);
    return f != NULL;
}

static uint8_t *file_read(const req_t *r)
{
    char path[40];
    tile_path(path, sizeof(path), r);
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    uint8_t *g = heap_caps_malloc(PACKED, MALLOC_CAP_SPIRAM);
    if (g && fread(g, 1, PACKED, f) != PACKED) {
        heap_caps_free(g);
        g = NULL;
    }
    fclose(f);
    return g;
}

static void write_sig(char c)
{
    FILE *f = fopen(STYLE_FILE, "wb");
    if (f) { fwrite(&c, 1, 1, f); fclose(f); }
    s_cache_sig = c;
}

// Deletes every file of the partition except the background pictures (bg*, owned by the launcher's bg_store): the partition is
// shared, and a tile source change must not wipe the user's pictures. A pass can skip entries when files vanish under the
// directory cursor, so it repeats until a pass removes nothing.
static void wipe_tiles(void)
{
    for (int pass = 0; pass < 8; pass++) {
        DIR *d = opendir("/tiles");
        if (!d) return;
        int removed = 0;
        struct dirent *e;
        while ((e = readdir(d)) != NULL) {
            char path[64];
            if (!strncmp(e->d_name, "bg", 2) || snprintf(path, sizeof(path), "/tiles/%s", e->d_name) >= (int)sizeof(path)) continue;
            if (remove(path) == 0) removed++;
        }
        closedir(d);
        if (!removed) return;
    }
}

static void format_cache(void)
{
    wipe_tiles();
    FILE *m = fopen(FORMAT_MARKER, "wb");
    if (m) fclose(m);
    write_sig(cur_sig());
    s_cache_full = false;
}

// Stores a tile if the flash cache has room. Never wipes the cache for a full partition: the tile just stays in RAM.
static bool file_write(const req_t *r, const uint8_t *g)
{
    size_t total = 0, used = 0;
    if (esp_spiffs_info("storage", &total, &used) != ESP_OK || total < used + MIN_FREE_BYTES) {
        if (!s_cache_full) ESP_LOGW(TAG, "tile cache full (%u of %u KB used): new tiles are kept in RAM only", (unsigned)(used / 1024), (unsigned)(total / 1024));
        s_cache_full = true;
        return false;
    }
    char path[40];
    tile_path(path, sizeof(path), r);
    FILE *f = fopen(path, "wb");
    size_t w = f ? fwrite(g, 1, PACKED, f) : 0;
    if (f) fclose(f);
    if (w != PACKED) {  // ran out of space half way through: drop the partial file
        remove(path);
        if (!s_cache_full) ESP_LOGW(TAG, "tile write failed: cache full, new tiles are kept in RAM only");
        s_cache_full = true;
        return false;
    }
    return true;
}

// ---------- download ----------
typedef struct { uint8_t *buf; size_t len; bool overflow; } body_t;

static esp_err_t http_event(esp_http_client_event_t *e)
{
    body_t *b = e->user_data;
    if (e->event_id == HTTP_EVENT_ON_DATA && b) {
        if (b->len + e->data_len > MAX_PNG) { b->overflow = true; return ESP_OK; }
        memcpy(b->buf + b->len, e->data, e->data_len);
        b->len += e->data_len;
    }
    return ESP_OK;
}

static void build_url(char *out, size_t n, const req_t *r)
{
    const char *t = s_tmpl[0] ? s_tmpl : STYLE_URL[s_style >= 0 && s_style < 3 ? s_style : 0];
    size_t o = 0;
    while (*t && o + 12 < n) {
        if (!strncmp(t, "{z}", 3)) { o += snprintf(out + o, n - o, "%d", r->z); t += 3; }
        else if (!strncmp(t, "{x}", 3)) { o += snprintf(out + o, n - o, "%d", r->x); t += 3; }
        else if (!strncmp(t, "{y}", 3)) { o += snprintf(out + o, n - o, "%d", r->y); t += 3; }
        else out[o++] = *t++;
    }
    out[o] = 0;
}

static esp_http_client_handle_t s_client;
static body_t s_body;

static void client_close(const char *why)
{
    if (!s_client) return;
    esp_http_client_cleanup(s_client);  // returns the connection's internal memory
    s_client = NULL;
    ESP_LOGI(TAG, "http client closed (%s), internal free %u largest %u", why,
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
}

static size_t download(const req_t *r, uint8_t *buf)
{
    char url[200];
    build_url(url, sizeof(url), r);
    s_body = (body_t){buf, 0, false};
    if (!s_client) {
        // a TLS handshake briefly needs internal RAM: do not start one while the heap is fragmented (give Wi-Fi/httpd a moment)
        for (int i = 0; i < 10 && heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT) < 9000; i++) vTaskDelay(pdMS_TO_TICKS(100));
        esp_http_client_config_t cfg = {.url = url, .timeout_ms = 10000, .crt_bundle_attach = esp_crt_bundle_attach,
                                        .event_handler = http_event, .user_data = &s_body, .user_agent = USER_AGENT,
                                        .keep_alive_enable = true};
        s_client = esp_http_client_init(&cfg);
        if (!s_client) return 0;
    } else {
        esp_http_client_set_url(s_client, url);  // same host: the TLS connection is reused
    }
    esp_err_t err = esp_http_client_perform(s_client);
    int code = esp_http_client_get_status_code(s_client);
    if (err != ESP_OK || code != 200 || s_body.overflow) {
        ESP_LOGW(TAG, "tile %d/%d/%d failed: %s HTTP %d", r->z, r->x, r->y, esp_err_to_name(err), code);
        esp_http_client_cleanup(s_client);
        s_client = NULL;
        return 0;
    }
    return s_body.len;
}

// Returns the tile (PSRAM, caller frees or hands it to the cache) from flash, or downloaded and stored; NULL on failure.
static uint8_t *fetch_tile(const req_t *r, uint8_t *netbuf, const char **how)
{
    if (s_sig_wipe) { *how = "tile source changed"; return NULL; }  // the old cache is about to be wiped
    const char sig = cur_sig();
    const bool invert = cur_invert();
    uint8_t *g = file_read(r);
    if (g) { *how = "from flash"; return g; }
    if (!netbuf || esp_timer_get_time() < s_fail_until_us) { *how = "not available"; return NULL; }
    size_t n = download(r, netbuf);
    if (!n) {
        s_fail_until_us = esp_timer_get_time() + 8 * 1000000LL;  // back off after a failure
        *how = "download failed";
        return NULL;
    }
    g = decode_tile(netbuf, n, invert);
    if (!g) { *how = "decode failed"; return NULL; }
    if (sig != cur_sig() || s_sig_wipe) {  // the source was switched while this tile was downloading: it belongs to the old one
        heap_caps_free(g);
        *how = "tile source changed";
        return NULL;
    }
    file_write(r, g);
    static int s_dec_count;
    if (++s_dec_count % 10 == 0)
        ESP_LOGI(TAG, "tile %d decoded, internal free %u largest %u", s_dec_count,
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
    *how = "downloaded";
    return g;
}

// ---------- task ----------
static void insert_tile(const req_t *r, uint8_t *g)
{
    xSemaphoreTake(s_mx, portMAX_DELAY);
    int slot = -1;
    uint32_t oldest = UINT32_MAX;
    for (int i = 0; i < RAM_TILES; i++) {
        if (!s_ent[i].g) { slot = i; break; }
        if (s_ent[i].used < oldest) { oldest = s_ent[i].used; slot = i; }
    }
    heap_caps_free(s_ent[slot].g);  // evicts the least recently used tile when the cache is full
    s_ent[slot] = (ent_t){r->z, r->x, r->y, g, ++s_clock};
    xSemaphoreGive(s_mx);
    s_gen++;
}

static void tile_task(void *arg)
{
    uint8_t *netbuf = heap_caps_malloc(MAX_PNG, MALLOC_CAP_SPIRAM);
    for (;;) {
        req_t r;
        if (s_sig_wipe) {  // another tile source: the stored tiles are useless (and the flash is needed for the new ones)
            ESP_LOGI(TAG, "tile source changed: clearing the tile cache (press Download the map again)");
            format_cache();
            s_sig_wipe = false;
            s_gen++;
        }
        bool prefetching = s_pre_done < s_pre_n;
        if (xQueueReceive(s_q, &r, prefetching ? pdMS_TO_TICKS(50) : (s_client ? pdMS_TO_TICKS(8000) : portMAX_DELAY)) == pdTRUE) {
            if (r.z < 0) continue;  // wake-up call after a prefetch was queued
            const char *how;
            uint8_t *g = fetch_tile(&r, netbuf, &how);
            ESP_LOGI(TAG, "tile %d/%d/%d: %s", r.z, r.x, r.y, how);
            if (g) insert_tile(&r, g);
            pending_remove(&r);
            vTaskDelay(pdMS_TO_TICKS(30));  // let Wi-Fi and the web server breathe between tiles
        } else if (!prefetching) {
            client_close("idle");  // nothing to do for 8 s: free the keep-alive connection
        } else if (prefetching) {  // nothing is waiting for the screen: work off the one-time prefetch list
            if (s_pre_wipe && s_pre_done == 0) {  // a new place: the old place's tiles would only fill the flash
                ESP_LOGI(TAG, "new location: clearing the tile cache");
                format_cache();
                s_pre_wipe = false;
            }
            req_t p = s_pre[s_pre_done];
            if (!file_exists(&p)) {
                const char *how;
                uint8_t *g = fetch_tile(&p, netbuf, &how);
                heap_caps_free(g);  // prefetched tiles only go to flash; the radar loads them when it needs them
                if (!g) vTaskDelay(pdMS_TO_TICKS(1500));  // network trouble: slow down
                if (s_cache_full) {  // no room left: stop instead of downloading tiles that cannot be stored
                    ESP_LOGW(TAG, "prefetch stopped: flash cache full after %d of %d tiles", s_pre_done, s_pre_n);
                    s_pre_done = s_pre_n;
                    continue;
                }
            }
            vTaskDelay(pdMS_TO_TICKS(30));
            s_pre_done++;
            if (s_pre_done >= s_pre_n) {
                ESP_LOGI(TAG, "prefetch done (%d tiles)", s_pre_n);
                client_close("prefetch done");
            }
        }
    }
}

// ---------- public API ----------
static void apply_cfg(void)
{
    flight_cfg_t c;
    flights_cfg_get(&c);
    s_style = c.map_style <= 2 ? c.map_style : 0;
    strlcpy(s_tmpl, c.map_url, sizeof(s_tmpl));
}

esp_err_t maptiles_start(void)
{
    esp_vfs_spiffs_conf_t conf = {.base_path = "/tiles", .partition_label = "storage", .max_files = 6,  // tiles + the background pictures (bg_store)
                                  .format_if_mount_failed = true};
    esp_err_t err = esp_vfs_spiffs_register(&conf);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "tile cache not mounted (%s): tiles will be fetched every time", esp_err_to_name(err));
    } else {
        apply_cfg();  // the tile source (style / custom URL) comes from the flights config, which is loaded before this runs
        FILE *m = fopen(FORMAT_MARKER, "rb");
        if (m) {
            fclose(m);
            FILE *sf = fopen(STYLE_FILE, "rb");
            char c = 0;
            if (sf) { if (fread(&c, 1, 1, sf) != 1) c = 0; fclose(sf); }
            s_cache_sig = c;
            if (c != cur_sig()) {
                ESP_LOGI(TAG, "tile source changed: clearing the tile cache (press Download the map again)");
                format_cache();
            }
        } else {  // first start with this format: drop anything an older version stored
            ESP_LOGI(TAG, "formatting the tile cache for the 4-bit tile format (v4, source %c)", cur_sig());
            format_cache();
        }
    }
    s_mx = xSemaphoreCreateMutex();
    s_q = xQueueCreate(MAX_PENDING, sizeof(req_t));
    // The stack must be in internal RAM: this task writes tile files to flash, and a flash write disables the cache, during
    // which a task running on a PSRAM stack cannot execute (assert in spi_flash_disable_interrupts_caches_and_other_cpu).
    xTaskCreatePinnedToCore(tile_task, "tiles", 12288, NULL, 3, NULL, 0);
    s_ready = true;
    return ESP_OK;
}

// Another tile source makes the cached tiles (different look, different server) useless: drop the RAM tiles at once and let the
// tile task wipe the flash cache. Called by the setters below, from any thread.
static void source_changed_check(void)
{
    if (!s_ready || cur_sig() == s_cache_sig || s_sig_wipe) return;
    xSemaphoreTake(s_mx, portMAX_DELAY);
    for (int i = 0; i < RAM_TILES; i++) {
        heap_caps_free(s_ent[i].g);
        s_ent[i] = (ent_t){0};
    }
    xSemaphoreGive(s_mx);
    s_pre_done = s_pre_n;  // a running prefetch would fetch the old source's tiles
    s_sig_wipe = true;
    req_t wake = {-1, 0, 0};
    xQueueSend(s_q, &wake, 0);
    s_gen++;
}

void maptiles_set_url(const char *tmpl)
{
    char t[128];
    strlcpy(t, tmpl ? tmpl : "", sizeof(t));  // empty: the style's own server
    if (strcmp(t, s_tmpl)) {
        strlcpy(s_tmpl, t, sizeof(s_tmpl));
        s_fail_until_us = 0;
        source_changed_check();
    }
}

static volatile int s_bright = 150;  // map background brightness in percent (applied through the LUT only: no re-download needed)
void maptiles_set_brightness(int pct) { s_bright = pct < 40 ? 40 : pct > 250 ? 250 : pct; }

void maptiles_set_style(int style)
{
    if (style < 0 || style > 2) style = 0;
    if (style != s_style) {
        s_style = style;
        s_fail_until_us = 0;
        source_changed_check();
    }
}

esp_err_t maptiles_prefetch_here(int *total)
{
    // the radar zoom levels, most used first: the prefetch cap (PREFETCH_MAX) cuts the least useful ones
    static const int RADII[] = {25, 50, 100, 10, 150, 250, 5, 500, 1000, 2500};
    double lat, lon;
    const char *src;
    location_get(&lat, &lon, &src);
    {   // make sure the tile source follows the saved config even when the radar was never opened
        flight_cfg_t c;
        flights_cfg_get(&c);
        maptiles_set_url(c.map_url);
        maptiles_set_style(c.map_style);
    }
    esp_err_t r = maptiles_prefetch(lat, lon, MAPTILES_RADAR_RADIUS_PX, 466, RADII, sizeof(RADII) / sizeof(RADII[0]));
    int done = 0, t = 0;
    maptiles_prefetch_status(&done, &t);
    if (total) *total = t;
    return r;
}

uint32_t maptiles_generation(void) { return s_gen; }

// tile zoom level and the screen/tile scale for a view
typedef struct { int z; double Xc, Yc, step; } view_t;

static bool view_for(view_t *v, double lat, double lon, float px_per_nm)
{
    if (px_per_nm <= 0 || fabs(lat) > 80.0) return false;
    const double cosl = cos(lat * M_PI / 180.0);
    const double mpp_need = 1852.0 / px_per_nm;  // meters per screen pixel
    int z = (int)lround(log2(156543.03392 * cosl / mpp_need) + 0.25);  // one tile pixel is 0.6 .. 1.2 screen pixels: thin lines are not skipped
    if (z < 2) z = 2;
    const int zmax = (s_tmpl[0] || s_style == 2) ? 17 : 16;  // Esri Canvas stops at zoom 16
    if (z > zmax) z = zmax;
    const double world = (double)(1 << z) * TILE;
    const double lr = lat * M_PI / 180.0;
    v->z = z;
    v->Xc = (lon + 180.0) / 360.0 * world;
    v->Yc = (1.0 - log(tan(lr) + 1.0 / cos(lr)) / M_PI) / 2.0 * world;
    v->step = mpp_need / (156543.03392 * cosl / (double)(1 << z));  // tile pixels per screen pixel
    return true;
}

// ---------- wide views (>= AZ_MIN_NM): the radar and the vector map use an azimuthal equidistant projection around the
// center, the tiles are Web Mercator. Each screen pixel is therefore mapped back to Mercator world coordinates through a coarse grid
// (inverse azimuthal projection at every AZ_STEP-th pixel, bilinear in between), so tiles and vectors line up at every zoom level.
#define AZ_MIN_NM 100.0f
#define AZ_STEP 8
#define NM_PER_RAD_F 3440.065f

typedef struct { float lat0, lon0, sl0, cl0, px_per_nm, world, Xc, Yc; } az_t;

// world-pixel offset (dX, dY from the center) of the screen offset (dx right, dy down) in pixels
static void az_node(const az_t *a, float dx, float dy, float *oX, float *oY)
{
    const float x = dx / a->px_per_nm / NM_PER_RAD_F, y = -dy / a->px_per_nm / NM_PER_RAD_F;  // radians, y = north
    const float rho = hypotf(x, y);
    float lat = a->lat0, lon = a->lon0;
    if (rho > 1e-7f) {
        const float sc = sinf(rho), cc = cosf(rho);
        float s = cc * a->sl0 + y * sc * a->cl0 / rho;
        if (s > 1) s = 1;
        if (s < -1) s = -1;
        lat = asinf(s);
        lon = a->lon0 + atan2f(x * sc, rho * a->cl0 * cc - y * a->sl0 * sc);
    }
    const float lim = 1.4844f;  // 85.05 degrees, the edge of the Web Mercator map
    if (lat > lim) lat = lim;
    if (lat < -lim) lat = -lim;
    float X = (lon / (2.0f * (float)M_PI) + 0.5f) * a->world;
    float Y = (1.0f - logf(tanf(lat) + 1.0f / cosf(lat)) / (float)M_PI) * 0.5f * a->world;
    float dX = X - a->Xc;
    while (dX > a->world * 0.5f) dX -= a->world;
    while (dX < -a->world * 0.5f) dX += a->world;
    *oX = dX;
    *oY = Y - a->Yc;
}

static void az_init(az_t *a, const view_t *v, double lat, double lon, float px_per_nm)
{
    a->lat0 = (float)(lat * M_PI / 180.0);
    a->lon0 = (float)(lon * M_PI / 180.0);
    a->sl0 = sinf(a->lat0);
    a->cl0 = cosf(a->lat0);
    a->px_per_nm = px_per_nm;
    a->world = (float)((double)(1 << v->z) * TILE);
    a->Xc = (float)v->Xc;
    a->Yc = (float)v->Yc;
}

esp_err_t maptiles_prefetch(double lat, double lon, int radius_px, int screen_px, const int *radii_nm, int n_radii)
{
    if (!s_ready) return ESP_ERR_INVALID_STATE;
    if (s_pre_done < s_pre_n) return ESP_ERR_INVALID_STATE;  // still busy with the previous one
    int n = 0;
    for (int i = 0; i < n_radii; i++) {
        view_t v;
        if (!view_for(&v, lat, lon, (float)radius_px / radii_nm[i])) continue;
        const int ntiles = 1 << v.z;
        if (radii_nm[i] >= AZ_MIN_NM) {  // wide view: collect the tiles under a sampled grid of the radar disk
            az_t az;
            az_init(&az, &v, lat, lon, (float)radius_px / radii_nm[i]);
            for (int sy = -radius_px; sy <= radius_px + 8; sy += 10) {
                for (int sx = -radius_px; sx <= radius_px + 8; sx += 10) {
                    if (sx * sx + sy * sy > (radius_px + 10) * (radius_px + 10)) continue;
                    float dX, dY;
                    az_node(&az, (float)sx, (float)sy, &dX, &dY);
                    float X = az.Xc + dX, Y = az.Yc + dY;
                    if (X < 0) X += az.world;
                    if (X >= az.world) X -= az.world;
                    if (Y < 0 || Y >= az.world) continue;
                    req_t r = {v.z, (int)(X / TILE) % ntiles, (int)(Y / TILE)};
                    bool dup = false;
                    for (int k = 0; k < n && !dup; k++) dup = s_pre[k].z == r.z && s_pre[k].x == r.x && s_pre[k].y == r.y;
                    if (!dup && n < PREFETCH_MAX) s_pre[n++] = r;
                }
            }
            continue;
        }
        const double half = screen_px / 2.0 * v.step;  // half of the screen in tile pixels
        const int x0 = (int)floor((v.Xc - half) / TILE), x1 = (int)floor((v.Xc + half) / TILE);
        const int y0 = (int)floor((v.Yc - half) / TILE), y1 = (int)floor((v.Yc + half) / TILE);
        for (int ty = y0; ty <= y1; ty++) {
            for (int tx = x0; tx <= x1; tx++) {
                if (ty < 0 || ty >= ntiles) continue;
                req_t r = {v.z, ((tx % ntiles) + ntiles) % ntiles, ty};
                bool dup = false;
                for (int k = 0; k < n && !dup; k++) dup = s_pre[k].z == r.z && s_pre[k].x == r.x && s_pre[k].y == r.y;
                if (!dup && n < PREFETCH_MAX) s_pre[n++] = r;
            }
        }
    }
    {   // a prefetch for a place more than ~20 km from the previous one starts with a clean cache
        const double dy = (lat - s_pre_lat) * 111.0, dx = (lon - s_pre_lon) * 111.0 * cos(lat * M_PI / 180.0);
        s_pre_wipe = !s_pre_have || dx * dx + dy * dy > 20.0 * 20.0;
        s_pre_lat = lat;
        s_pre_lon = lon;
        s_pre_have = true;
    }
    s_pre_done = 0;
    s_pre_n = n;
    ESP_LOGI(TAG, "prefetch %d tiles around %.4f,%.4f%s", n, lat, lon, s_pre_wipe ? " (new place, cache will be cleared)" : "");
    if (n) {
        req_t wake = {-1, 0, 0};
        xQueueSend(s_q, &wake, 0);  // wakes the task (ignored by it)
    }
    return ESP_OK;
}

void maptiles_prefetch_status(int *done, int *total)
{
    if (done) *done = s_pre_done;
    if (total) *total = s_pre_n;
}

void maptiles_render(uint16_t *dst, int w, int cx, int cy, int radius_px, double lat, double lon, float px_per_nm,
                     bool *complete)
{
    if (complete) *complete = true;
    view_t v;
    if (!s_ready || !view_for(&v, lat, lon, px_per_nm)) return;
    const int z = v.z;
    const int ntiles = 1 << z;
    const float step = (float)v.step;
    const int tx0 = (int)floor(v.Xc / TILE), ty0 = (int)floor(v.Yc / TILE);
    const float relX = (float)(v.Xc - (double)tx0 * TILE), relY = (float)(v.Yc - (double)ty0 * TILE);
    bool missing = false;

    // 4-bit level -> night-map color: a dim, slightly blue basemap (vectors are drawn brighter on top of it)
    uint16_t lut[16];
    for (int i = 0; i < 16; i++) {
        int g = i * 8 + (i > 9 ? (i - 9) * 10 : 0);  // roads and labels (high levels) pop: up to 180 at 100 %
        g = g * s_bright / 100;
        if (g > 255) g = 255;
        int r = (g * 3) >> 2, b = g + (g >> 2);
        if (b > 255) b = 255;
        lut[i] = (uint16_t)(((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3));
    }

    if (radius_px / px_per_nm >= AZ_MIN_NM) {  // wide view: azimuthal-aware painter (see above)
        az_t az;
        az_init(&az, &v, lat, lon, px_per_nm);
        const int x0 = cx - radius_px - 1, y0 = cy - radius_px - 1;
        const int NG = (2 * radius_px + 2) / AZ_STEP + 3;  // nodes per side
        float *nodes = heap_caps_malloc((size_t)NG * NG * 2 * sizeof(float), MALLOC_CAP_SPIRAM);
        if (!nodes) return;
        for (int j = 0; j < NG; j++)
            for (int i = 0; i < NG; i++) {
                float dX, dY;
                az_node(&az, (float)(x0 + i * AZ_STEP - cx), (float)(y0 + j * AZ_STEP - cy), &dX, &dY);
                nodes[(j * NG + i) * 2] = dX;
                nodes[(j * NG + i) * 2 + 1] = dY;
            }
        bool miss = false;
        xSemaphoreTake(s_mx, portMAX_DELAY);
        const uint8_t *curt = NULL;
        int ctx = INT32_MIN, cty = INT32_MIN;
        for (int y = cy - radius_px; y <= cy + radius_px; y++) {
            if (y < 0 || y >= w) continue;
            const int dy = y - cy;
            const int half = (int)sqrtf((float)(radius_px * radius_px - dy * dy));
            const int j = (y - y0) / AZ_STEP;
            const float v1 = (float)((y - y0) - j * AZ_STEP) * (1.0f / AZ_STEP), v0 = 1.0f - v1;
            uint16_t *row = dst + y * w;
            for (int x = cx - half; x <= cx + half; x++) {
                if (x < 0 || x >= w) continue;
                const int i = (x - x0) / AZ_STEP;
                const float u1 = (float)((x - x0) - i * AZ_STEP) * (1.0f / AZ_STEP), u0 = 1.0f - u1;
                const float *n00 = &nodes[(j * NG + i) * 2], *n10 = n00 + 2, *n01 = n00 + NG * 2, *n11 = n01 + 2;
                const float w00 = u0 * v0, w10 = u1 * v0, w01 = u0 * v1, w11 = u1 * v1;
                float X = az.Xc + n00[0] * w00 + n10[0] * w10 + n01[0] * w01 + n11[0] * w11;
                const float Y = az.Yc + n00[1] * w00 + n10[1] * w10 + n01[1] * w01 + n11[1] * w11;
                if (X < 0) X += az.world;
                if (X >= az.world) X -= az.world;
                if (Y < 0 || Y >= az.world) continue;
                const int tx = (int)X >> 8, ty = (int)Y >> 8;
                if (tx != ctx || ty != cty) {
                    ctx = tx;
                    cty = ty;
                    curt = tile_get(z, tx % ntiles, ty);
                    if (!curt) miss = true;
                }
                if (!curt) continue;
                const int px = (((int)Y & (TILE - 1)) << 8) + ((int)X & (TILE - 1));
                row[x] = lut[(curt[px >> 1] >> ((px & 1) << 2)) & 15];
            }
        }
        xSemaphoreGive(s_mx);
        heap_caps_free(nodes);
        if (complete) *complete = !miss;
        return;
    }

    xSemaphoreTake(s_mx, portMAX_DELAY);
    const uint8_t *cur = NULL;
    int cur_tx = INT32_MIN, cur_ty = INT32_MIN;
    for (int y = cy - radius_px; y <= cy + radius_px; y++) {
        if (y < 0 || y >= w) continue;
        const int dy = y - cy;
        const int half = (int)sqrtf((float)(radius_px * radius_px - dy * dy));
        const float Yp = relY + dy * step;
        const int ty_off = (int)floorf(Yp / TILE);
        const int ty = ty0 + ty_off;
        const int ly = (int)(Yp - ty_off * (float)TILE) & (TILE - 1);
        if (ty < 0 || ty >= ntiles) continue;
        uint16_t *row = dst + y * w;
        for (int x = cx - half; x <= cx + half; x++) {
            if (x < 0 || x >= w) continue;
            const float Xp = relX + (x - cx) * step;
            const int tx_off = (int)floorf(Xp / TILE);
            const int tx = tx0 + tx_off;
            if (tx != cur_tx || ty != cur_ty) {
                cur_tx = tx;
                cur_ty = ty;
                cur = tile_get(z, ((tx % ntiles) + ntiles) % ntiles, ty);
                if (!cur) missing = true;
            }
            if (!cur) continue;
            const int px = (ly << 8) + ((int)(Xp - tx_off * (float)TILE) & (TILE - 1));
            row[x] = lut[(cur[px >> 1] >> ((px & 1) << 2)) & 15];
        }
    }
    xSemaphoreGive(s_mx);
    ESP_LOGD(TAG, "paint z=%d center %.4f,%.4f: %s", z, lat, lon, missing ? "tiles missing (requested)" : "complete");
    if (complete) *complete = !missing;
}
