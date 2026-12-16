#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"
#include "esp_codec_dev.h"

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

/** Lets a long-running player (the radio) own the speaker codec. Blocking on the first call (codec init): never from the LVGL thread.
 *  NULL while a sound is playing, another owner holds it, or the codec failed to init. While owned, sound_play / sound_beep do not
 *  play at once: they ask the owner to stop through the preempt callback and play as soon as it calls sound_codec_release(). */
esp_codec_dev_handle_t sound_codec_claim(void);
/** Gives the codec back after esp_codec_dev_close(). Starts the sound that was requested while the owner held it, if any. */
void sound_codec_release(void);
/** The owner's request to stop (alarm, toast). Called from any task; it must only signal, never block. */
void sound_set_preempt(void (*stop_request)(void));
/** True while an owner (the radio) holds the codec. */
bool sound_codec_claimed(void);

#ifdef __cplusplus
}
#endif
