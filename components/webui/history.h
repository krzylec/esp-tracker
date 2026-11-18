#pragma once
#include <stddef.h>
#include "esp_err.h"

#define HIST_MAX 120         // samples kept: one hour at HIST_INTERVAL_S
#define HIST_INTERVAL_S 30   // sampling period, reported to the panel as interval_s

/** Allocates the ring in PSRAM and starts the periodic sampler. On failure the history stays empty. */
esp_err_t history_start(void);

/** Writes the /api/history JSON into out; returns its length, or -1 if cap is too small. */
int history_json(char *out, size_t cap);

/** Upper bound of the JSON size, for sizing the caller's buffer. */
#define HIST_JSON_MAX 4096
