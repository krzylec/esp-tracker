// Speaker output: synthesized tones played through the BSP codec (ES8311, 22050 Hz, mono, 16 bit; the BSP enables the amplifier).
// PCM is generated into PSRAM inside the playback task, and the codec is initialized there too, so no caller (LVGL thread, alarm,
// notifications) ever blocks on audio hardware.
#include <math.h>
#include <stdatomic.h>
#include <stdint.h>
#include <string.h>
#include "sound.h"
#include "settings.h"
#include "bsp/esp-bsp.h"
#include "esp_codec_dev.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "sound";
#define RATE 22050
#define INIT_RETRY_US (30 * 1000000LL)  // a failed init is not cached forever, nor retried on every beep
#define PLAY_TASK_STACK 6144            // internal RAM: the first run also initializes the codec (I2C / I2S setup)
#define STACK_FREE_WARN_BYTES 1024

typedef enum { SND_WOMP, SND_BEEP } snd_kind_t;

static esp_codec_dev_handle_t s_dev;         // written once by the play task, read only by it afterwards
static atomic_bool s_initing;                // test-and-set: one codec initialization at a time
static atomic_llong s_fail_until_us;         // no new init attempt before this time (0 = none)
static atomic_bool s_playing;                // test-and-set: one sound at a time, so esp_codec_dev_open is never doubled
static atomic_uint s_played, s_failed;       // diagnostics
static atomic_bool s_stack_logged;

// Initializes the codec on first use. Blocking (I2C/I2S setup): never call it from the LVGL thread; the play task does.
static esp_err_t ensure_dev(void)
{
    if (s_dev) return ESP_OK;
    if (esp_timer_get_time() < atomic_load(&s_fail_until_us)) return ESP_FAIL;
    if (atomic_exchange(&s_initing, true)) return ESP_ERR_INVALID_STATE;  // another task is already initializing
    if (!s_dev) s_dev = bsp_audio_codec_speaker_init();
    atomic_store(&s_initing, false);
    if (!s_dev) {
        atomic_store(&s_fail_until_us, esp_timer_get_time() + INIT_RETRY_US);
        ESP_LOGW(TAG, "speaker codec init failed (bsp_audio_codec_speaker_init returned NULL), retry in %d s", (int)(INIT_RETRY_US / 1000000));
        return ESP_FAIL;
    }
    ESP_LOGI(TAG, "speaker codec ready");
    return ESP_OK;
}

esp_err_t sound_init(void) { return ensure_dev(); }

// Non-blocking: "no init failure is pending", so a caller may try. The real answer is only known after the first sound has played.
bool sound_available(void) { return s_dev || esp_timer_get_time() >= atomic_load(&s_fail_until_us); }

void sound_get_stats(uint32_t *played, uint32_t *failed)
{
    if (played) *played = atomic_load(&s_played);
    if (failed) *failed = atomic_load(&s_failed);
}

// Adds a tone gliding from f0 to f1 Hz over n samples (vibrato, soft attack, exponential decay) at sample offset `at`.
static void tone(int16_t *pcm, int at, int n, float f0, float f1, float amp, float vib)
{
    float ph = 0;
    for (int i = 0; i < n; i++) {
        float t = (float)i / n;
        float f = f0 + (f1 - f0) * t;
        f *= 1.0f + vib * sinf(2 * (float)M_PI * 6.0f * i / RATE);
        ph += 2 * (float)M_PI * f / RATE;
        float env = fminf(1.0f, i / (0.015f * RATE)) * expf(-2.2f * t);
        float s = sinf(ph) + 0.35f * sinf(2 * ph) + 0.15f * sinf(3 * ph);  // a bit of brass
        int v = pcm[at + i] + (int)(s * env * amp * 32767.0f / 1.5f);
        pcm[at + i] = (int16_t)(v > 32767 ? 32767 : v < -32768 ? -32768 : v);
    }
}

static void play_task(void *arg)
{
    snd_kind_t kind = (snd_kind_t)(intptr_t)arg;
    ui_cfg_t u;
    uicfg_get(&u);
    bool ok = false;
    int total = kind == SND_WOMP ? RATE * 12 / 10 : RATE * 35 / 100;
    int16_t *pcm = heap_caps_calloc(total, sizeof(int16_t), MALLOC_CAP_SPIRAM);
    if (!pcm) {
        ESP_LOGW(TAG, "no PSRAM for the sound buffer (%d bytes)", total * 2);
    } else if (ensure_dev() == ESP_OK) {
        if (kind == SND_WOMP) {
            tone(pcm, 0, RATE * 40 / 100, 311, 277, 0.8f, 0.015f);               // first womp
            tone(pcm, RATE * 48 / 100, RATE * 72 / 100, 233, 196, 0.8f, 0.02f);  // second, lower and longer
        } else {
            tone(pcm, 0, RATE * 12 / 100, 1500, 1500, 0.6f, 0);
            tone(pcm, RATE * 20 / 100, RATE * 12 / 100, 1500, 1500, 0.6f, 0);
        }
        esp_codec_dev_sample_info_t fs = {.bits_per_sample = 16, .channel = 1, .sample_rate = RATE};
        int r = esp_codec_dev_open(s_dev, &fs);
        if (r == ESP_CODEC_DEV_OK) {
            ok = true;
            esp_codec_dev_set_out_vol(s_dev, (float)u.volume);
            const int chunk = 2048;  // bytes
            const uint8_t *p = (const uint8_t *)pcm;
            int left = total * 2;
            while (left > 0) {
                int n = left < chunk ? left : chunk;
                r = esp_codec_dev_write(s_dev, (void *)p, n);
                if (r != ESP_CODEC_DEV_OK) {
                    ok = false;
                    ESP_LOGW(TAG, "codec write failed (%d)", r);
                    break;
                }
                p += n;
                left -= n;
            }
            vTaskDelay(pdMS_TO_TICKS(60));  // let the DMA drain before closing (avoids a clipped tail)
            esp_codec_dev_close(s_dev);
        } else {
            ESP_LOGW(TAG, "codec open failed (%d)", r);
        }
    }
    heap_caps_free(pcm);
    atomic_fetch_add(ok ? &s_played : &s_failed, 1);
    if (!atomic_exchange(&s_stack_logged, true)) {  // once: shows whether the codec init fits the stack
        const uint32_t free_b = uxTaskGetStackHighWaterMark(NULL);
        if (free_b < STACK_FREE_WARN_BYTES) ESP_LOGW(TAG, "sound task stack nearly used up: %u of %d bytes never used", (unsigned)free_b, PLAY_TASK_STACK);
        else ESP_LOGI(TAG, "sound task stack: %u of %d bytes never used", (unsigned)free_b, PLAY_TASK_STACK);
    }
    atomic_store(&s_playing, false);
    vTaskDelete(NULL);
}

static void start(snd_kind_t kind)
{
    if (atomic_exchange(&s_playing, true)) return;  // a sound is playing (or starting)
    // internal-RAM stack (xTaskCreate): the task only synthesizes and writes I2S, no flash access
    if (xTaskCreate(play_task, "sound", PLAY_TASK_STACK, (void *)(intptr_t)kind, 3, NULL) != pdPASS) {
        atomic_store(&s_playing, false);
        atomic_fetch_add(&s_failed, 1);
        ESP_LOGW(TAG, "no memory for the sound task");
    }
}

void sound_play_womp(void) { start(SND_WOMP); }
void sound_beep(void) { start(SND_BEEP); }
