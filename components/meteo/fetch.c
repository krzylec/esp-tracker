#include <string.h>
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "meteo_internal.h"

static const char *TAG = "meteo";

#define FETCH_TIMEOUT_MS 15000
#define RX_BUFFER_BYTES 2048
#define TX_BUFFER_BYTES 1024  // the forecast URL is ~600 characters, more than the 512 byte default
#define USER_AGENT "ESP-Tracker-meteo/1"
#define HTTP_OK 200

static esp_err_t on_http(esp_http_client_event_t *e)
{
    meteo_dl_t *d = e->user_data;
    // error pages are not weather data
    if (e->event_id != HTTP_EVENT_ON_DATA || e->data_len <= 0 || esp_http_client_get_status_code(e->client) != HTTP_OK) return ESP_OK;
    size_t n = (size_t)e->data_len, room = METEO_MAX_DOWNLOAD - d->len;
    if (n > room) { n = room; d->truncated = true; }
    memcpy(d->buf + d->len, e->data, n);
    d->len += n;
    return ESP_OK;
}

void meteo_dl_free(meteo_dl_t *d)
{
    heap_caps_free(d->buf);
    d->buf = NULL;
    d->len = 0;
}

esp_err_t meteo_fetch(const char *url, meteo_dl_t *d)
{
    memset(d, 0, sizeof(*d));
    d->buf = heap_caps_malloc(METEO_MAX_DOWNLOAD + 1, MALLOC_CAP_SPIRAM);
    if (!d->buf) return ESP_ERR_NO_MEM;

    const esp_http_client_config_t cfg = {.url = url, .timeout_ms = FETCH_TIMEOUT_MS, .crt_bundle_attach = esp_crt_bundle_attach,
                                          .event_handler = on_http, .user_data = d, .user_agent = USER_AGENT,
                                          .buffer_size = RX_BUFFER_BYTES, .buffer_size_tx = TX_BUFFER_BYTES};
    esp_http_client_handle_t c = esp_http_client_init(&cfg);
    if (!c) { meteo_dl_free(d); return ESP_ERR_NO_MEM; }
    esp_err_t err = esp_http_client_perform(c);
    d->status = esp_http_client_get_status_code(c);
    esp_http_client_cleanup(c);

    if (err == ESP_OK && d->status != HTTP_OK) err = ESP_FAIL;
    if (err == ESP_OK && d->truncated) {
        ESP_LOGW(TAG, "answer truncated at %d bytes, ignored", METEO_MAX_DOWNLOAD);
        err = ESP_ERR_INVALID_SIZE;
    }
    if (err != ESP_OK) { meteo_dl_free(d); return err; }
    d->buf[d->len] = 0;
    return ESP_OK;
}
