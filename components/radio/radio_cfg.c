// Radio station list: one NVS blob, validated on load and on every change (URLs come from the panel and from backups).
#include <string.h>
#include "radio.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "nvs_flash.h"

static const char *TAG = "radio";
#define NS "tracker"
#define KEY "radio"
#define BLOB_VER 1

typedef struct {
    uint8_t ver, n;
    radio_station_t st[RADIO_MAX_STATIONS];
} blob_t;
_Static_assert(sizeof(blob_t) == 2 + RADIO_MAX_STATIONS * (RADIO_NAME_LEN + RADIO_URL_LEN), "radio blob layout changed: migrate by length");

static const radio_station_t DEFAULTS[] = {
    {"SomaFM Groove Salad", "http://ice1.somafm.com/groovesalad-128-mp3"},
    {"Radio ZET", "http://zt.cdn.eurozet.pl/zet-tun.mp3"},
    {"Antyradio", "http://an.cdn.eurozet.pl/ant-waw.mp3"},
};

static blob_t s_cfg;
static SemaphoreHandle_t s_mx;

// http://host[:port]/path with printable ASCII only: the player passes it to esp_http_client unchanged
static bool url_valid(const char *u)
{
    if (strncmp(u, "http://", 7)) return false;
    size_t n = strlen(u);
    if (n <= 7 || n >= RADIO_URL_LEN) return false;
    for (size_t i = 0; i < n; i++)
        if ((unsigned char)u[i] <= 32 || (unsigned char)u[i] >= 127) return false;
    return u[7] != '/' && u[7] != ':';
}

// Display names: printable ASCII only (the UI fonts used here have no other glyphs)
static void sanitize_name(char *dst, size_t n, const char *src)
{
    size_t k = 0;
    for (; *src && k + 1 < n; src++) {
        unsigned char c = (unsigned char)*src;
        if (c >= 32 && c < 127) {
            dst[k++] = (char)c;
        } else if (c >= 0x80) {
            dst[k++] = '?';
            while (((unsigned char)src[1] & 0xC0) == 0x80) src++;
        }
    }
    dst[k] = 0;
}

static void defaults(void)
{
    memset(&s_cfg, 0, sizeof(s_cfg));
    s_cfg.ver = BLOB_VER;
    s_cfg.n = sizeof(DEFAULTS) / sizeof(DEFAULTS[0]);
    memcpy(s_cfg.st, DEFAULTS, sizeof(DEFAULTS));
}

bool radio_cfg_load(void)
{
    if (!s_mx) s_mx = xSemaphoreCreateMutex();
    if (!s_mx) return false;
    defaults();
    nvs_handle_t h;
    if (nvs_open(NS, NVS_READONLY, &h) != ESP_OK) return true;
    blob_t b;
    size_t len = sizeof(b);
    if (nvs_get_blob(h, KEY, &b, &len) == ESP_OK && len == sizeof(b) && b.ver == BLOB_VER && b.n <= RADIO_MAX_STATIONS) {
        int k = 0;
        for (int i = 0; i < b.n; i++) {
            b.st[i].name[RADIO_NAME_LEN - 1] = 0;
            b.st[i].url[RADIO_URL_LEN - 1] = 0;
            if (b.st[i].name[0] && url_valid(b.st[i].url)) s_cfg.st[k++] = b.st[i];
        }
        s_cfg.n = (uint8_t)k;
        if (!k) defaults();
    }
    nvs_close(h);
    return true;
}

int radio_stations_get(radio_station_t *out)
{
    if (!s_mx) return 0;  // the radio is disabled (no memory at boot)
    xSemaphoreTake(s_mx, portMAX_DELAY);
    const int n = s_cfg.n;
    memcpy(out, s_cfg.st, sizeof(radio_station_t) * n);
    xSemaphoreGive(s_mx);
    return n;
}

esp_err_t radio_stations_set(const radio_station_t *st, int n)
{
    if (!s_mx) return ESP_ERR_NO_MEM;
    if (!st || n < 1 || n > RADIO_MAX_STATIONS) return ESP_ERR_INVALID_ARG;
    blob_t b = {.ver = BLOB_VER};
    for (int i = 0; i < n; i++) {
        radio_station_t *d = &b.st[b.n];
        sanitize_name(d->name, sizeof(d->name), st[i].name);
        if (!d->name[0]) continue;
        if (memchr(st[i].url, 0, RADIO_URL_LEN) == NULL) return ESP_ERR_INVALID_ARG;  // not terminated: it was cut by the caller
        strlcpy(d->url, st[i].url, sizeof(d->url));
        if (!url_valid(d->url)) return ESP_ERR_INVALID_ARG;
        b.n++;
    }
    if (!b.n) return ESP_ERR_INVALID_ARG;

    xSemaphoreTake(s_mx, portMAX_DELAY);
    s_cfg = b;
    xSemaphoreGive(s_mx);
    // The flash write runs outside the mutex, in the panel (httpd) thread, never on the LVGL thread.
    esp_err_t err = ESP_FAIL;
    nvs_handle_t h;
    if (nvs_open(NS, NVS_READWRITE, &h) == ESP_OK) {
        err = nvs_set_blob(h, KEY, &b, sizeof(b));
        if (err == ESP_OK) err = nvs_commit(h);
        nvs_close(h);
    }
    if (err != ESP_OK) ESP_LOGE(TAG, "saving the station list failed: %s", esp_err_to_name(err));
    return err;
}
