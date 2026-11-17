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
#define MT_PACKED (MT_TILE * MT_TILE / 2)     // stored tile, always 32 KB: gray = 256x256 at 4 bpp, imagery = 128x128 RGB565
#define MT_COLOR_DIM 128                      // side of a stored imagery tile
#define MT_RAM_TILES 40                       // 40 x 32 KB = 1.3 MB of PSRAM
#define MT_MAX_PENDING 8
#define MT_MAX_DL (96 * 1024)                 // download buffer for one PNG or JPEG tile
#define MT_PREFETCH_MAX 90                    // the flash cache holds about 105 tiles of 32 KB (partition "storage", about 3.9 MB)
#define MT_ANCHOR_KM 20.0                     // a location this far from the prefetched one needs a new prefetch
#define MT_AZ_MIN_NM 100.0f                   // views this wide use the azimuthal painter (and a sampled tile collection)

typedef struct { int z, x, y; } mt_req_t;

// Place and settings of the last (completed or running) prefetch; stored as the small file /tiles/anchor.
typedef struct {
    double lat, lon;
    uint32_t hash;      // style + custom URL + zoom presets the prefetch was made for
    uint8_t complete;   // 1 = finished: the map is downloaded and tiles are no longer requested from the network
    uint8_t rsv[3];
} mt_anchor_t;
_Static_assert(sizeof(mt_anchor_t) == 24, "mt_anchor_t is stored in a file");

typedef enum {
    MT_FETCH_FLASH,    // read from the flash cache
    MT_FETCH_NET,      // downloaded, decoded (and stored when there was room)
    MT_FETCH_ABSENT,   // not in flash and no download allowed
    MT_FETCH_FAILED,   // download or decode failed (http / err say why)
    MT_FETCH_RETRY,    // transient (cache wipe pending, back-off, source changed): try again later
} mt_fetch_st_t;

typedef struct {
    mt_fetch_st_t st;
    int http;          // HTTP status of a failed download, 0 = none
    esp_err_t err;
    char sig;          // tile source the result belongs to
} mt_fetch_res_t;

// ---- state owned by maptiles.c ----
extern SemaphoreHandle_t g_mt_mx;     // guards the RAM tile cache and the pending list; held by the painters while they read tiles
extern QueueHandle_t g_mt_q;          // tile requests (z < 0 = wake-up)
extern volatile uint32_t g_mt_gen;    // increases whenever the picture may have changed
extern volatile int g_mt_bright;      // map brightness in percent
extern volatile bool g_mt_offline;    // the map was downloaded completely: no tile requests to the network
extern volatile bool g_mt_sig_wipe;   // tile source changed: the tile task clears the flash cache first
extern volatile int64_t g_mt_fail_until_us;
extern bool g_mt_ready;

char mt_cur_sig(void);                // '0'..'3' = style, 'c' = custom URL
bool mt_cur_color(void);              // the current source is stored as RGB565 (satellite imagery)
bool mt_cur_photo_gray(void);          // the source is the satellite photo, converted to the gray map levels
bool mt_cur_invert(void);             // light source: inverted into the night look
int mt_zmax(void);                    // deepest tile zoom of the current source
void mt_build_url(char *out, size_t n, const mt_req_t *r);

// RAM cache (callers of mt_tile_get hold g_mt_mx). *wait is false when the tile will never come (not stored, no download allowed).
const uint8_t *mt_tile_get(int z, int x, int y, bool *wait);
void mt_cache_insert(const mt_req_t *r, uint8_t *g);   // takes ownership of g
void mt_pending_remove(const mt_req_t *r);
void mt_absent_add(const mt_req_t *r);
void mt_stats_note_failure(int http, esp_err_t err);

// tile task hooks (run in the tile task)
void mt_handle_wipe(void);
bool mt_prefetch_active(void);
void mt_prefetch_step(uint8_t *netbuf);

// ---- maptiles_store.c: flash cache in the SPIFFS partition "storage" mounted at /tiles ----
esp_err_t mt_store_mount(void);
void mt_store_open(char sig);          // checks the markers against the source, formats the cache when needed
void mt_store_format(char sig);        // wipes all tiles (not the bg* pictures) and writes the markers for `sig`
char mt_store_sig(void);
bool mt_store_has(const mt_req_t *r);
uint8_t *mt_store_read(const mt_req_t *r);             // PSRAM buffer of MT_PACKED bytes or NULL
bool mt_store_write(const mt_req_t *r, const uint8_t *g);
bool mt_store_full(void);
void mt_store_diag(uint32_t *write_failures, int *gc_err, int *gc_wipe_ms);  // fragmentation diagnostics for the stats
uint32_t mt_store_free_bytes(void);
uint32_t mt_store_tile_count(void);
bool mt_store_anchor_get(mt_anchor_t *out);            // false = no anchor (cache empty or from an older version)
void mt_store_anchor_save(const mt_anchor_t *a);       // flash write: tile task only

// ---- maptiles_fetch.c: download, decode, the tile task ----
esp_err_t mt_fetch_start(void);
uint8_t *mt_fetch_tile(const mt_req_t *r, uint8_t *netbuf, bool allow_net, mt_fetch_res_t *res);
void mt_client_close(const char *why);

// ---- maptiles_render.c: projections and painters ----
// Appends the tiles that a radar view of radius_nm needs to list (no duplicates, at most max); returns the new count.
int mt_collect_tiles(double lat, double lon, int radius_px, int screen_px, int radius_nm, mt_req_t *list, int n, int max);
