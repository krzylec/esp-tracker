// Flash cache of the map tiles: files in the SPIFFS partition "storage" mounted at /tiles.
//
// Files: g<z>_<x>_<y> (one JPEG exactly as the server sent it, about 20 KB), format6 (cache format marker), anchor (place and
// settings of the last prefetch). The partition is shared with the launcher's background pictures (bg*), which a wipe never touches.
//
// Cache format: format6 holds JPEG files. Older caches (format4/5: 32 KB gray or 128x128 tiles, a "style" file) are not readable
// as JPEG, so a cache without the format6 marker is wiped on the first start and downloaded again.
#include <dirent.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include "maptiles_internal.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_spiffs.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "maptiles";

#define FORMAT_MARKER "/tiles/format6"
#define ANCHOR_FILE "/tiles/anchor"
#define SPIFFS_BLOCK 4096                // SPIFFS needs free blocks to write and garbage collect
#define WIPE_GC_BYTES (4 * MT_JPEG_MAX)  // collected right after a wipe: room for the first tiles of the download
#define GC_BUDGET_US (3 * 1000000LL)     // one collection attempt stops after this long (a call is about 10 block erases)
#define GC_RETRY_US (10 * 1000000LL)     // a full cache tries to collect again this rarely
#define GC_PAUSE_MS 20

static volatile bool s_full;             // no room for another tile: prefetch stops, on-demand tiles stay in RAM
static uint32_t s_tiles;                 // tile files in the cache
static mt_anchor_t s_anchor;
static bool s_anchor_valid;
static portMUX_TYPE s_anchor_mux = portMUX_INITIALIZER_UNLOCKED;

esp_err_t mt_store_mount(void)
{
    esp_vfs_spiffs_conf_t conf = {.base_path = "/tiles", .partition_label = "storage", .max_files = 6,  // tiles + the background pictures (bg_store)
                                  .format_if_mount_failed = true};
    return esp_vfs_spiffs_register(&conf);
}

static bool file_exists(const char *path)
{
    FILE *f = fopen(path, "rb");
    if (f) fclose(f);
    return f != NULL;
}

static void tile_path(char *p, size_t n, const mt_req_t *r) { snprintf(p, n, "/tiles/g%d_%d_%d", r->z, r->x, r->y); }

bool mt_store_has(const mt_req_t *r)
{
    char path[40];
    tile_path(path, sizeof(path), r);
    return file_exists(path);
}

// Reads the stored JPEG into buf (cap bytes). A file that fills the whole buffer is treated as invalid (a tile is never that big).
bool mt_store_read(const mt_req_t *r, uint8_t *buf, size_t cap, size_t *len)
{
    char path[40];
    tile_path(path, sizeof(path), r);
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    const size_t n = fread(buf, 1, cap, f);
    fclose(f);
    if (n == 0 || n >= cap) return false;
    *len = n;
    return true;
}

void mt_store_remove(const mt_req_t *r)
{
    char path[40];
    tile_path(path, sizeof(path), r);
    if (remove(path) == 0 && s_tiles) s_tiles--;
}

bool mt_store_full(void) { return s_full; }
uint32_t mt_store_tile_count(void) { return s_tiles; }

uint32_t mt_store_free_bytes(void)
{
    size_t total = 0, used = 0;
    if (esp_spiffs_info("storage", &total, &used) != ESP_OK || total < used) return 0;
    return (uint32_t)(total - used);
}

// Stores a tile if the flash cache has room. Never wipes the cache for a full partition: the tile just stays in RAM.
// SPIFFS frees deleted pages only when it garbage-collects, which it does lazily: after a wipe a write can fail although the partition
// is nearly empty. Collecting just enough for this tile (not the whole partition: every erase stalls the flash cache) fixes that.
// s_full is cleared by the next write that goes through, so a prefetch retry continues once the flash has room again.
static uint32_t s_write_fail;  // diagnostics (see mt_store_diag)
static int s_gc_err, s_gc_wipe_ms;
static int64_t s_gc_try_us;  // last collection attempt of mt_store_write

void mt_store_diag(uint32_t *write_failures, int *gc_err, int *gc_wipe_ms)
{
    *write_failures = s_write_fail;
    *gc_err = s_gc_err;
    *gc_wipe_ms = s_gc_wipe_ms;
}

// CONFIG_SPIFFS_GC_MAX_RUNS limits one esp_spiffs_gc() call to a few block erases and it then returns ESP_ERR_NOT_FINISHED although it
// made progress (a wiped cache leaves hundreds of deleted pages). Calling again finishes the job; the pause lets the idle task feed the
// watchdog between the long flash erases (the tiles task runs at a higher priority and would otherwise starve it).
// Bounded by a time budget: the SPIFFS lock is held during each call, so a long collection would block every other SPIFFS user (the
// launcher's background pictures). What is not done stays done: the next attempt continues from the erased blocks.
static esp_err_t gc_until_done(size_t bytes)
{
    const int64_t t0 = esp_timer_get_time();
    esp_err_t err = ESP_FAIL;
    do {
        err = esp_spiffs_gc("storage", bytes);
        if (err != ESP_ERR_NOT_FINISHED) break;
        vTaskDelay(pdMS_TO_TICKS(GC_PAUSE_MS));
    } while (esp_timer_get_time() - t0 < GC_BUDGET_US);
    return err;
}

static bool write_file(const char *path, const uint8_t *data, size_t len)
{
    FILE *f = fopen(path, "wb");
    const size_t w = f ? fwrite(data, 1, len, f) : 0;
    const bool closed = f && fclose(f) == 0;  // SPIFFS can report a failed flush only here
    struct stat st;
    if (w == len && closed && stat(path, &st) == 0 && (size_t)st.st_size == len) return true;
    remove(path);  // ran out of space half way through, or the file is not the size written: drop it
    return false;
}

bool mt_store_write(const mt_req_t *r, const uint8_t *jpeg, size_t len)
{
    size_t total = 0, used = 0;
    const size_t reserve = len + len / 8 + 3 * SPIFFS_BLOCK;
    if (esp_spiffs_info("storage", &total, &used) != ESP_OK || total < used + reserve) {
        if (!s_full) ESP_LOGW(TAG, "tile cache full (%u of %u KB used): new tiles are kept in RAM only", (unsigned)(used / 1024), (unsigned)(total / 1024));
        s_full = true;
        return false;
    }
    char path[40];
    tile_path(path, sizeof(path), r);
    const bool existed = file_exists(path);
    bool ok = write_file(path, jpeg, len);
    // deleted pages not collected yet? collect enough for one tile and try once more. Once the cache is known to be full this happens
    // at most every GC_RETRY_US: every further on-demand tile would otherwise pay for erases that already did not help
    const int64_t now_us = esp_timer_get_time();
    if (!ok && (!s_full || now_us - s_gc_try_us >= GC_RETRY_US)) {
        s_gc_try_us = now_us;
        const esp_err_t gc = gc_until_done(2 * len);
        s_gc_err = (int)gc;
        ok = (gc == ESP_OK || gc == ESP_ERR_NOT_FINISHED) && write_file(path, jpeg, len);  // a partial collection may already have made room
        if (!ok) ESP_LOGW(TAG, "tile write failed after garbage collection (%s)", esp_err_to_name(gc));
    }
    if (!ok) {
        s_write_fail++;
        if (existed && s_tiles) s_tiles--;  // the failed write truncated and removed the stored copy
        if (!s_full) ESP_LOGW(TAG, "tile cache full: new tiles are kept in RAM only");
        s_full = true;
        return false;
    }
    if (s_full) ESP_LOGI(TAG, "tile cache accepts writes again");
    s_full = false;  // a write went through: the prefetch may continue (the earlier failure was fragmentation, not a full partition)
    if (!existed) s_tiles++;
    return true;
}

// ---------- anchor ----------
bool mt_store_anchor_get(mt_anchor_t *out)
{
    portENTER_CRITICAL(&s_anchor_mux);
    const bool ok = s_anchor_valid;
    if (ok) *out = s_anchor;
    portEXIT_CRITICAL(&s_anchor_mux);
    return ok;
}

void mt_store_anchor_save(const mt_anchor_t *a)
{
    portENTER_CRITICAL(&s_anchor_mux);
    s_anchor = *a;
    s_anchor_valid = true;
    portEXIT_CRITICAL(&s_anchor_mux);
    FILE *f = fopen(ANCHOR_FILE, "wb");
    const bool ok = f && fwrite(a, sizeof(*a), 1, f) == 1;
    if (f) fclose(f);
    if (!ok) ESP_LOGW(TAG, "anchor file not written: the next boot will prefetch again");
}

static void anchor_load(void)
{
    mt_anchor_t a;
    FILE *f = fopen(ANCHOR_FILE, "rb");
    const bool ok = f && fread(&a, sizeof(a), 1, f) == 1 && a.lat >= -90.0 && a.lat <= 90.0 && a.lon >= -180.0 && a.lon <= 180.0;
    if (f) fclose(f);
    portENTER_CRITICAL(&s_anchor_mux);
    s_anchor_valid = ok;
    if (ok) s_anchor = a;
    portEXIT_CRITICAL(&s_anchor_mux);
}

// ---------- marker, wipe ----------
// Deletes every file of the partition except the background pictures (bg*, owned by the launcher's bg_store): the partition is
// shared, and a format change must not wipe the user's pictures. A pass can skip entries when files vanish under the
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

void mt_store_format(void)
{
    wipe_tiles();
    // unlinked files only mark their pages deleted; collect room for the first few tiles now. Bounded: each erase stalls the flash cache
    // and holds the SPIFFS lock, and mt_store_write collects the rest on demand, one tile at a time
    size_t total = 0, used = 0;
    if (esp_spiffs_info("storage", &total, &used) == ESP_OK && total > used) {
        const size_t want = total - used < WIPE_GC_BYTES ? total - used : WIPE_GC_BYTES;
        const int64_t t0 = esp_timer_get_time();
        const esp_err_t gc = gc_until_done(want);
        s_gc_err = (int)gc;
        s_gc_wipe_ms = (int)((esp_timer_get_time() - t0) / 1000);
        ESP_LOGI(TAG, "cache wiped: garbage collection of %u KB %s, %d ms", (unsigned)(want / 1024), esp_err_to_name(gc), s_gc_wipe_ms);
    }
    FILE *m = fopen(FORMAT_MARKER, "wb");
    if (m) fclose(m);
    else ESP_LOGW(TAG, "format marker not written: the cache will be wiped again at the next boot");
    s_full = false;
    s_tiles = 0;
    portENTER_CRITICAL(&s_anchor_mux);
    s_anchor_valid = false;  // the wipe removed the anchor file too
    portEXIT_CRITICAL(&s_anchor_mux);
}

static uint32_t count_tiles(void)
{
    DIR *d = opendir("/tiles");
    if (!d) return 0;
    uint32_t n = 0;
    struct dirent *e;
    while ((e = readdir(d)) != NULL)
        if (e->d_name[0] == 'g' && e->d_name[1] >= '0' && e->d_name[1] <= '9') n++;
    closedir(d);
    return n;
}

void mt_store_open(void)
{
    if (!file_exists(FORMAT_MARKER)) {  // first start, or tiles of an older format: they are not JPEG, drop them
        ESP_LOGI(TAG, "formatting the tile cache (format 6: JPEG tiles); older tiles are dropped");
        mt_store_format();
        return;
    }
    s_tiles = count_tiles();
    anchor_load();
    ESP_LOGI(TAG, "tile cache: %u JPEG tiles, %u KB free", (unsigned)s_tiles, (unsigned)(mt_store_free_bytes() / 1024));
}
