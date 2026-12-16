#pragma once
// State shared by the radio's files: control (radio.c), network (radio_net.c) and decoder (radio_dec.c).
#include <stdatomic.h>
#include <stdbool.h>
#include "radio.h"
#include "esp_codec_dev.h"
#include "freertos/FreeRTOS.h"
#include "freertos/ringbuf.h"

#define RADIO_RB_SIZE (96 * 1024)  // stream bytes between the network task and the decoder (PSRAM)

typedef struct {
    atomic_int want;  // station to play, -1 = stop; every task polls it, so a change tears the session down
    atomic_int state, station, bitrate, rate, buffer_pct, http_status, volume;
    atomic_uint bytes, underruns, decode_errors, reconnects;
    RingbufHandle_t rb;  // created and deleted by the control task around a session
} radio_shared_t;
extern radio_shared_t g_radio;

static inline bool radio_wanted(int station) { return atomic_load(&g_radio.want) == station; }

bool radio_cfg_load(void);  // false when the lock could not be created
/** Station list saves done by the deferred writer and how many of them failed. */
void radio_cfg_nvs_stats(uint32_t *writes, uint32_t *errors);
/** Clears the stored failure reason (a reconnect worked). */
void radio_clear_error(void);
/** Stores the reason of a failure (copied under a mutex) and logs it at W level. printf-style. */
void radio_set_error(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

/** Blocks: connects to `url`, pushes the stream into g_radio.rb, reconnects with a backoff, until the station is no longer wanted or
 *  it failed too many times in a row (then it sets state RADIO_ERROR and drops `want`). */
void radio_net_run(int station, const char *url);
/** Starts the decoder task on core 0; it plays into `dev` until radio_dec_stop(). */
esp_err_t radio_dec_start(esp_codec_dev_handle_t dev);
/** Asks the decoder to finish and waits for it (codec closed). False when it is stuck: then the ring and the codec must not be freed. */
bool radio_dec_stop(void);
