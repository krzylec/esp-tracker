// Boot hang guard: the display start has been seen to hang (white screen, no Wi-Fi, nothing on serial) after a reset. 0.41.0 found one
// cause (a brightness command racing the first LVGL flush, see third_party/README.md); the guard stays to recover (restart) from
// any other and to record where the LVGL and main tasks were blocked.
#include "bootguard.h"
#include <stdio.h>
#include <string.h>
#include "esp_attr.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_private/freertos_debug.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "bootguard";

#define GUARD_TIMEOUT_MS 30000   // a normal boot reaches the UI in about 3 s and finishes starting services within about 10 s
#define GUARD_MAX_STREAK 5       // then stop restarting: a persistent fault would only loop (the log stays readable)
#define GUARD_MAGIC 0xB007600Eu  // change it whenever bootguard_info_t changes: an OTA restart keeps RTC memory of the old layout
#define GUARD_STACK 3072         // internal RAM: the task has to run while the system is in a bad state
#define GUARD_PRIO 5
#define STACK_SCAN_MAX_WORDS 1024
#define CODE_LO 0x42000000u      // flash-mapped code (masked: Xtensa return addresses carry the window size in the top bits)
#define CODE_HI 0x44000000u

static RTC_NOINIT_ATTR struct { uint32_t magic; bootguard_info_t info; } s_rtc;
static volatile bool s_ui_up, s_startup_done;

static void scan_stack(const char *name, uint8_t *state, uint8_t *count, uint32_t *out)
{
    TaskHandle_t t = xTaskGetHandle(name);
    if (!t) { ESP_LOGW(TAG, "task '%s' does not exist", name); return; }
    TaskSnapshot_t snap;
    if (vTaskGetSnapshot(t, &snap) != pdTRUE || snap.pxTopOfStack >= snap.pxEndOfStack) return;
    // a blocked task is not running, so reading its saved stack without locks is safe enough for a diagnostic
    uint32_t words = (uint32_t)(snap.pxEndOfStack - snap.pxTopOfStack);
    if (words > STACK_SCAN_MAX_WORDS) words = STACK_SCAN_MAX_WORDS;
    char line[16 * 11 + 1];
    size_t n = 0;
    uint8_t hits = 0;
    for (uint32_t i = 0; i < words && hits < BOOTGUARD_BT_MAX; i++) {
        const uint32_t v = (((const uint32_t *)snap.pxTopOfStack)[i] & 0x3fffffffu) | 0x40000000u;
        if (v < CODE_LO || v >= CODE_HI) continue;
        if (out && *count < BOOTGUARD_BT_MAX) out[(*count)++] = v;
        n += (size_t)snprintf(line + n, sizeof(line) - n, "0x%08x ", (unsigned)v);
        hits++;
    }
    ESP_LOGE(TAG, "task '%s' state %d, code addresses on its stack: %s", name, (int)eTaskGetState(t), n ? line : "(none)");
    if (state) *state = (uint8_t)eTaskGetState(t);
}

static void guard_task(void *arg)
{
    vTaskDelay(pdMS_TO_TICKS(GUARD_TIMEOUT_MS));
    if (!s_startup_done) {
        s_rtc.info.total++;
        s_rtc.info.streak++;
        s_rtc.info.last_hang_uptime_ms = GUARD_TIMEOUT_MS;
        s_rtc.info.bt_count = 0;
        s_rtc.info.main_bt_count = 0;
        ESP_LOGE(TAG, "boot hang: start-up is not complete after %d ms (UI up: %d) (hang %u since power-up, %u in a row)", GUARD_TIMEOUT_MS,
                 (int)s_ui_up, (unsigned)s_rtc.info.total, (unsigned)s_rtc.info.streak);
        scan_stack("lvgl", &s_rtc.info.lvgl_state, &s_rtc.info.bt_count, s_rtc.info.bt);
        scan_stack("main", &s_rtc.info.main_state, &s_rtc.info.main_bt_count, s_rtc.info.main_bt);
        scan_stack("touch", NULL, NULL, NULL);
        if (s_rtc.info.streak <= GUARD_MAX_STREAK) {
            ESP_LOGE(TAG, "restarting");
            esp_restart();
        }
        ESP_LOGE(TAG, "giving up after %d restarts", GUARD_MAX_STREAK);
    }
    vTaskDelete(NULL);
}

void bootguard_start(void)
{
    // RTC memory is random after a power loss: only trust it after a software restart with the magic present
    if (s_rtc.magic != GUARD_MAGIC || esp_reset_reason() != ESP_RST_SW) {
        memset(&s_rtc, 0, sizeof(s_rtc));
        s_rtc.magic = GUARD_MAGIC;
    }
    if (xTaskCreate(guard_task, "bootguard", GUARD_STACK, NULL, GUARD_PRIO, NULL) != pdPASS)
        ESP_LOGE(TAG, "guard task not started: a boot hang will not be detected");
}

void bootguard_ui_up(void)
{
    s_ui_up = true;
}

void bootguard_startup_done(void)
{
    s_startup_done = true;
    s_rtc.info.streak = 0;
}

bool bootguard_startup_is_done(void) { return s_startup_done; }

void bootguard_get_info(bootguard_info_t *out) { *out = s_rtc.info; }
