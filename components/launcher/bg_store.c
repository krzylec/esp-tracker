// Picture files of the background slots, kept in the "storage" SPIFFS partition. The partition is mounted by maptiles (at /tiles)
// and shared with the map tile cache: pictures use at most BG_QUOTA_BYTES, are named bgN.png / bgN.gif (the tile cache never
// touches names starting with "bg") and a full partition just means "no more room" here and "cache full" there.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include "bg_internal.h"
#include "freertos/FreeRTOS.h"
#include "freertos/portmacro.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_spiffs.h"

static const char *TAG = "bg_store";

#define SPIFFS_SPARE (4 * 4096)  // SPIFFS needs free blocks to garbage collect while it writes

struct bg_upload {
    FILE *f;                      // NULL until the header has been checked
    int slot;
    size_t expect, got;
    size_t hlen;
    uint8_t hdr[BG_HDR_LEN];
    bg_kind_t kind;
    char path[32];
};

static volatile int s_upload_busy;  // one upload at a time (both web servers share the flash and the quota)

static const char *const EXT[] = {"", "png", "gif"};

static void make_path(int slot, bg_kind_t kind, char *p, size_t n) { snprintf(p, n, BG_MOUNT "/bg%d.%s", slot, EXT[kind]); }

bool bg_store_ready(void) { return esp_spiffs_mounted(BG_PARTITION); }

// SPIFFS has no directory index: every stat() walks the lookup pages in flash with the cache disabled, and a missing file is the
// slowest case. /api/status asks for all slots (2 stats each) on every poll of an open panel, which starved the idle task. The
// answer only changes when this file writes, so it is remembered per slot and dropped by every writer below.
typedef struct { bool valid; bg_kind_t kind; size_t bytes; } find_cache_t;
static find_cache_t s_find[BG_SLOTS];
static portMUX_TYPE s_find_mux = portMUX_INITIALIZER_UNLOCKED;

static void find_cache_drop(int slot)
{
    portENTER_CRITICAL(&s_find_mux);
    s_find[slot].valid = false;
    portEXIT_CRITICAL(&s_find_mux);
}

bg_kind_t bg_store_find(int slot, size_t *bytes)
{
    if (slot < 0 || slot >= BG_SLOTS || !bg_store_ready()) return BG_KIND_NONE;
    find_cache_t c;
    portENTER_CRITICAL(&s_find_mux);
    c = s_find[slot];
    portEXIT_CRITICAL(&s_find_mux);
    if (c.valid) {
        if (bytes && c.kind != BG_KIND_NONE) *bytes = c.bytes;
        return c.kind;
    }
    c.kind = BG_KIND_NONE;
    c.bytes = 0;
    for (bg_kind_t k = BG_KIND_PNG; k <= BG_KIND_GIF; k++) {
        char p[32];
        struct stat st;
        make_path(slot, k, p, sizeof(p));
        if (stat(p, &st) == 0) {
            c.kind = k;
            c.bytes = (size_t)st.st_size;
            break;
        }
    }
    // a file that is still being written has no final size: do not remember it (bg_store_upload_close drops the entry anyway)
    c.valid = !s_upload_busy;
    portENTER_CRITICAL(&s_find_mux);
    s_find[slot] = c;
    portEXIT_CRITICAL(&s_find_mux);
    if (bytes && c.kind != BG_KIND_NONE) *bytes = c.bytes;
    return c.kind;
}

void bg_store_remove(int slot)
{
    if (slot < 0 || slot >= BG_SLOTS || !bg_store_ready()) return;
    for (bg_kind_t k = BG_KIND_PNG; k <= BG_KIND_GIF; k++) {
        char p[32];
        make_path(slot, k, p, sizeof(p));
        remove(p);  // a missing file is the normal case
    }
    find_cache_drop(slot);
}

void bg_store_usage(bg_quota_t *q)
{
    memset(q, 0, sizeof(*q));
    q->quota = BG_QUOTA_BYTES;
    if (!bg_store_ready()) return;
    for (int i = 0; i < BG_SLOTS; i++) {
        size_t b = 0;
        if (bg_store_find(i, &b) != BG_KIND_NONE) q->used += (uint32_t)b;
    }
    uint32_t room = q->used < q->quota ? q->quota - q->used : 0;
    size_t total = 0, used = 0;
    if (esp_spiffs_info(BG_PARTITION, &total, &used) == ESP_OK) {
        const uint32_t part_free = total > used + SPIFFS_SPARE ? (uint32_t)(total - used - SPIFFS_SPARE) : 0;
        if (part_free < room) room = part_free;
    }
    q->free_bytes = room;
}

bool bg_store_peek(int slot, uint8_t hdr[BG_HDR_LEN])
{
    size_t bytes = 0;
    const bg_kind_t k = bg_store_find(slot, &bytes);
    if (k == BG_KIND_NONE || bytes < BG_HDR_LEN) return false;
    char p[32];
    make_path(slot, k, p, sizeof(p));
    FILE *f = fopen(p, "rb");
    if (!f) return false;
    const bool ok = fread(hdr, 1, BG_HDR_LEN, f) == BG_HDR_LEN;
    fclose(f);
    return ok;
}

esp_err_t bg_store_read(int slot, bg_kind_t *kind, uint8_t **data, size_t *len, char err[BG_ERR_LEN])
{
    size_t bytes = 0;
    const bg_kind_t k = bg_store_find(slot, &bytes);
    if (k == BG_KIND_NONE) {
        snprintf(err, BG_ERR_LEN, "no picture stored");
        return ESP_ERR_NOT_FOUND;
    }
    if (bytes < BG_HDR_LEN || bytes > BG_FILE_MAX) {
        snprintf(err, BG_ERR_LEN, "stored file has a bad size (%u bytes)", (unsigned)bytes);
        return ESP_ERR_INVALID_SIZE;
    }
    char p[32];
    make_path(slot, k, p, sizeof(p));
    FILE *f = fopen(p, "rb");
    uint8_t *buf = f ? heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM) : NULL;
    if (!buf || fread(buf, 1, bytes, f) != bytes) {
        snprintf(err, BG_ERR_LEN, buf ? "flash read failed" : f ? "out of memory for the file" : "cannot open the stored file");
        heap_caps_free(buf);
        if (f) fclose(f);
        return buf ? ESP_FAIL : ESP_ERR_NO_MEM;
    }
    fclose(f);
    *kind = k;
    *data = buf;
    *len = bytes;
    return ESP_OK;
}

// ---------- upload ----------
bg_upload_t *bg_upload_begin(int slot, size_t content_len, char err[BG_ERR_LEN])
{
    if (slot < 0 || slot >= BG_SLOTS) {
        snprintf(err, BG_ERR_LEN, "bad slot");
        return NULL;
    }
    if (!bg_store_ready()) {
        snprintf(err, BG_ERR_LEN, "flash storage is not available");
        return NULL;
    }
    if (content_len < BG_HDR_LEN || content_len > BG_FILE_MAX) {
        snprintf(err, BG_ERR_LEN, "file is %u bytes, the limit is %u KB", (unsigned)content_len, (unsigned)(BG_FILE_MAX / 1024));
        return NULL;
    }
    // quota: the slot's old picture is replaced, so it does not count
    size_t old = 0;
    bg_store_find(slot, &old);
    bg_quota_t q;
    bg_store_usage(&q);
    if (content_len > q.free_bytes + old) {
        snprintf(err, BG_ERR_LEN, "no room: %u KB free of the %u KB for pictures", (unsigned)((q.free_bytes + old) / 1024),
                 (unsigned)(BG_QUOTA_BYTES / 1024));
        return NULL;
    }
    if (__sync_lock_test_and_set(&s_upload_busy, 1)) {
        snprintf(err, BG_ERR_LEN, "another upload is running");
        return NULL;
    }
    bg_upload_t *u = heap_caps_calloc(1, sizeof(*u), MALLOC_CAP_SPIRAM);
    if (!u) {
        __sync_lock_release(&s_upload_busy);
        snprintf(err, BG_ERR_LEN, "out of memory");
        return NULL;
    }
    u->slot = slot;
    u->expect = content_len;
    return u;
}

static void upload_free(bg_upload_t *u)
{
    if (u->f) fclose(u->f);
    heap_caps_free(u);
    __sync_lock_release(&s_upload_busy);
}

void bg_upload_abort(bg_upload_t *u)
{
    if (!u) return;
    if (u->f) {
        fclose(u->f);
        u->f = NULL;
        remove(u->path);
    }
    find_cache_drop(u->slot);
    upload_free(u);
}

// First BG_HDR_LEN bytes are in: check them, drop the old picture and open the new file.
static bool upload_open(bg_upload_t *u, char err[BG_ERR_LEN])
{
    uint16_t w = 0, h = 0;
    if (u->hdr[0] == 0x89) {
        u->kind = BG_KIND_PNG;
        if (!bg_png_check_header(u->hdr, &w, &h, err)) return false;
    } else if (u->hdr[0] == 'G') {
        u->kind = BG_KIND_GIF;
        if (!bg_gif_check_header(u->hdr, &w, &h, err)) return false;
    } else {
        snprintf(err, BG_ERR_LEN, "not a PNG or GIF file");
        return false;
    }
    bg_store_remove(u->slot);
    make_path(u->slot, u->kind, u->path, sizeof(u->path));
    u->f = fopen(u->path, "wb");
    find_cache_drop(u->slot);  // the new file exists from here on (size still growing)
    if (!u->f || fwrite(u->hdr, 1, BG_HDR_LEN, u->f) != BG_HDR_LEN) {
        snprintf(err, BG_ERR_LEN, "cannot write to flash");
        return false;
    }
    return true;
}

bool bg_upload_write(bg_upload_t *u, const void *data, size_t n, char err[BG_ERR_LEN])
{
    const uint8_t *d = data;
    if (u->got + n > u->expect) {
        snprintf(err, BG_ERR_LEN, "more data than announced");
        return false;
    }
    if (!u->f) {
        const size_t take = n < BG_HDR_LEN - u->hlen ? n : BG_HDR_LEN - u->hlen;
        memcpy(u->hdr + u->hlen, d, take);
        u->hlen += take;
        u->got += take;
        d += take;
        n -= take;
        if (u->hlen < BG_HDR_LEN) return true;
        if (!upload_open(u, err)) return false;
    }
    if (n && fwrite(d, 1, n, u->f) != n) {
        snprintf(err, BG_ERR_LEN, "flash write failed (storage full?)");
        return false;
    }
    u->got += n;
    return true;
}

bool bg_store_upload_close(bg_upload_t *u, int *slot, bg_kind_t *kind, char err[BG_ERR_LEN])
{
    if (u->got != u->expect || !u->f) {
        snprintf(err, BG_ERR_LEN, "upload incomplete (%u of %u bytes)", (unsigned)u->got, (unsigned)u->expect);
        return false;
    }
    const int rc = fclose(u->f);
    u->f = NULL;
    find_cache_drop(u->slot);  // the file now has its final size
    if (rc != 0) {
        snprintf(err, BG_ERR_LEN, "flash write failed on close");
        remove(u->path);
        return false;
    }
    *slot = u->slot;
    *kind = u->kind;
    ESP_LOGI(TAG, "slot %d: stored %s, %u bytes", u->slot, EXT[u->kind], (unsigned)u->expect);
    return true;
}

void bg_store_upload_free(bg_upload_t *u) { upload_free(u); }
