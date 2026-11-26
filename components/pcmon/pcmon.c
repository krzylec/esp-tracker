// Reader for the PC agent's status lines on the USB Serial/JTAG port.
//
// Console choice: the project console is UART0 with USB Serial/JTAG as the SECONDARY console (output only, polled VFS).
// Installing the usb_serial_jtag driver (rx 512 / tx 256 bytes) and reading with usb_serial_jtag_read_bytes() therefore does
// not touch stdin and does not change how logs are written; the driver's ISR only drains its own TX ring (which we never
// use) and fills the RX ring. We deliberately do NOT call usb_serial_jtag_vfs_use_driver() so the log path stays as it was.
// Parsing is done by hand (no cJSON): one status line per second must not churn the scarce internal heap.
#include "pcmon.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "driver/usb_serial_jtag.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

static const char *TAG = "pcmon";
#define PC_LINE_MAX 256
#define CONNECTED_MS 3000

static SemaphoreHandle_t s_mx;
static pcmon_data_t s_d;
static uint8_t s_cpu_ring[PCMON_HIST], s_ram_ring[PCMON_HIST];
static int s_head;  // index of the next slot to write
static int64_t s_last_us = -1;
static bool s_started;

// value of "key": in a flat JSON object, NAN when missing
static double jnum(const char *s, const char *key)
{
    char pat[16];
    snprintf(pat, sizeof(pat), "\"%s\":", key);
    const char *p = strstr(s, pat);
    if (!p) return NAN;
    p += strlen(pat);
    char *end;
    double v = strtod(p, &end);
    return end == p ? NAN : v;
}

#define MAX_VALUE 1e9   // above this a line is corrupt, not a measurement (also keeps the double -> float cast finite)

// "inf", "nan" or a huge number would reach the UI as a bogus reading: report it as unknown and say so once.
static bool s_warned_bad;
static bool usable(double v)
{
    if (isfinite(v) && v >= 0 && v <= MAX_VALUE) return true;
    if (!isnan(v) && !s_warned_bad) {   // NAN alone is the normal "field missing" case
        s_warned_bad = true;
        ESP_LOGW(TAG, "ignored an out-of-range value in a status line (further ones are not logged)");
    }
    return false;
}

static int ipct(double v) { return !usable(v) ? -1 : v > 100 ? 100 : (int)(v + 0.5); }
static int iint(double v) { return !usable(v) ? -1 : v > 999 ? 999 : (int)(v + 0.5); }
static float fval(double v) { return usable(v) ? (float)v : -1.0f; }

static void parse_line(const char *line)
{
    if (strncmp(line, "PC ", 3)) return;  // not ours: logs, echoes...
    const char *j = line + 3;
    while (*j == ' ') j++;
    if (*j != '{') return;
    pcmon_data_t n = {0};
    n.cpu = ipct(jnum(j, "cpu"));
    n.ram = ipct(jnum(j, "ram"));
    n.ram_used_gb = fval(jnum(j, "ramgb"));
    n.ram_total_gb = fval(jnum(j, "ramtot"));
    n.gpu = ipct(jnum(j, "gpu"));
    n.gpu_temp = iint(jnum(j, "gtemp"));
    n.vram = ipct(jnum(j, "vram"));
    n.cpu_temp = iint(jnum(j, "ctemp"));
    n.disk = ipct(jnum(j, "disk"));
    n.net_up_kbs = fval(jnum(j, "up"));
    n.net_dn_kbs = fval(jnum(j, "dn"));
    const char *h = strstr(j, "\"host\":\"");
    if (h) {
        h += 8;
        size_t k = 0;
        while (*h && *h != '"' && k < sizeof(n.host) - 1) {
            unsigned char c = (unsigned char)*h++;
            n.host[k++] = (c >= 32 && c < 127) ? (char)c : '?';  // the UI fonts are ASCII only
        }
        n.host[k] = 0;
    }
    xSemaphoreTake(s_mx, portMAX_DELAY);
    s_d.cpu = n.cpu; s_d.ram = n.ram;
    s_d.ram_used_gb = n.ram_used_gb; s_d.ram_total_gb = n.ram_total_gb;
    s_d.gpu = n.gpu; s_d.gpu_temp = n.gpu_temp; s_d.vram = n.vram; s_d.cpu_temp = n.cpu_temp; s_d.disk = n.disk;
    s_d.net_up_kbs = n.net_up_kbs; s_d.net_dn_kbs = n.net_dn_kbs;
    strlcpy(s_d.host, n.host, sizeof(s_d.host));
    s_d.ever = true;
    s_cpu_ring[s_head] = n.cpu < 0 ? 0 : (uint8_t)n.cpu;
    s_ram_ring[s_head] = n.ram < 0 ? 0 : (uint8_t)n.ram;
    s_head = (s_head + 1) % PCMON_HIST;
    s_last_us = esp_timer_get_time();
    xSemaphoreGive(s_mx);
}

static void reader_task(void *arg)
{
    char line[PC_LINE_MAX + 1];
    size_t len = 0;
    bool overflow = false;
    uint8_t buf[64];
    for (;;) {
        int n = usb_serial_jtag_read_bytes(buf, sizeof(buf), pdMS_TO_TICKS(250));
        for (int i = 0; i < n; i++) {
            char c = (char)buf[i];
            if (c == '\n' || c == '\r') {
                if (len > 0 && !overflow) { line[len] = 0; parse_line(line); }
                len = 0;
                overflow = false;
            } else if (len < PC_LINE_MAX) {
                line[len++] = c;
            } else {
                overflow = true;  // longer than 256 bytes: drop the whole line
            }
        }
    }
}

esp_err_t pcmon_start(void)
{
    if (s_started) return ESP_OK;
    if (!s_mx) s_mx = xSemaphoreCreateMutex();   // kept after a failed start: a retry must not create (and leak) another
    if (!s_mx) return ESP_ERR_NO_MEM;
    memset(&s_d, 0, sizeof(s_d));
    s_d.cpu = s_d.ram = s_d.gpu = s_d.gpu_temp = s_d.vram = s_d.cpu_temp = s_d.disk = -1;
    if (!usb_serial_jtag_is_driver_installed()) {
        usb_serial_jtag_driver_config_t cfg = {.tx_buffer_size = 256, .rx_buffer_size = 512};
        esp_err_t err = usb_serial_jtag_driver_install(&cfg);
        if (err != ESP_OK) { ESP_LOGW(TAG, "usb_serial_jtag driver: %s", esp_err_to_name(err)); return err; }
    }
    // no flash writes in this task, so the stack can live in PSRAM (internal RAM is scarce)
    if (xTaskCreatePinnedToCoreWithCaps(reader_task, "pcmon", 4096, NULL, 2, NULL, 0, MALLOC_CAP_SPIRAM) != pdPASS) {
        ESP_LOGW(TAG, "task creation failed");
        return ESP_ERR_NO_MEM;
    }
    s_started = true;
    ESP_LOGI(TAG, "listening for PC status lines on USB Serial/JTAG");
    return ESP_OK;
}

void pcmon_get(pcmon_data_t *out)
{
    if (!s_mx) {
        memset(out, 0, sizeof(*out));
        out->cpu = out->ram = out->gpu = out->gpu_temp = out->vram = out->cpu_temp = out->disk = -1;
        out->age_ms = UINT32_MAX;
        return;
    }
    xSemaphoreTake(s_mx, portMAX_DELAY);
    *out = s_d;
    for (int i = 0; i < PCMON_HIST; i++) {  // oldest first
        int idx = (s_head + i) % PCMON_HIST;
        out->cpu_hist[i] = s_cpu_ring[idx];
        out->ram_hist[i] = s_ram_ring[idx];
    }
    int64_t last = s_last_us;
    xSemaphoreGive(s_mx);
    out->age_ms = last < 0 ? UINT32_MAX : (uint32_t)((esp_timer_get_time() - last) / 1000);
    out->connected = last >= 0 && out->age_ms < CONNECTED_MS;
}

bool pcmon_seen(void)
{
    pcmon_data_t d;
    pcmon_get(&d);
    return d.ever;
}
