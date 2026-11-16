#pragma once
#include <stdbool.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/** Initializes the speaker codec (ES8311 via the BSP) on first use. Safe to call repeatedly. */
esp_err_t sound_init(void);
/** True when the speaker codec initialized successfully (calls sound_init() once). */
bool sound_available(void);
/** "Womp womp": two descending tones (~1.2 s). Non-blocking; ignored while a sound is still playing. Volume from ui_cfg_t.volume. */
void sound_play_womp(void);
/** Short double beep (for alerts). Non-blocking; ignored while a sound is still playing. */
void sound_beep(void);
/** Two tiny soft boops (pet eating, ~0.25 s). Non-blocking; ignored while a sound is still playing. */
void sound_play_eat(void);
/** Soft rising three-note chime (pet happy, ~0.8 s). Non-blocking; ignored while a sound is still playing. */
void sound_play_happy(void);

#ifdef __cplusplus
}
#endif
