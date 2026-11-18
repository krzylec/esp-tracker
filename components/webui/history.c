// Rolling history of board health samples for the panel's dashboard charts (GET /api/history).
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include <stdio.h>
#include "history.h"
#include "wifi_mgr.h"
#include "flights.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"
#include "esp_log.h"

static const char *TAG = "history";

#define HIST_KB_SHIFT 10  // bytes -> KB, rounded down
#define HIST_US_PER_S 1000000LL

typedef struct {
    uint16_t int_free_kb;
    uint16_t int_largest_kb;
    uint16_t psram_free_kb;
    int8_t rssi;
    uint16_t aircraft;
} hist_sample_t;

static hist_sample_t *s_ring;     // PSRAM, HIST_MAX entries, allocated once
static hist_sample_t *s_copy;     // PSRAM scratch so the ring lock is held only for a memcpy
static SemaphoreHandle_t s_fmt_mx;  // serialises users of s_copy (http and https servers)
static portMUX_TYPE s_ring_mux = portMUX_INITIALIZER_UNLOCKED;
static int s_head;                // next write index
static int s_count;               // valid samples, 0..HIST_MAX
static uint32_t s_last_uptime_s;  // uptime of the newest sample
static esp_timer_handle_t s_timer;

static uint16_t kb_clamped(size_t bytes)
{
    size_t kb = bytes >> HIST_KB_SHIFT;
    return kb > UINT16_MAX ? UINT16_MAX : (uint16_t)kb;
}

static void sample_cb(void *arg)
{
    (void)arg;
    wifi_status_t w;
    wifi_mgr_get_status(&w);
    int air = flights_aircraft_count();
    hist_sample_t s = {
        .int_free_kb = kb_clamped(heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)),
        .int_largest_kb = kb_clamped(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)),
        .psram_free_kb = kb_clamped(heap_caps_get_free_size(MALLOC_CAP_SPIRAM)),
        .rssi = w.sta_connected ? w.rssi : 0,
        .aircraft = (uint16_t)(air < 0 ? 0 : (air > UINT16_MAX ? UINT16_MAX : air)),
    };
    uint32_t up = (uint32_t)(esp_timer_get_time() / HIST_US_PER_S);
    portENTER_CRITICAL(&s_ring_mux);
    s_ring[s_head] = s;
    s_head = (s_head + 1) % HIST_MAX;
    if (s_count < HIST_MAX) s_count++;
    s_last_uptime_s = up;
    portEXIT_CRITICAL(&s_ring_mux);
}

esp_err_t history_start(void)
{
    s_ring = heap_caps_malloc(HIST_MAX * sizeof(hist_sample_t), MALLOC_CAP_SPIRAM);
    s_copy = heap_caps_malloc(HIST_MAX * sizeof(hist_sample_t), MALLOC_CAP_SPIRAM);
    s_fmt_mx = xSemaphoreCreateMutex();
    if (!s_ring || !s_copy || !s_fmt_mx) {
        ESP_LOGW(TAG, "no memory for the history ring, serving an empty history");
        heap_caps_free(s_ring);
        heap_caps_free(s_copy);
        s_ring = NULL;
        s_copy = NULL;
        return ESP_ERR_NO_MEM;
    }
    const esp_timer_create_args_t args = {.callback = sample_cb, .name = "hist"};
    esp_err_t err = esp_timer_create(&args, &s_timer);
    if (err == ESP_OK) err = esp_timer_start_periodic(s_timer, (uint64_t)HIST_INTERVAL_S * HIST_US_PER_S);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "sampler not started: %s", esp_err_to_name(err));
        return err;
    }
    ESP_LOGI(TAG, "history: %d samples every %d s", HIST_MAX, HIST_INTERVAL_S);
    return ESP_OK;
}

// One JSON array per field; get() picks the value out of a sample.
typedef int (*hist_get_fn)(const hist_sample_t *s);
static int get_int_free(const hist_sample_t *s) { return s->int_free_kb; }
static int get_int_largest(const hist_sample_t *s) { return s->int_largest_kb; }
static int get_psram_free(const hist_sample_t *s) { return s->psram_free_kb; }
static int get_rssi(const hist_sample_t *s) { return s->rssi; }
static int get_aircraft(const hist_sample_t *s) { return s->aircraft; }

static const struct {
    const char *name;
    hist_get_fn get;
} FIELDS[] = {
    {"int_free", get_int_free},
    {"int_largest", get_int_largest},
    {"psram_free", get_psram_free},
    {"rssi", get_rssi},
    {"aircraft", get_aircraft},
};

int history_json(char *out, size_t cap)
{
    int n = 0;
    uint32_t up = 0;
    bool locked = false;
    if (s_ring && s_copy && s_fmt_mx) {
        xSemaphoreTake(s_fmt_mx, portMAX_DELAY);
        locked = true;
        portENTER_CRITICAL(&s_ring_mux);
        n = s_count;
        up = s_last_uptime_s;
        int first = (s_head - n + HIST_MAX) % HIST_MAX;  // oldest sample
        for (int i = 0; i < n; i++) s_copy[i] = s_ring[(first + i) % HIST_MAX];
        portEXIT_CRITICAL(&s_ring_mux);
    }
    size_t pos = 0;
    int w = snprintf(out, cap, "{\"interval_s\":%d,\"n\":%d,\"uptime_s\":%lu", HIST_INTERVAL_S, n, (unsigned long)up);
    if (w < 0 || (size_t)w >= cap) goto fail;
    pos = (size_t)w;
    for (size_t f = 0; f < sizeof(FIELDS) / sizeof(FIELDS[0]); f++) {
        w = snprintf(out + pos, cap - pos, ",\"%s\":[", FIELDS[f].name);
        if (w < 0 || (size_t)w >= cap - pos) goto fail;
        pos += (size_t)w;
        for (int i = 0; i < n; i++) {
            w = snprintf(out + pos, cap - pos, i ? ",%d" : "%d", FIELDS[f].get(&s_copy[i]));
            if (w < 0 || (size_t)w >= cap - pos) goto fail;
            pos += (size_t)w;
        }
        if (cap - pos < 2) goto fail;
        out[pos++] = ']';
    }
    if (cap - pos < 2) goto fail;
    out[pos++] = '}';
    out[pos] = '\0';
    if (locked) xSemaphoreGive(s_fmt_mx);
    return (int)pos;
fail:
    if (locked) xSemaphoreGive(s_fmt_mx);
    return -1;
}
