// Flash cache of the map tiles: files in the SPIFFS partition "storage" mounted at /tiles.
//
// Files: g<z>_<x>_<y> (one 32 KB tile each), format5 (cache format marker), style (one character: the tile source the tiles came
// from), anchor (place and settings of the last prefetch). The partition is shared with the launcher's background pictures (bg*),
// which a wipe never touches.
//
// Cache format: format4 caches (gray tiles only) stay valid for the gray sources and are upgraded in place to format5, which adds
// the RGB565 imagery tiles. The source character tells which of the two tile layouts the files use.
#include <dirent.h>
#include <stdio.h>
#include <string.h>
#include "maptiles_internal.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_spiffs.h"

static const char *TAG = "maptiles";

#define FORMAT_MARKER "/tiles/format5"
#define LEGACY_MARKER "/tiles/format4"   // gray-only cache of the previous firmware
#define STYLE_FILE "/tiles/style"
#define ANCHOR_FILE "/tiles/anchor"
#define MIN_FREE_BYTES (MT_PACKED + MT_PACKED / 8 + 3 * 4096)  // SPIFFS needs free blocks to write and garbage collect

static char s_sig;                       // source of the tiles in the flash cache, 0 = unknown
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

uint8_t *mt_store_read(const mt_req_t *r)
{
    char path[40];
    tile_path(path, sizeof(path), r);
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    uint8_t *g = heap_caps_malloc(MT_PACKED, MALLOC_CAP_SPIRAM);
    if (g && fread(g, 1, MT_PACKED, f) != MT_PACKED) {
        heap_caps_free(g);
        g = NULL;
    }
    fclose(f);
    return g;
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
static uint32_t s_write_fail;  // diagnostics (see mt_store_diag)
static int s_gc_err, s_gc_wipe_ms;

void mt_store_diag(uint32_t *write_failures, int *gc_err, int *gc_wipe_ms)
{
    *write_failures = s_write_fail;
    *gc_err = s_gc_err;
    *gc_wipe_ms = s_gc_wipe_ms;
}

static bool write_file(const char *path, const uint8_t *g)
{
    FILE *f = fopen(path, "wb");
    const size_t w = f ? fwrite(g, 1, MT_PACKED, f) : 0;
    if (f) fclose(f);
    if (w == MT_PACKED) return true;
    remove(path);  // ran out of space half way through: drop the partial file
    return false;
}

bool mt_store_write(const mt_req_t *r, const uint8_t *g)
{
    size_t total = 0, used = 0;
    if (esp_spiffs_info("storage", &total, &used) != ESP_OK || total < used + MIN_FREE_BYTES) {
        if (!s_full) ESP_LOGW(TAG, "tile cache full (%u of %u KB used): new tiles are kept in RAM only", (unsigned)(used / 1024), (unsigned)(total / 1024));
        s_full = true;
        return false;
    }
    char path[40];
    tile_path(path, sizeof(path), r);
    const bool existed = file_exists(path);
    bool ok = write_file(path, g);
    if (!ok) {  // deleted pages not collected yet? collect enough for one tile and try once more
        const esp_err_t gc = esp_spiffs_gc("storage", 2 * MT_PACKED);
        s_gc_err = (int)gc;
        ok = gc == ESP_OK && write_file(path, g);
        if (!ok) ESP_LOGW(TAG, "tile write failed after garbage collection (%s)", esp_err_to_name(gc));
    }
    if (!ok) {
        s_write_fail++;
        if (!s_full) ESP_LOGW(TAG, "tile cache full: new tiles are kept in RAM only");
        s_full = true;
        return false;
    }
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

// ---------- markers, wipe ----------
char mt_store_sig(void) { return s_sig; }

static void write_sig(char c)
{
    FILE *f = fopen(STYLE_FILE, "wb");
    if (f) { fwrite(&c, 1, 1, f); fclose(f); }
    s_sig = c;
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

void mt_store_format(char sig)
{
    wipe_tiles();
    // unlinked files only mark their pages deleted; collect them now so the download that follows has room (a few erase operations, in
    // the background tile task; only on a tile source change)
    size_t total = 0, used = 0;
    if (esp_spiffs_info("storage", &total, &used) == ESP_OK && total > used) {
        const int64_t t0 = esp_timer_get_time();
        const esp_err_t gc = esp_spiffs_gc("storage", (total - used) / 4 * 3);
        s_gc_err = (int)gc;
        s_gc_wipe_ms = (int)((esp_timer_get_time() - t0) / 1000);
        ESP_LOGI(TAG, "cache wiped: garbage collection %s, %lld ms", esp_err_to_name(gc), (long long)((esp_timer_get_time() - t0) / 1000));
    }
    FILE *m = fopen(FORMAT_MARKER, "wb");
    if (m) fclose(m);
    write_sig(sig);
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

void mt_store_open(char sig)
{
    const bool v5 = file_exists(FORMAT_MARKER);
    const bool v4 = !v5 && file_exists(LEGACY_MARKER);
    if (!v5 && !v4) {  // first start: drop anything an older version stored
        ESP_LOGI(TAG, "formatting the tile cache (format 5, source %c)", sig);
        mt_store_format(sig);
        return;
    }
    char c = 0;
    FILE *sf = fopen(STYLE_FILE, "rb");
    if (sf) { if (fread(&c, 1, 1, sf) != 1) c = 0; fclose(sf); }
    s_sig = c;
    if (c != sig) {
        ESP_LOGI(TAG, "tile source changed: clearing the tile cache (press Download the map again)");
        mt_store_format(sig);
        return;
    }
    if (v4) {  // gray tiles keep their layout: upgrade the marker only
        FILE *m = fopen(FORMAT_MARKER, "wb");
        if (m) { fclose(m); remove(LEGACY_MARKER); }
        ESP_LOGI(TAG, "tile cache upgraded from format 4 (source %c kept)", sig);
    }
    s_tiles = count_tiles();
    anchor_load();
}
