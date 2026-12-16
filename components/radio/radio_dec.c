// Radio decoder side: ring buffer -> Helix MP3 -> mono PCM -> speaker codec (owned through sound_codec_claim()).
#include <string.h>
#include "radio_internal.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "mp3dec.h"

static const char *TAG = "radio";
#define DEC_STACK 10240          // PSRAM; Helix keeps its tables in the decoder object, not on the stack
#define DEC_PRIO 4
#define DEC_CORE 0               // with Wi-Fi, away from the LVGL core
#define IN_BUF 4096              // frame data waiting to be decoded (a frame is at most MAINBUF_SIZE)
#define PREBUFFER_BYTES (32 * 1024)
#define PREBUFFER_MAX_MS 8000    // slow streams start anyway
#define RECV_WAIT_MS 50
#define PCM_MAX_SAMPLES (1152 * 2)  // one MPEG-1 layer 3 frame, both channels
#define DRAIN_MS 60              // let the DMA play out before the codec is closed
#define STOP_WAIT_MS 10000

static esp_codec_dev_handle_t s_dev;
static SemaphoreHandle_t s_done;  // given by the decoder task when it has closed the codec and is about to exit
static atomic_bool s_stop;

typedef struct {
    HMP3Decoder dec;
    uint8_t *in;
    int16_t *pcm, *mono;
    int have;                // bytes in `in`
    int rate;                // codec sample rate in use, 0 = codec closed
    int vol;                 // last volume sent to the codec, -1 = none
    bool starved;            // the ring was empty at the last refill (counts an underrun once per episode)
} dec_t;

static bool dec_alloc(dec_t *d)
{
    memset(d, 0, sizeof(*d));
    d->vol = -1;
    d->dec = MP3InitDecoder();
    d->in = heap_caps_malloc(IN_BUF, MALLOC_CAP_SPIRAM);
    d->pcm = heap_caps_malloc(PCM_MAX_SAMPLES * sizeof(int16_t), MALLOC_CAP_SPIRAM);
    d->mono = heap_caps_malloc(PCM_MAX_SAMPLES / 2 * sizeof(int16_t), MALLOC_CAP_SPIRAM);
    return d->dec && d->in && d->pcm && d->mono;
}

static void dec_free(dec_t *d)
{
    if (d->dec) MP3FreeDecoder(d->dec);
    heap_caps_free(d->in);
    heap_caps_free(d->pcm);
    heap_caps_free(d->mono);
}

static int ring_fill_pct(void)
{
    const size_t free_b = xRingbufferGetCurFreeSize(g_radio.rb);
    return (int)((RADIO_RB_SIZE - (free_b > RADIO_RB_SIZE ? RADIO_RB_SIZE : free_b)) * 100 / RADIO_RB_SIZE);
}

// Waits until enough stream is buffered to ride out network jitter. False when the station was dropped meanwhile.
static bool prebuffer(int station)
{
    for (int waited = 0; waited < PREBUFFER_MAX_MS && !atomic_load(&s_stop) && radio_wanted(station); waited += RECV_WAIT_MS) {
        const int pct = ring_fill_pct();
        atomic_store(&g_radio.buffer_pct, pct);
        if (pct * (RADIO_RB_SIZE / 100) >= PREBUFFER_BYTES) return true;
        vTaskDelay(pdMS_TO_TICKS(RECV_WAIT_MS));
    }
    return !atomic_load(&s_stop) && radio_wanted(station);
}

// Moves stream bytes from the ring into the input buffer. Returns the bytes added.
static int refill(dec_t *d)
{
    size_t got = 0;
    void *p = xRingbufferReceiveUpTo(g_radio.rb, &got, pdMS_TO_TICKS(RECV_WAIT_MS), IN_BUF - d->have);
    if (!p) {
        if (!d->starved && atomic_load(&g_radio.state) == RADIO_PLAYING) atomic_fetch_add(&g_radio.underruns, 1);
        d->starved = true;
        return 0;
    }
    d->starved = false;
    memcpy(d->in + d->have, p, got);
    vRingbufferReturnItem(g_radio.rb, p);
    d->have += (int)got;
    atomic_store(&g_radio.buffer_pct, ring_fill_pct());
    return (int)got;
}

// (Re)opens the codec for the stream's sample rate. The stream is mono-mixed, so the codec is always opened with one channel.
static bool codec_open(dec_t *d, int rate)
{
    if (d->rate == rate) return true;
    if (d->rate) esp_codec_dev_close(s_dev);
    d->rate = 0;
    esp_codec_dev_sample_info_t fs = {.bits_per_sample = 16, .channel = 1, .sample_rate = (uint32_t)rate};
    const int r = esp_codec_dev_open(s_dev, &fs);
    if (r != ESP_CODEC_DEV_OK) {
        radio_set_error("codec open failed (%d) at %d Hz", r, rate);
        return false;
    }
    d->rate = rate;
    d->vol = -1;
    atomic_store(&g_radio.rate, rate);
    return true;
}

static bool play_frame(dec_t *d, const MP3FrameInfo *fi)
{
    if (fi->samprate <= 0 || fi->nChans < 1 || fi->nChans > 2 || fi->outputSamps <= 0 || fi->outputSamps > PCM_MAX_SAMPLES) return true;  // not audio
    if (!codec_open(d, fi->samprate)) return false;
    const int vol = atomic_load(&g_radio.volume);
    if (vol != d->vol) {
        esp_codec_dev_set_out_vol(s_dev, (float)vol);
        d->vol = vol;
    }
    const int frames = fi->outputSamps / fi->nChans;
    if (fi->nChans == 2) {
        for (int i = 0; i < frames; i++) d->mono[i] = (int16_t)(((int)d->pcm[2 * i] + d->pcm[2 * i + 1]) / 2);
    } else {
        memcpy(d->mono, d->pcm, frames * sizeof(int16_t));
    }
    const int r = esp_codec_dev_write(s_dev, d->mono, frames * (int)sizeof(int16_t));
    if (r != ESP_CODEC_DEV_OK) {
        radio_set_error("codec write failed (%d)", r);
        return false;
    }
    atomic_store(&g_radio.bitrate, fi->bitrate / 1000);
    atomic_store(&g_radio.state, RADIO_PLAYING);
    return true;
}

// Decodes one frame from the input buffer. False on a fatal (codec) error.
static bool decode_step(dec_t *d)
{
    if (d->have < MAINBUF_SIZE) return true;  // wait for a whole frame
    const int off = MP3FindSyncWord(d->in, d->have);
    if (off < 0) {
        memmove(d->in, d->in + d->have - 3, 3);  // keep the tail: a sync word may be split across reads
        d->have = 3;
        return true;
    }
    if (off > 0) {
        memmove(d->in, d->in + off, d->have - off);
        d->have -= off;
        if (d->have < MAINBUF_SIZE) return true;
    }
    unsigned char *ptr = d->in;
    int left = d->have;
    const int err = MP3Decode(d->dec, &ptr, &left, d->pcm, 0);
    int used = d->have - left;
    bool ok = true;
    if (err == ERR_MP3_NONE) {
        MP3FrameInfo fi;
        MP3GetLastFrameInfo(d->dec, &fi);
        ok = play_frame(d, &fi);
    } else if (err != ERR_MP3_MAINDATA_UNDERFLOW) {  // that one is normal right after joining a stream mid-frame
        atomic_fetch_add(&g_radio.decode_errors, 1);
        if (used < 1) used = 1;  // skip a byte and look for the next sync word
    }
    if (used < 1) used = 1;
    memmove(d->in, d->in + used, d->have - used);
    d->have -= used;
    return ok;
}

static void dec_task(void *arg)
{
    const int station = (int)(intptr_t)arg;
    dec_t d;
    if (!dec_alloc(&d)) {
        radio_set_error("no memory for the MP3 decoder");
        atomic_store(&g_radio.state, RADIO_ERROR);
        atomic_store(&g_radio.want, -1);
    } else if (prebuffer(station)) {
        bool ok = true;
        while (ok && !atomic_load(&s_stop) && radio_wanted(station)) {
            if (d.have < MAINBUF_SIZE) refill(&d);
            ok = decode_step(&d);
        }
        if (!ok) {
            atomic_store(&g_radio.state, RADIO_ERROR);
            int expected = station;
            atomic_compare_exchange_strong(&g_radio.want, &expected, -1);
        }
    }
    if (d.rate) {
        vTaskDelay(pdMS_TO_TICKS(DRAIN_MS));
        esp_codec_dev_close(s_dev);
    }
    dec_free(&d);
    ESP_LOGI(TAG, "decoder stopped, stack %u bytes never used", (unsigned)uxTaskGetStackHighWaterMark(NULL));
    xSemaphoreGive(s_done);
    vTaskDeleteWithCaps(NULL);
}

esp_err_t radio_dec_start(esp_codec_dev_handle_t dev)
{
    if (!s_done) s_done = xSemaphoreCreateBinary();
    if (!s_done) return ESP_ERR_NO_MEM;
    s_dev = dev;
    atomic_store(&s_stop, false);
    xSemaphoreTake(s_done, 0);
    const int station = atomic_load(&g_radio.want);
    if (xTaskCreatePinnedToCoreWithCaps(dec_task, "radio_dec", DEC_STACK, (void *)(intptr_t)station, DEC_PRIO, NULL, DEC_CORE,
                                        MALLOC_CAP_SPIRAM) != pdPASS)
        return ESP_ERR_NO_MEM;
    return ESP_OK;
}

bool radio_dec_stop(void)
{
    atomic_store(&s_stop, true);
    if (xSemaphoreTake(s_done, pdMS_TO_TICKS(STOP_WAIT_MS)) == pdTRUE) return true;
    ESP_LOGE(TAG, "decoder did not stop within %d ms", STOP_WAIT_MS);
    return false;
}
