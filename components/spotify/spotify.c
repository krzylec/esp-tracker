// Spotify "now playing" client: OAuth Authorization Code + PKCE (no client secret on the device),
// player polling, playback commands and album cover download/decoding.
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include <stdarg.h>
#include "spotify.h"
#include "wifi_mgr.h"
#include "esp_http_client.h"
#include "esp_crt_bundle.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_random.h"
#include "esp_heap_caps.h"
#include "cJSON.h"
#include "esp_jpeg_dec.h"
#include "mbedtls/sha256.h"
#include "mbedtls/base64.h"
#include "nvs.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"

static const char *TAG = "spotify";

#define SCOPES "user-read-playback-state user-modify-playback-state"
#define MAX_JSON (96 * 1024)
#define MAX_IMG (160 * 1024)
#define ART_MAX_BYTES (320 * 320 * 2)

static SemaphoreHandle_t s_mx;
static TaskHandle_t s_task;
static spotify_snapshot_t s_snap;

static char s_cid[48];
static int s_host_mode;
static char s_refresh[256];
static char s_access[512];
static int64_t s_access_exp_us;
static volatile bool s_active;
static volatile spotify_cmd_t s_cmd;

// login state
static char s_verifier[72], s_state[24], s_redirect[112];
static char s_code[512];
static volatile bool s_have_code;
static volatile bool s_do_logout;

// cover art (two buffers so LVGL can keep drawing the previous one)
static uint16_t *s_art[2];
static int s_art_i = -1;
static char s_art_url[160];

// ---------- helpers ----------
static void set_status(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void set_status(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    xSemaphoreTake(s_mx, portMAX_DELAY);
    vsnprintf(s_snap.status, sizeof(s_snap.status), fmt, ap);
    xSemaphoreGive(s_mx);
    va_end(ap);
}

static void set_error(const char *msg)
{
    xSemaphoreTake(s_mx, portMAX_DELAY);
    strlcpy(s_snap.error, msg, sizeof(s_snap.error));
    xSemaphoreGive(s_mx);
}

// The built-in LVGL fonts only have ASCII: fold common Latin letters, drop the rest.
static void fold_ascii(const char *in, char *out, size_t n)
{
    static const char *LAT1 = "AAAAAAACEEEEIIIIDNOOOOOxOUUUUYTsaaaaaaaceeeeiiiidnooooo/ouuuuyty";  // U+00C0..U+00FF
    size_t o = 0;
    const unsigned char *p = (const unsigned char *)in;
    while (*p && o + 1 < n) {
        if (*p < 0x80) { out[o++] = (char)*p++; continue; }
        uint32_t cp = 0;
        int len = (*p >> 5) == 6 ? 2 : (*p >> 4) == 14 ? 3 : (*p >> 3) == 30 ? 4 : 1;
        if (len == 2 && p[1]) cp = ((p[0] & 0x1F) << 6) | (p[1] & 0x3F);
        for (int i = 0; i < len && *p; i++) p++;
        char c = 0;
        if (cp >= 0xC0 && cp <= 0xFF) c = LAT1[cp - 0xC0];
        else switch (cp) {  // Latin Extended-A letters used in Polish and neighbouring languages
            case 0x104: c = 'A'; break; case 0x105: c = 'a'; break; case 0x106: case 0x10C: c = 'C'; break;
            case 0x107: case 0x10D: c = 'c'; break; case 0x118: case 0x11A: c = 'E'; break;
            case 0x119: case 0x11B: c = 'e'; break; case 0x141: c = 'L'; break; case 0x142: c = 'l'; break;
            case 0x143: case 0x147: c = 'N'; break; case 0x144: case 0x148: c = 'n'; break;
            case 0x15A: case 0x160: c = 'S'; break; case 0x15B: case 0x161: c = 's'; break;
            case 0x179: case 0x17B: case 0x17D: c = 'Z'; break; case 0x17A: case 0x17C: case 0x17E: c = 'z'; break;
            case 0x2019: case 0x2018: c = '\''; break; case 0x201C: case 0x201D: c = '"'; break;
            case 0x2013: case 0x2014: c = '-'; break;
            default: c = 0;
        }
        if (c) out[o++] = c;
    }
    out[o] = 0;
}

static void urlenc(const char *in, char *out, size_t n)
{
    size_t o = 0;
    for (; *in && o + 4 < n; in++) {
        unsigned char c = (unsigned char)*in;
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' || c == '~')
            out[o++] = c;
        else
            o += snprintf(out + o, n - o, "%%%02X", c);
    }
    out[o] = 0;
}

static void rand_str(char *out, size_t len)
{
    static const char SET[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-._~";
    for (size_t i = 0; i < len; i++) out[i] = SET[esp_random() % (sizeof(SET) - 1)];
    out[len] = 0;
}

// ---------- NVS ----------
static void nvs_load(void)
{
    nvs_handle_t h;
    s_cid[0] = 0;
    s_refresh[0] = 0;
    s_host_mode = 0;
    if (nvs_open("tracker", NVS_READONLY, &h) != ESP_OK) return;
    size_t l = sizeof(s_cid);
    if (nvs_get_str(h, "sp_cid", s_cid, &l) != ESP_OK) s_cid[0] = 0;
    l = sizeof(s_refresh);
    if (nvs_get_str(h, "sp_rt", s_refresh, &l) != ESP_OK) s_refresh[0] = 0;
    uint8_t hm = 0;
    if (nvs_get_u8(h, "sp_hm", &hm) == ESP_OK) s_host_mode = hm ? 1 : 0;
    nvs_close(h);
}

static void nvs_store_refresh(const char *rt)
{
    nvs_handle_t h;
    if (nvs_open("tracker", NVS_READWRITE, &h) != ESP_OK) return;
    if (rt && rt[0]) nvs_set_str(h, "sp_rt", rt);
    else nvs_erase_key(h, "sp_rt");
    nvs_commit(h);
    nvs_close(h);
}

bool spotify_config_get(char client_id[48], int *host_mode)
{
    xSemaphoreTake(s_mx, portMAX_DELAY);
    strlcpy(client_id, s_cid, 48);
    if (host_mode) *host_mode = s_host_mode;
    xSemaphoreGive(s_mx);
    return client_id[0] != 0;
}

esp_err_t spotify_config_set(const char *client_id, int host_mode)
{
    if (!client_id || strlen(client_id) > 40) return ESP_ERR_INVALID_ARG;
    for (const char *c = client_id; *c; c++)
        if (!((*c >= '0' && *c <= '9') || (*c >= 'a' && *c <= 'f') || (*c >= 'A' && *c <= 'F') || *c == '-')) return ESP_ERR_INVALID_ARG;
    nvs_handle_t h;
    esp_err_t err = nvs_open("tracker", NVS_READWRITE, &h);
    if (err != ESP_OK) return err;
    if (client_id[0]) err = nvs_set_str(h, "sp_cid", client_id);
    else { err = nvs_erase_key(h, "sp_cid"); if (err == ESP_ERR_NVS_NOT_FOUND) err = ESP_OK; }
    if (err == ESP_OK) err = nvs_set_u8(h, "sp_hm", host_mode ? 1 : 0);
    if (err == ESP_OK) err = nvs_commit(h);
    nvs_close(h);
    if (err != ESP_OK) return err;
    xSemaphoreTake(s_mx, portMAX_DELAY);
    bool changed = strcmp(s_cid, client_id) != 0;
    strlcpy(s_cid, client_id, sizeof(s_cid));
    s_host_mode = host_mode ? 1 : 0;
    s_snap.configured = s_cid[0] != 0;
    xSemaphoreGive(s_mx);
    if (changed) s_do_logout = true;  // a token belongs to one Client ID
    if (s_task) xTaskNotifyGive(s_task);
    return ESP_OK;
}

void spotify_link_host(char out[40])
{
    int hm;
    char cid[48];
    spotify_config_get(cid, &hm);
    wifi_status_t w;
    wifi_mgr_get_status(&w);
    if (hm == 1 && w.ip[0]) strlcpy(out, w.ip, 40);
    else strlcpy(out, "tracker.local", 40);
}

// ---------- HTTP ----------
// Performs a request and returns the status code (or -1). The body is allocated in PSRAM; the caller frees it.
static int http_req(esp_http_client_method_t m, const char *url, const char *bearer, const char *ctype, const char *body,
                    uint8_t **out, size_t *outlen, size_t cap)
{
    if (out) *out = NULL;
    if (outlen) *outlen = 0;
    esp_http_client_config_t cfg = {.url = url, .timeout_ms = 12000, .crt_bundle_attach = esp_crt_bundle_attach,
                                    .buffer_size = 2048, .buffer_size_tx = 1536, .method = m, .user_agent = "esp-tracker/1.0"};
    esp_http_client_handle_t c = esp_http_client_init(&cfg);
    if (!c) return -1;
    char auth[560];
    if (bearer) {
        snprintf(auth, sizeof(auth), "Bearer %s", bearer);
        esp_http_client_set_header(c, "Authorization", auth);
    }
    if (ctype) esp_http_client_set_header(c, "Content-Type", ctype);
    int blen = body ? (int)strlen(body) : 0;
    int status = -1;
    uint8_t *buf = NULL;
    int total = 0;
    if (esp_http_client_open(c, blen) != ESP_OK) goto done;
    if (blen && esp_http_client_write(c, body, blen) != blen) goto done;
    int clen = esp_http_client_fetch_headers(c);
    status = esp_http_client_get_status_code(c);
    if (!out || clen == 0) goto done;
    {
        int bcap = clen > 0 ? clen + 1 : 8192;
        if ((size_t)bcap > cap) { status = -2; goto done; }
        buf = heap_caps_malloc(bcap, MALLOC_CAP_SPIRAM);
        if (!buf) { status = -1; goto done; }
        for (;;) {
            if (total + 1 >= bcap) {
                int n2 = bcap * 2;
                if ((size_t)n2 > cap) { status = -2; total = 0; break; }
                uint8_t *nb = heap_caps_realloc(buf, n2, MALLOC_CAP_SPIRAM);
                if (!nb) { status = -1; total = 0; break; }
                buf = nb;
                bcap = n2;
            }
            int r = esp_http_client_read(c, (char *)buf + total, bcap - 1 - total);
            if (r < 0) { status = -1; total = 0; break; }
            if (r == 0) break;
            total += r;
        }
        if (total > 0) { buf[total] = 0; *out = buf; if (outlen) *outlen = total; buf = NULL; }
    }
done:
    free(buf);
    esp_http_client_close(c);
    esp_http_client_cleanup(c);
    return status;
}

// ---------- OAuth ----------
static void clear_login(void)
{
    s_refresh[0] = 0;
    s_access[0] = 0;
    s_access_exp_us = 0;
    nvs_store_refresh("");
    xSemaphoreTake(s_mx, portMAX_DELAY);
    s_snap.logged_in = false;
    s_snap.have_item = false;
    s_snap.playing = false;
    s_snap.title[0] = s_snap.artist[0] = s_snap.album[0] = 0;
    s_art_url[0] = 0;
    xSemaphoreGive(s_mx);
}

// Handles the token endpoint reply. Returns true on success.
static bool token_reply(int status, uint8_t *body)
{
    bool ok = false;
    cJSON *j = body ? cJSON_Parse((char *)body) : NULL;
    if (status == 200 && j) {
        cJSON *at = cJSON_GetObjectItem(j, "access_token"), *ex = cJSON_GetObjectItem(j, "expires_in");
        cJSON *rt = cJSON_GetObjectItem(j, "refresh_token");
        if (cJSON_IsString(at) && strlen(at->valuestring) < sizeof(s_access)) {
            strlcpy(s_access, at->valuestring, sizeof(s_access));
            s_access_exp_us = esp_timer_get_time() + (int64_t)(cJSON_IsNumber(ex) ? ex->valueint : 3600) * 1000000LL - 60000000LL;
            if (cJSON_IsString(rt) && rt->valuestring[0] && strlen(rt->valuestring) < sizeof(s_refresh) &&
                strcmp(rt->valuestring, s_refresh)) {
                strlcpy(s_refresh, rt->valuestring, sizeof(s_refresh));
                nvs_store_refresh(s_refresh);
            }
            ok = true;
        }
    } else if (j) {
        cJSON *d = cJSON_GetObjectItem(j, "error_description");
        cJSON *e = cJSON_GetObjectItem(j, "error");
        char msg[64];
        snprintf(msg, sizeof(msg), "%s", cJSON_IsString(d) ? d->valuestring : cJSON_IsString(e) ? e->valuestring : "login failed");
        set_error(msg);
        ESP_LOGW(TAG, "token endpoint: HTTP %d %s", status, msg);
    } else {
        set_error(status < 0 ? "Network error during login" : "Login failed");
    }
    cJSON_Delete(j);
    return ok;
}

static bool exchange_code(void)
{
    char cid_e[96], code_e[1100], ver_e[160], red_e[260];
    urlenc(s_cid, cid_e, sizeof(cid_e));
    urlenc(s_code, code_e, sizeof(code_e));
    urlenc(s_verifier, ver_e, sizeof(ver_e));
    urlenc(s_redirect, red_e, sizeof(red_e));
    char *body = malloc(1800);
    if (!body) return false;
    snprintf(body, 1800, "grant_type=authorization_code&code=%s&redirect_uri=%s&client_id=%s&code_verifier=%s", code_e, red_e,
             cid_e, ver_e);
    uint8_t *resp;
    size_t rl;
    int st = http_req(HTTP_METHOD_POST, "https://accounts.spotify.com/api/token", NULL, "application/x-www-form-urlencoded", body,
                      &resp, &rl, 16 * 1024);
    free(body);
    bool ok = token_reply(st, resp);
    free(resp);
    s_code[0] = 0;
    s_verifier[0] = 0;
    return ok;
}

static bool refresh_access(void)
{
    if (!s_refresh[0]) return false;
    char cid_e[96], rt_e[600], body[760];
    urlenc(s_cid, cid_e, sizeof(cid_e));
    urlenc(s_refresh, rt_e, sizeof(rt_e));
    snprintf(body, sizeof(body), "grant_type=refresh_token&refresh_token=%s&client_id=%s", rt_e, cid_e);
    uint8_t *resp;
    size_t rl;
    int st = http_req(HTTP_METHOD_POST, "https://accounts.spotify.com/api/token", NULL, "application/x-www-form-urlencoded", body,
                      &resp, &rl, 16 * 1024);
    bool ok = token_reply(st, resp);
    if (!ok && st >= 400 && st < 500) {  // the refresh token was revoked or is invalid: back to logged out
        clear_login();
        set_status("Logged out - scan the QR code to log in");
    }
    free(resp);
    return ok;
}

esp_err_t spotify_begin_login(const char *redirect_uri, char *url_out, size_t url_len)
{
    if (!s_cid[0]) return ESP_ERR_INVALID_STATE;
    if (!redirect_uri || strlen(redirect_uri) >= sizeof(s_redirect)) return ESP_ERR_INVALID_ARG;
    rand_str(s_verifier, 64);
    rand_str(s_state, 16);
    strlcpy(s_redirect, redirect_uri, sizeof(s_redirect));
    unsigned char hash[32], b64[64];
    size_t ol = 0;
    mbedtls_sha256((const unsigned char *)s_verifier, strlen(s_verifier), hash, 0);
    mbedtls_base64_encode(b64, sizeof(b64) - 1, &ol, hash, sizeof(hash));
    b64[ol] = 0;
    for (size_t i = 0; i < ol; i++) {  // base64url without padding
        if (b64[i] == '+') b64[i] = '-';
        else if (b64[i] == '/') b64[i] = '_';
    }
    while (ol && b64[ol - 1] == '=') b64[--ol] = 0;
    char cid_e[96], red_e[260], sc_e[120];
    urlenc(s_cid, cid_e, sizeof(cid_e));
    urlenc(s_redirect, red_e, sizeof(red_e));
    urlenc(SCOPES, sc_e, sizeof(sc_e));
    snprintf(url_out, url_len,
             "https://accounts.spotify.com/authorize?response_type=code&client_id=%s&scope=%s&redirect_uri=%s&state=%s"
             "&code_challenge_method=S256&code_challenge=%s",
             cid_e, sc_e, red_e, s_state, (char *)b64);
    set_error("");
    return ESP_OK;
}

esp_err_t spotify_callback(const char *code, const char *state, const char *error)
{
    if (error && error[0]) {
        char m[64];
        snprintf(m, sizeof(m), "Spotify: %s", error);
        set_error(m);
        return ESP_FAIL;
    }
    if (!code || !code[0] || strlen(code) >= sizeof(s_code)) { set_error("Missing authorization code"); return ESP_ERR_INVALID_ARG; }
    if (!state || strcmp(state, s_state) || !s_verifier[0]) { set_error("Login expired, scan the QR code again"); return ESP_ERR_INVALID_STATE; }
    strlcpy(s_code, code, sizeof(s_code));
    s_state[0] = 0;  // one use only
    s_have_code = true;
    set_error("");
    if (s_task) xTaskNotifyGive(s_task);
    return ESP_OK;
}

void spotify_logout(void)
{
    s_do_logout = true;
    if (s_task) xTaskNotifyGive(s_task);
}

// ---------- cover art ----------
static void load_cover(const char *url)
{
    uint8_t *img = NULL;
    size_t il = 0;
    int st = http_req(HTTP_METHOD_GET, url, NULL, NULL, NULL, &img, &il, MAX_IMG);
    if (st != 200 || !img) { free(img); ESP_LOGW(TAG, "cover HTTP %d", st); return; }
    jpeg_dec_config_t cfg = DEFAULT_JPEG_DEC_CONFIG();
    cfg.output_type = JPEG_PIXEL_FORMAT_RGB565_LE;
    jpeg_dec_handle_t dec = NULL;
    jpeg_dec_io_t io = {.inbuf = img, .inbuf_len = (int)il};
    jpeg_dec_header_info_t info;
    uint8_t *out = NULL;
    int outlen = 0;
    if (jpeg_dec_open(&cfg, &dec) != JPEG_ERR_OK) goto done;
    if (jpeg_dec_parse_header(dec, &io, &info) != JPEG_ERR_OK) goto done;
    if (jpeg_dec_get_outbuf_len(dec, &outlen) != JPEG_ERR_OK || outlen <= 0 || outlen > ART_MAX_BYTES) goto done;
    out = heap_caps_aligned_alloc(16, outlen, MALLOC_CAP_SPIRAM);
    if (!out) goto done;
    io.outbuf = out;
    if (jpeg_dec_process(dec, &io) != JPEG_ERR_OK) { heap_caps_free(out); out = NULL; goto done; }
    {
        int next = (s_art_i + 1) & 1;
        xSemaphoreTake(s_mx, portMAX_DELAY);
        uint16_t *old = s_art[next];  // the buffer before the one on screen: safe to free
        s_art[next] = (uint16_t *)out;
        s_art_i = next;
        s_snap.art = s_art[next];
        s_snap.art_w = info.width;
        s_snap.art_h = info.height;
        s_snap.art_gen++;
        xSemaphoreGive(s_mx);
        heap_caps_free(old);
        out = NULL;
    }
done:
    if (dec) jpeg_dec_close(dec);
    if (out) heap_caps_free(out);
    free(img);
}

// ---------- player ----------
static bool ensure_token(void)
{
    if (s_access[0] && esp_timer_get_time() < s_access_exp_us) return true;
    return refresh_access();
}

static void parse_player(const char *json)
{
    cJSON *j = cJSON_Parse(json);
    if (!j) { set_status("Unexpected reply"); return; }
    cJSON *item = cJSON_GetObjectItem(j, "item");
    cJSON *playing = cJSON_GetObjectItem(j, "is_playing");
    cJSON *prog = cJSON_GetObjectItem(j, "progress_ms");
    if (!cJSON_IsObject(item)) {
        xSemaphoreTake(s_mx, portMAX_DELAY);
        s_snap.have_item = false;
        s_snap.playing = false;
        xSemaphoreGive(s_mx);
        set_status("Nothing playing");
        cJSON_Delete(j);
        return;
    }
    char title[80] = "", artist[80] = "", album[64] = "", raw[160];
    cJSON *n = cJSON_GetObjectItem(item, "name");
    if (cJSON_IsString(n)) { strlcpy(raw, n->valuestring, sizeof(raw)); fold_ascii(raw, title, sizeof(title)); }
    cJSON *arts = cJSON_GetObjectItem(item, "artists"), *a;
    cJSON_ArrayForEach(a, arts) {
        cJSON *an = cJSON_GetObjectItem(a, "name");
        if (!cJSON_IsString(an)) continue;
        char t[80];
        fold_ascii(an->valuestring, t, sizeof(t));
        if (artist[0]) strlcat(artist, ", ", sizeof(artist));
        strlcat(artist, t, sizeof(artist));
    }
    cJSON *alb = cJSON_GetObjectItem(item, "album");
    if (!cJSON_IsObject(alb)) alb = cJSON_GetObjectItem(item, "show");  // podcasts
    char url[160] = "";
    if (cJSON_IsObject(alb)) {
        cJSON *an = cJSON_GetObjectItem(alb, "name");
        if (cJSON_IsString(an)) fold_ascii(an->valuestring, album, sizeof(album));
        int best_w = 100000;
        cJSON *im, *ims = cJSON_GetObjectItem(alb, "images");
        cJSON_ArrayForEach(im, ims) {  // smallest cover that is still at least 200 px wide
            cJSON *w = cJSON_GetObjectItem(im, "width"), *u = cJSON_GetObjectItem(im, "url");
            if (!cJSON_IsString(u) || strlen(u->valuestring) >= sizeof(url)) continue;
            int wv = cJSON_IsNumber(w) ? w->valueint : 0;
            if (wv >= 200 && wv < best_w) { best_w = wv; strlcpy(url, u->valuestring, sizeof(url)); }
        }
    }
    cJSON *dur = cJSON_GetObjectItem(item, "duration_ms");
    xSemaphoreTake(s_mx, portMAX_DELAY);
    s_snap.have_item = true;
    s_snap.playing = cJSON_IsTrue(playing);
    strlcpy(s_snap.title, title, sizeof(s_snap.title));
    strlcpy(s_snap.artist, artist, sizeof(s_snap.artist));
    strlcpy(s_snap.album, album, sizeof(s_snap.album));
    s_snap.progress_ms = cJSON_IsNumber(prog) ? prog->valueint : 0;
    s_snap.duration_ms = cJSON_IsNumber(dur) ? dur->valueint : 0;
    s_snap.fetched_ms = (uint32_t)(esp_timer_get_time() / 1000);
    xSemaphoreGive(s_mx);
    set_status("%s", cJSON_IsTrue(playing) ? "Playing" : "Paused");
    cJSON_Delete(j);
    if (url[0] && strcmp(url, s_art_url)) {
        strlcpy(s_art_url, url, sizeof(s_art_url));
        load_cover(url);
    }
}

static void poll_player(void)
{
    uint8_t *body;
    size_t bl;
    int st = http_req(HTTP_METHOD_GET, "https://api.spotify.com/v1/me/player", s_access, NULL, NULL, &body, &bl, MAX_JSON);
    if (st == 200 && body) parse_player((char *)body);
    else if (st == 204) {
        xSemaphoreTake(s_mx, portMAX_DELAY);
        s_snap.have_item = false;
        s_snap.playing = false;
        xSemaphoreGive(s_mx);
        set_status("No active device: start Spotify on a phone");
    } else if (st == 401) { s_access_exp_us = 0; }
    else if (st == 429) set_status("Rate limited, slowing down");
    else if (st == -2) set_status("Reply too large");
    else set_status("Spotify error (%d)", st);
    free(body);
}

static void run_command(spotify_cmd_t c)
{
    const char *url = NULL;
    esp_http_client_method_t m = HTTP_METHOD_PUT;
    xSemaphoreTake(s_mx, portMAX_DELAY);
    bool playing = s_snap.playing;
    xSemaphoreGive(s_mx);
    switch (c) {
    case SP_CMD_TOGGLE: url = playing ? "https://api.spotify.com/v1/me/player/pause" : "https://api.spotify.com/v1/me/player/play"; break;
    case SP_CMD_NEXT: url = "https://api.spotify.com/v1/me/player/next"; m = HTTP_METHOD_POST; break;
    case SP_CMD_PREV: url = "https://api.spotify.com/v1/me/player/previous"; m = HTTP_METHOD_POST; break;
    default: return;
    }
    int st = http_req(m, url, s_access, NULL, NULL, NULL, NULL, 0);
    if (st == 403) set_status("Controls need Spotify Premium");
    else if (st == 404) set_status("No active device: start Spotify on a phone");
    else if (st >= 400 || st < 0) set_status("Command failed (%d)", st);
}

static void spotify_task(void *arg)
{
    bool first = true;
    for (;;) {
        bool logged = s_refresh[0] != 0;
        uint32_t wait = !logged ? 30000 : s_active ? 2000 : 30000;
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(wait));

        if (s_do_logout) {
            s_do_logout = false;
            clear_login();
            set_status(s_cid[0] ? "Scan the QR code to log in" : "Add a Client ID in the panel");
            continue;
        }
        if (s_have_code) {
            s_have_code = false;
            set_status("Logging in...");
            if (exchange_code()) {
                xSemaphoreTake(s_mx, portMAX_DELAY);
                s_snap.logged_in = true;
                xSemaphoreGive(s_mx);
                set_status("Logged in");
                first = true;
            } else {
                set_status("Login failed");
            }
        }
        if (!s_refresh[0] || !s_cid[0]) continue;
        wifi_status_t w;
        wifi_mgr_get_status(&w);
        if (!w.sta_connected) { set_status("No Wi-Fi"); continue; }
        if (!ensure_token()) { if (s_refresh[0]) set_status("Cannot reach Spotify"); continue; }
        spotify_cmd_t c = s_cmd;
        s_cmd = SP_CMD_NONE;
        if (c != SP_CMD_NONE) {
            run_command(c);
            vTaskDelay(pdMS_TO_TICKS(600));  // let the player apply the change before reading it back
            poll_player();
            continue;
        }
        if (s_active || first) { poll_player(); first = false; }
    }
}

// ---------- public API ----------
void spotify_get(spotify_snapshot_t *out)
{
    xSemaphoreTake(s_mx, portMAX_DELAY);
    *out = s_snap;
    xSemaphoreGive(s_mx);
}

void spotify_set_active(bool active)
{
    s_active = active;
    if (active && s_task) xTaskNotifyGive(s_task);
}

void spotify_command(spotify_cmd_t cmd)
{
    s_cmd = cmd;
    if (s_task) xTaskNotifyGive(s_task);
}

esp_err_t spotify_start(void)
{
    s_mx = xSemaphoreCreateMutex();
    memset(&s_snap, 0, sizeof(s_snap));
    nvs_load();
    s_snap.configured = s_cid[0] != 0;
    s_snap.logged_in = s_refresh[0] != 0;
    strcpy(s_snap.status, s_cid[0] ? (s_refresh[0] ? "Connecting..." : "Scan the QR code to log in") : "Add a Client ID in the panel");
    // internal stack: this task writes NVS, which is not allowed with a stack in PSRAM
    xTaskCreate(spotify_task, "spotify", 10240, NULL, 3, &s_task);
    return ESP_OK;
}
