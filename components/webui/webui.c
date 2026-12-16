#include <string.h>
#include <stdlib.h>
#include <math.h>
#include "webui.h"
#include "history.h"
#include "tls_identity.h"
#include "webui_priv.h"
#include "settings.h"
#include "i18n.h"
#include "wifi_mgr.h"
#include "gps.h"
#include "flights.h"
#include "maptiles.h"
#include "vectormap.h"
#include "lvgl.h"
#include "bsp/esp-bsp.h"  // display lock and the panel window offset (debug aid /api/gap)
#include "power.h"
#include "bootguard.h"
#include "orient.h"
#include "launcher.h"
#include "touch_inject.h"
#include "analog_face.h"
#include "bg_image.h"
#include "timesync.h"
#include "ha.h"
#include "alarm.h"
#include "calfeed.h"
#include "meteo.h"
#include "flights_meteo_priv.h"   // wxw_fit_report (read-only panel hints: size cap)
#include "notify.h"
#include "weather.h"
#include "sound.h"
#include "radio.h"
#include "pcmon.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lwip/sockets.h"
#include "esp_http_server.h"
#include "esp_https_server.h"
#include "esp_wifi.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"
#include <strings.h>
#include "esp_app_desc.h"
#include "cJSON.h"
#include "esp_ota_ops.h"
#include "esp_app_format.h"
#include "ota_core.h"
#include "ota_online.h"
#include "mbedtls/base64.h"

static const char *TAG = "webui";

// Test phase: firmware updates are allowed without a panel password. Set to 1 so that updates
// require a password (recommended before the board is used outside a trusted network).
#define OTA_REQUIRE_PASSWORD 0

extern const uint8_t index_html_start[] asm("_binary_index_html_start");
extern const uint8_t index_html_end[] asm("_binary_index_html_end");


// ---------- HTTP Basic auth (only when a panel password is set) ----------
#define AUTH_FAILS_BEFORE_DELAY 5
static uint32_t s_auth_fails;  // consecutive failures; httpd is the only writer, a benign race is harmless

static bool auth_ok(httpd_req_t *req)
{
    char pw[33];
    if (!panel_password_get(pw)) return true;
    char hdr[128];
    if (httpd_req_get_hdr_value_str(req, "Authorization", hdr, sizeof(hdr)) == ESP_OK && !strncmp(hdr, "Basic ", 6)) {
        char plain[48];
        snprintf(plain, sizeof(plain), "admin:%s", pw);
        unsigned char enc[96];
        size_t ol = 0;
        if (mbedtls_base64_encode(enc, sizeof(enc) - 1, &ol, (unsigned char *)plain, strlen(plain)) == 0) {
            enc[ol] = 0;
            const char *got = hdr + 6;
            unsigned diff = (unsigned)(strlen(got) ^ ol);  // constant-time-ish compare
            for (size_t i = 0; i < ol; i++) diff |= (unsigned char)got[i] ^ enc[i];
            if (!diff) { s_auth_fails = 0; return true; }
        }
    }
    // brute-force brake: a streak of wrong passwords makes every further 401 take a second
    if (++s_auth_fails >= AUTH_FAILS_BEFORE_DELAY) {
        if (s_auth_fails == AUTH_FAILS_BEFORE_DELAY) ESP_LOGW(TAG, "%d failed panel logins in a row: answers are delayed", AUTH_FAILS_BEFORE_DELAY);
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
    httpd_resp_set_status(req, "401 Unauthorized");
    httpd_resp_set_hdr(req, "WWW-Authenticate", "Basic realm=\"ESP Tracker\"");
    httpd_resp_send(req, "Unauthorized", HTTPD_RESP_USE_STRLEN);
    return false;
}
// Anti drive-by protection: a web page on another site cannot set a custom header without a CORS preflight (which this server
// never answers), so requiring "X-Tracker" on every POST blocks cross-site requests. The Host check blocks DNS rebinding.
// Accepts exactly our own names ("tracker.local", "tracker", "localhost", optionally with :port) or a literal IPv4/IPv6 address,
// so a rebinding page (e.g. "tracker.evil.com", "1.evil.com") is rejected.
static bool host_ok(const char *h)
{
    char name[48];
    size_t n = 0;
    if (h[0] == '[') {  // [IPv6]:port
        const char *e = strchr(h, ']');
        if (!e || (size_t)(e - h) >= sizeof(name)) return false;
        n = (size_t)(e - h - 1);
        memcpy(name, h + 1, n);
        name[n] = 0;
        struct in6_addr a6;
        return inet_pton(AF_INET6, name, &a6) == 1;
    }
    const char *colon = strchr(h, ':');
    n = colon ? (size_t)(colon - h) : strlen(h);
    if (n == 0 || n >= sizeof(name)) return false;
    memcpy(name, h, n);
    name[n] = 0;
    if (!strcasecmp(name, "tracker.local") || !strcasecmp(name, "tracker") || !strcasecmp(name, "localhost")) return true;
    struct in_addr a4;
    return inet_pton(AF_INET, name, &a4) == 1;
}

// Anti drive-by protection: a web page on another site cannot set a custom header without a CORS preflight (which this server
// never answers), so requiring "X-Tracker" on every POST blocks cross-site requests. The Host check blocks DNS rebinding.
static bool request_ok(httpd_req_t *req)
{
    char host[64] = "";
    if (httpd_req_get_hdr_value_str(req, "Host", host, sizeof(host)) != ESP_OK || !host_ok(host)) {
        httpd_resp_send_err(req, HTTPD_403_FORBIDDEN, "Unknown host name");
        return false;
    }
    if (req->method == HTTP_POST || req->method == HTTP_DELETE) {
        char v[8];
        if (httpd_req_get_hdr_value_str(req, "X-Tracker", v, sizeof(v)) != ESP_OK) {
            httpd_resp_send_err(req, HTTPD_403_FORBIDDEN, "Missing X-Tracker header");
            return false;
        }
    }
    return true;
}
#define AUTH() do { if (!request_ok(req) || !auth_ok(req)) return ESP_OK; } while (0)

static esp_err_t send_json(httpd_req_t *req, cJSON *root)
{
    char *s = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!s) return httpd_resp_send_500(req);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    esp_err_t r = httpd_resp_send(req, s, HTTPD_RESP_USE_STRLEN);
    free(s);
    return r;
}

// cJSON_Parse recurses per '[' / '{' and the httpd task stack is small, so deep nesting is refused before parsing.
#define JSON_MAX_DEPTH 8
static uint32_t s_rej_deep_json, s_rej_screenshot;

static bool json_depth_ok(const char *s)
{
    int depth = 0;
    bool in_str = false;
    for (; *s; s++) {
        if (in_str) {
            if (*s == '\\' && s[1]) s++;
            else if (*s == '"') in_str = false;
        } else if (*s == '"') {
            in_str = true;
        } else if (*s == '[' || *s == '{') {
            if (++depth > JSON_MAX_DEPTH) return false;
        } else if ((*s == ']' || *s == '}') && depth > 0) {
            depth--;
        }
    }
    return true;
}

// Reads and parses the JSON request body. On failure the answer (400 / 408 / 413 / 500) has been sent already and NULL is returned:
// the caller then just returns ESP_OK.
static cJSON *read_json(httpd_req_t *req)
{
    if (req->content_len == 0) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad json");
        return NULL;
    }
    if (req->content_len > WEBUI_JSON_MAX) {
        ESP_LOGW(TAG, "request body of %u bytes refused (limit %d)", (unsigned)req->content_len, WEBUI_JSON_MAX);
        httpd_resp_send_err(req, HTTPD_413_CONTENT_TOO_LARGE, "Request too large (limit 16 KB)");
        return NULL;
    }
    char *buf = heap_caps_malloc(req->content_len + 1, MALLOC_CAP_SPIRAM);
    if (!buf) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "out of memory");
        return NULL;
    }
    size_t got = 0;
    while (got < req->content_len) {
        int n = httpd_req_recv(req, buf + got, req->content_len - got);
        if (n <= 0) {
            heap_caps_free(buf);
            httpd_resp_send_err(req, HTTPD_408_REQ_TIMEOUT, "upload interrupted");
            return NULL;
        }
        got += (size_t)n;
    }
    buf[got] = 0;
    if (!json_depth_ok(buf)) {
        heap_caps_free(buf);
        s_rej_deep_json++;
        ESP_LOGW(TAG, "request body refused: JSON nested deeper than %d levels", JSON_MAX_DEPTH);
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad json");
        return NULL;
    }
    cJSON *j = cJSON_Parse(buf);
    heap_caps_free(buf);
    if (!j) httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad json");
    return j;
}

// Answer for a failed save: a value the component refused is the client's mistake (400), anything else is ours (500).
static esp_err_t send_save_err(httpd_req_t *req, esp_err_t r, const char *what)
{
    ESP_LOGW(TAG, "%s not saved: %s", what, esp_err_to_name(r));
    if (r == ESP_ERR_INVALID_ARG) return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "A value is out of range");
    return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Saving failed");
}

static esp_err_t index_get(httpd_req_t *req)
{
    AUTH();
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    return httpd_resp_send(req, (const char *)index_html_start, index_html_end - index_html_start - 1);
}

static cJSON *settings_to_json(const settings_t *s)
{
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "wifi_ssid", s->wifi_ssid);
    cJSON_AddBoolToObject(o, "wifi_pass_set", s->wifi_pass[0] != 0);
    cJSON_AddNumberToObject(o, "lat", s->lat);
    cJSON_AddNumberToObject(o, "lon", s->lon);
    cJSON_AddNumberToObject(o, "radius_nm", s->radius_nm);
    cJSON_AddNumberToObject(o, "refresh_s", s->refresh_s);
    cJSON_AddNumberToObject(o, "brightness", s->brightness);
    cJSON_AddNumberToObject(o, "loc_source", s->loc_source);
    cJSON_AddNumberToObject(o, "rotation", s->rotation);
    cJSON_AddNumberToObject(o, "flights_demo", s->flights_demo);
    cJSON_AddNumberToObject(o, "saver_s", s->saver_s);
    return o;
}

static esp_err_t settings_get_h(httpd_req_t *req)
{
    AUTH();
    settings_t s;
    settings_get(&s);
    return send_json(req, settings_to_json(&s));
}

static void num(cJSON *j, const char *k, double *dst)
{
    cJSON *v = cJSON_GetObjectItem(j, k);
    if (cJSON_IsNumber(v)) *dst = v->valuedouble;
}
static double clampd(double v, double hi) { return v != v ? 0 : v < 0 ? 0 : v > hi ? hi : v; }  // NaN-safe
// Absent key: fine. Present: must be a number in [lo, hi]; the clamping macros below would silently turn anything else into another value.
static bool num_in_range(const cJSON *j, const char *key, double lo, double hi)
{
    const cJSON *v = cJSON_GetObjectItem(j, key);
    return !v || (cJSON_IsNumber(v) && v->valuedouble >= lo && v->valuedouble <= hi);
}
#define NUMI(j, k, field) do { cJSON *v_ = cJSON_GetObjectItem(j, k); if (cJSON_IsNumber(v_)) field = (typeof(field))clampd(v_->valuedouble, sizeof(field) == 1 ? 255.0 : 65535.0); } while (0)

static esp_err_t map_prefetch_now(int *total);  // defined with the other map handlers below

// Applies the known fields of a JSON object to a settings copy. Returns NULL, or the reason when the location is out of range
// (nothing is applied then); the other fields are range-checked by settings_update.
static const char *settings_apply_json(cJSON *j, settings_t *sp)
{
    settings_t s = *sp;
    num(j, "lat", &s.lat);
    num(j, "lon", &s.lon);
    if (!isfinite(s.lat) || !isfinite(s.lon) || fabs(s.lat) > 90.0 || fabs(s.lon) > 180.0) return "lat must be -90..90 and lon -180..180";
    NUMI(j, "radius_nm", s.radius_nm);
    NUMI(j, "refresh_s", s.refresh_s);
    NUMI(j, "brightness", s.brightness);
    NUMI(j, "loc_source", s.loc_source);
    NUMI(j, "rotation", s.rotation);
    NUMI(j, "flights_demo", s.flights_demo);
    NUMI(j, "saver_s", s.saver_s);
    *sp = s;
    return NULL;
}

static esp_err_t settings_post_h(httpd_req_t *req)
{
    AUTH();
    cJSON *j = read_json(req);
    if (!j) return ESP_OK;  // read_json has answered
    settings_t s;
    settings_get(&s);
    const double old_lat = s.lat, old_lon = s.lon;
    const char *bad = settings_apply_json(j, &s);
    cJSON_Delete(j);
    if (bad) return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, bad);
    const esp_err_t ur = settings_update(&s);
    if (ur != ESP_OK) return send_save_err(req, ur, "settings");
    flights_refresh_now();
    settings_get(&s);  // values after validation
    if (fabs(s.lat - old_lat) > 1e-4 || fabs(s.lon - old_lon) > 1e-4) {  // the user moved the radar center: fetch its map once
        flight_cfg_t fc;
        flights_cfg_get(&fc);
        int total = 0;
        if (fc.map_mode != MAP_OFF && fc.map_kind != MAPK_VECTOR) map_prefetch_now(&total);
    }
    return send_json(req, settings_to_json(&s));
}

static esp_err_t wifi_post_h(httpd_req_t *req)
{
    AUTH();
    cJSON *j = read_json(req);
    if (!j) return ESP_OK;  // read_json has answered
    cJSON *ssid = cJSON_GetObjectItem(j, "ssid");
    cJSON *pass = cJSON_GetObjectItem(j, "pass");
    if (!cJSON_IsString(ssid) || !ssid->valuestring[0] || strlen(ssid->valuestring) > 32) {
        cJSON_Delete(j);
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "SSID must be 1-32 characters");
    }
    // pass omitted: connect to an already saved network with its stored password
    esp_err_t r = wifi_mgr_add_network(ssid->valuestring, cJSON_IsString(pass) ? pass->valuestring : NULL);
    cJSON_Delete(j);
    if (r == ESP_ERR_INVALID_ARG) return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "A WPA password has 8-63 characters");
    cJSON *o = cJSON_CreateObject();
    cJSON_AddBoolToObject(o, "ok", r == ESP_OK);
    return send_json(req, o);
}

static esp_err_t wifi_forget_post_h(httpd_req_t *req)
{
    AUTH();
    cJSON *j = read_json(req);
    if (!j) return ESP_OK;  // read_json has answered
    cJSON *ssid = cJSON_GetObjectItem(j, "ssid");
    if (!cJSON_IsString(ssid)) {
        cJSON_Delete(j);
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "ssid required");
    }
    esp_err_t r = wifi_mgr_forget(ssid->valuestring);
    cJSON_Delete(j);
    cJSON *o = cJSON_CreateObject();
    cJSON_AddBoolToObject(o, "ok", r == ESP_OK);
    return send_json(req, o);
}

static esp_err_t wifi_networks_get_h(httpd_req_t *req)
{
    AUTH();
    wifi_saved_t list[WIFI_MGR_MAX_NETWORKS];
    int n = wifi_mgr_list_saved(list, WIFI_MGR_MAX_NETWORKS);
    cJSON *arr = cJSON_CreateArray();
    for (int i = 0; i < n; i++) {  // never include passwords
        cJSON *o = cJSON_CreateObject();
        cJSON_AddStringToObject(o, "ssid", list[i].ssid);
        cJSON_AddBoolToObject(o, "current", list[i].current);
        cJSON_AddBoolToObject(o, "visible", list[i].visible);
        cJSON_AddNumberToObject(o, "rssi", list[i].rssi);
        cJSON_AddItemToArray(arr, o);
    }
    return send_json(req, arr);
}

// The scan takes seconds: POST /api/wifi/scan starts it (idempotent), GET returns {"state":"idle|running|done","networks":[...]}
static esp_err_t scan_post_h(httpd_req_t *req)
{
    AUTH();
    const esp_err_t r = webui_job_start(JOB_WIFI_SCAN);
    if (r != ESP_OK) return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Cannot start the scan");
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "state", "running");
    return send_json(req, o);
}

static const char *job_state_name(job_state_t s)
{
    return s == JOB_RUNNING ? "running" : s == JOB_DONE ? "done" : "idle";
}

static esp_err_t scan_get_h(httpd_req_t *req)
{
    AUTH();
    const job_state_t st = webui_job_state(JOB_WIFI_SCAN, NULL);
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "state", job_state_name(st));
    cJSON *arr = cJSON_AddArrayToObject(o, "networks");
    wifi_scan_entry_t *e = st == JOB_DONE ? heap_caps_malloc(WEBUI_WIFI_SCAN_MAX * sizeof(*e), MALLOC_CAP_SPIRAM) : NULL;
    const int n = e ? webui_job_wifi_results(e, WEBUI_WIFI_SCAN_MAX) : 0;
    for (int i = 0; i < n; i++) {
        cJSON *a = cJSON_CreateObject();
        cJSON_AddStringToObject(a, "ssid", e[i].ssid);
        cJSON_AddNumberToObject(a, "rssi", e[i].rssi);
        cJSON_AddBoolToObject(a, "open", e[i].open);
        cJSON_AddBoolToObject(a, "saved", e[i].saved);
        cJSON_AddItemToArray(arr, a);
    }
    heap_caps_free(e);
    return send_json(req, o);
}

static esp_err_t status_get_h(httpd_req_t *req)
{
    AUTH();
    wifi_status_t w;
    wifi_mgr_get_status(&w);
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "fw", esp_app_get_description()->version);
    cJSON_AddNumberToObject(o, "uptime_s", esp_timer_get_time() / 1000000);
    struct tm tm;
    if (timesync_get(&tm)) {
        char tb[24];
        strftime(tb, sizeof(tb), "%Y-%m-%d %H:%M:%S", &tm);
        cJSON_AddStringToObject(o, "time", tb);
    }
    char pwtmp[33];
    cJSON_AddBoolToObject(o, "panel_password", panel_password_get(pwtmp));
    const esp_partition_t *run = esp_ota_get_running_partition();
    cJSON_AddStringToObject(o, "partition", run ? run->label : "?");
    power_status_t pw;
    power_get(&pw);
    cJSON *bj = cJSON_AddObjectToObject(o, "power");
    cJSON_AddBoolToObject(bj, "available", pw.available);
    cJSON_AddBoolToObject(bj, "battery", pw.battery);
    cJSON_AddBoolToObject(bj, "usb", pw.vbus);
    cJSON_AddNumberToObject(bj, "percent", pw.percent);
    cJSON_AddNumberToObject(bj, "mv", pw.mv);
    cJSON_AddNumberToObject(bj, "state", pw.state);
    cJSON_AddNumberToObject(o, "heap_free", esp_get_free_heap_size());
    cJSON_AddNumberToObject(o, "int_free", heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
    cJSON_AddNumberToObject(o, "int_largest", heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA));
    cJSON_AddNumberToObject(o, "psram_free", heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
    uint32_t inj_ok, inj_drop;
    touch_inject_stats(&inj_ok, &inj_drop);
    cJSON_AddNumberToObject(o, "touch_inj_ok", inj_ok);
    cJSON_AddNumberToObject(o, "touch_inj_drop", inj_drop);
    cJSON *wf = cJSON_AddObjectToObject(o, "wifi");
    cJSON_AddBoolToObject(wf, "connected", w.sta_connected);
    cJSON_AddBoolToObject(wf, "ap", w.ap_active);
    cJSON_AddBoolToObject(wf, "setup", w.setup_mode);
    cJSON_AddBoolToObject(wf, "failed", w.failed);
    cJSON_AddNumberToObject(wf, "ap_clients", w.ap_clients);
    cJSON_AddNumberToObject(wf, "saved", w.saved_count);
    cJSON_AddStringToObject(wf, "target", w.target);
    cJSON_AddStringToObject(wf, "ssid", w.ssid);
    cJSON_AddStringToObject(wf, "ip", w.ip);
    cJSON_AddNumberToObject(wf, "rssi", w.rssi);
    cJSON_AddNumberToObject(wf, "connect_attempts", wifi_mgr_connect_attempts());
    cJSON_AddNumberToObject(wf, "link_drops", wifi_mgr_link_drops());
    cJSON_AddNumberToObject(wf, "last_disc_reason", wifi_mgr_last_disc_reason());  // esp_wifi reason code, 0 = none yet
    bool pc_running;
    uint32_t pc_start;
    const char *pc_reason;
    launcher_pixel_clean_status(&pc_running, &pc_start, &pc_reason);
    cJSON *pc = cJSON_AddObjectToObject(o, "pclean");
    cJSON_AddBoolToObject(pc, "running", pc_running);
    cJSON_AddNumberToObject(pc, "last_start", pc_start);
    cJSON_AddStringToObject(pc, "last_reason", pc_reason);
    cJSON_AddItemToObject(o, "radio", webui_radio_json(false));  // player state and counters (underruns, decode errors, reconnects, last error)
    bg_diag_t bd;
    bg_image_diag(&bd);
    cJSON *bgj = cJSON_AddObjectToObject(o, "bg");  // background pictures: per slot ok / reason / size, GIF rate achieved, counters
    cJSON_AddNumberToObject(bgj, "active_slot", bd.active_slot);
    cJSON_AddNumberToObject(bgj, "gif_fps", bd.gif_fps_x10 / 10.0);
    cJSON_AddNumberToObject(bgj, "gif_target_fps", bd.gif_target_fps_x10 / 10.0);
    cJSON_AddNumberToObject(bgj, "gif_decode_ms", bd.gif_decode_ms);
    cJSON_AddNumberToObject(bgj, "gif_frame_ms", bd.gif_frame_ms);
    cJSON_AddNumberToObject(bgj, "gif_refr_ms", bd.gif_refr_ms);
    cJSON_AddNumberToObject(bgj, "gif_dropped", bd.gif_dropped);
    cJSON_AddStringToObject(bgj, "radar_composite", bd.radar_composite);  // none / additive / precomposed
    cJSON_AddNumberToObject(bgj, "gif_area_px", bd.gif_area_px);
    cJSON_AddNumberToObject(bgj, "gif_comp_us", bd.gif_comp_us);
    cJSON_AddNumberToObject(bgj, "radar_comp_us", bd.radar_comp_us);
    cJSON_AddNumberToObject(bgj, "loads", bd.loads);
    cJSON_AddNumberToObject(bgj, "decode_fail", bd.decode_fail);
    cJSON_AddNumberToObject(bgj, "rejected", bd.rejected);
    cJSON *bsl = cJSON_AddArrayToObject(bgj, "slots");
    for (int i = 0; i < BG_SLOTS; i++) {
        bg_info_t bi;
        bg_image_info(i, &bi);
        cJSON *sj = cJSON_CreateObject();
        cJSON_AddBoolToObject(sj, "ok", bi.ok);
        cJSON_AddStringToObject(sj, "err", bi.err);
        cJSON_AddNumberToObject(sj, "w", bi.w);
        cJSON_AddNumberToObject(sj, "h", bi.h);
        cJSON_AddItemToArray(bsl, sj);
    }
    cJSON *sf = cJSON_AddObjectToObject(o, "settings");  // the NVS write is deferred: a failure shows up here, not in the save answer
    cJSON_AddStringToObject(sf, "flush_err", esp_err_to_name(settings_flush_error()));
    cJSON_AddNumberToObject(sf, "flush_fails", settings_flush_fail_count());
    return send_json(req, o);
}

static esp_err_t gps_get_h(httpd_req_t *req)
{
    AUTH();
    gps_status_t g;
    gps_get_status(&g);
    cJSON *o = cJSON_CreateObject();
    cJSON_AddBoolToObject(o, "module", g.module_present);
    cJSON_AddBoolToObject(o, "sim", g.sim);
    cJSON_AddBoolToObject(o, "frames", g.frames_recent);
    cJSON_AddStringToObject(o, "link", g.link);
    cJSON_AddNumberToObject(o, "fix", g.fix);
    cJSON_AddNumberToObject(o, "sats", g.sats);
    cJSON_AddNumberToObject(o, "hdop", g.hdop);
    cJSON_AddNumberToObject(o, "lat", g.lat);
    cJSON_AddNumberToObject(o, "lon", g.lon);
    cJSON_AddNumberToObject(o, "alt", g.alt_m);
    cJSON_AddNumberToObject(o, "speed_kn", g.speed_kn);
    cJSON_AddStringToObject(o, "utc", g.utc);
    cJSON_AddNumberToObject(o, "age_ms", g.last_frame_age_ms == UINT32_MAX ? -1 : (double)g.last_frame_age_ms);
    cJSON_AddNumberToObject(o, "rx_pin", g.rx_pin);
    cJSON_AddNumberToObject(o, "tx_pin", g.tx_pin);
    cJSON_AddNumberToObject(o, "baud", g.baud);
    cJSON_AddNumberToObject(o, "frames_ok", g.frames_ok);
    cJSON_AddNumberToObject(o, "frames_bad", g.frames_bad);
    cJSON_AddNumberToObject(o, "pos_rejected", g.pos_rejected);
    cJSON_AddNumberToObject(o, "i2c_bad_len", g.i2c_bad_len);
    cJSON_AddNumberToObject(o, "i2c_reprobes", g.i2c_reprobes);
    double la, lo;
    const char *src;
    location_get(&la, &lo, &src);
    cJSON *loc = cJSON_AddObjectToObject(o, "location");
    cJSON_AddNumberToObject(loc, "lat", la);
    cJSON_AddNumberToObject(loc, "lon", lo);
    cJSON_AddStringToObject(loc, "source", src);
    char (*lines)[GPS_LINE_MAX] = calloc(GPS_RECENT_LINES, GPS_LINE_MAX);  // per request: two servers run handlers concurrently
    int n = lines ? gps_get_recent(lines, GPS_RECENT_LINES) : 0;
    cJSON *arr = cJSON_AddArrayToObject(o, "nmea");
    for (int i = 0; i < n; i++) cJSON_AddItemToArray(arr, cJSON_CreateString(lines[i]));
    free(lines);
    return send_json(req, o);
}

static esp_err_t gps_sim_post_h(httpd_req_t *req)
{
    AUTH();
    cJSON *j = read_json(req);
    if (!j) return ESP_OK;  // read_json has answered
    cJSON *on = cJSON_GetObjectItem(j, "on");
    if (cJSON_IsBool(on)) gps_set_sim(cJSON_IsTrue(on));
    cJSON_Delete(j);
    cJSON *o = cJSON_CreateObject();
    cJSON_AddBoolToObject(o, "ok", true);
    return send_json(req, o);
}

static esp_err_t flights_get_h(httpd_req_t *req)
{
    AUTH();
    flights_snapshot_t *fp = heap_caps_malloc(sizeof(*fp), MALLOC_CAP_SPIRAM);  // per request (~7 KB), not shared
    if (!fp) return httpd_resp_send_500(req);
    flights_get(fp);
#define f (*fp)
    cJSON *o = cJSON_CreateObject();
    cJSON_AddBoolToObject(o, "ok", f.ok);
    cJSON_AddBoolToObject(o, "demo", f.demo);
    cJSON_AddNumberToObject(o, "demo_reason", f.demo_reason);  // FLIGHT_DEMO_*: 1 = setting, 2 = no Wi-Fi, 3 = night
    cJSON_AddStringToObject(o, "status", f.status);
    cJSON_AddNumberToObject(o, "age_ms", f.age_ms == UINT32_MAX ? -1 : (double)f.age_ms);
    cJSON_AddNumberToObject(o, "total", f.total);
    cJSON_AddNumberToObject(o, "radius_nm", f.radius_nm);
    cJSON_AddNumberToObject(o, "lat", f.center_lat);
    cJSON_AddNumberToObject(o, "lon", f.center_lon);
    cJSON_AddBoolToObject(o, "alert", f.alert);
    cJSON_AddBoolToObject(o, "sim", f.sim);
    cJSON_AddNumberToObject(o, "sim_age_s", f.sim_age_s);
    cJSON_AddNumberToObject(o, "requests", flights_request_count());  // aircraft feed requests since boot
    cJSON_AddNumberToObject(o, "trail_points", flights_trail_points());
    {   // radar zoom: the view radius and what the auto zoom did
        flights_zoom_diag_t zd;
        flights_zoom_diag_get(&zd);
        cJSON_AddNumberToObject(o, "view_nm", zd.view_nm);
        cJSON_AddBoolToObject(o, "auto_zoom", zd.auto_active);
        cJSON_AddNumberToObject(o, "auto_zoom_steps", zd.auto_steps);
    }
    {   // why "No data" appeared: the status text is overwritten by the next good fetch
        flights_fail_stats_t fs;
        flights_fail_stats(&fs);
        cJSON_AddNumberToObject(o, "fails", fs.fails);
        cJSON_AddNumberToObject(o, "last_fail_s", fs.last_fail_s);
        cJSON_AddNumberToObject(o, "last_ok_s", fs.last_ok_s);
        cJSON_AddStringToObject(o, "last_fail_reason", fs.last_reason);
        cJSON_AddStringToObject(o, "last_fail_source", fs.last_source);
    }
    {   // route lookups (origin / destination on the aircraft card): outcome counters to diagnose a missing route
        flights_route_stats_t rs;
        flights_route_stats(&rs);
        cJSON_AddNumberToObject(o, "route_lookups", rs.lookups);
        cJSON_AddNumberToObject(o, "route_ok", rs.ok);
        cJSON_AddNumberToObject(o, "route_unknown", rs.unknown);
        cJSON_AddNumberToObject(o, "route_error", rs.error);
        cJSON_AddNumberToObject(o, "route_last_status", rs.last_status);
        cJSON_AddNumberToObject(o, "route_last_ms", rs.last_ms);
        cJSON_AddNumberToObject(o, "route_conn_reused", rs.reused);
        cJSON_AddNumberToObject(o, "route_conn_new", rs.new_conn);
        cJSON_AddNumberToObject(o, "route_prefetch_requests", rs.prefetch_requests);
        cJSON_AddNumberToObject(o, "route_prefetch_hits", rs.prefetch_hits);
        uint32_t dh, dm;
        flights_detail_stats(&dh, &dm);
        cJSON_AddNumberToObject(o, "detail_hits", dh);
        cJSON_AddNumberToObject(o, "detail_misses", dm);
    }
    {   // statistics for the Dashboard (also shown on the radar's long-press overlay)
        flight_cfg_t fc;
        flights_cfg_get(&fc);
        settings_t st;
        settings_get(&st);
        cJSON_AddNumberToObject(o, "shown", f.count);
        cJSON_AddNumberToObject(o, "max_aircraft", fc.max_aircraft);
        cJSON_AddNumberToObject(o, "refresh_s", st.refresh_s);
        cJSON_AddStringToObject(o, "source", flights_source_name(flights_source_in_use()));  // may be the fallback feed
        cJSON_AddNumberToObject(o, "wx_frames", weather_frame_count());
        cJSON_AddNumberToObject(o, "wx_time", weather_frame_count() > 0 ? (double)weather_frame_time(weather_frame_count() - 1) : 0);
        cJSON_AddBoolToObject(o, "wx_on", fc.wx_mode != WX_OFF);
        cJSON_AddNumberToObject(o, "wx_mode", fc.wx_mode);
        cJSON_AddNumberToObject(o, "wx_color_mode", fc.wx_color_mode);
        // the dimmed newest-frame overlay is painted by the radar while the screensaver runs in mode 2 (needs a frame to show)
        cJSON_AddBoolToObject(o, "wx_saver_active", fc.wx_mode == WX_AWAKE_SAVER && launcher_saver_active() && weather_frame_count() > 0);
    }
    char bv[4] = "";
    char qs[24];
    const bool is_brief = httpd_req_get_url_query_str(req, qs, sizeof(qs)) == ESP_OK && httpd_query_key_value(qs, "brief", bv, sizeof(bv)) == ESP_OK && bv[0] == '1';
    cJSON *arr = cJSON_AddArrayToObject(o, "aircraft");
    for (int i = 0; i < f.count && i < 25 && !is_brief; i++) {
        const aircraft_t *a = &f.list[i];
        cJSON *x = cJSON_CreateObject();
        cJSON_AddStringToObject(x, "callsign", a->callsign);
        cJSON_AddStringToObject(x, "type", a->type);
        cJSON_AddStringToObject(x, "reg", a->reg);
        cJSON_AddNumberToObject(x, "alt_ft", a->alt_ft);
        cJSON_AddBoolToObject(x, "ground", a->on_ground);
        cJSON_AddNumberToObject(x, "gs_kn", a->gs_kn);
        cJSON_AddNumberToObject(x, "track", a->track);
        cJSON_AddNumberToObject(x, "dist_nm", a->dist_nm);
        cJSON_AddNumberToObject(x, "brg", a->brg);
        cJSON_AddStringToObject(x, "cat", a->cat);
        cJSON_AddNumberToObject(x, "vs_fpm", a->vs_fpm);
        cJSON_AddNumberToObject(x, "flags", a->flags);
        cJSON_AddItemToArray(arr, x);
    }
    esp_err_t fr = send_json(req, o);
#undef f
    heap_caps_free(fp);
    return fr;
}

static void fcfg_add_layer_array(cJSON *o, const char *key, const uint8_t *v)
{
    cJSON *a = cJSON_AddArrayToObject(o, key);
    if (a)
        for (int i = 0; i < FLIGHT_LAYER_N; i++) cJSON_AddItemToArray(a, cJSON_CreateNumber(v[i]));
}

static cJSON *fcfg_to_json(const flight_cfg_t *c)
{
    cJSON *o = cJSON_CreateObject();
    cJSON_AddNumberToObject(o, "unit_alt", c->unit_alt);
    cJSON_AddNumberToObject(o, "unit_spd", c->unit_spd);
    cJSON_AddNumberToObject(o, "unit_dist", c->unit_dist);
    cJSON_AddNumberToObject(o, "hide_ground", c->hide_ground);
    cJSON_AddNumberToObject(o, "hide_vehicles", c->hide_vehicles);
    cJSON_AddNumberToObject(o, "only_moving", c->only_moving);
    cJSON_AddNumberToObject(o, "max_aircraft", c->max_aircraft);
    cJSON_AddNumberToObject(o, "alt_min_ft", c->alt_min_ft);
    cJSON_AddNumberToObject(o, "alt_max_ft", c->alt_max_ft);
    cJSON_AddNumberToObject(o, "callsign_only", c->callsign_only);
    cJSON_AddStringToObject(o, "callsigns", c->callsigns);
    cJSON_AddNumberToObject(o, "rings", c->rings);
    cJSON_AddNumberToObject(o, "labels", c->labels);
    cJSON_AddNumberToObject(o, "label_count", c->label_count);
    cJSON_AddNumberToObject(o, "label_rank", c->label_rank);
    cJSON_AddNumberToObject(o, "icon_size", c->icon_size);
    cJSON_AddNumberToObject(o, "color_mode", c->color_mode);
    cJSON_AddNumberToObject(o, "trails", c->trails);
    cJSON_AddNumberToObject(o, "smooth", c->smooth);
    cJSON_AddNumberToObject(o, "radar_items", c->radar_items);
    cJSON_AddNumberToObject(o, "sweep_s", c->sweep_s);
    cJSON_AddNumberToObject(o, "alert_nm", c->alert_nm);
    cJSON_AddNumberToObject(o, "source", c->source);
    cJSON_AddNumberToObject(o, "source_strict", c->source_strict);
    cJSON_AddNumberToObject(o, "demo_count", c->demo_count);
    cJSON_AddStringToObject(o, "custom_url", c->custom_url);
    cJSON_AddNumberToObject(o, "map_mode", c->map_mode);
    cJSON_AddNumberToObject(o, "sweep_style", c->sweep_style);
    cJSON_AddNumberToObject(o, "map_kind", c->map_kind);
    cJSON_AddNumberToObject(o, "map_preset", c->map_preset);
    cJSON_AddNumberToObject(o, "saver_map_kind", c->saver_map_kind);
    cJSON_AddNumberToObject(o, "saver_map_preset", c->saver_map_preset);
    cJSON_AddNumberToObject(o, "map_saver", c->map_saver);
    cJSON_AddNumberToObject(o, "map_bright", c->map_bright);
    cJSON_AddNumberToObject(o, "saver_map_bright", c->saver_map_bright);
    cJSON_AddNumberToObject(o, "saver_airports", c->saver_airports);
    cJSON_AddNumberToObject(o, "saver_cities", c->saver_cities);
    cJSON_AddNumberToObject(o, "wx_mode", c->wx_mode);
    cJSON_AddNumberToObject(o, "wx_opacity", c->wx_opacity);
    cJSON_AddNumberToObject(o, "saver_wx_opacity", c->saver_wx_opacity);
    cJSON_AddNumberToObject(o, "wx_anim", c->wx_anim);
    cJSON_AddNumberToObject(o, "wx_color_mode", c->wx_color_mode);
    {
        char hex[8];
        snprintf(hex, sizeof(hex), "#%02x%02x%02x", c->wx_color_rgb[0], c->wx_color_rgb[1], c->wx_color_rgb[2]);
        cJSON_AddStringToObject(o, "wx_color", hex);
    }
    cJSON_AddNumberToObject(o, "theme", c->theme);
    cJSON_AddNumberToObject(o, "line_bright", c->line_bright);
    cJSON_AddNumberToObject(o, "line_width", c->line_width);
    cJSON_AddNumberToObject(o, "map_layers", c->map_layers);
    cJSON_AddNumberToObject(o, "saver_map_layers", c->saver_map_layers);
    cJSON_AddNumberToObject(o, "radar_detail", c->radar_detail);
    cJSON_AddNumberToObject(o, "saver_rings", c->saver_rings);
    cJSON_AddNumberToObject(o, "saver_labels", c->saver_labels);
    cJSON_AddNumberToObject(o, "saver_icon_size", c->saver_icon_size);
    cJSON_AddNumberToObject(o, "saver_trails", c->saver_trails);
    cJSON_AddNumberToObject(o, "saver_sweep_style", c->saver_sweep_style);
    cJSON_AddNumberToObject(o, "saver_sweep_s", c->saver_sweep_s);
    cJSON_AddNumberToObject(o, "saver_theme", c->saver_theme);
    cJSON_AddNumberToObject(o, "saver_line_bright", c->saver_line_bright);
    cJSON_AddNumberToObject(o, "saver_line_width", c->saver_line_width);
    fcfg_add_layer_array(o, "layer_bright", c->layer_bright);
    fcfg_add_layer_array(o, "saver_layer_bright", c->saver_layer_bright);
    cJSON_AddNumberToObject(o, "label_max_nm", c->label_max_nm);
    cJSON_AddNumberToObject(o, "names_max_nm", c->names_max_nm);
    cJSON_AddNumberToObject(o, "detail_open", c->detail_open);
    cJSON_AddBoolToObject(o, "auto_zoom", c->auto_zoom != 0);
    cJSON_AddNumberToObject(o, "auto_zoom_count", c->auto_zoom_count);
    cJSON *zoom = cJSON_AddArrayToObject(o, "zoom");
    if (zoom)
        for (int i = 0; i < c->zoom_n && i < FLIGHT_ZOOM_MAX_N; i++) cJSON_AddItemToArray(zoom, cJSON_CreateNumber(c->zoom_nm[i]));
    cJSON *names = cJSON_AddArrayToObject(o, "themes");  // read-only: the panel builds its theme list from this
    for (int i = 0; i < vm_theme_count(); i++) cJSON_AddItemToArray(names, cJSON_CreateString(vm_theme_get(i)->name));
    cJSON *items = cJSON_AddArrayToObject(o, "radar_item_names");  // read-only: RADAR_I_* bit order, for radar_items and saver_items
    for (int i = 0; i < RADAR_I_COUNT; i++) cJSON_AddItemToArray(items, cJSON_CreateString(radar_item_name(i)));
    cJSON *layers = cJSON_AddArrayToObject(o, "layers");  // read-only: VM_L_* bit order, the panel builds its switches from this
    for (int i = 0; i < VM_L_COUNT; i++) cJSON_AddItemToArray(layers, cJSON_CreateString(vm_layer_name(i)));
    return o;
}

#define FNUM(j, k, field) do { cJSON *v_ = cJSON_GetObjectItem(j, k); if (cJSON_IsNumber(v_)) field = (typeof(field))clampd(v_->valuedouble, sizeof(field) == 1 ? 255.0 : 65535.0); } while (0)
#define FSTR(j, k, field) do { cJSON *v_ = cJSON_GetObjectItem(j, k); if (cJSON_IsString(v_)) strlcpy(field, v_->valuestring, sizeof(field)); } while (0)

static int cmp_u16(const void *a, const void *b)
{
    return (int)*(const uint16_t *)a - (int)*(const uint16_t *)b;
}

// "zoom": 2..5 radii in nm. A wrong length or any value outside 1..FLIGHT_ZOOM_NM_MAX rejects the whole key; duplicates are dropped
static void fcfg_apply_zoom(const cJSON *arr, flight_cfg_t *c)
{
    if (!cJSON_IsArray(arr)) return;
    const int n = cJSON_GetArraySize(arr);
    if (n < FLIGHT_ZOOM_MIN_N || n > FLIGHT_ZOOM_MAX_N) return;
    uint16_t v[FLIGHT_ZOOM_MAX_N];
    int i = 0;
    const cJSON *it;
    cJSON_ArrayForEach(it, arr) {
        if (!cJSON_IsNumber(it) || it->valuedouble < 1 || it->valuedouble > FLIGHT_ZOOM_NM_MAX) return;
        v[i++] = (uint16_t)(it->valuedouble + 0.5);
    }
    qsort(v, n, sizeof(v[0]), cmp_u16);
    int m = 0;
    for (i = 0; i < n; i++)
        if (m == 0 || v[i] != v[m - 1]) v[m++] = v[i];
    if (m < FLIGHT_ZOOM_MIN_N) return;
    memset(c->zoom_nm, 0, sizeof(c->zoom_nm));
    memcpy(c->zoom_nm, v, m * sizeof(v[0]));
    c->zoom_n = (uint8_t)m;
}

// "#rrggbb" (what the panel's colour input sends and GET returns) or an array of three 0..255 numbers; anything else keeps rgb
static void fcfg_apply_color(const cJSON *it, uint8_t rgb[3])
{
    uint8_t v[3];
    if (cJSON_IsString(it)) {
        const char *s = it->valuestring;
        if (!s || s[0] != '#' || strlen(s) != 7) return;
        for (int i = 0; i < 3; i++) {
            char pair[3] = {s[1 + 2 * i], s[2 + 2 * i], 0};
            char *end = NULL;
            const long n = strtol(pair, &end, 16);
            if (end != pair + 2) return;  // not two hex digits (also rejects a sign or a space)
            v[i] = (uint8_t)n;
        }
    } else if (cJSON_IsArray(it) && cJSON_GetArraySize(it) == 3) {
        for (int i = 0; i < 3; i++) {
            const cJSON *e = cJSON_GetArrayItem(it, i);
            if (!cJSON_IsNumber(e) || e->valuedouble < 0 || e->valuedouble > 255) return;
            v[i] = (uint8_t)(e->valuedouble + 0.5);
        }
    } else {
        return;
    }
    memcpy(rgb, v, sizeof(v));
}

// A string field that has to fit its buffer: too long (or with control characters) is refused instead of cut. Absent key: unchanged.
static bool fstr_strict(const cJSON *j, const char *key, char *dst, size_t n)
{
    const cJSON *v = cJSON_GetObjectItem(j, key);
    if (!cJSON_IsString(v)) return true;
    if (strlen(v->valuestring) >= n) return false;
    for (const unsigned char *p = (const unsigned char *)v->valuestring; *p; p++)
        if (*p < 0x20 || *p == 0x7f) return false;
    strlcpy(dst, v->valuestring, n);
    return true;
}

static bool url_scheme_ok(const char *u)  // empty clears the custom source
{
    return !u[0] || !strncasecmp(u, "http://", 7) || !strncasecmp(u, "https://", 8);
}

// Per-layer brightness array: absent = keep; present = exactly FLIGHT_LAYER_N numbers in range, else the reason it was refused.
static bool fcfg_apply_layer_array(const cJSON *j, const char *key, uint8_t *dst)
{
    const cJSON *a = cJSON_GetObjectItem(j, key);
    if (!a) return true;
    if (!cJSON_IsArray(a) || cJSON_GetArraySize(a) != FLIGHT_LAYER_N) return false;
    uint8_t tmp[FLIGHT_LAYER_N];
    int i = 0;
    const cJSON *it;
    cJSON_ArrayForEach(it, a) {
        if (!cJSON_IsNumber(it) || it->valuedouble < FLIGHT_LAYER_BRIGHT_MIN || it->valuedouble > FLIGHT_LAYER_BRIGHT_MAX) return false;
        tmp[i++] = (uint8_t)it->valuedouble;
    }
    memcpy(dst, tmp, sizeof(tmp));
    return true;
}

// Returns NULL, or the reason a text field was refused (nothing is applied then).
static const char *fcfg_apply_json(cJSON *j, flight_cfg_t *cp)
{
    flight_cfg_t c = *cp;
    FNUM(j, "unit_alt", c.unit_alt);
    FNUM(j, "unit_spd", c.unit_spd);
    FNUM(j, "unit_dist", c.unit_dist);
    FNUM(j, "hide_ground", c.hide_ground);
    FNUM(j, "hide_vehicles", c.hide_vehicles);
    FNUM(j, "only_moving", c.only_moving);
    FNUM(j, "max_aircraft", c.max_aircraft);
    FNUM(j, "alt_min_ft", c.alt_min_ft);
    FNUM(j, "alt_max_ft", c.alt_max_ft);
    FNUM(j, "callsign_only", c.callsign_only);
    if (!fstr_strict(j, "callsigns", c.callsigns, sizeof(c.callsigns))) return "callsigns: at most 39 characters";
    FNUM(j, "rings", c.rings);
    FNUM(j, "labels", c.labels);
    FNUM(j, "label_count", c.label_count);
    FNUM(j, "label_rank", c.label_rank);
    FNUM(j, "icon_size", c.icon_size);
    FNUM(j, "color_mode", c.color_mode);
    FNUM(j, "trails", c.trails);
    FNUM(j, "smooth", c.smooth);
    FNUM(j, "radar_items", c.radar_items);
    {   // backups from before radar_items carry only the sweep switch
        const cJSON *sw = cJSON_GetObjectItem(j, "sweep");
        if (cJSON_IsNumber(sw) && !cJSON_GetObjectItem(j, "radar_items"))
            c.radar_items = sw->valuedouble != 0 ? (c.radar_items | RADAR_I_SWEEP) : (c.radar_items & ~RADAR_I_SWEEP);
    }
    FNUM(j, "sweep_s", c.sweep_s);
    FNUM(j, "alert_nm", c.alert_nm);
    FNUM(j, "source", c.source);
    FNUM(j, "source_strict", c.source_strict);
    FNUM(j, "demo_count", c.demo_count);
    if (!fstr_strict(j, "custom_url", c.custom_url, sizeof(c.custom_url)) || !url_scheme_ok(c.custom_url)) return "custom_url: http:// or https:// only, at most 95 characters";
    FNUM(j, "map_mode", c.map_mode);
    FNUM(j, "sweep_style", c.sweep_style);
    if (!num_in_range(j, "map_kind", 0, MAPK_BOTH)) return "map_kind: 0 to 2";
    FNUM(j, "map_kind", c.map_kind);
    if (!num_in_range(j, "map_preset", 0, MAP_PRESET_COUNT - 1)) return "map_preset: 0 to 5";
    FNUM(j, "map_preset", c.map_preset);
    if (!num_in_range(j, "saver_map_kind", 0, MAPK_BOTH)) return "saver_map_kind: 0 to 2";
    FNUM(j, "saver_map_kind", c.saver_map_kind);
    if (!num_in_range(j, "saver_map_preset", 0, MAP_PRESET_COUNT - 1)) return "saver_map_preset: 0 to 5";
    FNUM(j, "saver_map_preset", c.saver_map_preset);
    FNUM(j, "map_saver", c.map_saver);
    FNUM(j, "map_bright", c.map_bright);
    if (!num_in_range(j, "saver_map_bright", 40, 250)) return "saver_map_bright: 40 to 250";
    FNUM(j, "saver_map_bright", c.saver_map_bright);
    FNUM(j, "saver_airports", c.saver_airports);
    FNUM(j, "saver_cities", c.saver_cities);
    FNUM(j, "wx_mode", c.wx_mode);
    FNUM(j, "wx_opacity", c.wx_opacity);
    if (!num_in_range(j, "saver_wx_opacity", 1, 100)) return "saver_wx_opacity: 1 to 100";
    FNUM(j, "saver_wx_opacity", c.saver_wx_opacity);
    FNUM(j, "wx_anim", c.wx_anim);
    FNUM(j, "wx_color_mode", c.wx_color_mode);  // range is enforced by flights_cfg_set
    fcfg_apply_color(cJSON_GetObjectItem(j, "wx_color"), c.wx_color_rgb);
    FNUM(j, "theme", c.theme);
    FNUM(j, "line_bright", c.line_bright);
    FNUM(j, "line_width", c.line_width);
    FNUM(j, "map_layers", c.map_layers);
    FNUM(j, "saver_map_layers", c.saver_map_layers);
    FNUM(j, "radar_detail", c.radar_detail);
    FNUM(j, "saver_rings", c.saver_rings);
    FNUM(j, "saver_labels", c.saver_labels);
    FNUM(j, "saver_icon_size", c.saver_icon_size);
    FNUM(j, "saver_trails", c.saver_trails);
    FNUM(j, "saver_sweep_style", c.saver_sweep_style);
    FNUM(j, "saver_sweep_s", c.saver_sweep_s);
    FNUM(j, "saver_theme", c.saver_theme);
    FNUM(j, "saver_line_bright", c.saver_line_bright);
    FNUM(j, "saver_line_width", c.saver_line_width);
    if (!fcfg_apply_layer_array(j, "layer_bright", c.layer_bright)) return "layer_bright: 9 values 20 to 200";
    if (!fcfg_apply_layer_array(j, "saver_layer_bright", c.saver_layer_bright)) return "saver_layer_bright: 9 values 20 to 200";
    {
        const cJSON *az = cJSON_GetObjectItem(j, "auto_zoom");
        if (cJSON_IsBool(az)) c.auto_zoom = cJSON_IsTrue(az) ? 1 : 0;
        else if (cJSON_IsNumber(az)) c.auto_zoom = az->valuedouble != 0 ? 1 : 0;
    }
    if (!num_in_range(j, "label_max_nm", 0, FLIGHT_ZOOM_NM_MAX)) return "label_max_nm: 0 to 2500";
    FNUM(j, "label_max_nm", c.label_max_nm);
    if (!num_in_range(j, "names_max_nm", 0, FLIGHT_ZOOM_NM_MAX)) return "names_max_nm: 0 to 2500";
    FNUM(j, "names_max_nm", c.names_max_nm);
    if (!num_in_range(j, "detail_open", DETAIL_OPEN_LONG, DETAIL_OPEN_TAP)) return "detail_open: 0 (long press) or 1 (tap)";
    FNUM(j, "detail_open", c.detail_open);
    FNUM(j, "auto_zoom_count", c.auto_zoom_count);  // range is enforced by flights_cfg_set
    fcfg_apply_zoom(cJSON_GetObjectItem(j, "zoom"), &c);
    if (c.theme >= vm_theme_count()) c.theme = cp->theme;  // unknown theme: keep the current one
    if (c.saver_theme >= vm_theme_count()) c.saver_theme = cp->saver_theme;
    *cp = c;
    return NULL;
}

// after a flight config change: switching to the satellite map downloads it at once (the follow check would do it within a minute)
static void tiles_follow_cfg(const flight_cfg_t *old)
{
    flight_cfg_t c;
    flights_cfg_get(&c);
    if (c.map_mode == MAP_OFF) return;
    const bool awake_new = c.map_kind != old->map_kind && c.map_kind != MAPK_VECTOR;
    const bool saver_new = c.saver_map_kind != old->saver_map_kind && c.saver_map_kind != MAPK_VECTOR;
    if (!awake_new && !saver_new) return;
    int total = 0;
    map_prefetch_now(&total);
}

static esp_err_t fcfg_get_h(httpd_req_t *req)
{
    AUTH();
    flight_cfg_t c;
    flights_cfg_get(&c);
    return send_json(req, fcfg_to_json(&c));
}

static esp_err_t fcfg_post_h(httpd_req_t *req)
{
    AUTH();
    cJSON *j = read_json(req);
    if (!j) return ESP_OK;  // read_json has answered
    flight_cfg_t c;
    flights_cfg_get(&c);
    const flight_cfg_t old = c;  // switching to a satellite map starts its download (tiles_follow_cfg)
    const char *bad = fcfg_apply_json(j, &c);
    cJSON_Delete(j);
    if (bad) return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, bad);
    const esp_err_t fr = flights_cfg_set(&c);
    if (fr != ESP_OK) return send_save_err(req, fr, "radar settings");
    tiles_follow_cfg(&old);
    flights_cfg_get(&c);  // values after validation
    return send_json(req, fcfg_to_json(&c));
}

// Captive portal: while the setup AP is up, probes from phones (foreign host names such as captive.apple.com) are sent to the
// panel; anything else, e.g. a LAN browser asking for /favicon.ico, gets a plain 404.
static esp_err_t not_found_h(httpd_req_t *req, httpd_err_code_t err)
{
    wifi_status_t w;
    wifi_mgr_get_status(&w);
    char host[64] = "";
    httpd_req_get_hdr_value_str(req, "Host", host, sizeof(host));
    bool ours = !host[0] || !strncasecmp(host, "tracker", 7) || (host[0] >= '0' && host[0] <= '9') || host[0] == '[';
    if (w.ap_active && !ours) {
        httpd_resp_set_status(req, "302 Found");
        httpd_resp_set_hdr(req, "Location", "http://192.168.4.1/?setup=1");
        return httpd_resp_send(req, NULL, 0);
    }
    httpd_resp_set_status(req, "404 Not Found");
    return httpd_resp_send(req, "Not found", HTTPD_RESP_USE_STRLEN);
}


// ---------- Home Assistant (the token is write-only: no response ever contains it) ----------
static cJSON *ha_to_json(void)
{
    ha_cfg_view_t v;
    ha_cfg_get(&v);
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "url", v.url);
    cJSON_AddBoolToObject(o, "token_set", v.token_set);
    cJSON_AddStringToObject(o, "status", ha_status());
    cJSON *a = cJSON_AddArrayToObject(o, "fav");
    for (int i = 0; i < v.nfav; i++) {
        cJSON *f = cJSON_CreateObject();
        cJSON_AddStringToObject(f, "id", v.fav[i].id);
        cJSON_AddStringToObject(f, "name", v.fav[i].name);
        cJSON_AddItemToArray(a, f);
    }
    return o;
}

static esp_err_t ha_get_h(httpd_req_t *req)
{
    AUTH();
    return send_json(req, ha_to_json());
}

// Applies url / token / favorites from a request body. An omitted or empty token keeps the stored one, except that ha_cfg_set drops
// it when the address changes (it must never be sent to a host it was not entered for).
static esp_err_t ha_apply_body(cJSON *j, bool with_fav)
{
    cJSON *url = cJSON_GetObjectItem(j, "url"), *tok = cJSON_GetObjectItem(j, "token"), *fav = cJSON_GetObjectItem(j, "fav");
    ha_fav_t f[HA_MAX_LIGHTS];
    int n = 0;
    if (with_fav && cJSON_IsArray(fav)) {
        cJSON *it;
        cJSON_ArrayForEach(it, fav)
        {
            cJSON *id = cJSON_GetObjectItem(it, "id"), *nm = cJSON_GetObjectItem(it, "name");
            if (!cJSON_IsString(id)) continue;
            if (strlen(id->valuestring) >= sizeof(f[n].id)) return ESP_ERR_INVALID_ARG;  // a cut id could name another entity
            if (n >= HA_MAX_LIGHTS) continue;
            memset(&f[n], 0, sizeof(f[n]));
            strlcpy(f[n].id, id->valuestring, sizeof(f[n].id));
            strlcpy(f[n].name, cJSON_IsString(nm) ? nm->valuestring : "", sizeof(f[n].name));  // a display name: cutting is harmless
            n++;
        }
    }
    const char *t = (cJSON_IsString(tok) && tok->valuestring[0]) ? tok->valuestring : NULL;
    return ha_cfg_set(cJSON_IsString(url) ? url->valuestring : NULL, t, (with_fav && cJSON_IsArray(fav)) ? f : NULL, n);
}

static esp_err_t ha_post_h(httpd_req_t *req)
{
    AUTH();
    cJSON *j = read_json(req);
    if (!j) return ESP_OK;  // read_json has answered
    const esp_err_t r = ha_apply_body(j, true);
    cJSON_Delete(j);
    if (r == ESP_ERR_INVALID_ARG) return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "URL must look like http://192.168.1.10:8123");
    if (r != ESP_OK) return send_save_err(req, r, "Home Assistant settings");
    return send_json(req, ha_to_json());
}

static esp_err_t ha_test_post_h(httpd_req_t *req)
{
    AUTH();
    if (req->content_len) {  // optional url / token to test: they are saved first. A new address drops the stored token, so the
        cJSON *j = read_json(req);  // test can only ever use credentials that belong to the address under test.
        if (!j) return ESP_OK;
        const esp_err_t r = ha_apply_body(j, false);
        cJSON_Delete(j);
        if (r == ESP_ERR_INVALID_ARG) return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "URL must look like http://192.168.1.10:8123");
        if (r != ESP_OK) return send_save_err(req, r, "Home Assistant settings");
    }
    char msg[96];
    esp_err_t r = ha_test(msg, sizeof(msg));
    cJSON *o = cJSON_CreateObject();
    cJSON_AddBoolToObject(o, "ok", r == ESP_OK);
    cJSON_AddStringToObject(o, "message", msg);
    return send_json(req, o);
}

// The device search takes a few seconds: POST starts it (idempotent), GET returns {"state","ok","lights":[],"error"}.
static esp_err_t ha_lights_post_h(httpd_req_t *req)
{
    AUTH();
    if (webui_job_start(JOB_HA_LIST) != ESP_OK) return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Cannot start the search");
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "state", "running");
    return send_json(req, o);
}

static esp_err_t ha_lights_get_h(httpd_req_t *req)
{
    AUTH();
    const job_state_t st = webui_job_state(JOB_HA_LIST, NULL);
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "state", job_state_name(st));
    cJSON *a = cJSON_AddArrayToObject(o, "lights");
    char err[96] = "";
    int n = 0;
    if (st == JOB_DONE) {
        ha_fav_t *l = heap_caps_malloc(sizeof(ha_fav_t) * WEBUI_HA_LIST_MAX, MALLOC_CAP_SPIRAM);
        if (!l) {
            cJSON_Delete(o);
            return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "out of memory");
        }
        n = webui_job_ha_results(l, WEBUI_HA_LIST_MAX, err, sizeof(err));
        for (int i = 0; i < n; i++) {
            cJSON *f = cJSON_CreateObject();
            cJSON_AddStringToObject(f, "id", l[i].id);
            cJSON_AddStringToObject(f, "name", l[i].name);
            cJSON_AddItemToArray(a, f);
        }
        heap_caps_free(l);
    }
    cJSON_AddBoolToObject(o, "ok", st == JOB_DONE && n >= 0);
    cJSON_AddStringToObject(o, "error", err);
    return send_json(req, o);
}

// ---------- screenshot (debug aid: BMP of the current screen) ----------
esp_err_t snapshot_send(httpd_req_t *req);  // components/webui/snapshot.c
// debug aid: POST /api/gap?x=0&y=8 moves the picture's window in the panel RAM live (not saved) to find the offset of a rotation
static esp_err_t gap_post_h(httpd_req_t *req)
{
    AUTH();
    char q[32], v[8];
    int x = -1, y = -1;
    if (httpd_req_get_url_query_str(req, q, sizeof(q)) == ESP_OK) {
        if (httpd_query_key_value(q, "x", v, sizeof(v)) == ESP_OK) x = atoi(v);
        if (httpd_query_key_value(q, "y", v, sizeof(v)) == ESP_OK) y = atoi(v);
    }
    if (bsp_display_lock(1000) != ESP_OK) return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "display busy");
    esp_err_t r = bsp_display_gap_set(x, y);
    if (r == ESP_OK) lv_obj_invalidate(lv_screen_active());  // every pixel lands somewhere else now
    bsp_display_unlock();
    if (r != ESP_OK) return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "x, y: 0..14");
    cJSON *o = cJSON_CreateObject();
    cJSON_AddNumberToObject(o, "x", x);
    cJSON_AddNumberToObject(o, "y", y);
    return send_json(req, o);
}

static esp_err_t screenshot_h(httpd_req_t *req)
{
    AUTH();
    char pw[33];
    wifi_status_t w;
    wifi_mgr_get_status(&w);
    if (w.setup_mode && !panel_password_get(pw)) {  // the screen shows the setup AP password and QR
        s_rej_screenshot++;
        ESP_LOGW(TAG, "screenshot refused: Wi-Fi setup is active and no panel password is set");
        httpd_resp_set_status(req, "403 Forbidden");
        return httpd_resp_send(req, "Screenshot disabled during Wi-Fi setup", HTTPD_RESP_USE_STRLEN);
    }
    return snapshot_send(req);
}

// debug aid: POST /api/open?i=N opens the app with index N (-1 = home), so screenshots of every screen can be taken remotely
static esp_err_t open_app_h(httpd_req_t *req)
{
    AUTH();
    char q[24], v[8];
    int i = -2;
    if (httpd_req_get_url_query_str(req, q, sizeof(q)) == ESP_OK && httpd_query_key_value(q, "i", v, sizeof(v)) == ESP_OK) i = atoi(v);
    if (i == -1) launcher_home();
    else if (i >= 0 && i < LAUNCHER_MAX_APPS) launcher_open(i);
    else return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "i=-1..11");
    cJSON *o = cJSON_CreateObject();
    cJSON_AddBoolToObject(o, "ok", true);
    return send_json(req, o);
}

static esp_err_t touch_post_h(httpd_req_t *req)
{
    AUTH();
    return webui_touch_handle(req);
}

// POST /api/pixelclean: one pixel-cleaning colour cycle now (the LVGL tick starts it; a touch stops it)
static esp_err_t pixelclean_post_h(httpd_req_t *req)
{
    AUTH();
    if (!launcher_pixel_clean_now()) return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Not available while the Wi-Fi setup screen is shown");
    cJSON *o = cJSON_CreateObject();
    cJSON_AddBoolToObject(o, "ok", true);
    return send_json(req, o);
}

// ---------- display / clock preferences ----------
static cJSON *ui_to_json(void)
{
    ui_cfg_t u;
    uicfg_get(&u);
    cJSON *o = cJSON_CreateObject();
    cJSON_AddNumberToObject(o, "tz", u.tz);
    cJSON_AddNumberToObject(o, "clock_24h", u.clock_24h);
    cJSON_AddNumberToObject(o, "clock_style", u.clock_style);
    cJSON_AddNumberToObject(o, "saver_mode", u.saver_mode);
    cJSON_AddNumberToObject(o, "saver_dim", u.saver_dim);
    cJSON_AddNumberToObject(o, "night_on", u.night_on);
    cJSON_AddNumberToObject(o, "night_start_h", u.night_start_h);
    cJSON_AddNumberToObject(o, "night_end_h", u.night_end_h);
    cJSON_AddNumberToObject(o, "night_bright", u.night_bright);
    cJSON_AddNumberToObject(o, "home_clock", u.home_clock);
    cJSON_AddNumberToObject(o, "show_seconds", u.show_seconds);
    cJSON_AddNumberToObject(o, "fit_inset", u.fit_inset);
    cJSON_AddNumberToObject(o, "fit_dx", u.fit_dx);
    cJSON_AddNumberToObject(o, "fit_dy", u.fit_dy);
    cJSON_AddNumberToObject(o, "saver_clock_size", u.saver_clock_size);
    cJSON_AddNumberToObject(o, "volume", u.volume);
    cJSON_AddNumberToObject(o, "saver_items", u.saver_items);
    cJSON_AddNumberToObject(o, "saver_detail", u.saver_detail);
    cJSON_AddNumberToObject(o, "night_hide_home", u.night_hide_home);
    cJSON_AddNumberToObject(o, "night_hide_saver_clock", u.night_hide_saver_clock);
    cJSON_AddNumberToObject(o, "night_hide_radar_text", u.night_hide_radar_text);
    cJSON_AddNumberToObject(o, "pclean_on", u.pclean_on);
    cJSON_AddNumberToObject(o, "pclean_h", u.pclean_h);
    cJSON_AddNumberToObject(o, "pclean_min", u.pclean_min);
    cJSON_AddNumberToObject(o, "night_sim", u.night_sim);
    cJSON_AddNumberToObject(o, "clock_tap", u.clock_tap);
    cJSON_AddNumberToObject(o, "clock_pos", u.clock_pos);
    cJSON_AddNumberToObject(o, "radar_clock_pos", u.radar_clock_pos);
    cJSON_AddNumberToObject(o, "awake_clock_size", u.awake_clock_size);
    cJSON_AddNumberToObject(o, "bounce_speed", u.bounce_speed);
    cJSON_AddNumberToObject(o, "aircraft_over_clock", u.aircraft_over_clock);
    cJSON_AddNumberToObject(o, "cal_chip", u.cal_chip);
    cJSON_AddNumberToObject(o, "analog_style", u.analog_style);
    cJSON_AddNumberToObject(o, "radar_clock_kind", u.radar_clock_kind);
    cJSON_AddNumberToObject(o, "analog_hide", u.analog_hide);
    cJSON_AddNumberToObject(o, "analog_sec_radar", u.analog_sec_radar);
    cJSON_AddNumberToObject(o, "digital_style", u.digital_style);
    cJSON_AddNumberToObject(o, "lang", u.lang);
    cJSON_AddNumberToObject(o, "bg_on", u.bg_on);
    for (int i = 0; i < BG_SLOTS; i++) {
        char key[12];
        snprintf(key, sizeof(key), "bg_dim%d", i);
        cJSON_AddNumberToObject(o, key, u.bg_dim[i]);
    }
    cJSON *tz =cJSON_AddArrayToObject(o, "tz_names");
    for (int i = 0; i < settings_tz_count(); i++) cJSON_AddItemToArray(tz, cJSON_CreateString(settings_tz_name(i)));
    return o;
}

static esp_err_t ui_get_h(httpd_req_t *req)
{
    AUTH();
    return send_json(req, ui_to_json());
}

// Returns NULL, or the reason a value was refused (nothing is applied then).
static const char *ui_apply_json(cJSON *j, ui_cfg_t *up)
{
    if (!num_in_range(j, "awake_clock_size", 0, 3)) return "awake_clock_size: 0 to 3";
    if (!num_in_range(j, "bounce_speed", UICFG_BOUNCE_SPEED_MIN, UICFG_BOUNCE_SPEED_MAX)) return "bounce_speed: 10 to 150";
    if (!num_in_range(j, "analog_style", 0, ANALOG_STYLE_COUNT - 1)) return "analog_style: 0 to 6";
    if (!num_in_range(j, "radar_clock_kind", 0, RADAR_CLOCK_KIND_COUNT - 1)) return "radar_clock_kind: 0 to 2";
    if (!num_in_range(j, "analog_hide", 0, ANALOG_HIDE_MASK)) return "analog_hide: 0 to 15";
    if (!num_in_range(j, "analog_sec_radar", 0, 1)) return "analog_sec_radar: 0 or 1";
    if (!num_in_range(j, "digital_style", 0, 2)) return "digital_style: 0 to 2";
    if (!num_in_range(j, "lang", 0, LANG_COUNT - 1)) return "lang: 0 (English) or 1 (Polish)";
    ui_cfg_t u = *up;
    NUMI(j, "tz", u.tz);
    NUMI(j, "clock_24h", u.clock_24h);
    NUMI(j, "clock_style", u.clock_style);
    NUMI(j, "saver_mode", u.saver_mode);
    NUMI(j, "saver_dim", u.saver_dim);
    NUMI(j, "night_on", u.night_on);
    NUMI(j, "night_start_h", u.night_start_h);
    NUMI(j, "night_end_h", u.night_end_h);
    NUMI(j, "night_bright", u.night_bright);
    NUMI(j, "home_clock", u.home_clock);
    NUMI(j, "show_seconds", u.show_seconds);
    NUMI(j, "fit_inset", u.fit_inset);
    {   // signed fields (-20..20): NUMI clamps to 0..255
        cJSON *v;
        if (cJSON_IsNumber(v = cJSON_GetObjectItem(j, "fit_dx"))) u.fit_dx = (int8_t)(v->valuedouble < -20 ? -20 : v->valuedouble > 20 ? 20 : (int)v->valuedouble);
        if (cJSON_IsNumber(v = cJSON_GetObjectItem(j, "fit_dy"))) u.fit_dy = (int8_t)(v->valuedouble < -20 ? -20 : v->valuedouble > 20 ? 20 : (int)v->valuedouble);
    }
    NUMI(j, "saver_clock_size", u.saver_clock_size);
    NUMI(j, "volume", u.volume);
    NUMI(j, "saver_items", u.saver_items);
    NUMI(j, "saver_detail", u.saver_detail);
    NUMI(j, "night_hide_home", u.night_hide_home);
    NUMI(j, "night_hide_saver_clock", u.night_hide_saver_clock);
    NUMI(j, "night_hide_radar_text", u.night_hide_radar_text);
    NUMI(j, "pclean_on", u.pclean_on);
    NUMI(j, "pclean_h", u.pclean_h);
    NUMI(j, "pclean_min", u.pclean_min);
    NUMI(j, "night_sim", u.night_sim);
    NUMI(j, "clock_tap", u.clock_tap);
    NUMI(j, "clock_pos", u.clock_pos);
    NUMI(j, "radar_clock_pos", u.radar_clock_pos);
    NUMI(j, "awake_clock_size", u.awake_clock_size);
    NUMI(j, "bounce_speed", u.bounce_speed);
    NUMI(j, "aircraft_over_clock", u.aircraft_over_clock);
    NUMI(j, "cal_chip", u.cal_chip);
    NUMI(j, "analog_style", u.analog_style);
    NUMI(j, "radar_clock_kind", u.radar_clock_kind);
    NUMI(j, "analog_hide", u.analog_hide);
    NUMI(j, "analog_sec_radar", u.analog_sec_radar);
    NUMI(j, "digital_style", u.digital_style);
    NUMI(j, "lang", u.lang);
    NUMI(j, "bg_on", u.bg_on);
    for (int i = 0; i < BG_SLOTS; i++) {
        char key[12];
        snprintf(key, sizeof(key), "bg_dim%d", i);
        NUMI(j, key, u.bg_dim[i]);
    }
    *up = u;
    return NULL;
}

static esp_err_t ui_post_h(httpd_req_t *req)
{
    AUTH();
    cJSON *j = read_json(req);
    if (!j) return ESP_OK;  // read_json has answered
    ui_cfg_t u;
    uicfg_get(&u);
    const char *bad = ui_apply_json(j, &u);
    cJSON_Delete(j);
    if (bad) return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, bad);
    const esp_err_t ur = uicfg_update(&u);
    if (ur != ESP_OK) return send_save_err(req, ur, "display settings");
    launcher_refresh_brightness();
    launcher_fit_changed();
    bg_image_changed(false);
    return send_json(req, ui_to_json());
}

// ---------- background pictures (files in flash, see bg_image.h) ----------
#define BG_CHUNK 4096
#define BG_YIELD_BYTES (64 * 1024)  // a fast upload never blocks in recv: give core 0's idle task a tick now and then

// "?slot=N" of the request: 0..BG_SLOTS-1, or -1
static int bg_slot_arg(httpd_req_t *req)
{
    char q[24], v[8];
    if (httpd_req_get_url_query_str(req, q, sizeof(q)) != ESP_OK || httpd_query_key_value(q, "slot", v, sizeof(v)) != ESP_OK) return -1;
    char *end = NULL;
    const long n = strtol(v, &end, 10);
    return (end != v && *end == 0 && n >= 0 && n < BG_SLOTS) ? (int)n : -1;
}

static cJSON *bg_slot_json(int slot)
{
    bg_info_t b;
    bg_image_info(slot, &b);
    cJSON *o = cJSON_CreateObject();
    cJSON_AddNumberToObject(o, "slot", slot);
    cJSON_AddBoolToObject(o, "present", b.present);
    cJSON_AddStringToObject(o, "kind", b.kind);
    cJSON_AddNumberToObject(o, "w", b.w);
    cJSON_AddNumberToObject(o, "h", b.h);
    cJSON_AddNumberToObject(o, "bytes", b.bytes);
    cJSON_AddNumberToObject(o, "frames", b.frames);
    cJSON_AddBoolToObject(o, "ok", b.ok);
    cJSON_AddStringToObject(o, "err", b.err);
    return o;
}

static esp_err_t bg_get_h(httpd_req_t *req)
{
    AUTH();
    cJSON *o = cJSON_CreateObject();
    cJSON *a = cJSON_AddArrayToObject(o, "slots");
    for (int i = 0; i < BG_SLOTS; i++) cJSON_AddItemToArray(a, bg_slot_json(i));
    bg_quota_t q;
    bg_image_quota(&q);
    cJSON *qj = cJSON_AddObjectToObject(o, "quota");
    cJSON_AddNumberToObject(qj, "used", q.used);
    cJSON_AddNumberToObject(qj, "free", q.free_bytes);
    cJSON_AddNumberToObject(qj, "total", q.quota);
    cJSON *lj = cJSON_AddObjectToObject(o, "limits");  // the panel shrinks pictures to these before it uploads
    cJSON_AddNumberToObject(lj, "png_dim", BG_PNG_MAX_DIM);
    cJSON_AddNumberToObject(lj, "gif_dim", BG_GIF_MAX_DIM);
    cJSON_AddNumberToObject(lj, "gif_frames", BG_GIF_MAX_FRAMES);
    cJSON_AddNumberToObject(lj, "file_bytes", BG_FILE_MAX);
    return send_json(req, o);
}

static esp_err_t bg_reject(httpd_req_t *req, const char *why)
{
    httpd_resp_set_status(req, "400 Bad Request");
    cJSON *o = cJSON_CreateObject();
    cJSON_AddBoolToObject(o, "ok", false);
    cJSON_AddStringToObject(o, "err", why);
    return send_json(req, o);
}

// POST /api/bg?slot=N, the raw PNG / GIF as the body. The body is streamed into flash in small chunks (the header is checked on
// the first one); after a refusal it is still read to the end, so the browser gets the reason instead of a reset connection.
static esp_err_t bg_post_h(httpd_req_t *req)
{
    AUTH();
    const int slot = bg_slot_arg(req);
    if (slot < 0) return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "slot=0..3");
    char err[BG_ERR_LEN] = "";
    bg_upload_t *u = bg_upload_begin(slot, req->content_len, err);
    uint8_t *buf = req->content_len <= WEBUI_BG_BODY_MAX ? heap_caps_malloc(BG_CHUNK, MALLOC_CAP_SPIRAM) : NULL;
    const bool have_buf = buf != NULL;
    if (u && !have_buf) {
        bg_upload_abort(u);
        u = NULL;
        snprintf(err, sizeof(err), "out of memory");
    }
    size_t got = 0;
    int timeouts = 0;
    while (have_buf && got < req->content_len) {
        const size_t want = req->content_len - got < BG_CHUNK ? req->content_len - got : BG_CHUNK;
        const int n = httpd_req_recv(req, (char *)buf, want);
        if (n == HTTPD_SOCK_ERR_TIMEOUT) {
            if (++timeouts > 10) break;
            continue;
        }
        if (n <= 0) break;
        timeouts = 0;
        if (u && !bg_upload_write(u, buf, (size_t)n, err)) {  // refused: stop storing, keep reading
            bg_upload_abort(u);
            u = NULL;
        }
        if ((got / BG_YIELD_BYTES) != ((got + (size_t)n) / BG_YIELD_BYTES)) vTaskDelay(1);
        got += (size_t)n;
    }
    heap_caps_free(buf);
    if (got < req->content_len && have_buf) {  // the connection broke: nothing to answer
        if (u) bg_upload_abort(u);
        ESP_LOGW(TAG, "background upload interrupted at %u of %u bytes", (unsigned)got, (unsigned)req->content_len);
        return httpd_resp_send_err(req, HTTPD_408_REQ_TIMEOUT, "Upload interrupted");
    }
    bg_info_t info;
    if (!u || !bg_upload_end(u, &info, err)) return bg_reject(req, err[0] ? err : "upload refused");
    cJSON *o = bg_slot_json(slot);
    cJSON_AddBoolToObject(o, "uploaded", true);
    return send_json(req, o);
}

static esp_err_t bg_delete_h(httpd_req_t *req)
{
    AUTH();
    const int slot = bg_slot_arg(req);
    if (slot < 0) return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "slot=0..3");
    bg_image_remove(slot);
    return send_json(req, bg_slot_json(slot));
}

// ---------- rotation ----------
static esp_err_t orient_get_h(httpd_req_t *req)
{
    AUTH();
    orient_status_t st;
    orient_get(&st);
    cJSON *o = cJSON_CreateObject();
    cJSON_AddNumberToObject(o, "mode", st.mode);
    cJSON_AddNumberToObject(o, "applied_deg", st.applied_deg);
    cJSON_AddBoolToObject(o, "calibrated", st.calibrated);
    cJSON_AddBoolToObject(o, "have_pose_a", st.have_pose_a);
    return send_json(req, o);
}

static esp_err_t orient_cal_post_h(httpd_req_t *req)
{
    AUTH();
    cJSON *j = read_json(req);
    if (!j) return ESP_OK;  // read_json has answered
    cJSON *p = cJSON_GetObjectItem(j, "pose");
    if (!cJSON_IsString(p) || (p->valuestring[0] != 'A' && p->valuestring[0] != 'B')) {
        cJSON_Delete(j);
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "pose must be A or B");
    }
    esp_err_t r = orient_capture_pose(p->valuestring[0]);
    cJSON_Delete(j);
    cJSON *o = cJSON_CreateObject();
    cJSON_AddBoolToObject(o, "ok", r == ESP_OK);
    cJSON_AddStringToObject(o, "error", r == ESP_OK ? "" : r == ESP_ERR_INVALID_ARG ? "The board was not turned enough between the two poses"
                                       : r == ESP_ERR_INVALID_STATE ? "Capture pose A first" : "IMU reading failed");
    orient_status_t st;
    orient_get(&st);
    cJSON_AddBoolToObject(o, "calibrated", st.calibrated);
    cJSON_AddBoolToObject(o, "have_pose_a", st.have_pose_a);
    return send_json(req, o);
}

// ---------- password + OTA ----------
static esp_err_t password_post_h(httpd_req_t *req)
{
    AUTH();
    cJSON *j = read_json(req);
    if (!j) return ESP_OK;  // read_json has answered
    cJSON *pw = cJSON_GetObjectItem(j, "pw");
    if (!cJSON_IsString(pw) || strlen(pw->valuestring) > 32) {
        cJSON_Delete(j);
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "pw must be a string of at most 32 characters");
    }
    esp_err_t r = panel_password_set(pw->valuestring);
    cJSON_Delete(j);
    cJSON *o = cJSON_CreateObject();
    char cur[33];
    cJSON_AddBoolToObject(o, "ok", r == ESP_OK);
    cJSON_AddBoolToObject(o, "set", panel_password_get(cur));
    return send_json(req, o);
}

static void restart_cb(void *arg) { settings_flush(); alarm_flush(); calfeed_flush(); meteo_flush(); radio_flush(); esp_restart(); }

// Diagnostics (/api/diag): outcome of the last restore, with uptime in ms (the firmware write keeps its own in ota_core.c)
typedef struct {
    esp_err_t last_result;
    int64_t last_ms;
    int n_applied;
    int n_failed;
} op_diag_t;
static op_diag_t s_restore_diag;

void ota_schedule_restart(void)
{
    static esp_timer_handle_t t;  // only one OTA can run (see ota_busy_acquire), so one timer is enough
    esp_timer_create_args_t a = {.callback = restart_cb, .name = "ota_restart"};
    if (esp_timer_create(&a, &t) == ESP_OK) esp_timer_start_once(t, 1500000);
}

static esp_err_t ota_fail(httpd_req_t *req, ota_ctx_t *c, char *buf, httpd_err_code_t code, esp_err_t why, const char *msg)
{
    if (c) ota_core_abort(c);
    free(buf);
    ota_note(why);
    ESP_LOGW(TAG, "OTA rejected: %s (%s)", msg, esp_err_to_name(why));
    return httpd_resp_send_err(req, code, msg);
}

// Receives the body into the slot. Answers with an error itself and returns false on failure (the slot is then aborted).
static bool ota_receive(httpd_req_t *req, ota_ctx_t *c, esp_err_t *sent)
{
    char *buf = malloc(4096);
    if (!buf) {
        *sent = ota_fail(req, c, NULL, HTTPD_500_INTERNAL_SERVER_ERROR, ESP_ERR_NO_MEM, "Out of memory");
        return false;
    }
    int timeouts = 0;
    while (c->got < req->content_len) {
        size_t want = req->content_len - c->got < 4096 ? req->content_len - c->got : 4096;
        int n = httpd_req_recv(req, buf, want);
        if (n == HTTPD_SOCK_ERR_TIMEOUT) {
            if (++timeouts > 10) {
                *sent = ota_fail(req, c, buf, HTTPD_408_REQ_TIMEOUT, ESP_ERR_TIMEOUT, "Upload timed out");
                return false;
            }
            continue;
        }
        timeouts = 0;
        if (n <= 0) {
            *sent = ota_fail(req, c, buf, HTTPD_500_INTERNAL_SERVER_ERROR, ESP_FAIL, "Upload interrupted");
            return false;
        }
        const esp_err_t fe = ota_core_feed(c, (const uint8_t *)buf, n);
        if (fe == ESP_ERR_INVALID_ARG) {
            *sent = ota_fail(req, c, buf, HTTPD_400_BAD_REQUEST, fe, "Not an ESP Tracker firmware image");
            return false;
        }
        if (fe != ESP_OK) {
            *sent = ota_fail(req, c, buf, HTTPD_500_INTERNAL_SERVER_ERROR, fe, "Flash write failed");
            return false;
        }
    }
    free(buf);
    return true;
}

static esp_err_t ota_post_inner(httpd_req_t *req)
{
    char pw[33];
    if (OTA_REQUIRE_PASSWORD && !panel_password_get(pw))
        return httpd_resp_send_err(req, HTTPD_403_FORBIDDEN, "Set a panel password first");
    ota_ctx_t c;
    const esp_err_t be = ota_core_begin(&c, req->content_len);
    if (be == ESP_ERR_INVALID_SIZE) {
        ota_note(be);
        ESP_LOGW(TAG, "OTA rejected: firmware size %u", (unsigned)req->content_len);
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Bad firmware size");
    }
    if (be != ESP_OK) {
        ota_note(be);
        ESP_LOGW(TAG, "OTA begin failed: %s", esp_err_to_name(be));
        return httpd_resp_send_500(req);
    }
    esp_err_t sent = ESP_OK;
    if (!ota_receive(req, &c, &sent)) return sent;
    const esp_err_t er = ota_core_finish(&c, true);
    if (er != ESP_OK) {
        if (c.fail == OTA_FAIL_SHORT) return ota_fail(req, NULL, NULL, HTTPD_400_BAD_REQUEST, er, "Image too short");
        ota_note(er);
        if (c.fail == OTA_FAIL_END) {
            ESP_LOGW(TAG, "OTA image verification failed: %s", esp_err_to_name(er));
            return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Image verification failed");
        }
        ESP_LOGW(TAG, "OTA set boot partition failed: %s", esp_err_to_name(er));
        return httpd_resp_send_500(req);
    }
    ota_note(ESP_OK);
    ESP_LOGI(TAG, "OTA ok: %u bytes -> %s, restarting", (unsigned)c.got, c.part->label);
    cJSON *o = cJSON_CreateObject();
    cJSON_AddBoolToObject(o, "ok", true);
    cJSON_AddNumberToObject(o, "bytes", c.got);
    esp_err_t r = send_json(req, o);
    ota_schedule_restart();
    return r;
}

static esp_err_t ota_post_h(httpd_req_t *req)
{
    AUTH();
    if (!ota_busy_acquire()) {
        httpd_resp_set_status(req, "409 Conflict");
        return httpd_resp_send(req, "Update already running", HTTPD_RESP_USE_STRLEN);
    }
    radio_stop();  // the stream, decoder and 96 KB buffer compete with the upload for CPU, bandwidth and internal RAM
    flights_set_paused(true);  // the board reboots after a good upload; after a failed one the radar resumes below
    meteo_set_paused(true);
    esp_err_t r = ota_post_inner(req);
    meteo_set_paused(false);
    flights_set_paused(false);
    ota_busy_release();
    return r;
}

// ---------- online update (GitHub Releases): the board talks to GitHub itself, the panel only starts and polls ----------
static const char *const UPDATE_STATE_NAMES[] = {"idle", "checking", "downloading", "installing", "error"};

static esp_err_t update_get_h(httpd_req_t *req)
{
    AUTH();
    ota_online_info_t i;
    ota_online_get(&i);
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "current", i.current);
    cJSON_AddStringToObject(o, "latest", i.latest);
    cJSON_AddBoolToObject(o, "available", i.available);
    cJSON_AddStringToObject(o, "notes", i.notes);
    cJSON_AddNumberToObject(o, "size", i.size);
    cJSON_AddNumberToObject(o, "checked_ago_s", i.checked_ago_s);
    cJSON_AddStringToObject(o, "state", UPDATE_STATE_NAMES[i.state]);
    cJSON_AddNumberToObject(o, "progress", i.progress);
    cJSON_AddStringToObject(o, "error", i.error);
    return send_json(req, o);
}

// Answer of the two update POSTs: 202 when the worker started, otherwise the status for the reason.
static esp_err_t update_start_reply(httpd_req_t *req, esp_err_t r)
{
    const char *status = "202 Accepted";
    const char *msg = NULL;
    if (r == ESP_ERR_INVALID_STATE) { status = "409 Conflict"; msg = "An update operation is already running"; }
    else if (r == ESP_ERR_NOT_FINISHED) { status = "429 Too Many Requests"; msg = "Checked a moment ago, try again in a few seconds"; }
    else if (r == ESP_ERR_NOT_FOUND) { status = "400 Bad Request"; msg = "No newer signed release is known: check for updates first"; }
    else if (r != ESP_OK) { status = "500 Internal Server Error"; msg = "Could not start the update worker"; }
    httpd_resp_set_status(req, status);
    cJSON *o = cJSON_CreateObject();
    cJSON_AddBoolToObject(o, "ok", r == ESP_OK);
    if (msg) cJSON_AddStringToObject(o, "error", msg);
    return send_json(req, o);
}

static esp_err_t update_check_post_h(httpd_req_t *req)
{
    AUTH();
    return update_start_reply(req, ota_online_check());
}

static esp_err_t update_install_post_h(httpd_req_t *req)
{
    AUTH();
    return update_start_reply(req, ota_online_install());
}

// ---------- map prefetch ----------
static esp_err_t map_prefetch_now(int *total) { return maptiles_prefetch_here(total); }

static esp_err_t map_prefetch_post_h(httpd_req_t *req)
{
    AUTH();
    int total = 0;
    esp_err_t r = map_prefetch_now(&total);
    cJSON *o = cJSON_CreateObject();
    cJSON_AddBoolToObject(o, "ok", r == ESP_OK);
    cJSON_AddBoolToObject(o, "busy", r == ESP_ERR_INVALID_STATE);
    cJSON_AddNumberToObject(o, "total", total);
    return send_json(req, o);
}

static esp_err_t map_status_get_h(httpd_req_t *req)
{
    AUTH();
    int done = 0, total = 0;
    maptiles_prefetch_status(&done, &total);
    cJSON *o = cJSON_CreateObject();
    cJSON_AddNumberToObject(o, "done", done);
    cJSON_AddNumberToObject(o, "total", total);
    cJSON_AddBoolToObject(o, "active", done < total);
    {   // why the map is or is not there: result of the last download run and the state of the flash cache
        maptiles_stats_t ms;
        maptiles_get_stats(&ms);
        cJSON_AddNumberToObject(o, "anchor_lat", ms.anchor_lat);
        cJSON_AddNumberToObject(o, "anchor_lon", ms.anchor_lon);
        cJSON_AddNumberToObject(o, "tiles_failed", ms.tiles_failed);
        cJSON_AddBoolToObject(o, "complete", ms.complete);
        cJSON_AddBoolToObject(o, "offline_only", ms.offline_only);
        cJSON_AddNumberToObject(o, "last_http", ms.last_http);
        cJSON_AddNumberToObject(o, "last_err", ms.last_err);
        cJSON_AddNumberToObject(o, "last_run_s", ms.last_run_s);
        cJSON_AddNumberToObject(o, "flash_tiles", ms.flash_tiles);
        cJSON_AddNumberToObject(o, "flash_free_bytes", ms.flash_free_bytes);
        cJSON_AddNumberToObject(o, "write_failures", ms.write_failures);
        cJSON_AddNumberToObject(o, "gc_err", ms.gc_err);
        cJSON_AddNumberToObject(o, "gc_wipe_ms", ms.gc_wipe_ms);
        cJSON_AddNumberToObject(o, "tiles_ram", ms.tiles_ram);
        cJSON_AddNumberToObject(o, "decode_ok", ms.decode_ok);
        cJSON_AddNumberToObject(o, "decode_failures", ms.decode_failures);
        cJSON_AddNumberToObject(o, "decode_last_ms", ms.decode_last_ms);
        cJSON_AddNumberToObject(o, "decode_avg_ms", ms.decode_avg_ms);
        cJSON_AddNumberToObject(o, "decode_max_ms", ms.decode_max_ms);
        cJSON_AddNumberToObject(o, "decode_last_err", ms.decode_last_err);
    }
    return send_json(req, o);
}

// ---------- menu layout (order, hidden apps, start app) ----------
static int menu_find_app(uint16_t id)  // index of the listed app with this id, -1 if none
{
    for (int i = 0; i < launcher_app_count(); i++)
        if (launcher_app_listed(i) && menu_app_id(launcher_app_name(i)) == id) return i;
    return -1;
}

static cJSON *menu_to_json(void)
{
    menu_cfg_t m;
    menucfg_get(&m);
    cJSON *o = cJSON_CreateObject();
    cJSON *arr = cJSON_AddArrayToObject(o, "apps");
    bool used[32] = {0};
    // stored layout first (same rule as the launcher), then the apps that are not stored yet, visible
    for (int k = 0; k < m.count && k < MENU_MAX; k++) {
        int i = menu_find_app(m.e[k].id);
        if (i < 0 || i >= 32 || used[i]) continue;
        used[i] = true;
        cJSON *a = cJSON_CreateObject();
        cJSON_AddNumberToObject(a, "id", m.e[k].id);
        cJSON_AddStringToObject(a, "name", launcher_app_name(i));
        cJSON_AddBoolToObject(a, "hidden", m.e[k].hidden != 0);
        cJSON_AddItemToArray(arr, a);
    }
    for (int i = 0; i < launcher_app_count() && i < 32; i++) {
        if (used[i] || !launcher_app_listed(i)) continue;
        cJSON *a = cJSON_CreateObject();
        cJSON_AddNumberToObject(a, "id", menu_app_id(launcher_app_name(i)));
        cJSON_AddStringToObject(a, "name", launcher_app_name(i));
        cJSON_AddBoolToObject(a, "hidden", false);
        cJSON_AddItemToArray(arr, a);
    }
    cJSON_AddNumberToObject(o, "start", m.start_id);
    return o;
}

// Applies {apps:[{id,hidden}], start} (ids that are not listed apps are ignored)
static esp_err_t menu_apply_json(cJSON *j)
{
    menu_cfg_t m;
    menucfg_get(&m);
    cJSON *apps = cJSON_GetObjectItem(j, "apps"), *it;
    if (cJSON_IsArray(apps)) {
        int n = 0;
        cJSON_ArrayForEach(it, apps)
        {
            cJSON *id = cJSON_GetObjectItem(it, "id"), *hd = cJSON_GetObjectItem(it, "hidden");
            if (!cJSON_IsNumber(id) || id->valuedouble < 1 || id->valuedouble > 65535 || n >= MENU_MAX) continue;
            if (menu_find_app((uint16_t)id->valuedouble) < 0) continue;
            m.e[n].id = (uint16_t)id->valuedouble;
            m.e[n].hidden = cJSON_IsTrue(hd) || (cJSON_IsNumber(hd) && hd->valuedouble != 0);
            m.e[n].pad = 0;
            n++;
        }
        m.count = (uint8_t)n;
    }
    cJSON *st = cJSON_GetObjectItem(j, "start");
    if (cJSON_IsNumber(st)) m.start_id = (st->valuedouble >= 1 && st->valuedouble <= 65535 && menu_find_app((uint16_t)st->valuedouble) >= 0) ? (uint16_t)st->valuedouble : 0;
    const esp_err_t r = menucfg_update(&m);
    if (r == ESP_OK) launcher_menu_changed();
    return r;
}

static esp_err_t menu_get_h(httpd_req_t *req)
{
    AUTH();
    return send_json(req, menu_to_json());
}

static esp_err_t menu_post_h(httpd_req_t *req)
{
    AUTH();
    cJSON *j = read_json(req);
    if (!j) return ESP_OK;  // read_json has answered
    const esp_err_t r = menu_apply_json(j);
    cJSON_Delete(j);
    if (r != ESP_OK) return send_save_err(req, r, "menu");
    return send_json(req, menu_to_json());
}

// ---------- alarms ----------
static cJSON *alarms_to_json(void)
{
    alarm_cfg_t c;
    alarm_get(&c);
    cJSON *o = cJSON_CreateObject();
    cJSON *arr = cJSON_AddArrayToObject(o, "alarms");
    for (int i = 0; i < ALARM_COUNT; i++) {
        cJSON *a = cJSON_CreateObject();
        cJSON_AddNumberToObject(a, "hour", c.a[i].hour);
        cJSON_AddNumberToObject(a, "min", c.a[i].min);
        cJSON_AddNumberToObject(a, "days", c.a[i].days);
        cJSON_AddNumberToObject(a, "on", c.a[i].on);
        cJSON_AddStringToObject(a, "label", c.a[i].label);
        cJSON_AddItemToArray(arr, a);
    }
    cJSON *wz = cJSON_AddArrayToObject(o, "world_tz");
    for (int i = 0; i < 3; i++) cJSON_AddItemToArray(wz, cJSON_CreateNumber(c.world_tz[i]));
    cJSON_AddNumberToObject(o, "snooze_min", c.snooze_min);
    return o;
}

static esp_err_t alarms_apply_json(cJSON *j)
{
    alarm_cfg_t c;
    alarm_get(&c);
    cJSON *arr = cJSON_GetObjectItem(j, "alarms"), *it;
    int i = 0;
    if (cJSON_IsArray(arr))
        cJSON_ArrayForEach(it, arr)
        {
            if (i >= ALARM_COUNT) break;
            NUMI(it, "hour", c.a[i].hour);
            NUMI(it, "min", c.a[i].min);
            NUMI(it, "days", c.a[i].days);
            NUMI(it, "on", c.a[i].on);
            FSTR(it, "label", c.a[i].label);
            i++;
        }
    cJSON *wz = cJSON_GetObjectItem(j, "world_tz");
    for (int k = 0; k < 3 && cJSON_IsArray(wz); k++) {
        cJSON *v = cJSON_GetArrayItem(wz, k);
        if (cJSON_IsNumber(v)) c.world_tz[k] = (uint8_t)clampd(v->valuedouble, 255.0);
    }
    NUMI(j, "snooze_min", c.snooze_min);
    return alarm_set(&c);  // the component validates (hours, minutes, weekday mask, snooze 1..30)
}

static esp_err_t alarms_get_h(httpd_req_t *req)
{
    AUTH();
    cJSON *o = alarms_to_json();
    cJSON *tz = cJSON_AddArrayToObject(o, "tz_names");
    for (int i = 0; i < settings_tz_count(); i++) cJSON_AddItemToArray(tz, cJSON_CreateString(settings_tz_name(i)));
    return send_json(req, o);
}

static esp_err_t alarms_post_h(httpd_req_t *req)
{
    AUTH();
    cJSON *j = read_json(req);
    if (!j) return ESP_OK;  // read_json has answered
    const esp_err_t r = alarms_apply_json(j);
    cJSON_Delete(j);
    if (r != ESP_OK) return send_save_err(req, r, "alarms");
    return send_json(req, alarms_to_json());
}

// ---------- calendar notifications. The iCal addresses are secrets: they are never returned, only url_set + scheme/host hint. ----------
static void cal_url_hint(const char *url, char *out, size_t n)
{
    out[0] = 0;
    const char *host = strstr(url, "://");
    if (!host) return;
    host += 3;
    size_t len = strcspn(host, "/?#");
    snprintf(out, n, "%.*s%.*s/...", (int)(host - url), url, (int)len, host);
}

static cJSON *cal_to_json(bool with_status)
{
    cal_cfg_t c;
    calfeed_get(&c);
    cJSON *o = cJSON_CreateObject();
    cJSON_AddBoolToObject(o, "enabled", c.enabled);
    cJSON_AddBoolToObject(o, "wake_screen", c.wake_screen);
    cJSON_AddNumberToObject(o, "lead_min", c.lead_min);
    cJSON_AddNumberToObject(o, "lead2_min", c.lead2_min);
    cJSON_AddNumberToObject(o, "refresh_min", c.refresh_min);
    cJSON_AddBoolToObject(o, "quiet_on", c.quiet_on);
    cJSON_AddNumberToObject(o, "quiet_from", c.quiet_from);
    cJSON_AddNumberToObject(o, "quiet_to", c.quiet_to);
    cJSON_AddNumberToObject(o, "sources", CAL_SRC_COUNT);
    if (with_status) {
        calfeed_status_t st;
        calfeed_status(&st);
        static const char *const k_src_state[] = {"unknown", "ok", "error"};   // indexed by CAL_SRC_*
        cJSON *u = cJSON_AddArrayToObject(o, "urls");
        for (int i = 0; i < CAL_SRC_COUNT; i++) {
            char hint[96];
            cal_url_hint(c.url[i], hint, sizeof(hint));
            cJSON *s = cJSON_CreateObject();
            cJSON_AddBoolToObject(s, "url_set", c.url[i][0] != 0);
            cJSON_AddStringToObject(s, "url_hint", hint);
            cJSON_AddStringToObject(s, "state", k_src_state[st.src_state[i] <= CAL_SRC_ERR ? st.src_state[i] : CAL_SRC_UNKNOWN]);
            cJSON_AddItemToArray(u, s);
        }
        cJSON *sj = cJSON_AddObjectToObject(o, "status");
        cJSON_AddBoolToObject(sj, "enabled", st.enabled);
        cJSON_AddNumberToObject(sj, "sources_ok", st.sources_ok);
        cJSON_AddNumberToObject(sj, "sources_err", st.sources_err);
        cJSON_AddNumberToObject(sj, "events", st.events);
        cJSON_AddNumberToObject(sj, "last_sync", (double)st.last_sync);
        cJSON_AddStringToObject(sj, "last_error", st.last_error);
    }
    return o;
}

// Absent URL keeps the stored one, a non-empty string replaces it, clear_url_N empties it.
static esp_err_t cal_apply_json_why(cJSON *j, const char **why)
{
    cal_cfg_t c;
    calfeed_get(&c);
    cJSON *v;
    *why = NULL;
    if (cJSON_IsBool(v = cJSON_GetObjectItem(j, "enabled"))) c.enabled = cJSON_IsTrue(v);
    if (cJSON_IsBool(v = cJSON_GetObjectItem(j, "wake_screen"))) c.wake_screen = cJSON_IsTrue(v);
    if (cJSON_IsBool(v = cJSON_GetObjectItem(j, "quiet_on"))) c.quiet_on = cJSON_IsTrue(v);
    NUMI(j, "lead_min", c.lead_min);
    if (!num_in_range(j, "lead2_min", 0, 59)) { *why = "lead2_min: 0 to 59"; return ESP_ERR_INVALID_ARG; }
    NUMI(j, "lead2_min", c.lead2_min);
    if (c.lead2_min && c.lead2_min >= c.lead_min) { *why = "lead2_min: must be shorter than lead_min (0 = off)"; return ESP_ERR_INVALID_ARG; }
    NUMI(j, "refresh_min", c.refresh_min);
    NUMI(j, "quiet_from", c.quiet_from);
    NUMI(j, "quiet_to", c.quiet_to);
    for (int i = 0; i < CAL_SRC_COUNT; i++) {
        char k[16];
        snprintf(k, sizeof(k), "clear_url_%d", i + 1);
        if (cJSON_IsTrue(cJSON_GetObjectItem(j, k))) c.url[i][0] = 0;
        snprintf(k, sizeof(k), "url_%d", i + 1);
        v = cJSON_GetObjectItem(j, k);
        if (cJSON_IsString(v) && v->valuestring[0]) {
            if (strlen(v->valuestring) >= CAL_URL_MAX) return ESP_ERR_INVALID_ARG;  // never store a cut address
            strlcpy(c.url[i], v->valuestring, CAL_URL_MAX);
        }
    }
    return calfeed_set(&c);  // the component sanitizes (lead 1..60, refresh 2..60, hours 0..23)
}

static esp_err_t cal_apply_json(cJSON *j)  // backup restore
{
    const char *why;
    return cal_apply_json_why(j, &why);
}

static esp_err_t cal_get_h(httpd_req_t *req)
{
    AUTH();
    return send_json(req, cal_to_json(true));
}

static esp_err_t cal_post_h(httpd_req_t *req)
{
    AUTH();
    cJSON *j = read_json(req);
    if (!j) return ESP_OK;  // read_json has answered
    const char *why;
    const esp_err_t r = cal_apply_json_why(j, &why);
    cJSON_Delete(j);
    if (why) return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, why);
    if (r != ESP_OK) return send_save_err(req, r, "calendar settings");
    return send_json(req, cal_to_json(true));
}

static esp_err_t cal_sync_post_h(httpd_req_t *req)
{
    AUTH();
    calfeed_sync_now();
    return send_json(req, cal_to_json(true));
}

#define CAL_EVENTS_MAX 24

static esp_err_t cal_events_get_h(httpd_req_t *req)
{
    AUTH();
    cal_event_view_t *ev = heap_caps_malloc(CAL_EVENTS_MAX * sizeof(*ev), MALLOC_CAP_SPIRAM);   // not on the 8 KB task stack
    if (!ev) return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "no memory");
    const int n = calfeed_events(ev, CAL_EVENTS_MAX);
    cJSON *o = cJSON_CreateObject();
    cJSON *a = cJSON_AddArrayToObject(o, "events");
    for (int i = 0; i < n; i++) {
        cJSON *e = cJSON_CreateObject();
        cJSON_AddNumberToObject(e, "start", (double)ev[i].start);
        cJSON_AddStringToObject(e, "title", ev[i].title);   // cJSON escapes the text
        cJSON_AddNumberToObject(e, "src", ev[i].src);
        cJSON_AddItemToArray(a, e);
    }
    heap_caps_free(ev);
    return send_json(req, o);
}

// The test takes up to 25 s: POST /api/cal/test starts it (idempotent), GET returns the calendar status plus
// "state":"idle|running|done" and, when done, "result":"ok|timeout|busy|error".
static esp_err_t cal_test_post_h(httpd_req_t *req)
{
    AUTH();
    if (webui_job_start(JOB_CAL_TEST) != ESP_OK) return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Cannot start the test");
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "state", "running");
    return send_json(req, o);
}

static esp_err_t cal_test_get_h(httpd_req_t *req)
{
    AUTH();
    esp_err_t r = ESP_OK;
    const job_state_t st = webui_job_state(JOB_CAL_TEST, &r);
    cJSON *o = cal_to_json(true);
    cJSON_AddStringToObject(o, "state", job_state_name(st));
    if (st == JOB_DONE)
        cJSON_AddStringToObject(o, "result", r == ESP_OK ? "ok" : r == ESP_ERR_TIMEOUT ? "timeout" : r == ESP_ERR_INVALID_STATE ? "busy" : "error");
    return send_json(req, o);
}

static esp_err_t cal_wipe_post_h(httpd_req_t *req)
{
    AUTH();
    calfeed_wipe();
    return send_json(req, cal_to_json(true));
}

// ---------- weather (Open-Meteo): settings, status and the current snapshot ----------
static const struct {
    const char *key;
    size_t off;       // offsetof into meteo_cfg_t (every field is a uint8_t)
    bool is_bool;
    int lo, hi;       // numbers only
    bool invert;      // bools only: the byte is an "off" switch, JSON true = byte 0 (widget_flags, whose only bit is METEO_WF_NO_BIG_FIRST)
} METEO_FIELDS[] = {
    {"enabled", offsetof(meteo_cfg_t, enabled), true, 0, 1},
    {"refresh_min", offsetof(meteo_cfg_t, refresh_min), false, METEO_REFRESH_MIN, METEO_REFRESH_MAX},
    {"unit_temp", offsetof(meteo_cfg_t, unit_temp), false, 0, METEO_TEMP_COUNT - 1},
    {"unit_wind", offsetof(meteo_cfg_t, unit_wind), false, 0, METEO_WIND_COUNT - 1},
    {"unit_press", offsetof(meteo_cfg_t, unit_press), false, 0, METEO_PRESS_COUNT - 1},
    {"radar_widget", offsetof(meteo_cfg_t, radar_widget), false, 0, METEO_WIDGET_COUNT - 1},
    {"radar_widget_saver", offsetof(meteo_cfg_t, radar_widget_saver), true, 0, 1},
    {"wind_ring", offsetof(meteo_cfg_t, wind_ring), true, 0, 1},
    {"rain_alert", offsetof(meteo_cfg_t, rain_alert), true, 0, 1},
    {"rain_alert_mm10", offsetof(meteo_cfg_t, rain_alert_mm10), false, METEO_RAIN_MM10_MIN, METEO_RAIN_MM10_MAX},
    {"aqi_on", offsetof(meteo_cfg_t, aqi_on), true, 0, 1},
    {"widget_size", offsetof(meteo_cfg_t, widget_size), false, METEO_WSIZE_MIN, METEO_WSIZE_MAX},
    {"widget_bright", offsetof(meteo_cfg_t, widget_bright), false, METEO_WBRIGHT_MIN, METEO_WBRIGHT_MAX},
    {"widget_pos", offsetof(meteo_cfg_t, widget_pos), false, 0, METEO_WPOS_COUNT - 1},
    {"widget_big_first", offsetof(meteo_cfg_t, widget_flags), true, 0, 1, true},
    {"wx_icon1", offsetof(meteo_cfg_t, wx_icon[0]), false, 0, METEO_WI_COUNT - 1},
    {"wx_icon2", offsetof(meteo_cfg_t, wx_icon[1]), false, 0, METEO_WI_COUNT - 1},
    {"wx_icon3", offsetof(meteo_cfg_t, wx_icon[2]), false, 0, METEO_WI_COUNT - 1},
};

// widget_size changed its scale (v2: the old 150 % maximum is 100 %). A restore without this key carries the old scale and is converted.
#define METEO_SCALE_KEY "widget_scale_ver"
#define METEO_SCALE_VER_JSON 2

static cJSON *meteo_cfg_json(void)
{
    meteo_cfg_t c;
    meteo_cfg_get(&c);
    cJSON *o = cJSON_CreateObject();
    for (size_t i = 0; i < sizeof(METEO_FIELDS) / sizeof(METEO_FIELDS[0]); i++) {
        const uint8_t v = *((const uint8_t *)&c + METEO_FIELDS[i].off);
        if (METEO_FIELDS[i].is_bool) cJSON_AddBoolToObject(o, METEO_FIELDS[i].key, (v != 0) != METEO_FIELDS[i].invert);
        else cJSON_AddNumberToObject(o, METEO_FIELDS[i].key, v);
    }
    cJSON_AddNumberToObject(o, METEO_SCALE_KEY, METEO_SCALE_VER_JSON);   // backups name the scale of widget_size
    return o;
}

static cJSON *meteo_status_json(void)
{
    meteo_status_t s;
    meteo_status(&s);
    cJSON *o = cJSON_CreateObject();
    cJSON_AddBoolToObject(o, "enabled", s.enabled);
    cJSON_AddBoolToObject(o, "paused", s.paused);
    cJSON_AddNumberToObject(o, "last_ok", (double)s.last_ok);
    cJSON_AddNumberToObject(o, "last_try", (double)s.last_try);
    cJSON_AddNumberToObject(o, "last_http", s.last_http);
    cJSON_AddStringToObject(o, "last_err", s.last_err);
    cJSON_AddNumberToObject(o, "bytes", s.bytes);
    cJSON_AddNumberToObject(o, "parse_ms", s.parse_ms);
    cJSON_AddNumberToObject(o, "fetch_ok", s.fetch_ok);
    cJSON_AddNumberToObject(o, "fetch_fail", s.fetch_fail);
    cJSON_AddNumberToObject(o, "backoff_s", s.backoff_s);
    cJSON_AddNumberToObject(o, "next_in_s", s.next_in_s);
    cJSON_AddNumberToObject(o, "lat100", s.lat100);   // rounded on purpose: the exact home position is not exported
    cJSON_AddNumberToObject(o, "lon100", s.lon100);
    cJSON_AddBoolToObject(o, "aqi_ok", s.aqi_ok);
    cJSON_AddNumberToObject(o, "alerts_sent", s.alerts_sent);
    return o;
}

// Absent key keeps the value; a present one must have the right type and range (nothing is applied otherwise).
// The refusal text goes into the caller's buffer: the HTTP and the HTTPS server each run these handlers on their own task.
// v1_scale: widget_size is in the old scale (restore of a backup without widget_scale_ver) and is converted.
static esp_err_t meteo_apply_json_why(cJSON *j, bool v1_scale, char *why, size_t why_n)
{
    meteo_cfg_t c;
    meteo_cfg_get(&c);
    why[0] = 0;
    for (size_t i = 0; i < sizeof(METEO_FIELDS) / sizeof(METEO_FIELDS[0]); i++) {
        const cJSON *v = cJSON_GetObjectItem(j, METEO_FIELDS[i].key);
        if (!v) continue;
        int val;
        if (v1_scale && METEO_FIELDS[i].off == offsetof(meteo_cfg_t, widget_size)) {
            if (!cJSON_IsNumber(v) || v->valuedouble < METEO_WSIZE_V1_MIN || v->valuedouble > METEO_WSIZE_V1_MAX) {
                snprintf(why, why_n, "%s: %d to %d", METEO_FIELDS[i].key, METEO_WSIZE_V1_MIN, METEO_WSIZE_V1_MAX);
                return ESP_ERR_INVALID_ARG;
            }
            val = meteo_scale_migrate((uint8_t)v->valuedouble);
        } else if (METEO_FIELDS[i].is_bool && cJSON_IsBool(v)) {
            val = cJSON_IsTrue(v) != METEO_FIELDS[i].invert;
        } else if (!METEO_FIELDS[i].is_bool && cJSON_IsNumber(v) && v->valuedouble >= METEO_FIELDS[i].lo && v->valuedouble <= METEO_FIELDS[i].hi) {
            val = (int)v->valuedouble;
        } else {
            if (METEO_FIELDS[i].is_bool) snprintf(why, why_n, "%s: true or false", METEO_FIELDS[i].key);
            else snprintf(why, why_n, "%s: %d to %d", METEO_FIELDS[i].key, METEO_FIELDS[i].lo, METEO_FIELDS[i].hi);
            return ESP_ERR_INVALID_ARG;
        }
        *((uint8_t *)&c + METEO_FIELDS[i].off) = (uint8_t)val;
    }
    return meteo_cfg_set(&c);
}

static esp_err_t meteo_apply_json(cJSON *j)  // backup restore
{
    char why[64];
    const cJSON *ver = cJSON_GetObjectItem(j, METEO_SCALE_KEY);
    if (ver && (!cJSON_IsNumber(ver) || (int)ver->valuedouble != METEO_SCALE_VER_JSON)) {
        ESP_LOGW("webui", "weather restore refused: %s must be %d", METEO_SCALE_KEY, METEO_SCALE_VER_JSON);
        return ESP_ERR_INVALID_ARG;
    }
    // Options added after a backup was made: the restore sets their old behaviour instead of keeping what the board has now.
    if (!cJSON_GetObjectItem(j, "widget_pos")) cJSON_AddNumberToObject(j, "widget_pos", METEO_WPOS_AUTO);
    if (!cJSON_GetObjectItem(j, "widget_big_first")) cJSON_AddBoolToObject(j, "widget_big_first", true);
    const esp_err_t e = meteo_apply_json_why(j, ver == NULL, why, sizeof(why));
    if (e != ESP_OK) ESP_LOGW("webui", "weather restore refused: %s", why);
    return e;
}

static esp_err_t meteo_send_state(httpd_req_t *req)
{
    cJSON *o = meteo_cfg_json();
    // read-only, outside METEO_FIELDS: neither POST nor backup/restore touch them. Computed now for the saved config and the current
    // data (text metrics need the LVGL lock), so a changed widget selection shows its cap at once, with or without the radar open.
    // Absent when there is no valid data or the display is busy.
    meteo_data_t *d = heap_caps_malloc(sizeof(*d), MALLOC_CAP_SPIRAM);   // ~1 KB: not on the httpd task stack
    if (d && meteo_get(d) && d->valid) {
        meteo_cfg_t c;
        meteo_cfg_get(&c);
        int max_fit = 0, eff = 0;
        if (bsp_display_lock(1000) == ESP_OK) {
            wxw_fit_report(d, &c, &max_fit, &eff);
            bsp_display_unlock();
            cJSON_AddNumberToObject(o, "widget_size_max", max_fit);
            cJSON_AddNumberToObject(o, "widget_size_eff", eff);
        } else {
            ESP_LOGW("webui", "weather size cap not computed: display busy");
        }
    }
    heap_caps_free(d);
    cJSON_AddItemToObject(o, "status", meteo_status_json());
    char why[48];
    meteo_reason_copy(why, sizeof(why));  // httpd thread: meteo_reason() is LVGL-only
    cJSON_AddStringToObject(o, "reason", why);
    return send_json(req, o);
}

static esp_err_t meteo_get_h(httpd_req_t *req)
{
    AUTH();
    return meteo_send_state(req);
}

static esp_err_t meteo_post_h(httpd_req_t *req)
{
    AUTH();
    cJSON *j = read_json(req);
    if (!j) return ESP_OK;  // read_json has answered
    char why[64];
    const esp_err_t r = meteo_apply_json_why(j, false, why, sizeof(why));
    cJSON_Delete(j);
    if (why[0]) return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, why);
    if (r != ESP_OK) return send_save_err(req, r, "weather settings");
    return meteo_send_state(req);
}

static esp_err_t meteo_refresh_post_h(httpd_req_t *req)
{
    AUTH();
    meteo_refresh_now();
    return meteo_send_state(req);
}

static cJSON *meteo_now_json(const meteo_now_t *n)
{
    cJSON *o = cJSON_CreateObject();
    cJSON_AddNumberToObject(o, "t", (double)n->t);
    cJSON_AddNumberToObject(o, "temp_c10", n->temp_c10);
    cJSON_AddNumberToObject(o, "feels_c10", n->feels_c10);
    cJSON_AddNumberToObject(o, "rh", n->rh);
    cJSON_AddNumberToObject(o, "cloud", n->cloud);
    cJSON_AddNumberToObject(o, "code", n->code);
    cJSON_AddStringToObject(o, "text", meteo_code_text(n->code));
    cJSON_AddBoolToObject(o, "is_day", n->is_day != 0);
    cJSON_AddNumberToObject(o, "wind_kmh10", n->wind_kmh10);
    cJSON_AddNumberToObject(o, "gust_kmh10", n->gust_kmh10);
    cJSON_AddNumberToObject(o, "wind_dir", n->wind_dir);
    cJSON_AddNumberToObject(o, "press_hpa10", n->press_hpa10);
    cJSON_AddNumberToObject(o, "precip_mm10", n->precip_mm10);
    return o;
}

static void meteo_lists_json(cJSON *o, const meteo_data_t *d)
{
    cJSON *hs = cJSON_AddArrayToObject(o, "hours");
    for (int i = 0; i < d->n_hours && i < METEO_HOURS; i++) {
        cJSON *h = cJSON_CreateObject();
        cJSON_AddNumberToObject(h, "t", (double)d->hour[i].t);
        cJSON_AddNumberToObject(h, "temp_c10", d->hour[i].temp_c10);
        cJSON_AddNumberToObject(h, "pop", d->hour[i].pop);
        cJSON_AddNumberToObject(h, "code", d->hour[i].code);
        cJSON_AddNumberToObject(h, "wind_kmh10", d->hour[i].wind_kmh10);
        cJSON_AddItemToArray(hs, h);
    }
    cJSON *ds = cJSON_AddArrayToObject(o, "days");
    for (int i = 0; i < d->n_days && i < METEO_DAYS; i++) {
        cJSON *e = cJSON_CreateObject();
        cJSON_AddNumberToObject(e, "day", (double)d->day[i].day);
        cJSON_AddNumberToObject(e, "sunrise", (double)d->day[i].sunrise);
        cJSON_AddNumberToObject(e, "sunset", (double)d->day[i].sunset);
        cJSON_AddNumberToObject(e, "tmin_c10", d->day[i].tmin_c10);
        cJSON_AddNumberToObject(e, "tmax_c10", d->day[i].tmax_c10);
        cJSON_AddNumberToObject(e, "pop", d->day[i].pop);
        cJSON_AddNumberToObject(e, "code", d->day[i].code);
        cJSON_AddNumberToObject(e, "uv10", d->day[i].uv10);
        cJSON_AddItemToArray(ds, e);
    }
    cJSON *rr = cJSON_AddArrayToObject(o, "rain15");
    for (int i = 0; i < METEO_RAIN15; i++) cJSON_AddItemToArray(rr, cJSON_CreateNumber(d->rain.mm10[i]));
    cJSON_AddNumberToObject(o, "rain15_t0", (double)d->rain.t0);
}

static esp_err_t meteo_data_get_h(httpd_req_t *req)
{
    AUTH();
    meteo_data_t *d = heap_caps_malloc(sizeof(*d), MALLOC_CAP_SPIRAM);   // ~1 KB: not on the httpd task stack
    if (!d) return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "no memory");
    const bool have = meteo_get(d);
    cJSON *o = cJSON_CreateObject();
    cJSON_AddBoolToObject(o, "valid", have && d->valid);
    char why[48];
    meteo_reason_copy(why, sizeof(why));
    cJSON_AddStringToObject(o, "reason", why);
    if (have && d->valid) {
        cJSON_AddNumberToObject(o, "fetched", (double)d->fetched);
        cJSON_AddBoolToObject(o, "stale", meteo_is_stale(d));
        cJSON_AddItemToObject(o, "now", meteo_now_json(&d->now));
        meteo_lists_json(o, d);
        cJSON_AddNumberToObject(o, "aqi", d->aqi);
        cJSON_AddNumberToObject(o, "pm25", d->pm25_10);
        cJSON_AddNumberToObject(o, "pm10", d->pm10_10);
    }
    heap_caps_free(d);
    return send_json(req, o);
}

static esp_err_t notify_post_h(httpd_req_t *req)
{
    AUTH();
    cJSON *j = read_json(req);
    if (!j) return ESP_OK;  // read_json has answered
    char title[64] = "Test", text[160] = "";
    FSTR(j, "title", title);
    FSTR(j, "text", text);
    cJSON_Delete(j);
    notify_push(title, text, true);
    cJSON *o = cJSON_CreateObject();
    cJSON_AddBoolToObject(o, "ok", true);
    return send_json(req, o);
}

// ---------- PC monitor ----------
static esp_err_t pc_get_h(httpd_req_t *req)
{
    AUTH();
    pcmon_data_t d;
    pcmon_get(&d);
    cJSON *o = cJSON_CreateObject();
    cJSON_AddBoolToObject(o, "connected", d.connected);
    cJSON_AddBoolToObject(o, "ever", d.ever);
    cJSON_AddNumberToObject(o, "age_ms", d.age_ms == UINT32_MAX ? -1 : (double)d.age_ms);
    cJSON_AddNumberToObject(o, "cpu", d.cpu);
    cJSON_AddNumberToObject(o, "ram", d.ram);
    cJSON_AddNumberToObject(o, "ram_used_gb", d.ram_used_gb);
    cJSON_AddNumberToObject(o, "ram_total_gb", d.ram_total_gb);
    cJSON_AddNumberToObject(o, "gpu", d.gpu);
    cJSON_AddNumberToObject(o, "gpu_temp", d.gpu_temp);
    cJSON_AddNumberToObject(o, "vram", d.vram);
    cJSON_AddNumberToObject(o, "cpu_temp", d.cpu_temp);
    cJSON_AddNumberToObject(o, "disk", d.disk);
    cJSON_AddNumberToObject(o, "net_up_kbs", d.net_up_kbs);
    cJSON_AddNumberToObject(o, "net_dn_kbs", d.net_dn_kbs);
    cJSON_AddStringToObject(o, "host", d.host);
    return send_json(req, o);
}

// ---------- diagnostics ----------
static const char *reset_reason_name(esp_reset_reason_t r)
{
    switch (r) {
    case ESP_RST_POWERON: return "power on";
    case ESP_RST_EXT: return "external pin";
    case ESP_RST_SW: return "software restart";
    case ESP_RST_PANIC: return "crash (panic)";
    case ESP_RST_INT_WDT: return "interrupt watchdog";
    case ESP_RST_TASK_WDT: return "task watchdog";
    case ESP_RST_WDT: return "other watchdog";
    case ESP_RST_DEEPSLEEP: return "deep sleep";
    case ESP_RST_BROWNOUT: return "brownout";
    default: return "unknown";
    }
}

static esp_err_t hist_get_h(httpd_req_t *req)
{
    AUTH();
    char *buf = heap_caps_malloc(HIST_JSON_MAX, MALLOC_CAP_SPIRAM);  // ~3 KB, kept out of internal RAM
    if (!buf) return httpd_resp_send_500(req);
    int len = history_json(buf, HIST_JSON_MAX);
    esp_err_t r;
    if (len < 0) {
        r = httpd_resp_send_500(req);
    } else {
        httpd_resp_set_type(req, "application/json");
        httpd_resp_set_hdr(req, "Cache-Control", "no-store");
        r = httpd_resp_send(req, buf, len);
    }
    heap_caps_free(buf);
    return r;
}

static esp_err_t diag_get_h(httpd_req_t *req)
{
    AUTH();
    wifi_status_t w;
    wifi_mgr_get_status(&w);
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "fw", esp_app_get_description()->version);
    const esp_partition_t *run = esp_ota_get_running_partition();
    cJSON_AddStringToObject(o, "partition", run ? run->label : "?");
    cJSON_AddStringToObject(o, "reset_reason", reset_reason_name(esp_reset_reason()));
    cJSON_AddNumberToObject(o, "uptime_s", (double)(esp_timer_get_time() / 1000000));
    cJSON_AddNumberToObject(o, "heap_free_internal", heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
    cJSON_AddNumberToObject(o, "heap_min_free_internal", heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
    cJSON_AddNumberToObject(o, "heap_largest_internal", heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
    cJSON_AddNumberToObject(o, "psram_free", heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
    cJSON_AddNumberToObject(o, "wifi_rssi", w.sta_connected ? w.rssi : 0);
    cJSON_AddBoolToObject(o, "wifi_connected", w.sta_connected);
    tls_identity_diag(o);
    {   // full panel RAM clear (once at init)
        int n, ms, er;
        bsp_display_ram_clear_stats(&n, &ms, &er);
        cJSON *dj = cJSON_AddObjectToObject(o, "display_ram_clear");
        cJSON_AddNumberToObject(dj, "count", n);
        cJSON_AddNumberToObject(dj, "last_ms", ms);
        cJSON_AddNumberToObject(dj, "errors", er);
    }
    {   // software display rotation
        bsp_display_rotation_stats_t rs;
        bsp_display_rotation_stats(&rs);
        cJSON *rj = cJSON_AddObjectToObject(o, "display_rotation");
        cJSON_AddNumberToObject(rj, "degrees", rs.degrees);
        cJSON_AddNumberToObject(rj, "buf_bytes", rs.buf_bytes);
        cJSON_AddNumberToObject(rj, "flushes", rs.flushes);
        cJSON_AddNumberToObject(rj, "errors", rs.errors);
        cJSON_AddNumberToObject(rj, "last_us", rs.last_us);
        cJSON_AddNumberToObject(rj, "max_us", rs.max_us);
    }
    {   // refused requests since boot
        cJSON *rj = cJSON_AddObjectToObject(o, "http_rejected");
        cJSON_AddNumberToObject(rj, "deep_json", s_rej_deep_json);
        cJSON_AddNumberToObject(rj, "screenshot_setup", s_rej_screenshot);
        cJSON_AddNumberToObject(rj, "auth_fail_streak", s_auth_fails);
    }
    cJSON_AddNumberToObject(o, "radar_wake_touches_dropped", flights_wake_touches_dropped());  // radar touches that only woke the screen
    {   // analog radar clock: the chosen look, whether it is drawn and why not, and the cost of drawing the hands
        ui_cfg_t u;
        uicfg_get(&u);
        aface_stats_t st;
        aface_stats_get(&st);
        cJSON *ro = cJSON_AddObjectToObject(o, "radar_clock");
        cJSON_AddNumberToObject(ro, "kind", u.radar_clock_kind);
        cJSON_AddNumberToObject(ro, "style", u.analog_style);
        cJSON_AddNumberToObject(ro, "hide", u.analog_hide);
        cJSON_AddNumberToObject(ro, "sec_radar", u.analog_sec_radar);
        cJSON_AddStringToObject(ro, "style_name", aface_style_name(u.analog_style));
        cJSON_AddBoolToObject(ro, "analog_on", st.radar_on);
        cJSON_AddStringToObject(ro, "reason", st.radar_reason ? st.radar_reason : "");
        cJSON_AddNumberToObject(ro, "hands_n", st.hands_n);
        cJSON_AddNumberToObject(ro, "hands_us_avg", st.hands_us_avg);
        cJSON_AddNumberToObject(ro, "hands_us_max", st.hands_us_max);
    }
    {   // UI language: the one in use and the stored setting (they differ only between a change and its apply)
        ui_cfg_t u;
        uicfg_get(&u);
        cJSON *lo = cJSON_AddObjectToObject(o, "i18n");
        cJSON_AddStringToObject(lo, "lang", i18n_lang_code(i18n_lang()));
        cJSON_AddNumberToObject(lo, "stored", u.lang);
    }
    {   // last vector map render: how heavy the urban layer and labels are at the current view
        vm_stats_t vs;
        vectormap_get_stats(&vs);
        cJSON *vo = cJSON_AddObjectToObject(o, "vector_map");
        cJSON_AddNumberToObject(vo, "urban_rings", vs.urban_rings);
        cJSON_AddNumberToObject(vo, "labels", vs.labels);
        cJSON_AddNumberToObject(vo, "render_ms", vs.render_ms);
    }
    {   // boot hang guard: where the LVGL task was blocked when a boot hung and was restarted (addr2line on the ELF of this build)
        bootguard_info_t bi;
        bootguard_get_info(&bi);
        cJSON *bo = cJSON_AddObjectToObject(o, "boot_guard");
        cJSON_AddNumberToObject(bo, "hangs", bi.total);
        cJSON_AddNumberToObject(bo, "streak", bi.streak);
        cJSON_AddNumberToObject(bo, "lvgl_state", bi.lvgl_state);
        cJSON *bt = cJSON_AddArrayToObject(bo, "lvgl_stack_code");
        for (uint8_t i = 0; i < bi.bt_count && i < BOOTGUARD_BT_MAX; i++) {
            char a[12];
            snprintf(a, sizeof(a), "0x%08x", (unsigned)bi.bt[i]);
            cJSON_AddItemToArray(bt, cJSON_CreateString(a));
        }
        cJSON_AddNumberToObject(bo, "main_state", bi.main_state);
        cJSON *mbt = cJSON_AddArrayToObject(bo, "main_stack_code");
        for (uint8_t i = 0; i < bi.main_bt_count && i < BOOTGUARD_BT_MAX; i++) {
            char a[12];
            snprintf(a, sizeof(a), "0x%08x", (unsigned)bi.main_bt[i]);
            cJSON_AddItemToArray(mbt, cJSON_CreateString(a));
        }
    }
    {   // tile overlays, sound and calendar sync health: counters that explain a missing overlay, a silent alarm or skipped events
        weather_diag_t wd;
        weather_diag_get(&wd);
        cJSON *wo = cJSON_AddObjectToObject(o, "weather_tiles");
        cJSON_AddNumberToObject(wo, "ok", wd.tiles_ok);
        cJSON_AddNumberToObject(wo, "not_found", wd.tiles_404);
        cJSON_AddNumberToObject(wo, "decode_fail", wd.decode_fail);
        cJSON_AddNumberToObject(wo, "net_errors", wd.net_errors);
        cJSON_AddNumberToObject(wo, "queue_full", wd.queue_full);
        cJSON_AddNumberToObject(wo, "list_rejected", wd.list_rejected);
        cJSON_AddNumberToObject(wo, "conn_retries", wd.conn_retries);
        cJSON_AddNumberToObject(wo, "stale_used", wd.stale_used);
        cJSON *mo = cJSON_AddObjectToObject(o, "map_tiles");
        cJSON_AddNumberToObject(mo, "task_stack_free", maptiles_diag_stack_free());
        cJSON_AddNumberToObject(mo, "queue_drops", maptiles_diag_queue_drops());
        flight_cfg_t mc;
        flights_cfg_get(&mc);
        cJSON_AddNumberToObject(mo, "kind", mc.map_kind);
        cJSON_AddNumberToObject(mo, "preset", mc.map_preset);
        cJSON_AddNumberToObject(mo, "saver_kind", mc.saver_map_kind);
        cJSON_AddNumberToObject(mo, "saver_preset", mc.saver_map_preset);
        uint32_t played, failed;
        sound_get_stats(&played, &failed);
        cJSON *so = cJSON_AddObjectToObject(o, "sound");
        cJSON_AddNumberToObject(so, "played", played);
        cJSON_AddNumberToObject(so, "failed", failed);
        calfeed_status_t cs;
        calfeed_status(&cs);
        cJSON_AddNumberToObject(o, "calendar_skipped_rules", cs.skipped_rules);
    }
    cJSON_AddItemToObject(o, "meteo", meteo_status_json());   // weather download health: counters, last error, back-off
    {   // outcome of the last firmware upload / restore (last_ms 0 = none since boot)
        cJSON *oo = cJSON_AddObjectToObject(o, "ota");
        esp_err_t ota_result;
        int64_t ota_ms;
        ota_diag_get(&ota_result, &ota_ms);
        cJSON_AddNumberToObject(oo, "last_result", ota_result);
        cJSON_AddStringToObject(oo, "last_name", esp_err_to_name(ota_result));
        cJSON_AddNumberToObject(oo, "last_ms", (double)ota_ms);
        ota_online_diag_t ud;
        ota_online_diag(&ud);
        cJSON *uo = cJSON_AddObjectToObject(o, "update");
        cJSON_AddStringToObject(uo, "last_check_result", esp_err_to_name(ud.last_check));
        cJSON_AddNumberToObject(uo, "last_http_status", ud.last_http_status);
        cJSON_AddStringToObject(uo, "last_install_result", esp_err_to_name(ud.last_install));
        cJSON_AddNumberToObject(uo, "bytes", ud.bytes);
        cJSON_AddNumberToObject(uo, "ms", ud.ms);
        cJSON_AddStringToObject(uo, "last_error_reason", ud.reason);
        cJSON *ro = cJSON_AddObjectToObject(o, "restore");
        cJSON_AddNumberToObject(ro, "last_result", s_restore_diag.last_result);
        cJSON_AddStringToObject(ro, "last_name", esp_err_to_name(s_restore_diag.last_result));
        cJSON_AddNumberToObject(ro, "last_ms", (double)s_restore_diag.last_ms);
        cJSON_AddNumberToObject(ro, "applied", s_restore_diag.n_applied);
        cJSON_AddNumberToObject(ro, "failed", s_restore_diag.n_failed);
    }
#if (configUSE_TRACE_FACILITY == 1)
    cJSON *tasks = cJSON_AddArrayToObject(o, "tasks");
    UBaseType_t n = uxTaskGetNumberOfTasks();
    if (n > 24) n = 24;
    TaskStatus_t *ts = heap_caps_malloc(sizeof(TaskStatus_t) * n, MALLOC_CAP_SPIRAM);
    if (ts) {
        n = uxTaskGetSystemState(ts, n, NULL);
        for (UBaseType_t i = 0; i < n && i < 16; i++) {
            cJSON *t = cJSON_CreateObject();
            cJSON_AddStringToObject(t, "name", ts[i].pcTaskName);
            cJSON_AddNumberToObject(t, "stack_high_water", ts[i].usStackHighWaterMark);
            cJSON_AddItemToArray(tasks, t);
        }
        heap_caps_free(ts);
    }
#else
    cJSON_AddArrayToObject(o, "tasks");  // stays empty: stack statistics need CONFIG_FREERTOS_USE_TRACE_FACILITY
#endif
    return send_json(req, o);
}

// ---------- backup / restore (everything except Wi-Fi networks, passwords and the Home Assistant token) ----------

static esp_err_t backup_get_h(httpd_req_t *req)
{
    AUTH();
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "format", "esp-tracker-backup");
    cJSON_AddNumberToObject(o, "version", 1);
    cJSON_AddStringToObject(o, "fw", esp_app_get_description()->version);
    settings_t s;
    settings_get(&s);
    cJSON *sj = settings_to_json(&s);
    cJSON_DeleteItemFromObject(sj, "wifi_ssid");
    cJSON_DeleteItemFromObject(sj, "wifi_pass_set");
    cJSON_AddItemToObject(o, "settings", sj);
    cJSON *uj = ui_to_json();
    cJSON_DeleteItemFromObject(uj, "tz_names");
    cJSON_AddItemToObject(o, "ui", uj);
    flight_cfg_t fc;
    flights_cfg_get(&fc);
    cJSON *fj = fcfg_to_json(&fc);
    cJSON_DeleteItemFromObject(fj, "custom_url");  // may hold an API key; restore keeps the current value
    cJSON_AddItemToObject(o, "flights", fj);
    cJSON_AddItemToObject(o, "menu", menu_to_json());
    cJSON_AddItemToObject(o, "alarms", alarms_to_json());
    cJSON_AddItemToObject(o, "calendar", cal_to_json(false));  // settings only: the secret iCal addresses are never exported
    cJSON_AddItemToObject(o, "meteo", meteo_cfg_json());
    cJSON *hj = ha_to_json();  // url + favorites; the token is never part of it
    cJSON_DeleteItemFromObject(hj, "token_set");
    cJSON_DeleteItemFromObject(hj, "status");
    cJSON_AddItemToObject(o, "ha", hj);
    cJSON *rj = cJSON_CreateObject();
    cJSON_AddItemToObject(rj, "stations", webui_radio_stations_json());
    cJSON_AddItemToObject(o, "radio", rj);
    httpd_resp_set_hdr(req, "Content-Disposition", "attachment; filename=\"esp-tracker-backup.json\"");
    return send_json(req, o);
}

static bool ha_url_same(const char *a, const char *b)  // the same address, ignoring trailing slashes (ha_cfg_set strips them too)
{
    size_t la = strlen(a), lb = strlen(b);
    while (la > 8 && a[la - 1] == '/') la--;
    while (lb > 8 && b[lb - 1] == '/') lb--;
    return la == lb && !strncmp(a, b, la);
}

// A backup has no token. A different address would make the board send the stored token to a new host, so it is only taken
// together with a token in the same file; otherwise the Home Assistant part is refused (ESP_ERR_INVALID_STATE).
static esp_err_t restore_ha(cJSON *part)
{
    const cJSON *url = cJSON_GetObjectItem(part, "url"), *tok = cJSON_GetObjectItem(part, "token");
    if (cJSON_IsString(url) && url->valuestring[0] && !(cJSON_IsString(tok) && tok->valuestring[0])) {
        ha_cfg_view_t v;
        ha_cfg_get(&v);
        if (!ha_url_same(v.url, url->valuestring)) return ESP_ERR_INVALID_STATE;
    }
    return ha_apply_body(part, true);
}

// Records the outcome of one backup part: applied (name) or failed ({part, err}).
static void restore_note(cJSON *applied, cJSON *failed, const char *part, esp_err_t r)
{
    if (r == ESP_OK) {
        cJSON_AddItemToArray(applied, cJSON_CreateString(part));
        return;
    }
    ESP_LOGW(TAG, "restore: %s not applied: %s", part, esp_err_to_name(r));
    cJSON *f = cJSON_CreateObject();
    cJSON_AddStringToObject(f, "part", part);
    cJSON_AddStringToObject(f, "err", r == ESP_ERR_INVALID_STATE ? "needs the access token: set the address and token in the panel" : esp_err_to_name(r));
    cJSON_AddItemToArray(failed, f);
    if (s_restore_diag.last_result == ESP_OK) s_restore_diag.last_result = r;  // the first failure is the one kept
}

static esp_err_t restore_settings(cJSON *part)
{
    settings_t st;
    settings_get(&st);
    if (settings_apply_json(part, &st)) return ESP_ERR_INVALID_ARG;
    return settings_update(&st);
}

static esp_err_t restore_ui(cJSON *part)
{
    ui_cfg_t u;
    uicfg_get(&u);
    if (ui_apply_json(part, &u)) return ESP_ERR_INVALID_ARG;
    return uicfg_update(&u);
}

static esp_err_t restore_flights(cJSON *part)
{
    flight_cfg_t fc;
    flights_cfg_get(&fc);
    if (fcfg_apply_json(part, &fc)) return ESP_ERR_INVALID_ARG;
    return flights_cfg_set(&fc);
}

static const struct {
    const char *key;   // member of the backup file
    const char *name;  // shown to the user
    esp_err_t (*apply)(cJSON *part);
} RESTORE_PARTS[] = {
    {"settings", "settings", restore_settings}, {"ui", "display and clock", restore_ui},
    {"flights", "radar", restore_flights},      {"menu", "menu", menu_apply_json},
    {"alarms", "alarms", alarms_apply_json},    {"calendar", "calendar", cal_apply_json},  // no url_N in a backup: stored addresses stay
    {"meteo", "weather", meteo_apply_json},
    {"ha", "home assistant", restore_ha},
    {"radio", "radio stations", webui_radio_apply_json},
};

// Answer: {"ok":bool (something applied, nothing failed), "applied":[names], "failed":[{part, err}]}
static esp_err_t restore_post_h(httpd_req_t *req)
{
    AUTH();
    cJSON *root = read_json(req);
    if (!root) return ESP_OK;  // read_json has answered
    cJSON *fmt = cJSON_GetObjectItem(root, "format");
    if (!cJSON_IsString(fmt) || strcmp(fmt->valuestring, "esp-tracker-backup")) {
        cJSON_Delete(root);
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "not an ESP Tracker backup file");
    }
    cJSON *res = cJSON_CreateObject();
    cJSON *applied = cJSON_AddArrayToObject(res, "applied");
    cJSON *failed = cJSON_AddArrayToObject(res, "failed");
    s_restore_diag.last_result = ESP_OK;
    for (size_t i = 0; i < sizeof(RESTORE_PARTS) / sizeof(RESTORE_PARTS[0]); i++) {
        cJSON *part = cJSON_GetObjectItem(root, RESTORE_PARTS[i].key);
        if (cJSON_IsObject(part)) restore_note(applied, failed, RESTORE_PARTS[i].name, RESTORE_PARTS[i].apply(part));
    }
    cJSON_Delete(root);
    const int na = cJSON_GetArraySize(applied), nf = cJSON_GetArraySize(failed);
    s_restore_diag.n_applied = na;
    s_restore_diag.n_failed = nf;
    s_restore_diag.last_ms = esp_timer_get_time() / 1000;
    ESP_LOGI(TAG, "restore: %d part(s) applied, %d failed", na, nf);
    if (na > 0) {
        launcher_refresh_brightness();
        launcher_fit_changed();
        bg_image_changed(false);
        flights_refresh_now();
    }
    cJSON_AddBoolToObject(res, "ok", na > 0 && nf == 0);
    return send_json(req, res);
}


// ---------- restore defaults, per area. Kept on purpose: location, Wi-Fi, passwords, time zone, rotation and screen fit (they
// describe this board and this place, not a look), alarms and Home Assistant. ----------
static esp_err_t defaults_radar(void)
{
    flight_cfg_t old, fc;
    flights_cfg_get(&old);
    flights_cfg_defaults(&fc);
    esp_err_t r = flights_cfg_set(&fc);
    if (r != ESP_OK) return r;
    tiles_follow_cfg(&old);
    settings_t d, s;
    settings_defaults(&d);
    settings_get(&s);
    s.radius_nm = d.radius_nm;
    s.refresh_s = d.refresh_s;
    s.flights_demo = d.flights_demo;
    return settings_update(&s);
}

static esp_err_t defaults_display(void)
{
    ui_cfg_t d, u;
    uicfg_defaults(&d);
    uicfg_get(&u);
    d.tz = u.tz;
    d.fit_inset = u.fit_inset;
    d.fit_dx = u.fit_dx;
    d.fit_dy = u.fit_dy;
    esp_err_t r = uicfg_update(&d);
    if (r != ESP_OK) return r;
    settings_t sd, s;
    settings_defaults(&sd);
    settings_get(&s);
    s.brightness = sd.brightness;
    s.saver_s = sd.saver_s;
    return settings_update(&s);
}

static esp_err_t defaults_menu(void)
{
    menu_cfg_t m = {.version = 1};  // no entries: every app in registration order, visible; the board starts on the menu
    const esp_err_t r = menucfg_update(&m);
    if (r == ESP_OK) launcher_menu_changed();
    return r;
}

static esp_err_t defaults_meteo(void)
{
    meteo_cfg_t m;
    meteo_cfg_defaults(&m);
    return meteo_cfg_set(&m);
}

static const struct {
    const char *name;
    esp_err_t (*apply)(void);
} DEFAULT_AREAS[] = {{"radar", defaults_radar}, {"display", defaults_display}, {"menu", defaults_menu}, {"meteo", defaults_meteo}};

static bool json_has_string(const cJSON *arr, const char *s)
{
    const cJSON *it;
    cJSON_ArrayForEach(it, arr) if (cJSON_IsString(it) && !strcmp(it->valuestring, s)) return true;
    return false;
}

// POST {"parts":["radar","display","menu"]} -> {"applied":[...],"failed":[{part, err}],"ok":bool}
static esp_err_t defaults_post_h(httpd_req_t *req)
{
    AUTH();
    cJSON *j = read_json(req);
    if (!j) return ESP_OK;  // read_json has answered
    const cJSON *parts = cJSON_GetObjectItem(j, "parts");
    if (!cJSON_IsArray(parts)) {
        cJSON_Delete(j);
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "parts: array expected");
    }
    cJSON *res = cJSON_CreateObject();
    cJSON *applied = cJSON_AddArrayToObject(res, "applied");
    cJSON *failed = cJSON_AddArrayToObject(res, "failed");
    for (size_t i = 0; i < sizeof(DEFAULT_AREAS) / sizeof(DEFAULT_AREAS[0]); i++) {
        if (!json_has_string(parts, DEFAULT_AREAS[i].name)) continue;
        const esp_err_t r = DEFAULT_AREAS[i].apply();
        if (r == ESP_OK) {
            cJSON_AddItemToArray(applied, cJSON_CreateString(DEFAULT_AREAS[i].name));
        } else {
            ESP_LOGW(TAG, "defaults: %s not applied: %s", DEFAULT_AREAS[i].name, esp_err_to_name(r));
            cJSON *f = cJSON_CreateObject();
            cJSON_AddStringToObject(f, "part", DEFAULT_AREAS[i].name);
            cJSON_AddStringToObject(f, "err", esp_err_to_name(r));
            cJSON_AddItemToArray(failed, f);
        }
    }
    cJSON_Delete(j);
    launcher_refresh_brightness();
    launcher_fit_changed();
    bg_image_changed(false);
    flights_refresh_now();
    cJSON_AddBoolToObject(res, "ok", cJSON_GetArraySize(applied) > 0 && cJSON_GetArraySize(failed) == 0);
    return send_json(req, res);
}

// Same flushes as the on-device Restart row; the timer lets the answer leave before the board goes down.
static esp_err_t restart_post_h(httpd_req_t *req)
{
    AUTH();
    static esp_timer_handle_t t;
    if (!t) {
        const esp_timer_create_args_t a = {.callback = restart_cb, .name = "panel_restart"};
        const esp_err_t er = esp_timer_create(&a, &t);
        if (er != ESP_OK) {
            ESP_LOGW(TAG, "restart timer failed: %s", esp_err_to_name(er));
            return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Restart failed");
        }
    }
    cJSON *o = cJSON_CreateObject();
    cJSON_AddBoolToObject(o, "ok", true);
    const esp_err_t r = send_json(req, o);
    ESP_LOGI(TAG, "restart requested from the panel");
    esp_timer_start_once(t, 1000000);
    return r;
}

// The Settings "Sound test" row's sound; the player runs in its own task, so the handler returns at once.
static esp_err_t sound_test_post_h(httpd_req_t *req)
{
    AUTH();
    const bool avail = sound_available();
    int id = SOUND_TEST;  // no "id" query: the full test sequence
    char q[24], v[8];
    if (httpd_req_get_url_query_str(req, q, sizeof(q)) == ESP_OK && httpd_query_key_value(q, "id", v, sizeof(v)) == ESP_OK) id = atoi(v);
    if (id < 0 || id >= SOUND_COUNT) return bg_reject(req, "id: 0 to 5");
    const bool started = avail && sound_play((sound_id_t)id);
    uint32_t played = 0, failed = 0;
    sound_get_stats(&played, &failed);
    const char *err = sound_last_error();
    cJSON *o = cJSON_CreateObject();
    cJSON_AddBoolToObject(o, "ok", true);
    cJSON_AddBoolToObject(o, "available", avail);
    cJSON_AddBoolToObject(o, "started", started);  // false: another sound is still playing
    cJSON_AddNumberToObject(o, "played", played);
    cJSON_AddNumberToObject(o, "failed", failed);
    if (err) cJSON_AddStringToObject(o, "last_error", err);
    ESP_LOGI(TAG, "sound test: available=%d started=%d played=%u failed=%u err=%s", avail, started, (unsigned)played, (unsigned)failed,
             err ? err : "-");
    return send_json(req, o);
}

// Station list (POST {"stations":[...]}), start ({"play":N}) and stop ({"stop":true}) in one endpoint; the answer is the player state.
static esp_err_t radio_get_h(httpd_req_t *req)
{
    AUTH();
    return send_json(req, webui_radio_json(true));
}

static esp_err_t radio_post_h(httpd_req_t *req)
{
    AUTH();
    cJSON *j = read_json(req);
    if (!j) return ESP_OK;  // read_json has answered
    esp_err_t r = ESP_OK;
    bool bad_index = false;
    if (cJSON_IsArray(cJSON_GetObjectItem(j, "stations"))) r = webui_radio_apply_json(j);
    cJSON *play = cJSON_GetObjectItem(j, "play");
    if (r == ESP_OK && cJSON_IsNumber(play)) {
        r = radio_play(play->valueint);
        bad_index = r == ESP_ERR_INVALID_ARG;
    }
    if (r == ESP_OK && cJSON_IsTrue(cJSON_GetObjectItem(j, "stop"))) radio_stop();
    cJSON_Delete(j);
    if (bad_index) return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "station index out of range");
    if (r == ESP_ERR_INVALID_ARG) return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "1 to 6 stations, URL like http://host/stream.mp3 (HTTP, MP3)");
    if (r != ESP_OK) return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "radio failed");
    return send_json(req, webui_radio_json(true));
}

static const httpd_uri_t URIS[] = {
    {.uri = "/api/radio", .method = HTTP_GET, .handler = radio_get_h},
    {.uri = "/api/radio", .method = HTTP_POST, .handler = radio_post_h},
    {.uri = "/api/restart", .method = HTTP_POST, .handler = restart_post_h},
    {.uri = "/api/sound/test", .method = HTTP_POST, .handler = sound_test_post_h},
    {.uri = "/api/status", .method = HTTP_GET, .handler = status_get_h},
    {.uri = "/api/settings", .method = HTTP_GET, .handler = settings_get_h},
    {.uri = "/api/settings", .method = HTTP_POST, .handler = settings_post_h},
    {.uri = "/api/wifi", .method = HTTP_POST, .handler = wifi_post_h},
    {.uri = "/api/wifi/scan", .method = HTTP_GET, .handler = scan_get_h},
    {.uri = "/api/wifi/scan", .method = HTTP_POST, .handler = scan_post_h},
    {.uri = "/api/wifi/networks", .method = HTTP_GET, .handler = wifi_networks_get_h},
    {.uri = "/api/wifi/forget", .method = HTTP_POST, .handler = wifi_forget_post_h},
    {.uri = "/api/gps", .method = HTTP_GET, .handler = gps_get_h},
    {.uri = "/api/flights", .method = HTTP_GET, .handler = flights_get_h},
    {.uri = "/api/gps/sim", .method = HTTP_POST, .handler = gps_sim_post_h},
    {.uri = "/api/flights/config", .method = HTTP_GET, .handler = fcfg_get_h},
    {.uri = "/api/map/prefetch", .method = HTTP_POST, .handler = map_prefetch_post_h},
    {.uri = "/api/map/status", .method = HTTP_GET, .handler = map_status_get_h},
    {.uri = "/api/flights/config", .method = HTTP_POST, .handler = fcfg_post_h},
    {.uri = "/api/ha", .method = HTTP_GET, .handler = ha_get_h},
    {.uri = "/api/ha", .method = HTTP_POST, .handler = ha_post_h},
    {.uri = "/api/ha/test", .method = HTTP_POST, .handler = ha_test_post_h},
    {.uri = "/api/ha/lights", .method = HTTP_GET, .handler = ha_lights_get_h},
    {.uri = "/api/ha/lights", .method = HTTP_POST, .handler = ha_lights_post_h},
    {.uri = "/api/open", .method = HTTP_POST, .handler = open_app_h},
    {.uri = "/api/screenshot", .method = HTTP_GET, .handler = screenshot_h},
    {.uri = "/api/touch", .method = HTTP_POST, .handler = touch_post_h},
    {.uri = "/api/gap", .method = HTTP_POST, .handler = gap_post_h},
    {.uri = "/api/pixelclean", .method = HTTP_POST, .handler = pixelclean_post_h},
    {.uri = "/api/menu", .method = HTTP_GET, .handler = menu_get_h},
    {.uri = "/api/menu", .method = HTTP_POST, .handler = menu_post_h},
    {.uri = "/api/alarms", .method = HTTP_GET, .handler = alarms_get_h},
    {.uri = "/api/alarms", .method = HTTP_POST, .handler = alarms_post_h},
    {.uri = "/api/cal", .method = HTTP_GET, .handler = cal_get_h},
    {.uri = "/api/cal", .method = HTTP_POST, .handler = cal_post_h},
    {.uri = "/api/cal/sync", .method = HTTP_POST, .handler = cal_sync_post_h},
    {.uri = "/api/cal/events", .method = HTTP_GET, .handler = cal_events_get_h},
    {.uri = "/api/cal/test", .method = HTTP_POST, .handler = cal_test_post_h},
    {.uri = "/api/cal/test", .method = HTTP_GET, .handler = cal_test_get_h},
    {.uri = "/api/cal/wipe", .method = HTTP_POST, .handler = cal_wipe_post_h},
    {.uri = "/api/meteo", .method = HTTP_GET, .handler = meteo_get_h},
    {.uri = "/api/meteo", .method = HTTP_POST, .handler = meteo_post_h},
    {.uri = "/api/meteo/refresh", .method = HTTP_POST, .handler = meteo_refresh_post_h},
    {.uri = "/api/meteo/data", .method = HTTP_GET, .handler = meteo_data_get_h},
    {.uri = "/api/notify", .method = HTTP_POST, .handler = notify_post_h},
    {.uri = "/api/pc", .method = HTTP_GET, .handler = pc_get_h},
    {.uri = "/api/diag", .method = HTTP_GET, .handler = diag_get_h},
    {.uri = "/api/history", .method = HTTP_GET, .handler = hist_get_h},
    {.uri = "/api/backup", .method = HTTP_GET, .handler = backup_get_h},
    {.uri = "/api/restore", .method = HTTP_POST, .handler = restore_post_h},
    {.uri = "/api/defaults", .method = HTTP_POST, .handler = defaults_post_h},
    {.uri = "/api/ui", .method = HTTP_GET, .handler = ui_get_h},
    {.uri = "/api/ui", .method = HTTP_POST, .handler = ui_post_h},
    {.uri = "/api/bg", .method = HTTP_GET, .handler = bg_get_h},
    {.uri = "/api/bg", .method = HTTP_POST, .handler = bg_post_h},
    {.uri = "/api/bg", .method = HTTP_DELETE, .handler = bg_delete_h},
    {.uri = "/api/orient", .method = HTTP_GET, .handler = orient_get_h},
    {.uri = "/api/orient/calibrate", .method = HTTP_POST, .handler = orient_cal_post_h},
    {.uri = "/api/password", .method = HTTP_POST, .handler = password_post_h},
    {.uri = "/api/ota", .method = HTTP_POST, .handler = ota_post_h},
    {.uri = "/api/update", .method = HTTP_GET, .handler = update_get_h},
    {.uri = "/api/update/check", .method = HTTP_POST, .handler = update_check_post_h},
    {.uri = "/api/update/install", .method = HTTP_POST, .handler = update_install_post_h},
    {.uri = "/",.method = HTTP_GET, .handler = index_get},
};

#define URI_HANDLERS_MAX 64  // the table has 61 entries; a registration that does not fit is only noticed as a 404
_Static_assert(sizeof(URIS) / sizeof(URIS[0]) <= URI_HANDLERS_MAX, "raise URI_HANDLERS_MAX");

static void register_all(httpd_handle_t srv)
{
    for (size_t i = 0; i < sizeof(URIS) / sizeof(URIS[0]); i++) httpd_register_uri_handler(srv, &URIS[i]);
    httpd_register_err_handler(srv, HTTPD_404_NOT_FOUND, not_found_h);
}

esp_err_t webui_start(void)
{
    esp_err_t err = webui_jobs_init();
    if (err != ESP_OK) return err;
    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.max_uri_handlers = URI_HANDLERS_MAX;
    cfg.max_open_sockets = 4;
    cfg.lru_purge_enable = true;
    cfg.stack_size = 8192;
    cfg.uri_match_fn = httpd_uri_match_wildcard;
    httpd_handle_t srv;
    err = httpd_start(&srv, &cfg);
    if (err != ESP_OK) return err;
    history_start();  // failure is logged inside; the panel then gets an empty history
    register_all(srv);
    ESP_LOGI(TAG, "web panel started (http)");

    // HTTPS (self-signed) exists because phone browsers only allow geolocation on secure origins
    // The certificate is per device (NVS); without one HTTPS stays off and the reason is in /api/diag "tls"
    const uint8_t *cert, *key;
    size_t cert_len, key_len;
    if (tls_identity_load_or_create(&cert, &cert_len, &key, &key_len) != ESP_OK) {
        ESP_LOGW(TAG, "https server not started: no TLS identity; phone location button will not work");
        return ESP_OK;
    }
    httpd_ssl_config_t ssl = HTTPD_SSL_CONFIG_DEFAULT();
    ssl.servercert = cert;
    ssl.servercert_len = cert_len;
    ssl.prvtkey_pem = key;
    ssl.prvtkey_len = key_len;
    ssl.httpd.max_uri_handlers = URI_HANDLERS_MAX;
    ssl.httpd.max_open_sockets = 3;
    ssl.httpd.lru_purge_enable = true;
    ssl.httpd.stack_size = 12288;
    ssl.httpd.uri_match_fn = httpd_uri_match_wildcard;
    httpd_handle_t ssrv;
    if (httpd_ssl_start(&ssrv, &ssl) == ESP_OK) {
        register_all(ssrv);
        ESP_LOGI(TAG, "web panel started (https)");
    } else {
        ESP_LOGW(TAG, "https server failed to start; phone location button will not work");
    }
    return ESP_OK;
}
