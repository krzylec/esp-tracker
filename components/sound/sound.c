// Speaker output: synthesized tones played through the BSP codec (ES8311, 22050 Hz, mono, 16 bit; the BSP enables the amplifier).
// PCM is generated into PSRAM inside the playback task, so the caller (LVGL thread) never blocks.
#include <math.h>
#include <stdint.h>
#include <string.h>
#include "sound.h"
#include "settings.h"
#include "bsp/esp-bsp.h"
#include "esp_codec_dev.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "sound";
#define RATE 22050

typedef enum { SND_WOMP, SND_BEEP, SND_EAT, SND_HAPPY } snd_kind_t;

static esp_codec_dev_handle_t s_dev;
static bool s_tried;
static volatile bool s_playing;

esp_err_t sound_init(void)
{
    if (s_dev) return ESP_OK;
    if (s_tried) return ESP_FAIL;
    s_tried = true;
    s_dev = bsp_audio_codec_speaker_init();
    if (!s_dev) {
        ESP_LOGW(TAG, "speaker codec not available");
        return ESP_FAIL;
    }
    return ESP_OK;
}

bool sound_available(void) { return sound_init() == ESP_OK; }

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
    int total = kind == SND_WOMP ? RATE * 12 / 10 : kind == SND_HAPPY ? RATE * 8 / 10 : RATE * 35 / 100;
    int16_t *pcm = heap_caps_calloc(total, sizeof(int16_t), MALLOC_CAP_SPIRAM);
    if (pcm && s_dev) {
        if (kind == SND_WOMP) {
            tone(pcm, 0, RATE * 40 / 100, 311, 277, 0.8f, 0.015f);               // first womp
            tone(pcm, RATE * 48 / 100, RATE * 72 / 100, 233, 196, 0.8f, 0.02f);  // second, lower and longer
        } else if (kind == SND_HAPPY) {  // C5-E5-G5, a soft rising chime
            tone(pcm, 0, RATE * 25 / 100, 523, 523, 0.35f, 0);
            tone(pcm, RATE * 15 / 100, RATE * 25 / 100, 659, 659, 0.35f, 0);
            tone(pcm, RATE * 30 / 100, RATE * 50 / 100, 784, 784, 0.35f, 0);
        } else if (kind == SND_EAT) {  // two tiny low boops
            tone(pcm, 0, RATE * 10 / 100, 330, 300, 0.4f, 0);
            tone(pcm, RATE * 14 / 100, RATE * 10 / 100, 330, 300, 0.4f, 0);
        } else {
            tone(pcm, 0, RATE * 12 / 100, 1500, 1500, 0.6f, 0);
            tone(pcm, RATE * 20 / 100, RATE * 12 / 100, 1500, 1500, 0.6f, 0);
        }
        esp_codec_dev_sample_info_t fs = {.bits_per_sample = 16, .channel = 1, .sample_rate = RATE};
        if (esp_codec_dev_open(s_dev, &fs) == ESP_CODEC_DEV_OK) {
            esp_codec_dev_set_out_vol(s_dev, (float)u.volume);
            const int chunk = 2048;  // bytes
            const uint8_t *p = (const uint8_t *)pcm;
            int left = total * 2;
            while (left > 0) {
                int n = left < chunk ? left : chunk;
                if (esp_codec_dev_write(s_dev, (void *)p, n) != ESP_CODEC_DEV_OK) break;
                p += n;
                left -= n;
            }
            vTaskDelay(pdMS_TO_TICKS(60));  // let the DMA drain before closing (avoids a clipped tail)
            esp_codec_dev_close(s_dev);
        } else {
            ESP_LOGW(TAG, "codec open failed");
        }
    }
    heap_caps_free(pcm);
    s_playing = false;
    vTaskDelete(NULL);
}

static void start(snd_kind_t kind)
{
    if (s_playing || sound_init() != ESP_OK) return;
    s_playing = true;
    // internal-RAM stack (xTaskCreate): the task only synthesizes and writes I2S, no flash access
    if (xTaskCreate(play_task, "sound", 4096, (void *)(intptr_t)kind, 3, NULL) != pdPASS) {
        s_playing = false;
        ESP_LOGW(TAG, "no memory for the sound task");
    }
}

void sound_play_womp(void) { start(SND_WOMP); }
void sound_beep(void) { start(SND_BEEP); }
void sound_play_eat(void) { start(SND_EAT); }
void sound_play_happy(void) { start(SND_HAPPY); }
