// Weather radar overlay for the flight radar (rain echoes from RainViewer).
//
// Data: https://api.rainviewer.com/public/weather-maps.json lists the latest radar frames (10 minutes apart); every frame is a set of
// 256 px Web Mercator PNG tiles: {host}{path}/256/{z}/{x}/{y}/{color}/{smooth}_{snow}.png (max tile zoom 7). Personal use only,
// the attribution "Weather data by RainViewer" must be shown, and the tiles must be cached: this module fetches one tile at a time,
// only for the visible area of the radar, and never writes anything to flash.
//
// Colour scheme: the API currently serves one palette whatever the colour parameter says ("universal blue"). Measured on real tiles:
//   alpha < 255 (20..190), grey-brown     -> faint echoes
//   opaque blues, dark (0,71,104) .. light (136,221,238) -> rain, light to moderate
//   opaque yellow (255,238,0) -> orange -> red (255,68,0) -> dark red (118,0,0)  -> heavy rain / hail
// Each pixel is reduced to one 8-bit intensity (1..255, 0 = no echo, see intensity()) and a 128x128 tile (2x2 max) is kept in PSRAM,
// 16 KB each. The radar paints them through a 256-entry colour LUT (green -> yellow -> orange -> red, translucent).
#include <math.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include "weather.h"
#include "cJSON.h"
#include "esp_http_client.h"
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "freertos/queue.h"
#include "png.h"

static const char *TAG = "weather";

#define TILE 256
#define GRID 128
#define WX_FRAMES 6
#define RAM_TILES 60          // 60 x 16 KB = 960 KB of PSRAM at most
#define MAX_PENDING 12
#define MAX_PNG (64 * 1024)
#define MAX_Z 7
#define API_URL "https://api.rainviewer.com/public/weather-maps.json"
#define DEFAULT_HOST "https://tilecache.rainviewer.com"
#define USER_AGENT "esp-tracker/1.0 (personal flight radar display)"
#define REFRESH_MS (10 * 60 * 1000)
#define FREE_AFTER_MS (5 * 60 * 1000)
#define BACKOFF_MS (60 * 1000)

typedef struct { uint32_t t; char path[40]; } frame_t;
typedef struct { uint32_t t; int z, x, y; uint8_t *g; uint32_t used; } ent_t;
typedef struct { uint32_t t; int z, x, y; } req_t;

static frame_t s_fr[WX_FRAMES];
static int s_nfr;
static char s_host[64] = DEFAULT_HOST;
static ent_t s_ent[RAM_TILES];
static req_t s_pending[MAX_PENDING];
static int s_npending;
static SemaphoreHandle_t s_mx;
static QueueHandle_t s_q;
static volatile uint32_t s_gen;
static uint32_t s_clock;
static volatile bool s_enabled, s_ready;
static int64_t s_list_ms = -REFRESH_MS * 2, s_fail_until_ms, s_disabled_ms;
static bool s_have_tiles;
static volatile bool s_started;  // the task runs; s_mx and s_q, once created, are kept (other threads may hold them)

static int64_t now_ms(void) { return esp_timer_get_time() / 1000; }

// Tiles that cannot be had (HTTP 404, or a PNG that does not decode) are not asked for again for a while: without this the radar
// repaint would request the same bad tile every cycle. s_mx held.
#define NEG_N 24
#define NEG_TTL_MS (2 * 60 * 1000)
typedef struct { req_t r; int64_t until_ms; } neg_t;
static neg_t s_neg[NEG_N];
static int s_neg_next;
static weather_diag_t s_diag;  // guarded by s_mx

static bool neg_cached(const req_t *r)
{
    const int64_t now = now_ms();
    for (int i = 0; i < NEG_N; i++)
        if (s_neg[i].until_ms > now && s_neg[i].r.t == r->t && s_neg[i].r.z == r->z && s_neg[i].r.x == r->x && s_neg[i].r.y == r->y)
            return true;
    return false;
}

static void neg_add(const req_t *r)
{
    xSemaphoreTake(s_mx, portMAX_DELAY);
    s_neg[s_neg_next] = (neg_t){*r, now_ms() + NEG_TTL_MS};
    s_neg_next = (s_neg_next + 1) % NEG_N;
    xSemaphoreGive(s_mx);
}

static void diag_count(uint32_t *counter)
{
    xSemaphoreTake(s_mx, portMAX_DELAY);
    (*counter)++;
    xSemaphoreGive(s_mx);
}

// ---------- RAM cache (s_mx held) ----------
static const uint8_t *cache_find(uint32_t t, int z, int x, int y)
{
    for (int i = 0; i < RAM_TILES; i++)
        if (s_ent[i].g && s_ent[i].t == t && s_ent[i].z == z && s_ent[i].x == x && s_ent[i].y == y) {
            s_ent[i].used = ++s_clock;
            return s_ent[i].g;
        }
    return NULL;
}

// The newest cached tile of the same place from another frame: shown while the exact one downloads, so a new frame does not blank
// the overlay. s_mx held.
static const uint8_t *cache_find_other_frame(uint32_t t, int z, int x, int y)
{
    const uint8_t *best = NULL;
    uint32_t best_t = 0;
    for (int i = 0; i < RAM_TILES; i++)
        if (s_ent[i].g && s_ent[i].t != t && s_ent[i].z == z && s_ent[i].x == x && s_ent[i].y == y && s_ent[i].t >= best_t) {
            best = s_ent[i].g;
            best_t = s_ent[i].t;
        }
    return best;
}

static bool is_pending(const req_t *r)
{
    for (int i = 0; i < s_npending; i++)
        if (s_pending[i].t == r->t && s_pending[i].z == r->z && s_pending[i].x == r->x && s_pending[i].y == r->y) return true;
    return false;
}

// NULL when the tile is not in the cache; *hopeless is set when it will not come (negative cache), so the picture is as complete as it gets.
// *stale is set when the returned tile belongs to another frame (the exact one is requested): the caller keeps the picture incomplete.
static const uint8_t *tile_get(uint32_t t, int z, int x, int y, bool *hopeless, bool *stale)
{
    const uint8_t *p = cache_find(t, z, x, y);
    *stale = false;
    if (p || !s_ready || !s_enabled) return p;
    req_t r = {t, z, x, y};
    if (neg_cached(&r)) { *hopeless = true; return NULL; }
    if (!is_pending(&r) && s_npending < MAX_PENDING) {
        s_pending[s_npending++] = r;
        if (xQueueSend(s_q, &r, 0) != pdTRUE) {  // never queued: it must not stay "pending" and block later requests
            s_npending--;
            s_diag.queue_full++;
        }
    }
    p = cache_find_other_frame(t, z, x, y);
    if (p) { *stale = true; s_diag.stale_used++; }
    return p;
}

static void pending_remove(const req_t *r)
{
    xSemaphoreTake(s_mx, portMAX_DELAY);
    for (int i = 0; i < s_npending; i++)
        if (s_pending[i].t == r->t && s_pending[i].z == r->z && s_pending[i].x == r->x && s_pending[i].y == r->y) {
            s_pending[i] = s_pending[--s_npending];
            break;
        }
    xSemaphoreGive(s_mx);
}

static void free_all_tiles(void)
{
    xSemaphoreTake(s_mx, portMAX_DELAY);
    for (int i = 0; i < RAM_TILES; i++) {
        heap_caps_free(s_ent[i].g);
        s_ent[i].g = NULL;
    }
    s_have_tiles = false;
    xSemaphoreGive(s_mx);
    ESP_LOGI(TAG, "tiles freed");
}

static void insert_tile(const req_t *r, uint8_t *g)
{
    xSemaphoreTake(s_mx, portMAX_DELAY);
    if (!s_enabled) {  // switched off while this tile was downloading
        xSemaphoreGive(s_mx);
        heap_caps_free(g);
        return;
    }
    int slot = -1;
    uint32_t oldest = UINT32_MAX;
    for (int i = 0; i < RAM_TILES; i++) {
        if (!s_ent[i].g) { slot = i; break; }
        if (s_ent[i].used < oldest) { oldest = s_ent[i].used; slot = i; }
    }
    heap_caps_free(s_ent[slot].g);  // evicts the least recently used tile when the cache is full
    s_ent[slot] = (ent_t){r->t, r->z, r->x, r->y, g, ++s_clock};
    s_have_tiles = true;
    xSemaphoreGive(s_mx);
    s_gen++;
}

// ---------- RGBA -> intensity ----------
// 0 = no echo, 1..60 faint, 70..140 rain (blues), 150..255 heavy (yellow -> orange -> red -> dark red)
static uint8_t intensity(uint8_t r, uint8_t g, uint8_t b, uint8_t a)
{
    if (a == 0) return 0;
    if (a < 255) {  // faint echoes: the alpha channel carries the strength (20..190)
        int v = 1 + ((int)a - 20) * 59 / 170;
        return (uint8_t)(v < 1 ? 1 : v > 60 ? 60 : v);
    }
    if (b > 0 && b >= g && r <= 136) {  // blue family, dark (g 71) to light (g 221)
        int t = ((int)g - 71) * 100 / 150;
        t = t < 0 ? 0 : t > 100 ? 100 : t;
        return (uint8_t)(70 + t * 70 / 100);
    }
    if (b == 0 && r >= 118) {  // yellow (g 238) -> orange (g 68) with r 255, then red -> dark red with falling r
        int w;
        if (r == 255) {
            int gg = g > 238 ? 238 : g < 68 ? 68 : g;
            w = (238 - gg) * 70 / 170;
        } else {
            w = 70 + (255 - r) * 30 / 137;
        }
        return (uint8_t)(150 + w * 105 / 100);
    }
    return 200;
}

// ---------- PNG -> 128x128 intensity ----------
static uint8_t *s_rgba;  // 256 KB scratch, owned by the task

static uint8_t *decode_png(const uint8_t *data, size_t len)
{
    png_image img;
    memset(&img, 0, sizeof(img));
    img.version = PNG_IMAGE_VERSION;
    if (!png_image_begin_read_from_memory(&img, data, len)) return NULL;
    if (img.width != TILE || img.height != TILE) { png_image_free(&img); return NULL; }
    img.format = PNG_FORMAT_RGBA;
    uint8_t *out = heap_caps_malloc(GRID * GRID, MALLOC_CAP_SPIRAM);
    if (!out || !png_image_finish_read(&img, NULL, s_rgba, 0, NULL)) {
        heap_caps_free(out);
        png_image_free(&img);
        return NULL;
    }
    png_image_free(&img);
    for (int y = 0; y < GRID; y++) {
        for (int x = 0; x < GRID; x++) {
            uint8_t m = 0;
            for (int j = 0; j < 4; j++) {  // 2x2 block: keep the strongest echo
                const uint8_t *p = s_rgba + (((y * 2 + (j >> 1)) * TILE) + x * 2 + (j & 1)) * 4;
                uint8_t v = intensity(p[0], p[1], p[2], p[3]);
                if (v > m) m = v;
            }
            out[y * GRID + x] = m;
        }
    }
    return out;
}

// ---------- HTTP ----------
typedef struct { uint8_t *buf; size_t len, cap; bool overflow; } body_t;

static esp_err_t http_event(esp_http_client_event_t *e)
{
    body_t *b = e->user_data;
    if (e->event_id == HTTP_EVENT_ON_DATA && b) {
        if (b->len + e->data_len > b->cap) { b->overflow = true; return ESP_OK; }
        memcpy(b->buf + b->len, e->data, e->data_len);
        b->len += e->data_len;
    }
    return ESP_OK;
}

static esp_http_client_handle_t s_client;  // tile connection, kept alive between tiles
static body_t s_body;

// Returns the body length, 0 on failure. *status: HTTP status of the reply, 0 when there was none (network error, no memory).
static size_t http_get(esp_http_client_handle_t *client, const char *url, uint8_t *buf, size_t cap, bool keep, int *status)
{
    *status = 0;
    bool reused = *client != NULL;
    s_body = (body_t){buf, 0, cap, false};
retry:
    if (!*client) {
        esp_http_client_config_t cfg = {.url = url, .timeout_ms = 10000, .crt_bundle_attach = esp_crt_bundle_attach,
                                        .event_handler = http_event, .user_data = &s_body, .user_agent = USER_AGENT,
                                        .keep_alive_enable = keep};
        *client = esp_http_client_init(&cfg);
        if (!*client) return 0;
    } else {
        esp_http_client_set_url(*client, url);
    }
    esp_err_t err = esp_http_client_perform(*client);
    if (err != ESP_OK && reused) {  // an idle keep-alive connection the server has closed: one retry on a fresh one before any backoff
        ESP_LOGI(TAG, "reused connection failed (%s), retrying on a new one", esp_err_to_name(err));
        diag_count(&s_diag.conn_retries);
        esp_http_client_cleanup(*client);
        *client = NULL;
        reused = false;
        s_body = (body_t){buf, 0, cap, false};
        goto retry;
    }
    int code = esp_http_client_get_status_code(*client);
    *status = err == ESP_OK ? code : 0;
    size_t n = s_body.len;
    bool bad = err != ESP_OK || code != 200 || s_body.overflow;
    if (bad) ESP_LOGW(TAG, "GET failed: %s HTTP %d", esp_err_to_name(err), code);
    if (bad || !keep) {
        esp_http_client_cleanup(*client);
        *client = NULL;
    }
    return bad ? 0 : n;
}

static bool refresh_list(uint8_t *buf)
{
    esp_http_client_handle_t c = NULL;
    int status;
    size_t n = http_get(&c, API_URL, buf, MAX_PNG - 1, false, &status);
    if (!n) return false;
    buf[n] = 0;
    cJSON *j = cJSON_Parse((const char *)buf);
    cJSON *past = j ? cJSON_GetObjectItem(cJSON_GetObjectItem(j, "radar"), "past") : NULL;
    int cnt = cJSON_IsArray(past) ? cJSON_GetArraySize(past) : 0;
    if (cnt <= 0) {
        ESP_LOGW(TAG, "frame list has no radar frames: keeping the %d known", s_nfr);
        cJSON_Delete(j);
        return false;
    }
    frame_t fr[WX_FRAMES];
    int k = 0;
    for (int i = cnt > WX_FRAMES ? cnt - WX_FRAMES : 0; i < cnt && k < WX_FRAMES; i++) {  // the newest frames, oldest first
        cJSON *it = cJSON_GetArrayItem(past, i);
        cJSON *t = cJSON_GetObjectItem(it, "time"), *p = cJSON_GetObjectItem(it, "path");
        if (!cJSON_IsNumber(t) || !cJSON_IsString(p) || strlen(p->valuestring) >= sizeof(fr[0].path)) continue;
        if (!(t->valuedouble > 0 && t->valuedouble < 4e9) || p->valuestring[0] != '/') continue;  // untrusted: a time, a path for the URL
        fr[k].t = (uint32_t)t->valuedouble;
        strlcpy(fr[k].path, p->valuestring, sizeof(fr[k].path));
        k++;
    }
    if (k == 0) {  // nothing usable: an empty list must not replace frames that still work
        ESP_LOGW(TAG, "frame list: %d entries, none valid: keeping the %d known frames", cnt, s_nfr);
        diag_count(&s_diag.list_rejected);
        cJSON_Delete(j);
        return false;
    }
    cJSON *h = cJSON_GetObjectItem(j, "host");
    xSemaphoreTake(s_mx, portMAX_DELAY);
    if (cJSON_IsString(h) && strlen(h->valuestring) < sizeof(s_host) && !strncmp(h->valuestring, "https://", 8))
        strlcpy(s_host, h->valuestring, sizeof(s_host));
    memcpy(s_fr, fr, sizeof(fr[0]) * k);
    s_nfr = k;
    xSemaphoreGive(s_mx);
    cJSON_Delete(j);
    s_gen++;
    ESP_LOGI(TAG, "%d radar frames, newest %u", k, k ? (unsigned)fr[k - 1].t : 0);
    return true;
}

// false = a network / server problem (the caller backs off); true = the tile is handled: *out holds it, or NULL when there is none
// (the frame is gone, HTTP 404, or the PNG does not decode: the last two are remembered in the negative cache)
static bool fetch_tile(const req_t *r, uint8_t *netbuf, uint8_t **out)
{
    char url[160];
    xSemaphoreTake(s_mx, portMAX_DELAY);
    const char *path = NULL;
    for (int i = 0; i < s_nfr; i++)
        if (s_fr[i].t == r->t) path = s_fr[i].path;
    if (!path) { xSemaphoreGive(s_mx); return true; }  // the frame is gone (list refreshed): nothing to do
    snprintf(url, sizeof(url), "%s%s/256/%d/%d/%d/2/0_0.png", s_host, path, r->z, r->x, r->y);
    xSemaphoreGive(s_mx);
    int status;
    size_t n = http_get(&s_client, url, netbuf, MAX_PNG, true, &status);
    if (!n) {
        if (status == 404) {  // this tile does not exist; the server itself is fine
            diag_count(&s_diag.tiles_404);
            neg_add(r);
            return true;
        }
        diag_count(&s_diag.net_errors);
        return false;
    }
    *out = decode_png(netbuf, n);
    if (!*out) {
        ESP_LOGW(TAG, "tile %d/%d/%d: decode failed (%u bytes), not asked again for %d s", r->z, r->x, r->y, (unsigned)n, NEG_TTL_MS / 1000);
        diag_count(&s_diag.decode_fail);
        neg_add(r);
    } else {
        diag_count(&s_diag.tiles_ok);
        int nz = 0, mx = 0;
        for (int i = 0; i < 128 * 128; i++) if ((*out)[i]) { nz++; if ((*out)[i] > mx) mx = (*out)[i]; }
        ESP_LOGD(TAG, "tile %d/%d/%d ok: %u bytes, %d echo px, max %d", r->z, r->x, r->y, (unsigned)n, nz, mx);
    }
    return true;
}

// ---------- task ----------
static void wx_task(void *arg)
{
    uint8_t *netbuf = heap_caps_malloc(MAX_PNG, MALLOC_CAP_SPIRAM);
    s_rgba = heap_caps_malloc(TILE * TILE * 4, MALLOC_CAP_SPIRAM);
    if (!netbuf || !s_rgba) {
        ESP_LOGE(TAG, "no PSRAM for the download buffers: weather overlay disabled (weather_start may be called again)");
        heap_caps_free(netbuf);
        heap_caps_free(s_rgba);
        s_rgba = NULL;
        s_started = false;
        vTaskDelete(NULL);
        return;
    }
    s_ready = true;
    for (;;) {
        const int64_t now = now_ms();
        if (!s_enabled) {
            if (s_have_tiles && now - s_disabled_ms > FREE_AFTER_MS) free_all_tiles();
            if (s_client) { esp_http_client_cleanup(s_client); s_client = NULL; }
        } else if ((s_nfr == 0 || now - s_list_ms > REFRESH_MS) && now >= s_fail_until_ms) {
            if (refresh_list(netbuf)) s_list_ms = now;
            else s_fail_until_ms = now + BACKOFF_MS;  // offline or the API is down: try again in a minute
        }
        req_t r;
        if (xQueueReceive(s_q, &r, pdMS_TO_TICKS(s_enabled ? 20000 : 60000)) != pdTRUE || r.z < 0) continue;
        if (!s_enabled || now_ms() < s_fail_until_ms) {
            pending_remove(&r);
            continue;
        }
        uint8_t *g = NULL;
        if (!fetch_tile(&r, netbuf, &g)) {
            s_fail_until_ms = now_ms() + BACKOFF_MS;
            // drop what is queued: it would fail the same way, the radar asks again on its next repaint
            req_t q;
            while (xQueueReceive(s_q, &q, 0) == pdTRUE) pending_remove(&q);
        } else if (g) {
            insert_tile(&r, g);
        }
        pending_remove(&r);
    }
}

// ---------- public API ----------
esp_err_t weather_start(void)
{
    if (s_started) return ESP_OK;
    // the mutex and the queue stay once created (other threads may already use them); a retry reuses them
    if (!s_mx) s_mx = xSemaphoreCreateMutex();
    if (!s_q) s_q = xQueueCreate(MAX_PENDING + 4, sizeof(req_t));
    if (!s_mx || !s_q) {
        ESP_LOGE(TAG, "no memory for the %s", s_mx ? "queue" : "mutex");
        return ESP_ERR_NO_MEM;
    }
    s_started = true;
    // No flash writes in this task, so its stack can live in PSRAM (internal RAM is scarce); libpng + TLS need a roomy one.
    if (xTaskCreatePinnedToCoreWithCaps(wx_task, "weather", 16384, NULL, 2, NULL, 0, MALLOC_CAP_SPIRAM) != pdPASS) {
        ESP_LOGE(TAG, "task creation failed");
        s_started = false;
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

static void wake(void)
{
    if (!s_q) return;
    req_t w = {0, -1, 0, 0};
    xQueueSend(s_q, &w, 0);
}

void weather_set_enabled(bool on)
{
    if (on == s_enabled) return;
    if (on) s_fail_until_ms = 0;
    else s_disabled_ms = now_ms();
    s_enabled = on;
    wake();
}

int weather_frame_count(void) { return s_nfr; }

uint32_t weather_frame_time(int idx)
{
    uint32_t t = 0;
    if (!s_mx) return 0;
    xSemaphoreTake(s_mx, portMAX_DELAY);
    if (idx >= 0 && idx < s_nfr) t = s_fr[idx].t;
    xSemaphoreGive(s_mx);
    return t;
}

uint32_t weather_generation(void) { return s_gen; }

void weather_diag_get(weather_diag_t *out)
{
    memset(out, 0, sizeof(*out));
    if (!s_mx) return;
    xSemaphoreTake(s_mx, portMAX_DELAY);
    *out = s_diag;
    xSemaphoreGive(s_mx);
}

// ---------- rendering ----------
// Same projection as components/maptiles (Web Mercator tiles under the radar's azimuthal-equidistant scale), kept in step with it.
typedef struct { int z; double Xc, Yc, step; } view_t;

static bool view_for(view_t *v, double lat, double lon, float px_per_nm)
{
    if (px_per_nm <= 0 || fabs(lat) > 80.0) return false;
    const double cosl = cos(lat * M_PI / 180.0);
    const double mpp_need = 1852.0 / px_per_nm;  // meters per screen pixel
    int z = (int)lround(log2(156543.03392 * cosl / mpp_need));
    if (z < 2) z = 2;
    if (z > MAX_Z) z = MAX_Z;  // the server has nothing finer: the picture simply gets blocky when zoomed in
    const double world = (double)(1 << z) * TILE;
    const double lr = lat * M_PI / 180.0;
    v->z = z;
    v->Xc = (lon + 180.0) / 360.0 * world;
    v->Yc = (1.0 - log(tan(lr) + 1.0 / cos(lr)) / M_PI) / 2.0 * world;
    v->step = mpp_need / (156543.03392 * cosl / (double)(1 << z));  // tile pixels per screen pixel
    return true;
}

#define AZ_MIN_NM 100.0f
#define AZ_STEP 8
#define NM_PER_RAD_F 3440.065f

typedef struct { float lat0, lon0, sl0, cl0, px_per_nm, world, Xc, Yc; } az_t;

static void az_node(const az_t *a, float dx, float dy, float *oX, float *oY)
{
    const float x = dx / a->px_per_nm / NM_PER_RAD_F, y = -dy / a->px_per_nm / NM_PER_RAD_F;
    const float rho = hypotf(x, y);
    float lat = a->lat0, lon = a->lon0;
    if (rho > 1e-7f) {
        const float sc = sinf(rho), cc = cosf(rho);
        float s = cc * a->sl0 + y * sc * a->cl0 / rho;
        if (s > 1) s = 1;
        if (s < -1) s = -1;
        lat = asinf(s);
        lon = a->lon0 + atan2f(x * sc, rho * a->cl0 * cc - y * a->sl0 * sc);
    }
    const float lim = 1.4844f;
    if (lat > lim) lat = lim;
    if (lat < -lim) lat = -lim;
    float X = (lon / (2.0f * (float)M_PI) + 0.5f) * a->world;
    float Y = (1.0f - logf(tanf(lat) + 1.0f / cosf(lat)) / (float)M_PI) * 0.5f * a->world;
    float dX = X - a->Xc;
    while (dX > a->world * 0.5f) dX -= a->world;
    while (dX < -a->world * 0.5f) dX += a->world;
    *oX = dX;
    *oY = Y - a->Yc;
}

// intensity -> overlay colour: faint teal, rain green -> yellow-green, heavy yellow -> orange -> red. fg is spread into the
// 0x07E0F81F layout, al is a 5-bit alpha (0..32) already scaled by the user's opacity.
static uint8_t s_color_mode;  // weather_set_color(); the setter and weather_render() both run on the LVGL thread
static uint8_t s_color_rgb[3];

void weather_set_color(int mode, const uint8_t rgb[3])
{
    const uint8_t m = (uint8_t)(mode == WEATHER_COLOR_GRAY || mode == WEATHER_COLOR_CUSTOM ? mode : WEATHER_COLOR_RAINVIEWER);
    if (m == s_color_mode && (m != WEATHER_COLOR_CUSTOM || memcmp(rgb, s_color_rgb, sizeof(s_color_rgb)) == 0)) return;
    s_color_mode = m;
    if (rgb) memcpy(s_color_rgb, rgb, sizeof(s_color_rgb));
    ESP_LOGI(TAG, "overlay colour: mode %u, tint #%02X%02X%02X", (unsigned)m, s_color_rgb[0], s_color_rgb[1], s_color_rgb[2]);
}

// Tint modes keep the alpha curve of the palette and replace only the colour: the echo strength (LUT index) scales the brightness,
// so heavy rain is lighter (gray: towards white) and faint echoes darker.
static void tint_rgb(int i, float *r, float *g, float *b)
{
    const float t = i / 255.0f;
    if (s_color_mode == WEATHER_COLOR_GRAY) {
        *r = *g = *b = 110.0f + 145.0f * t;
        return;
    }
    const float k = 0.55f + 0.45f * t;
    *r = s_color_rgb[0] * k;
    *g = s_color_rgb[1] * k;
    *b = s_color_rgb[2] * k;
}

static void build_lut(uint32_t fg[256], uint8_t al[256], int opacity)
{
    if (opacity < 20) opacity = 20;
    if (opacity > 100) opacity = 100;
    for (int i = 0; i < 256; i++) {
        if (i == 0) { fg[0] = 0; al[0] = 0; continue; }
        float r, g, b, a;
        if (i <= 60) {
            const float t = i / 60.0f;
            r = 20; g = 110; b = 85;
            a = 0.12f + 0.18f * t;
        } else if (i <= 140) {
            const float t = (i - 61) / 79.0f;
            r = 40 + 160 * t; g = 200 + 30 * t; b = 90 - 40 * t;
            a = 0.40f + 0.15f * t;
        } else {
            float t = (i - 150) / 105.0f;
            if (t < 0) t = 0;
            if (t < 0.5f) {  // yellow -> orange
                const float u = t / 0.5f;
                r = 255; g = 225 - 85 * u; b = 40 - 40 * u;
            } else {         // orange -> red
                const float u = (t - 0.5f) / 0.5f;
                r = 255; g = 140 - 100 * u; b = 30 * u;
            }
            a = 0.55f + 0.30f * t;
        }
        if (s_color_mode != WEATHER_COLOR_RAINVIEWER) tint_rgb(i, &r, &g, &b);
        a *= opacity / 100.0f;
        int ai = (int)(a * 32.0f + 0.5f);
        if (ai < 1) ai = 1;
        if (ai > 32) ai = 32;
        const uint16_t c = (uint16_t)((((int)r >> 3) << 11) | (((int)g >> 2) << 5) | ((int)b >> 3));
        fg[i] = ((uint32_t)c | ((uint32_t)c << 16)) & 0x07E0F81F;
        al[i] = (uint8_t)ai;
    }
}

static inline uint16_t blend(uint16_t d, uint32_t fg, uint32_t a)
{
    uint32_t bg = ((uint32_t)d | ((uint32_t)d << 16)) & 0x07E0F81F;
    uint32_t r = ((bg * (32 - a) + fg * a) >> 5) & 0x07E0F81F;
    return (uint16_t)(r | (r >> 16));
}

void weather_render(uint16_t *dst, int w, int cx, int cy, int radius_px, double lat, double lon, float px_per_nm, int frame_idx,
                    int opacity, bool *complete)
{
    if (complete) *complete = true;
    view_t v;
    if (!s_ready || !s_enabled || !view_for(&v, lat, lon, px_per_nm)) return;
    xSemaphoreTake(s_mx, portMAX_DELAY);
    if (s_nfr == 0) {
        xSemaphoreGive(s_mx);
        if (complete) *complete = false;
        return;
    }
    if (frame_idx < 0) frame_idx = 0;
    if (frame_idx >= s_nfr) frame_idx = s_nfr - 1;
    const uint32_t ft = s_fr[frame_idx].t;
    xSemaphoreGive(s_mx);

    uint32_t fg[256];
    uint8_t al[256];
    build_lut(fg, al, opacity);
    const int z = v.z;
    const int ntiles = 1 << z;
    bool missing = false;

    if (radius_px / px_per_nm >= AZ_MIN_NM) {  // wide view: each pixel goes back to Mercator through a coarse grid
        az_t az;
        az.lat0 = (float)(lat * M_PI / 180.0);
        az.lon0 = (float)(lon * M_PI / 180.0);
        az.sl0 = sinf(az.lat0);
        az.cl0 = cosf(az.lat0);
        az.px_per_nm = px_per_nm;
        az.world = (float)((double)(1 << z) * TILE);
        az.Xc = (float)v.Xc;
        az.Yc = (float)v.Yc;
        const int x0 = cx - radius_px - 1, y0 = cy - radius_px - 1;
        const int NG = (2 * radius_px + 2) / AZ_STEP + 3;
        float *nodes = heap_caps_malloc((size_t)NG * NG * 2 * sizeof(float), MALLOC_CAP_SPIRAM);
        if (!nodes) {
            if (complete) *complete = false;  // nothing was drawn: the radar must repaint later, not treat it as done
            ESP_LOGW(TAG, "no PSRAM for the wide-view grid (%u bytes)", (unsigned)((size_t)NG * NG * 2 * sizeof(float)));
            return;
        }
        for (int j = 0; j < NG; j++)
            for (int i = 0; i < NG; i++) {
                float dX, dY;
                az_node(&az, (float)(x0 + i * AZ_STEP - cx), (float)(y0 + j * AZ_STEP - cy), &dX, &dY);
                nodes[(j * NG + i) * 2] = dX;
                nodes[(j * NG + i) * 2 + 1] = dY;
            }
        xSemaphoreTake(s_mx, portMAX_DELAY);
        const uint8_t *curt = NULL;
        int ctx = INT32_MIN, cty = INT32_MIN;
        for (int y = cy - radius_px; y <= cy + radius_px; y++) {
            if (y < 0 || y >= w) continue;
            const int dy = y - cy;
            const int half = (int)sqrtf((float)(radius_px * radius_px - dy * dy));
            const int j = (y - y0) / AZ_STEP;
            const float v1 = (float)((y - y0) - j * AZ_STEP) * (1.0f / AZ_STEP), v0 = 1.0f - v1;
            uint16_t *row = dst + y * w;
            for (int x = cx - half; x <= cx + half; x++) {
                if (x < 0 || x >= w) continue;
                const int i = (x - x0) / AZ_STEP;
                const float u1 = (float)((x - x0) - i * AZ_STEP) * (1.0f / AZ_STEP), u0 = 1.0f - u1;
                const float *n00 = &nodes[(j * NG + i) * 2], *n10 = n00 + 2, *n01 = n00 + NG * 2, *n11 = n01 + 2;
                const float w00 = u0 * v0, w10 = u1 * v0, w01 = u0 * v1, w11 = u1 * v1;
                float X = az.Xc + n00[0] * w00 + n10[0] * w10 + n01[0] * w01 + n11[0] * w11;
                const float Y = az.Yc + n00[1] * w00 + n10[1] * w10 + n01[1] * w01 + n11[1] * w11;
                if (X < 0) X += az.world;
                if (X >= az.world) X -= az.world;
                if (Y < 0 || Y >= az.world) continue;
                const int tx = (int)X >> 8, ty = (int)Y >> 8;
                if (tx != ctx || ty != cty) {
                    ctx = tx;
                    cty = ty;
                    bool hopeless = false, stale = false;
                    curt = tile_get(ft, z, tx % ntiles, ty, &hopeless, &stale);
                    if (stale || (!curt && !hopeless)) missing = true;
                }
                if (!curt) continue;
                const uint8_t iv = curt[(((int)Y & (TILE - 1)) >> 1) * GRID + (((int)X & (TILE - 1)) >> 1)];
                if (iv) row[x] = blend(row[x], fg[iv], al[iv]);
            }
        }
        xSemaphoreGive(s_mx);
        heap_caps_free(nodes);
        if (complete) *complete = !missing;
        return;
    }

    const float step = (float)v.step;
    const int tx0 = (int)floor(v.Xc / TILE), ty0 = (int)floor(v.Yc / TILE);
    const float relX = (float)(v.Xc - (double)tx0 * TILE), relY = (float)(v.Yc - (double)ty0 * TILE);
    xSemaphoreTake(s_mx, portMAX_DELAY);
    const uint8_t *cur = NULL;
    int cur_tx = INT32_MIN, cur_ty = INT32_MIN;
    for (int y = cy - radius_px; y <= cy + radius_px; y++) {
        if (y < 0 || y >= w) continue;
        const int dy = y - cy;
        const int half = (int)sqrtf((float)(radius_px * radius_px - dy * dy));
        const float Yp = relY + dy * step;
        const int ty_off = (int)floorf(Yp / TILE);
        const int ty = ty0 + ty_off;
        const int ly = ((int)(Yp - ty_off * (float)TILE) & (TILE - 1)) >> 1;
        if (ty < 0 || ty >= ntiles) continue;
        uint16_t *row = dst + y * w;
        for (int x = cx - half; x <= cx + half; x++) {
            if (x < 0 || x >= w) continue;
            const float Xp = relX + (x - cx) * step;
            const int tx_off = (int)floorf(Xp / TILE);
            const int tx = tx0 + tx_off;
            if (tx != cur_tx || ty != cur_ty) {
                cur_tx = tx;
                cur_ty = ty;
                bool hopeless = false, stale = false;
                cur = tile_get(ft, z, ((tx % ntiles) + ntiles) % ntiles, ty, &hopeless, &stale);
                if (stale || (!cur && !hopeless)) missing = true;
            }
            if (!cur) continue;
            const int lx = ((int)(Xp - tx_off * (float)TILE) & (TILE - 1)) >> 1;
            const uint8_t iv = cur[ly * GRID + lx];
            if (iv) row[x] = blend(row[x], fg[iv], al[iv]);
        }
    }
    xSemaphoreGive(s_mx);
    if (complete) *complete = !missing;
}
