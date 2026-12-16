// Debug aid: POST /api/touch?x=&y=&act=tap|down|move|up feeds the virtual touch indev (launcher/touch_inject.c).
#include <stdlib.h>
#include <string.h>
#include "esp_http_server.h"
#include "touch_inject.h"
#include "webui_priv.h"

#define ACT_MAX_LEN 8

static const struct {
    const char *name;
    touch_act_t act;
} ACTS[] = {
    {"tap", TOUCH_ACT_TAP}, {"down", TOUCH_ACT_DOWN}, {"move", TOUCH_ACT_MOVE}, {"up", TOUCH_ACT_UP},
};

// strtol with full-string and range validation: atoi would turn garbage into 0 and tap the corner.
static bool parse_coord(const char *s, int *out)
{
    char *end;
    long v = strtol(s, &end, 10);
    if (end == s || *end != '\0' || v < 0 || v > TOUCH_INJECT_MAX) return false;
    *out = (int)v;
    return true;
}

// Called after the caller's origin and auth checks (webui.c).
esp_err_t webui_touch_handle(httpd_req_t *req)
{
    char q[64], xs[8], ys[8], as[ACT_MAX_LEN];
    int x, y;
    if (httpd_req_get_url_query_str(req, q, sizeof(q)) != ESP_OK || httpd_query_key_value(q, "x", xs, sizeof(xs)) != ESP_OK ||
        httpd_query_key_value(q, "y", ys, sizeof(ys)) != ESP_OK || httpd_query_key_value(q, "act", as, sizeof(as)) != ESP_OK ||
        !parse_coord(xs, &x) || !parse_coord(ys, &y))
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "x, y: 0..465; act: tap|down|move|up");
    touch_act_t act = TOUCH_ACT_TAP;
    bool found = false;
    for (size_t i = 0; i < sizeof(ACTS) / sizeof(ACTS[0]) && !found; i++) {
        if (strcmp(as, ACTS[i].name) == 0) { act = ACTS[i].act; found = true; }
    }
    if (!found) return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "x, y: 0..465; act: tap|down|move|up");

    esp_err_t r = touch_inject(x, y, act);
    if (r == ESP_ERR_NOT_FINISHED || r == ESP_ERR_NO_MEM) {
        httpd_resp_set_status(req, "429 Too Many Requests");
        return httpd_resp_send(req, "Touch queue busy, slow down", HTTPD_RESP_USE_STRLEN);
    }
    if (r != ESP_OK) return httpd_resp_send_err(req, r == ESP_ERR_INVALID_ARG ? HTTPD_400_BAD_REQUEST : HTTPD_500_INTERNAL_SERVER_ERROR, "touch injection failed");
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_send(req, "{\"ok\":true}", HTTPD_RESP_USE_STRLEN);
}
