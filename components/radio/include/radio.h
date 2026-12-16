#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define RADIO_MAX_STATIONS 6
#define RADIO_NAME_LEN 24
#define RADIO_URL_LEN 128

typedef struct {
    char name[RADIO_NAME_LEN];
    char url[RADIO_URL_LEN];  // http://host[:port]/path, MP3 (Icecast); https is not supported
} radio_station_t;

typedef enum { RADIO_IDLE, RADIO_CONNECTING, RADIO_BUFFERING, RADIO_PLAYING, RADIO_ERROR } radio_state_t;

typedef struct {
    radio_state_t state;
    int station;               // index of the station started last (kept after a stop), -1 before the first start
    char error[48];           // reason of the last failure ("" when none): HTTP status, error code, timeout
    int bitrate_kbps;          // of the last decoded frame
    int sample_rate;
    int buffer_pct;            // input buffer fill
    uint32_t bytes;            // stream bytes received since the station was started
    uint32_t underruns;        // decoder found the input buffer empty while playing
    uint32_t decode_errors;
    uint32_t reconnects;
    int http_status;           // of the last connection attempt, 0 = none yet
    uint32_t nvs_writes;       // station list saves by the deferred writer (diagnostics: radio_nvs_writes)
    uint32_t nvs_errors;       // of those, failed ones (radio_nvs_errors)
} radio_status_t;

/** Loads the station list from NVS (defaults on first start) and registers with the speaker. Call once at boot. */
void radio_init(void);

/** Copies the stations (up to RADIO_MAX_STATIONS); returns how many. */
int radio_stations_get(radio_station_t *out);
/** Replaces the list. Entries with an empty name are skipped; an invalid URL rejects the whole list (ESP_ERR_INVALID_ARG, as does n out of
 *  range or no valid entry). Updates the RAM list at once; the NVS write is deferred (~1 s, repeated calls coalesce) to the esp_timer
 *  task, so any thread may call it. */
esp_err_t radio_stations_set(const radio_station_t *st, int n);

/** Starts a station (stops the current one first). Non-blocking; progress is in radio_get_status(). */
esp_err_t radio_play(int station);
/** Stops playback and gives the speaker back. Non-blocking. */
void radio_stop(void);
void radio_get_status(radio_status_t *out);
/** Output volume 0..100 (applies at once while playing). Does not store it. */
void radio_set_volume(int percent);
/** Writes a pending (deferred) station-list save now. Call before a restart or OTA. */
void radio_flush(void);

#ifdef __cplusplus
}
#endif
