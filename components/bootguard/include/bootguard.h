#pragma once
#include <stdint.h>
#include <stdbool.h>

#define BOOTGUARD_BT_MAX 16

typedef struct {
    uint32_t total;                   // hangs detected since power-up (RTC memory survives the restart it causes, not a power loss)
    uint32_t streak;                  // restarts in a row that did not reach the UI
    uint32_t last_hang_uptime_ms;     // when the last hang was declared (always the guard timeout)
    uint8_t lvgl_state;               // eTaskState of the "lvgl" task at that moment (1 = ready, 2 = blocked, 3 = suspended)
    uint8_t bt_count;
    uint32_t bt[BOOTGUARD_BT_MAX];    // code addresses found on the LVGL task stack (symbolise with addr2line)
    uint8_t main_state;               // the same for the "main" task, which runs app_main (launcher_start waits for the display lock there)
    uint8_t main_bt_count;
    uint32_t main_bt[BOOTGUARD_BT_MAX];
} bootguard_info_t;

/** First thing in app_main: starts the watchdog task. If bootguard_startup_done() is not called in time it logs where the LVGL and main tasks are
 *  blocked, keeps that in RTC memory and restarts the chip (a white screen that never recovers). */
void bootguard_start(void);
/** The UI is running (diagnostic stage only: the guard stays armed). */
void bootguard_ui_up(void);
/** app_main finished starting the services the device cannot do without: stop watching and clear the restart streak. */
void bootguard_startup_done(void);
bool bootguard_startup_is_done(void);
void bootguard_get_info(bootguard_info_t *out);
