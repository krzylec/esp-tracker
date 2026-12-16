// Internet radio control: one task owns a playback session (speaker claim, ring buffer, decoder task, network loop) and tears it down
// when the wanted station changes. Callers (LVGL thread, panel) only set what they want and return at once.
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include "radio_internal.h"
#include "settings.h"
#include "sound.h"
#include "esp_log.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

static const char *TAG = "radio";
#define CTL_STACK 8192         // PSRAM: esp_http_client plus lwip DNS need more than a small stack
#define CTL_PRIO 3
#define CTL_CORE 0
#define CLAIM_RETRY_MS 100     // a short sound (alarm beep) may still hold the speaker
#define CLAIM_TRIES 20

radio_shared_t g_radio = {.want = -1, .state = RADIO_IDLE, .station = -1, .volume = 60};

static atomic_bool s_running;  // the control task exists
static SemaphoreHandle_t s_err_mx;
static char s_error[48];

void radio_set_error(const char *fmt, ...)
{
    char b[sizeof(s_error)];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(b, sizeof(b), fmt, ap);
    va_end(ap);
    xSemaphoreTake(s_err_mx, portMAX_DELAY);
    strlcpy(s_error, b, sizeof(s_error));
    xSemaphoreGive(s_err_mx);
    ESP_LOGW(TAG, "%s", b);
}

static void fail(const char *why)
{
    radio_set_error("%s", why);
    atomic_store(&g_radio.state, RADIO_ERROR);
    atomic_store(&g_radio.want, -1);
}

static void reset_stats(int station)
{
    xSemaphoreTake(s_err_mx, portMAX_DELAY);
    s_error[0] = 0;
    xSemaphoreGive(s_err_mx);
    atomic_store(&g_radio.station, station);
    atomic_store(&g_radio.state, RADIO_CONNECTING);
    atomic_store(&g_radio.bitrate, 0);
    atomic_store(&g_radio.rate, 0);
    atomic_store(&g_radio.buffer_pct, 0);
    atomic_store(&g_radio.http_status, 0);
    atomic_store(&g_radio.bytes, 0);
    atomic_store(&g_radio.underruns, 0);
    atomic_store(&g_radio.decode_errors, 0);
    atomic_store(&g_radio.reconnects, 0);
}

static esp_codec_dev_handle_t claim_speaker(int station)
{
    for (int i = 0; i < CLAIM_TRIES && radio_wanted(station); i++) {
        esp_codec_dev_handle_t dev = sound_codec_claim();
        if (dev) return dev;
        vTaskDelay(pdMS_TO_TICKS(CLAIM_RETRY_MS));
    }
    return NULL;
}

static void run_session(int station)
{
    radio_station_t st[RADIO_MAX_STATIONS];
    const int n = radio_stations_get(st);
    reset_stats(station);
    ui_cfg_t u;
    uicfg_get(&u);   // the volume may have changed in Settings or the panel since the last session
    atomic_store(&g_radio.volume, u.volume);
    if (station >= n) {
        fail("no such station");
        return;
    }

    bool stopped = true;
    esp_codec_dev_handle_t dev = claim_speaker(station);
    if (!dev) {
        if (radio_wanted(station)) fail("speaker busy or codec init failed");
        else atomic_store(&g_radio.state, RADIO_IDLE);  // stopped or preempted while waiting: do not stay on "connecting"
        return;
    }
    g_radio.rb = xRingbufferCreateWithCaps(RADIO_RB_SIZE, RINGBUF_TYPE_BYTEBUF, MALLOC_CAP_SPIRAM);
    if (!g_radio.rb) {
        fail("no PSRAM for the stream buffer");
    } else if (radio_dec_start(dev) != ESP_OK) {
        fail("no memory for the decoder task");
    } else {
        ESP_LOGI(TAG, "playing station %d (%s)", station, st[station].name);
        radio_net_run(station, st[station].url);
        stopped = radio_dec_stop();
        ESP_LOGI(TAG, "stopped: %u bytes, %u underruns, %u decode errors, %u reconnects", (unsigned)atomic_load(&g_radio.bytes),
                 (unsigned)atomic_load(&g_radio.underruns), (unsigned)atomic_load(&g_radio.decode_errors),
                 (unsigned)atomic_load(&g_radio.reconnects));
    }
    if (!stopped) {  // the decoder still uses the ring and the codec: leak them rather than free them under it
        fail("decoder stuck, restart the board");
        return;
    }
    if (g_radio.rb) vRingbufferDeleteWithCaps(g_radio.rb);
    g_radio.rb = NULL;
    sound_codec_release();
    if (atomic_load(&g_radio.state) != RADIO_ERROR) atomic_store(&g_radio.state, RADIO_IDLE);
}

static void radio_task(void *arg)
{
    for (;;) {
        const int station = atomic_load(&g_radio.want);
        if (station < 0) {
            atomic_store(&s_running, false);
            // a play request that arrived after the check above saw s_running still set and created no task: take it over
            if (atomic_load(&g_radio.want) >= 0 && !atomic_exchange(&s_running, true)) continue;
            break;
        }
        run_session(station);
    }
    vTaskDeleteWithCaps(NULL);
}

// An alarm or a toast wants the speaker: the radio gives it up, the sound plays once the codec is released.
static void on_preempt(void)
{
    atomic_store(&g_radio.want, -1);
    ESP_LOGI(TAG, "stopped for an alert sound");
}

void radio_init(void)
{
    s_err_mx = xSemaphoreCreateMutex();
    if (!s_err_mx || !radio_cfg_load()) {
        ESP_LOGE(TAG, "no memory for the radio locks: the radio stays disabled");
        s_err_mx = NULL;
        return;
    }
    ui_cfg_t u;
    uicfg_get(&u);
    atomic_store(&g_radio.volume, u.volume);
    sound_set_preempt(on_preempt);
}

esp_err_t radio_play(int station)
{
    radio_station_t st[RADIO_MAX_STATIONS];
    if (!s_err_mx) return ESP_ERR_INVALID_STATE;
    if (station < 0 || station >= radio_stations_get(st)) return ESP_ERR_INVALID_ARG;
    atomic_store(&g_radio.want, station);
    if (atomic_exchange(&s_running, true)) return ESP_OK;  // the control task sees the new station by itself
    if (xTaskCreatePinnedToCoreWithCaps(radio_task, "radio", CTL_STACK, NULL, CTL_PRIO, NULL, CTL_CORE, MALLOC_CAP_SPIRAM) != pdPASS) {
        atomic_store(&s_running, false);
        atomic_store(&g_radio.want, -1);
        radio_set_error("no memory for the radio task");
        atomic_store(&g_radio.state, RADIO_ERROR);
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

void radio_stop(void) { atomic_store(&g_radio.want, -1); }

void radio_set_volume(int percent)
{
    atomic_store(&g_radio.volume, percent < 0 ? 0 : percent > 100 ? 100 : percent);
}

void radio_get_status(radio_status_t *o)
{
    memset(o, 0, sizeof(*o));
    o->station = -1;
    if (!s_err_mx) {
        o->state = RADIO_ERROR;
        strlcpy(o->error, "radio disabled (no memory at boot)", sizeof(o->error));
        return;
    }
    o->state = (radio_state_t)atomic_load(&g_radio.state);
    o->station = atomic_load(&g_radio.station);
    o->bitrate_kbps = atomic_load(&g_radio.bitrate);
    o->sample_rate = atomic_load(&g_radio.rate);
    o->buffer_pct = atomic_load(&g_radio.buffer_pct);
    o->bytes = atomic_load(&g_radio.bytes);
    o->underruns = atomic_load(&g_radio.underruns);
    o->decode_errors = atomic_load(&g_radio.decode_errors);
    o->reconnects = atomic_load(&g_radio.reconnects);
    o->http_status = atomic_load(&g_radio.http_status);
    radio_cfg_nvs_stats(&o->nvs_writes, &o->nvs_errors);
    xSemaphoreTake(s_err_mx, portMAX_DELAY);
    strlcpy(o->error, s_error, sizeof(o->error));
    xSemaphoreGive(s_err_mx);
}

void radio_clear_error(void)
{
    xSemaphoreTake(s_err_mx, portMAX_DELAY);
    s_error[0] = 0;
    xSemaphoreGive(s_err_mx);
}
