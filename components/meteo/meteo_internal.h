#pragma once
// Internal interfaces between meteo.c (task, state), meteo_cfg.c (config blob), fetch.c (HTTPS), parse.c (JSON) and wmo.c (tables).
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"
#include "meteo.h"

#define METEO_MAX_DOWNLOAD (16 * 1024)  // a full answer is about 5 KB; a larger one is refused as a whole (the old data stays)
#define METEO_ERR_LEN 48                // same size as meteo_status_t.last_err

// ---------- meteo_cfg.c ----------
/** Creates the mutex and the deferred-write timer, loads the blob (defaults when absent or invalid). */
esp_err_t meteo_cfg_init(void);

// ---------- meteo.c (called by meteo_cfg.c after a change was stored) ----------
/** A new config is live: bumps the generation and wakes the task. */
void meteo_on_cfg_changed(const meteo_cfg_t *old_cfg, const meteo_cfg_t *new_cfg);

// ---------- fetch.c ----------
typedef struct {
    char *buf;        // PSRAM, NUL terminated, METEO_MAX_DOWNLOAD + 1 bytes; NULL when not allocated
    size_t len;
    int status;       // HTTP status of the last answer, 0 = none
    bool truncated;
} meteo_dl_t;
/** GET into d->buf. ESP_OK only for HTTP 200 with a complete body. On error the buffer is already freed. */
esp_err_t meteo_fetch(const char *url, meteo_dl_t *d);
void meteo_dl_free(meteo_dl_t *d);

// ---------- parse.c ----------
/** Fills *out (zeroed first) from a forecast answer. false = broken or partial: err names the field. now = unix seconds. */
bool meteo_parse_forecast(const char *json, int64_t now, meteo_data_t *out, char *err, size_t err_n);
/** Adds european_aqi / pm2_5 / pm10 from an air-quality answer to *out. false leaves out->aqi untouched. */
bool meteo_parse_aqi(const char *json, meteo_data_t *out, char *err, size_t err_n);
