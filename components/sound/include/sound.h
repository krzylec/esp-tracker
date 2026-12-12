#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/** Non-blocking. False only while a recent codec init failure is waiting out its retry delay. */
bool sound_available(void);
/** Short double beep (for alerts). Non-blocking; ignored while a sound is still playing. */
void sound_beep(void);
typedef enum { SOUND_BEEP, SOUND_LOW, SOUND_MID, SOUND_HIGH, SOUND_SWEEP, SOUND_TEST, SOUND_COUNT } sound_id_t;
/** Plays one of the sounds (panel sound test buttons). False if another sound is playing, the id is invalid or the task did not start. */
bool sound_play(sound_id_t id);
/** Sound test (~2.7 s): two beeps, low/mid/high tones, a rising sweep. False if a sound is already playing or the task did not start. */
bool sound_play_test(void);
/** True while a sound is playing or starting. */
bool sound_is_playing(void);
/** Static string with the reason of the last failed sound (codec init / open / write, no memory); NULL after a success. */
const char *sound_last_error(void);
/** Diagnostics: sounds played completely and sounds that failed (codec init / open / write, no memory) since boot. */
void sound_get_stats(uint32_t *played, uint32_t *failed);

#ifdef __cplusplus
}
#endif
