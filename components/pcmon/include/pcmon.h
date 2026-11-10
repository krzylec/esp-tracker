#pragma once
// PC monitor: reads one status line per second that a small agent on the PC (tools/pc_agent.py) writes to the board's
// USB Serial/JTAG port. Line format (newline terminated, everything else on the port is ignored):
//   PC {"cpu":12,"ram":43,"ramgb":13.7,"ramtot":31.9,"gpu":5,"gtemp":48,"vram":22,"ctemp":55,"disk":61,"up":120.5,"dn":3400,"host":"PC-NAME"}
// cpu/ram/gpu/vram/disk are percent, gtemp/ctemp degrees C, up/dn KB/s; a missing field or -1 means "unknown".
#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define PCMON_HIST 60

typedef struct {
    bool connected;      // a sample younger than 3 s
    bool ever;           // at least one sample since boot
    int cpu, ram;        // percent, -1 unknown
    float ram_used_gb, ram_total_gb;  // -1 unknown
    int gpu, gpu_temp, vram, cpu_temp, disk;  // -1 unknown
    float net_up_kbs, net_dn_kbs;     // -1 unknown
    char host[24];
    uint32_t age_ms;     // time since the last sample (UINT32_MAX if none)
    uint8_t cpu_hist[PCMON_HIST];  // oldest first, percent (0 where unknown)
    uint8_t ram_hist[PCMON_HIST];
} pcmon_data_t;

/** Installs the USB Serial/JTAG driver (small buffers) and starts the reader task (PSRAM stack, no flash writes). Idempotent. */
esp_err_t pcmon_start(void);
/** Copy of the latest data (thread-safe). */
void pcmon_get(pcmon_data_t *out);
/** True once a sample was received since boot (the PC tile uses it to appear in the menu). */
bool pcmon_seen(void);

#ifdef __cplusplus
}
#endif
