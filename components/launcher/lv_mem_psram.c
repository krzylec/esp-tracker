// LVGL allocator in PSRAM (CONFIG_LV_USE_CUSTOM_MALLOC). The builtin allocator kept a 64 KB pool in internal DRAM (.bss),
// and internal RAM is the bottleneck of this firmware (Wi-Fi, TLS, the web server and the display DMA all need it).
// All LVGL objects, styles and canvases now come from PSRAM; the display draw buffers are allocated by the esp_lvgl_adapter
// with heap_caps (internal, DMA capable) and do not go through lv_malloc.
#include <string.h>
#include "lvgl.h"
#include "esp_heap_caps.h"

#define CAPS (MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)

static size_t s_max_used;

void lv_mem_init(void) {}
void lv_mem_deinit(void) {}

lv_mem_pool_t lv_mem_add_pool(void *mem, size_t bytes)
{
    (void)mem;
    (void)bytes;
    return NULL;  // not supported: the PSRAM heap grows by itself
}

void lv_mem_remove_pool(lv_mem_pool_t pool) { (void)pool; }

void *lv_malloc_core(size_t size)
{
    return heap_caps_aligned_alloc(8, size, CAPS);  // LVGL expects LV_MEM_ALIGN (8) alignment
}

void *lv_realloc_core(void *p, size_t new_size)
{
    return heap_caps_realloc(p, new_size, CAPS);  // heap_caps allocations are at least 4-byte aligned; 8 in practice for PSRAM
}

void lv_free_core(void *p)
{
    heap_caps_free(p);
}

void lv_mem_monitor_core(lv_mem_monitor_t *mon)
{
    multi_heap_info_t info;
    heap_caps_get_info(&info, CAPS);
    memset(mon, 0, sizeof(*mon));
    mon->total_size = info.total_free_bytes + info.total_allocated_bytes;
    mon->free_cnt = info.free_blocks;
    mon->free_size = info.total_free_bytes;
    mon->free_biggest_size = info.largest_free_block;
    mon->used_cnt = info.allocated_blocks;
    size_t used = info.total_allocated_bytes;
    if (used > s_max_used) s_max_used = used;
    mon->max_used = s_max_used;
    mon->used_pct = mon->total_size ? (uint8_t)(100 * used / mon->total_size) : 0;
    mon->frag_pct = info.total_free_bytes ? (uint8_t)(100 - 100 * info.largest_free_block / info.total_free_bytes) : 0;
}

lv_result_t lv_mem_test_core(void)
{
    return heap_caps_check_integrity(CAPS, false) ? LV_RESULT_OK : LV_RESULT_INVALID;
}
