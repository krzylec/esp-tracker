// Internal interface between the files of the maptiles component. Not part of the public API (see include/maptiles.h).
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/queue.h"

#define MT_TILE 256                           // tile size on the server and in the world coordinates
#define MT_RGB_BYTES (MT_TILE * MT_TILE * 2)  // a decoded tile in the RAM cache: 256x256 RGB565 = 128 KB (PSRAM)
#define MT_RAM_TILES 16                       // 16 x 128 KB = 2 MB of PSRAM; a radar view needs 4 to 9 tiles, the rest is look-ahead
#define MT_MAX_PENDING 8
#define MT_MAX_DL (96 * 1024)                 // JPEG buffer: the download, and the stored file read back for decoding
#define MT_JPEG_MAX (40 * 1024)               // Esri imagery tiles are 15..40 KB (about 20 KB typical); sizes the flash reserves for the worst case
#define MT_PREFETCH_MAX 90                    // about 2 MB of JPEG in the flash cache (partition "storage", about 3.9 MB, shared with bg*)
#define MT_ZMAX 16                            // deepest tile zoom of the Esri imagery
#define MT_ANCHOR_KM 20.0                     // a location this far from the prefetched one needs a new prefetch
#define MT_AZ_MIN_NM 100.0f                   // views this wide use the azimuthal painter (and a sampled tile collection)
#define MT_DEC_NOMEM (-1)                     // jpeg_err of mt_stats_note_decode: no PSRAM for the work area or the tile

typedef struct { int z, x, y; } mt_req_t;

// Place and settings of the last (completed or running) prefetch; stored as the small file /tiles/anchor.
typedef struct {
    double lat, lon;
    uint32_t hash;      // zoom presets the prefetch was made for
    uint8_t complete;   // 1 = finished: the map is downloaded and tiles are no longer requested from the network
    uint8_t rsv[3];
} mt_anchor_t;
_Static_assert(sizeof(mt_anchor_t) == 24, "mt_anchor_t is stored in a file");

typedef enum {
    MT_FETCH_FLASH,    // read from the flash cache
    MT_FETCH_NET,      // downloaded and validated (and stored when there was room)
    MT_FETCH_ABSENT,   // not in flash (or its file was corrupt) and no download allowed
    MT_FETCH_FAILED,   // download or decode failed (http / err say why)
    MT_FETCH_RETRY,    // transient (back-off after a failure): try again later
} mt_fetch_st_t;

typedef struct {
    mt_fetch_st_t st;
    int http;          // HTTP status of a failed download, 0 = none
    esp_err_t err;
    bool stored;       // MT_FETCH_NET: the JPEG reached the flash cache (false = no room, the tile only lives in RAM)
} mt_fetch_res_t;

// ---- state owned by maptiles.c ----
extern SemaphoreHandle_t g_mt_mx;     // guards the RAM tile cache and the pending list; held by the painters while they read tiles
extern QueueHandle_t g_mt_q;          // tile requests (z < 0 = wake-up)
extern volatile uint32_t g_mt_gen;    // increases whenever the picture may have changed
extern volatile int g_mt_bright;      // map brightness in percent
extern volatile bool g_mt_offline;    // the map was downloaded completely: no tile requests to the network
extern volatile int64_t g_mt_fail_until_us;
extern bool g_mt_ready;

// RAM cache (callers of mt_tile_get hold g_mt_mx). *wait is false when the tile will never come (not stored, no download allowed).
const uint8_t *mt_tile_get(int z, int x, int y, bool *wait);   // MT_RGB_BYTES of RGB565
void mt_cache_insert(const mt_req_t *r, uint8_t *g);   // takes ownership of g
void mt_pending_remove(const mt_req_t *r);
void mt_absent_add(const mt_req_t *r);
void mt_stats_note_failure(int http, esp_err_t err);
void mt_stats_note_decode(int ms, int jpeg_err);       // jpeg_err 0 = decoded; else a JDR_* code or MT_DEC_NOMEM

// tile task hooks (run in the tile task)
bool mt_prefetch_active(void);
void mt_prefetch_step(uint8_t *netbuf);

// ---- maptiles_store.c: flash cache in the SPIFFS partition "storage" mounted at /tiles ----
esp_err_t mt_store_mount(void);
void mt_store_open(void);              // formats the cache when it was written by an older format (gray tiles are not usable)
void mt_store_format(void);            // wipes all tiles (not the bg* pictures) and writes the format marker
bool mt_store_has(const mt_req_t *r);
bool mt_store_read(const mt_req_t *r, uint8_t *buf, size_t cap, size_t *len);  // the stored JPEG; false = absent or empty
void mt_store_remove(const mt_req_t *r);               // drops a tile whose file cannot be decoded
bool mt_store_write(const mt_req_t *r, const uint8_t *jpeg, size_t len);
bool mt_store_full(void);
void mt_store_diag(uint32_t *write_failures, int *gc_err, int *gc_wipe_ms);  // fragmentation diagnostics for the stats
uint32_t mt_store_free_bytes(void);
uint32_t mt_store_tile_count(void);
bool mt_store_anchor_get(mt_anchor_t *out);            // false = no anchor (cache empty or from an older version)
void mt_store_anchor_save(const mt_anchor_t *a);       // flash write: tile task only

// ---- maptiles_fetch.c: download, decode, the tile task ----
esp_err_t mt_fetch_start(void);
// Flash first, then the network (allow_net). decode = true returns the RGB565 tile (PSRAM, MT_RGB_BYTES, caller frees or hands it to
// the cache); false only makes sure the JPEG is stored (prefetch) and returns NULL. res says what happened.
uint8_t *mt_fetch_tile(const mt_req_t *r, uint8_t *netbuf, bool allow_net, bool decode, mt_fetch_res_t *res);
void mt_client_close(const char *why);

// ---- maptiles_render.c: projections and painters ----
// Appends the tiles that a radar view of radius_nm needs to list (no duplicates, at most max); returns the new count.
int mt_collect_tiles(double lat, double lon, int radius_px, int screen_px, int radius_nm, mt_req_t *list, int n, int max);
