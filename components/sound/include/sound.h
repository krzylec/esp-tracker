#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/** Initializes the speaker codec (ES8311 via the BSP) if that has not happened yet. Blocking: do not call it from the LVGL thread
 *  (the playback task does it on first use). Safe to call repeatedly; a failure is not retried for about 30 s. */
esp_err_t sound_init(void);
/** Non-blocking. False only while a recent codec init failure is waiting out its retry delay. */
bool sound_available(void);
/** "Womp womp": two descending tones (~1.2 s). Non-blocking; ignored while a sound is still playing. Volume from ui_cfg_t.volume. */
void sound_play_womp(void);
/** Short double beep (for alerts). Non-blocking; ignored while a sound is still playing. */
void sound_beep(void);
/** Diagnostics: sounds played completely and sounds that failed (codec init / open / write, no memory) since boot. */
void sound_get_stats(uint32_t *played, uint32_t *failed);

#ifdef __cplusplus
}
#endif
