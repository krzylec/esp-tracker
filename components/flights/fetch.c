// Live aircraft feeds: one HTTP request to a point endpoint (adsb.lol / airplanes.live v2, or a custom tar1090-style URL) and the
// JSON reply parsed into aircraft_t. Runs in the flights task only (TLS + JSON need its large PSRAM stack).
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include "flights_internal.h"
#include "esp_http_client.h"
#include "esp_crt_bundle.h"
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "cJSON.h"

static const char *TAG = "flights";

#define MAX_BODY (768 * 1024)
#define BODY_CHUNK (64 * 1024)  // first buffer when the server sends no length (chunked)

static void copy_str(char *dst, size_t n, const cJSON *item)
{
    dst[0] = 0;
    if (!cJSON_IsString(item) || !item->valuestring) return;
    strlcpy(dst, item->valuestring, n);
    for (int i = (int)strlen(dst) - 1; i >= 0 && dst[i] == ' '; i--) dst[i] = 0;  // callsigns are space padded
}

static bool is_emergency_squawk(const char *sq)
{
    return !strcmp(sq, "7500") || !strcmp(sq, "7600") || !strcmp(sq, "7700");
}

// one entry of the "ac" array; false when it has no position
static bool parse_aircraft(const cJSON *it, aircraft_t *p)
{
    const cJSON *la = cJSON_GetObjectItem(it, "lat"), *lo = cJSON_GetObjectItem(it, "lon");
    if (!cJSON_IsNumber(la) || !cJSON_IsNumber(lo)) return false;
    memset(p, 0, sizeof(*p));
    copy_str(p->hex, sizeof(p->hex), cJSON_GetObjectItem(it, "hex"));
    copy_str(p->callsign, sizeof(p->callsign), cJSON_GetObjectItem(it, "flight"));
    copy_str(p->type, sizeof(p->type), cJSON_GetObjectItem(it, "t"));
    copy_str(p->reg, sizeof(p->reg), cJSON_GetObjectItem(it, "r"));
    copy_str(p->cat, sizeof(p->cat), cJSON_GetObjectItem(it, "category"));
    copy_str(p->squawk, sizeof(p->squawk), cJSON_GetObjectItem(it, "squawk"));
    p->lat = la->valuedouble;
    p->lon = lo->valuedouble;
    const cJSON *alt = cJSON_GetObjectItem(it, "alt_baro");
    p->alt_ft = -1;
    if (cJSON_IsNumber(alt)) p->alt_ft = (int)alt->valuedouble;
    else if (cJSON_IsString(alt) && !strcmp(alt->valuestring, "ground")) { p->alt_ft = 0; p->on_ground = true; }
    const cJSON *gs = cJSON_GetObjectItem(it, "gs"), *tr = cJSON_GetObjectItem(it, "track");
    p->gs_kn = cJSON_IsNumber(gs) ? (float)gs->valuedouble : 0;
    p->track = cJSON_IsNumber(tr) ? (float)tr->valuedouble : 0;
    const cJSON *vs = cJSON_GetObjectItem(it, "baro_rate");
    if (!cJSON_IsNumber(vs)) vs = cJSON_GetObjectItem(it, "geom_rate");
    p->vs_fpm = cJSON_IsNumber(vs) ? (int)vs->valuedouble : 0;
    const cJSON *db = cJSON_GetObjectItem(it, "dbFlags");
    if (cJSON_IsNumber(db) && ((int)db->valuedouble & 1)) p->flags |= FLIGHT_F_MILITARY;
    if (is_emergency_squawk(p->squawk)) p->flags |= FLIGHT_F_EMERGENCY;
    if (!p->callsign[0]) strlcpy(p->callsign, p->hex, sizeof(p->callsign));
    return true;
}

static int parse_body(const char *body, double clat, double clon, int view_nm, aircraft_t *out, int max)
{
    cJSON *root = cJSON_Parse(body);
    if (!root) { flights_set_status(false, "Parse error"); return -1; }
    const cJSON *ac = cJSON_GetObjectItem(root, "ac");
    if (!cJSON_IsArray(ac)) ac = cJSON_GetObjectItem(root, "aircraft");  // tar1090 / dump1090 style
    if (!cJSON_IsArray(ac)) { cJSON_Delete(root); flights_set_status(false, "Unexpected reply"); return -1; }
    int n = 0;
    const cJSON *it;
    cJSON_ArrayForEach(it, ac) {
        if (n >= max) break;
        aircraft_t *p = &out[n];
        if (!parse_aircraft(it, p)) continue;
        flights_rel_pos(clat, clon, p->lat, p->lon, &p->dist_nm, &p->brg);
        if (p->dist_nm > view_nm * 1.5f + 5) continue;  // custom feeds may return everything they know
        n++;
    }
    cJSON_Delete(root);
    return n;
}

static void build_url(char *url, size_t n, const flight_cfg_t *c, double lat, double lon, int radius)
{
    if (c->source == SRC_CUSTOM && c->custom_url[0]) {
        char tmp[96 + 40];
        strlcpy(tmp, c->custom_url, sizeof(tmp));
        // replace {lat} {lon} {r}
        char out[200] = "";
        const char *p = tmp;
        while (*p && strlen(out) < sizeof(out) - 24) {
            if (!strncmp(p, "{lat}", 5)) { snprintf(out + strlen(out), sizeof(out) - strlen(out), "%.4f", lat); p += 5; }
            else if (!strncmp(p, "{lon}", 5)) { snprintf(out + strlen(out), sizeof(out) - strlen(out), "%.4f", lon); p += 5; }
            else if (!strncmp(p, "{r}", 3)) { snprintf(out + strlen(out), sizeof(out) - strlen(out), "%d", radius); p += 3; }
            else { size_t l = strlen(out); out[l] = *p++; out[l + 1] = 0; }
        }
        strlcpy(url, out, n);
        return;
    }
    const char *host = c->source == SRC_AIRPLANES_LIVE ? "https://api.airplanes.live" : "https://api.adsb.lol";
    snprintf(url, n, "%s/v2/point/%.4f/%.4f/%d", host, lat, lon, radius);
}

// reads the whole reply into a PSRAM buffer (the caller frees it); NULL after setting an error status
static char *read_body(esp_http_client_handle_t cl)
{
    int clen = esp_http_client_fetch_headers(cl);
    int code = esp_http_client_get_status_code(cl);
    if (code != 200) {
        flights_set_status(false, code == 429 ? "Rate limited (HTTP 429)" : "HTTP error %d", code);
        return NULL;
    }
    int cap = clen > 0 ? clen + 1 : BODY_CHUNK;
    if (cap > MAX_BODY) { flights_set_status(false, "Too much data: lower radius"); return NULL; }
    char *buf = heap_caps_malloc(cap, MALLOC_CAP_SPIRAM);
    if (!buf) { flights_set_status(false, "Out of memory"); return NULL; }
    int total = 0;
    for (;;) {
        if (total + 1 >= cap) {  // unknown length (chunked): grow
            int ncap = cap * 2;
            if (ncap > MAX_BODY) { flights_set_status(false, "Too much data: lower radius"); break; }
            char *nb = heap_caps_realloc(buf, ncap, MALLOC_CAP_SPIRAM);
            if (!nb) { flights_set_status(false, "Out of memory"); break; }
            buf = nb;
            cap = ncap;
        }
        int r = esp_http_client_read(cl, buf + total, cap - 1 - total);
        if (r < 0) { flights_set_status(false, "Network error"); break; }
        if (r == 0) {
            buf[total] = 0;
            return buf;
        }
        total += r;
    }
    heap_caps_free(buf);
    return NULL;
}

int flights_fetch(double plat, double plon, int fetch_nm, double clat, double clon, int view_nm, const flight_cfg_t *c,
                  aircraft_t *out, int max)
{
    char url[200];
    build_url(url, sizeof(url), c, plat, plon, fetch_nm);
    esp_http_client_config_t cfg = {.url = url, .timeout_ms = 12000, .crt_bundle_attach = esp_crt_bundle_attach,
                                    .buffer_size = 2048, .user_agent = "esp-tracker/1.0"};
    esp_http_client_handle_t cl = esp_http_client_init(&cfg);
    if (!cl) { flights_set_status(false, "HTTP init failed"); return -1; }
    int n = -1;
    esp_err_t err = esp_http_client_open(cl, 0);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "open failed: %s", esp_err_to_name(err));
        flights_set_status(false, "Network error");
    } else {
        char *body = read_body(cl);
        if (body) {
            n = parse_body(body, clat, clon, view_nm, out, max);
            heap_caps_free(body);
        }
    }
    esp_http_client_close(cl);
    esp_http_client_cleanup(cl);
    return n;
}
