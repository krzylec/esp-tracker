// Radio network side: HTTP stream -> ring buffer. Plain HTTP only (Icecast MP3); redirects are followed by hand because the stream
// never ends, so esp_http_client_perform() cannot be used.
#include <string.h>
#include "radio_internal.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"

static const char *TAG = "radio";
#define READ_CHUNK 2048
#define HTTP_TIMEOUT_MS 5000
#define MAX_REDIRECTS 4
#define MAX_FAILS 5          // connection failures in a row before the radio gives up
#define MAX_STALLS 3         // read timeouts in a row (3 x HTTP_TIMEOUT_MS) before the stream counts as dropped
#define BACKOFF_START_MS 1000
#define BACKOFF_MAX_MS 8000
#define PUSH_RETRY_MS 100

static bool is_redirect(int s) { return s == 301 || s == 302 || s == 303 || s == 307 || s == 308; }

// The decoder only handles MP3; refuse other codecs up front with a clear reason instead of a stream of decode errors.
static bool content_type_ok(esp_http_client_handle_t c)
{
    char *ct = NULL;
    if (esp_http_client_get_header(c, "Content-Type", &ct) != ESP_OK || !ct) return true;  // unknown: let the decoder try
    if (strcasestr(ct, "aac") || strcasestr(ct, "ogg") || strcasestr(ct, "mpegurl")) {
        radio_set_error("unsupported stream type (MP3 only): %.20s", ct);
        return false;
    }
    return true;
}

// Opens the stream and returns the client positioned at the body, or NULL with the reason stored.
static esp_http_client_handle_t open_stream(const char *url)
{
    esp_http_client_config_t cfg = {.url = url, .timeout_ms = HTTP_TIMEOUT_MS, .buffer_size = 2048, .user_agent = "esp-tracker-radio"};
    esp_http_client_handle_t c = esp_http_client_init(&cfg);
    if (!c) {
        radio_set_error("no memory for the HTTP client");
        return NULL;
    }
    for (int hop = 0; hop <= MAX_REDIRECTS; hop++) {
        esp_err_t e = esp_http_client_open(c, 0);
        if (e != ESP_OK) {
            radio_set_error("connect failed: %s", esp_err_to_name(e));
            break;
        }
        esp_http_client_fetch_headers(c);  // its return value is the body length, which a stream does not have
        const int st = esp_http_client_get_status_code(c);
        atomic_store(&g_radio.http_status, st);
        if (st == 0) {
            radio_set_error("no valid HTTP reply (Shoutcast/ICY?)");
            break;
        }
        if (is_redirect(st) && hop < MAX_REDIRECTS) {
            if (esp_http_client_set_redirection(c) != ESP_OK) {
                radio_set_error("bad redirect (HTTP %d)", st);
                break;
            }
            esp_http_client_close(c);
            continue;
        }
        if (st != 200) {
            radio_set_error("HTTP %d", st);
            break;
        }
        if (!content_type_ok(c)) break;
        return c;
    }
    esp_http_client_cleanup(c);
    return NULL;
}

// Whole block or nothing: the ring is a byte buffer, so a partial send would never happen, but a full ring blocks until the decoder drains it.
static bool push(const uint8_t *p, int n, int station)
{
    while (radio_wanted(station)) {
        if (xRingbufferSend(g_radio.rb, p, n, pdMS_TO_TICKS(PUSH_RETRY_MS)) == pdTRUE) return true;
    }
    return false;
}

// Reads the open stream into the ring until it drops or the station changes; returns the bytes received.
static uint32_t pump(esp_http_client_handle_t c, uint8_t *buf, int station)
{
    uint32_t total = 0;
    int stalls = 0;
    while (radio_wanted(station)) {
        const int n = esp_http_client_read(c, (char *)buf, READ_CHUNK);
        if (n == -ESP_ERR_HTTP_EAGAIN) {
            if (++stalls >= MAX_STALLS) {
                radio_set_error("stream stalled (%d s without data)", MAX_STALLS * HTTP_TIMEOUT_MS / 1000);
                break;
            }
            continue;
        }
        if (n < 0) {
            radio_set_error("read error %d", n);
            break;
        }
        if (n == 0) {
            radio_set_error("server closed the stream");
            break;
        }
        stalls = 0;
        total += (uint32_t)n;
        atomic_fetch_add(&g_radio.bytes, (unsigned)n);
        if (atomic_load(&g_radio.state) == RADIO_CONNECTING) atomic_store(&g_radio.state, RADIO_BUFFERING);
        if (!push(buf, n, station)) break;
    }
    return total;
}

static void wait_wanted(int station, int ms)
{
    for (int t = 0; t < ms && radio_wanted(station); t += 100) vTaskDelay(pdMS_TO_TICKS(100));
}

void radio_net_run(int station, const char *url)
{
    uint8_t *buf = heap_caps_malloc(READ_CHUNK, MALLOC_CAP_SPIRAM);
    if (!buf) {
        radio_set_error("no PSRAM for the read buffer");
        atomic_store(&g_radio.state, RADIO_ERROR);
        atomic_store(&g_radio.want, -1);
        return;
    }
    int fails = 0, backoff = BACKOFF_START_MS;
    while (radio_wanted(station)) {
        uint32_t got = 0;
        esp_http_client_handle_t c = open_stream(url);
        if (c) {
            radio_clear_error();  // connected: an old failure reason no longer applies
            got = pump(c, buf, station);
            esp_http_client_close(c);
            esp_http_client_cleanup(c);
        }
        if (!radio_wanted(station)) break;
        atomic_fetch_add(&g_radio.reconnects, 1);
        if (got) {
            fails = 0;
            backoff = BACKOFF_START_MS;
        } else if (++fails >= MAX_FAILS) {
            atomic_store(&g_radio.state, RADIO_ERROR);
            int expected = station;
            atomic_compare_exchange_strong(&g_radio.want, &expected, -1);  // gave up: do not overwrite a newer request
            ESP_LOGW(TAG, "giving up after %d failed connections", fails);
            break;
        }
        if (atomic_load(&g_radio.state) != RADIO_PLAYING) atomic_store(&g_radio.state, RADIO_CONNECTING);
        wait_wanted(station, backoff);
        if (backoff < BACKOFF_MAX_MS) backoff *= 2;
    }
    heap_caps_free(buf);
}
