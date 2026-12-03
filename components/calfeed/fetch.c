#include <string.h>
#include <strings.h>
#include "calfeed_internal.h"
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"

static const char *TAG = "calfeed";

#define FETCH_TIMEOUT_MS 15000
#define RX_BUFFER_BYTES 2048
#define USER_AGENT "ESP-Tracker-calfeed/1"
#define HTTP_OK 200
#define MAX_REDIRECTS 3
#define LOC_MAX 512  // longest redirect target accepted

static bool s_warned_trunc;  // the cap is hit again at every refresh: log it once

typedef struct {
    cal_download_t *d;
    char *loc;     // Location header of the last answer (heap, LOC_MAX bytes); empty when absent or too long
    bool loc_big;
} fetch_ctx_t;

static esp_err_t on_http(esp_http_client_event_t *e)
{
    fetch_ctx_t *ctx = e->user_data;
    cal_download_t *d = ctx->d;
    if (e->event_id == HTTP_EVENT_ON_HEADER && e->header_key && !strcasecmp(e->header_key, "Location")) {
        if (strlen(e->header_value) >= LOC_MAX) ctx->loc_big = true;
        else strlcpy(ctx->loc, e->header_value, LOC_MAX);
        return ESP_OK;
    }
    // redirect and error bodies are not calendar data
    if (e->event_id != HTTP_EVENT_ON_DATA || e->data_len <= 0 || esp_http_client_get_status_code(e->client) != HTTP_OK) return ESP_OK;
    size_t n = (size_t)e->data_len, room = CAL_MAX_DOWNLOAD - d->len;
    if (n > room) { n = room; d->truncated = true; }
    memcpy(d->buf + d->len, e->data, n);
    d->len += n;
    return ESP_OK;
}

void cal_download_free(cal_download_t *d)
{
    heap_caps_free(d->buf);
    d->buf = NULL;
    d->len = 0;
}

esp_err_t cal_fetch(const char *url, cal_download_t *d)
{
    memset(d, 0, sizeof(*d));
    d->buf = heap_caps_malloc(CAL_MAX_DOWNLOAD + 1, MALLOC_CAP_SPIRAM);
    if (!d->buf) return ESP_ERR_NO_MEM;

    fetch_ctx_t ctx = {.d = d, .loc = heap_caps_calloc(1, LOC_MAX, MALLOC_CAP_SPIRAM)};
    if (!ctx.loc) { cal_download_free(d); return ESP_ERR_NO_MEM; }
    // Redirects are followed by hand: only https targets, so a secret address can never be replayed over plain http.
    const esp_http_client_config_t cfg = {.url = url, .timeout_ms = FETCH_TIMEOUT_MS, .crt_bundle_attach = esp_crt_bundle_attach,
                                          .event_handler = on_http, .user_data = &ctx, .user_agent = USER_AGENT,
                                          .buffer_size = RX_BUFFER_BYTES, .disable_auto_redirect = true};
    esp_http_client_handle_t c = esp_http_client_init(&cfg);
    if (!c) { heap_caps_free(ctx.loc); cal_download_free(d); return ESP_ERR_NO_MEM; }
    esp_err_t err = ESP_OK;
    for (int hop = 0;; hop++) {
        ctx.loc[0] = 0;
        ctx.loc_big = false;
        err = esp_http_client_perform(c);
        d->status = esp_http_client_get_status_code(c);
        if (err != ESP_OK || d->status < 300 || d->status >= 400) break;
        const char *why = NULL;
        if (hop >= MAX_REDIRECTS) why = "too many redirects";
        else if (ctx.loc_big || !ctx.loc[0]) why = "missing or oversized Location";
        else if (strncasecmp(ctx.loc, "https://", 8)) why = "target is not https";
        if (why) {
            ESP_LOGW(TAG, "redirect (HTTP %d) refused: %s", d->status, why);
            err = ESP_FAIL;
            break;
        }
        err = esp_http_client_set_url(c, ctx.loc);
        if (err != ESP_OK) { ESP_LOGW(TAG, "redirect target rejected: %s", esp_err_to_name(err)); break; }
    }
    esp_http_client_cleanup(c);
    heap_caps_free(ctx.loc);
    if (err == ESP_OK && d->status != HTTP_OK) err = ESP_FAIL;
    if (err != ESP_OK) { cal_download_free(d); return err; }

    d->buf[d->len] = 0;
    if (d->truncated && !s_warned_trunc) {
        s_warned_trunc = true;
        ESP_LOGW(TAG, "calendar feed truncated at %d bytes", CAL_MAX_DOWNLOAD);
    }
    return ESP_OK;
}
