// Calendar notifications: config, sync scheduling and the "event is about to start" check. HTTP is in fetch.c, parsing in ics.c.
#include "calfeed.h"
#include <stdio.h>
#include <string.h>
#include <time.h>
#include "calfeed_internal.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "notify.h"
#include "nvs.h"
#include "timesync.h"
#include "wifi_mgr.h"

static const char *TAG = "calfeed";

#define NS "tracker"
#define KEY "calcfg"
#define WRITE_DELAY_US 500000
#define TICK_MS 30000                 // scheduler period
#define TASK_STACK_BYTES 16384        // TLS handshake; the stack lives in PSRAM
#define TASK_PRIO 2
#define TASK_CORE 0
#define RETRY_BASE_S 30               // back-off after a failed sync: 30 s, 60 s, ... up to refresh_min
#define RETRY_MAX_SHIFT 5
#define NOTIFIED_RING 64  // two keys per event (one per reminder stage)
#define MAX_PER_TICK 8
#define HTTPS_PREFIX "https://"
#define ICS_MAGIC "BEGIN:VCALENDAR"
#define HTTP_OK_STATUS 200

#define DEF_LEAD_MIN 10
#define DEF_REFRESH_MIN 10
#define DEF_QUIET_FROM 22
#define DEF_QUIET_TO 7

static SemaphoreHandle_t s_mx;        // protects everything below except task-local state
static cal_cfg_t s_cfg;
static cal_event_t (*s_ev)[CAL_MAX_EVENTS];   // [CAL_SRC_COUNT], PSRAM
static int s_ev_n[CAL_SRC_COUNT];
static int64_t s_cov_to[CAL_SRC_COUNT];   // per source: the cache is complete before this time, 0 = not synced
static cal_event_t *s_stage;          // parser output before it replaces a source, PSRAM, task only
static uint32_t s_ring[NOTIFIED_RING];
static int s_ring_n, s_ring_pos;
static uint32_t s_gen;                // bumped by set/wipe: a download that started earlier is discarded
static uint32_t s_cache_gen;          // bumped whenever the cached events change (calfeed_cache_gen), under s_mx
static int s_skipped[CAL_SRC_COUNT];  // per source: recurring events skipped for an unsupported RRULE
static bool s_force;
static bool s_test_req;               // calfeed_test() asked for one download (works with the feed off)
static bool s_test_ok;                // result of the test with sequence s_test_res_seq, written by the task before s_test_done is given
static uint32_t s_test_seq;           // sequence of the latest calfeed_test() request
static uint32_t s_test_res_seq;       // sequence the result in s_test_ok belongs to (a late result of an abandoned test is ignored)
static SemaphoreHandle_t s_test_lock; // one test at a time
static SemaphoreHandle_t s_test_done;
static calfeed_status_t s_st;
#define PIN_SLOTS 4
static struct { uint32_t id; cal_pin_t pin; bool used; } s_pins[PIN_SLOTS];   // announced meetings for the radar chip, under s_mx
static esp_timer_handle_t s_wtimer;
static TaskHandle_t s_task;

// ---------- config ----------
static void defaults(cal_cfg_t *c)
{
    memset(c, 0, sizeof(*c));
    c->wake_screen = 1;
    c->lead_min = DEF_LEAD_MIN;
    c->refresh_min = DEF_REFRESH_MIN;
    c->quiet_from = DEF_QUIET_FROM;
    c->quiet_to = DEF_QUIET_TO;
}

static bool url_valid(const char *u)
{
    if (strncmp(u, HTTPS_PREFIX, strlen(HTTPS_PREFIX)) != 0 || u[strlen(HTTPS_PREFIX)] == 0) return false;
    for (; *u; u++)
        if ((uint8_t)*u <= ' ' || (uint8_t)*u >= 0x7f) return false;
    return true;
}

static void sanitize(cal_cfg_t *c)
{
    c->enabled = !!c->enabled;
    c->wake_screen = !!c->wake_screen;
    c->quiet_on = !!c->quiet_on;
    if (c->lead_min < 1 || c->lead_min > 60) c->lead_min = DEF_LEAD_MIN;
    if (c->refresh_min < 2 || c->refresh_min > 60) c->refresh_min = DEF_REFRESH_MIN;
    if (c->quiet_from > 23) c->quiet_from = DEF_QUIET_FROM;
    if (c->quiet_to > 23) c->quiet_to = DEF_QUIET_TO;
    if (c->lead2_min >= c->lead_min || c->lead2_min > 59) c->lead2_min = 0;  // off, or not before the first reminder
    for (int i = 0; i < CAL_SRC_COUNT; i++) {
        c->url[i][CAL_URL_MAX - 1] = 0;
        if (!url_valid(c->url[i])) memset(c->url[i], 0, CAL_URL_MAX);
    }
}

static void write_now(void)
{
    cal_cfg_t c;
    xSemaphoreTake(s_mx, portMAX_DELAY);
    c = s_cfg;
    xSemaphoreGive(s_mx);
    nvs_handle_t h;
    if (nvs_open(NS, NVS_READWRITE, &h) != ESP_OK) { ESP_LOGE(TAG, "NVS open for write failed"); return; }
    esp_err_t e = nvs_set_blob(h, KEY, &c, sizeof(c));
    if (e == ESP_OK) e = nvs_commit(h);
    if (e != ESP_OK) ESP_LOGE(TAG, "NVS write failed: %s", esp_err_to_name(e));
    nvs_close(h);
}

static void write_cb(void *arg) { (void)arg; write_now(); }

static void load_config(void)
{
    defaults(&s_cfg);
    nvs_handle_t h;
    if (nvs_open(NS, NVS_READONLY, &h) != ESP_OK) return;
    cal_cfg_t tmp;
    defaults(&tmp);
    size_t len = sizeof(tmp);
    // An older, shorter blob (2 URLs) keeps the zeroed defaults for the fields appended later: the saved links survive the update
    // and the new source starts empty. A longer blob makes nvs_get_blob fail with INVALID_LENGTH and is ignored.
    if (nvs_get_blob(h, KEY, &tmp, &len) == ESP_OK && len >= offsetof(cal_cfg_t, url) && len <= sizeof(tmp)) {
        sanitize(&tmp);
        s_cfg = tmp;
    }
    nvs_close(h);
}

void calfeed_get(cal_cfg_t *out)
{
    if (!s_mx) { defaults(out); return; }
    xSemaphoreTake(s_mx, portMAX_DELAY);
    *out = s_cfg;
    xSemaphoreGive(s_mx);
}

static void wake_task(void)
{
    if (s_task) xTaskNotifyGive(s_task);
}

esp_err_t calfeed_set(const cal_cfg_t *in)
{
    if (!s_mx || !in) return ESP_ERR_INVALID_STATE;
    cal_cfg_t tmp = *in;
    sanitize(&tmp);
    xSemaphoreTake(s_mx, portMAX_DELAY);
    for (int i = 0; i < CAL_SRC_COUNT; i++) {
        if (!tmp.enabled || strcmp(tmp.url[i], s_cfg.url[i]) != 0) {
            s_ev_n[i] = 0; s_cov_to[i] = 0; s_skipped[i] = 0; s_st.src_state[i] = CAL_SRC_UNKNOWN;
            memset(s_pins, 0, sizeof(s_pins));   // the pinned meetings may belong to the old feed
        }
    }
    s_cache_gen++;
    if (!tmp.enabled) { s_st.sources_ok = s_st.sources_err = 0; s_st.last_error[0] = 0; }
    s_cfg = tmp;
    s_gen++;
    s_force = true;
    xSemaphoreGive(s_mx);
    esp_timer_stop(s_wtimer);   // a newer change re-arms the delay
    esp_timer_start_once(s_wtimer, WRITE_DELAY_US);
    wake_task();
    return ESP_OK;
}

void calfeed_flush(void)
{
    if (s_wtimer && esp_timer_is_active(s_wtimer)) {
        esp_timer_stop(s_wtimer);
        write_now();
    }
}

void calfeed_sync_now(void)
{
    if (!s_mx) return;
    xSemaphoreTake(s_mx, portMAX_DELAY);
    s_force = true;
    xSemaphoreGive(s_mx);
    wake_task();
}

void calfeed_status(calfeed_status_t *out)
{
    memset(out, 0, sizeof(*out));
    if (!s_mx) return;
    xSemaphoreTake(s_mx, portMAX_DELAY);
    *out = s_st;
    out->enabled = s_cfg.enabled;
    const int64_t now = time(NULL);
    for (int i = 0; i < PIN_SLOTS; i++)
        if (s_pins[i].used && now <= s_pins[i].pin.start + CAL_PIN_AFTER_S) out->pins++;
    for (int i = 0; i < CAL_SRC_COUNT; i++) {
        out->events += (uint16_t)s_ev_n[i];
        out->skipped_rules += (uint16_t)s_skipped[i];
    }
    xSemaphoreGive(s_mx);
}

uint32_t calfeed_cache_gen(void) { return __atomic_load_n(&s_cache_gen, __ATOMIC_RELAXED); }

void calfeed_wipe(void)
{
    if (!s_mx) return;
    xSemaphoreTake(s_mx, portMAX_DELAY);
    defaults(&s_cfg);
    memset(s_ev_n, 0, sizeof(s_ev_n));
    memset(s_cov_to, 0, sizeof(s_cov_to));
    memset(s_skipped, 0, sizeof(s_skipped));
    memset(s_pins, 0, sizeof(s_pins));
    s_cache_gen++;
    memset(s_ring, 0, sizeof(s_ring));
    s_ring_n = s_ring_pos = 0;
    memset(&s_st, 0, sizeof(s_st));
    s_gen++;
    xSemaphoreGive(s_mx);
    esp_timer_stop(s_wtimer);   // a pending write would bring the old data back
    notify_clear();
    nvs_handle_t h;
    if (nvs_open(NS, NVS_READWRITE, &h) == ESP_OK) {
        esp_err_t e = nvs_erase_key(h, KEY);
        if (e == ESP_OK || e == ESP_ERR_NVS_NOT_FOUND) e = nvs_commit(h);
        if (e != ESP_OK) ESP_LOGE(TAG, "NVS erase failed: %s", esp_err_to_name(e));
        nvs_close(h);
    } else {
        ESP_LOGE(TAG, "NVS open for erase failed");
    }
    wake_task();
}

// ---------- sync ----------
static bool link_ready(void)
{
    wifi_status_t ws;
    struct tm lt;
    wifi_mgr_get_status(&ws);
    return ws.sta_connected && timesync_get(&lt);
}

// Local midnight of the day containing `now`, as unix seconds.
static int64_t local_midnight(int64_t now, int32_t off)
{
    return cal_floor_div(now + off, CAL_SEC_PER_DAY) * CAL_SEC_PER_DAY - off;
}

static bool window_now(ics_window_t *w)
{
    struct tm lt;
    if (!timesync_get(&lt)) return false;
    w->now = time(NULL);
    w->horizon = w->now + CAL_HORIZON_S;
    w->local_off_sec = cal_local_offset(&lt, w->now);
    w->start = local_midnight(w->now, w->local_off_sec) - (int64_t)CAL_PAST_DAYS * CAL_SEC_PER_DAY;
    return true;
}

// Human readable and secret-free: never includes the URL.
static void format_error(char *out, size_t cap, int src, bool prefix, const cal_download_t *d, esp_err_t e)
{
    char what[40];
    if (d->status > 0 && d->status != HTTP_OK_STATUS) snprintf(what, sizeof(what), "HTTP %d", d->status);
    else if (e == ESP_ERR_TIMEOUT || e == ESP_ERR_HTTP_EAGAIN || e == ESP_ERR_HTTP_FETCH_HEADER) snprintf(what, sizeof(what), "download timeout");
    else if (e == ESP_ERR_HTTP_CONNECT) snprintf(what, sizeof(what), "connection failed");
    else snprintf(what, sizeof(what), "%s", esp_err_to_name(e));
    if (prefix) snprintf(out, cap, "src %d: %s", src + 1, what);
    else strlcpy(out, what, cap);
}

// A Google calendar page link returns HTML instead of the secret iCal address.
static bool looks_like_ics(const char *buf)
{
    if ((uint8_t)buf[0] == 0xEF && (uint8_t)buf[1] == 0xBB && (uint8_t)buf[2] == 0xBF) buf += 3;   // UTF-8 BOM
    return strncmp(buf, ICS_MAGIC, strlen(ICS_MAGIC)) == 0;
}

static void finish_status(uint32_t gen, int ok, int err, const char *msg, const uint8_t st[CAL_SRC_COUNT])
{
    xSemaphoreTake(s_mx, portMAX_DELAY);
    if (gen == s_gen) {
        s_st.sources_ok = (uint8_t)ok;
        s_st.sources_err = (uint8_t)err;
        memcpy(s_st.src_state, st, sizeof(s_st.src_state));
        if (ok > 0) s_st.last_sync = time(NULL);
        strlcpy(s_st.last_error, msg, sizeof(s_st.last_error));
    }
    xSemaphoreGive(s_mx);
}

// Downloads every configured source one after another (one TLS session at a time). Returns true when all of them worked.
static bool sync_all(const cal_cfg_t *cfg, uint32_t gen)
{
    int ok = 0, err = 0, used = 0;
    char msg[sizeof(s_st.last_error)] = "";
    uint8_t st[CAL_SRC_COUNT] = {0};   // CAL_SRC_UNKNOWN until a source has been tried
    for (int i = 0; i < CAL_SRC_COUNT; i++)
        if (cfg->url[i][0]) used++;
    if (used == 0) { finish_status(gen, 0, 0, "no URL set", st); return false; }
    if (!link_ready()) { finish_status(gen, 0, 0, "no Wi-Fi or time", st); return false; }
    for (int i = 0; i < CAL_SRC_COUNT; i++) {
        if (!cfg->url[i][0]) continue;
        ics_window_t win;
        cal_download_t d;
        if (!window_now(&win)) { finish_status(gen, ok, err, "no time sync", st); return false; }
        esp_err_t e = cal_fetch(cfg->url[i], &d);
        if (e != ESP_OK) {
            err++;
            st[i] = CAL_SRC_ERR;
            format_error(msg, sizeof(msg), i, used > 1, &d, e);
            ESP_LOGW(TAG, "source %d: download failed (%s, HTTP status %d)", i + 1, esp_err_to_name(e), d.status);
            continue;
        }
        if (!looks_like_ics(d.buf)) {
            err++;
            st[i] = CAL_SRC_ERR;
            if (used > 1) snprintf(msg, sizeof(msg), "src %d: not an iCal file (got HTML)", i + 1);
            else strlcpy(msg, "not an iCal file (got HTML)", sizeof(msg));
            ESP_LOGW(TAG, "source %d: response is not an iCal file", i + 1);
            cal_download_free(&d);
            continue;
        }
        int skipped = 0;
        const int n = ics_parse(d.buf, d.len, &win, s_stage, CAL_MAX_EVENTS, &skipped);
        const bool truncated = d.truncated;
        cal_download_free(&d);
        // The cache is complete only up to the last event it kept when it is full, and (the feed is not sorted) only up to the
        // last parsed event when the download was cut: later events may be missing, the UI must not say "No events" there.
        int64_t cov = win.horizon;
        if (n == CAL_MAX_EVENTS) cov = s_stage[n - 1].start;
        if (truncated) {
            const int64_t last = n > 0 ? s_stage[n - 1].start : win.start;
            if (last < cov) cov = last;
        }
        xSemaphoreTake(s_mx, portMAX_DELAY);
        if (gen == s_gen) {
            memcpy(s_ev[i], s_stage, (size_t)n * sizeof(cal_event_t));
            s_ev_n[i] = n;
            s_skipped[i] = skipped;
            s_cov_to[i] = cov;
            s_cache_gen++;
        }
        xSemaphoreGive(s_mx);
        if (truncated && !msg[0]) {
            if (used > 1) snprintf(msg, sizeof(msg), "src %d: feed too large, partial", i + 1);
            else strlcpy(msg, "feed too large, partial", sizeof(msg));
            ESP_LOGW(TAG, "source %d: feed cut at %d bytes, %d events kept, coverage ends at %lld", i + 1, CAL_MAX_DOWNLOAD, n, (long long)cov);
        }
        ok++;
        st[i] = CAL_SRC_OK;
    }
    finish_status(gen, ok, err, msg, st);
    return err == 0;
}

_Static_assert(CAL_MAX_EVENTS * CAL_SRC_COUNT <= CAL_CACHE_EVENTS, "calfeed.h must promise room for the whole cache");

// An event overlaps [from, to) when it starts before `to` and has not ended before `from`; one without a length counts at its start.
static bool wanted(const cal_event_t *e, int64_t from, int64_t to, bool with_all_day)
{
    if (e->all_day && !with_all_day) return false;
    return e->start < to && (e->end > from || e->start >= from);
}

static void fill_view(cal_event_view_t *o, const cal_event_t *e, int src)
{
    memset(o, 0, sizeof(*o));
    o->start = e->start;
    o->end = e->end;
    o->all_day = e->all_day;
    o->src = (uint8_t)src;
    strlcpy(o->title, e->title, sizeof(o->title));
    strlcpy(o->location, e->location, sizeof(o->location));
    strlcpy(o->description, e->description, sizeof(o->description));
}

// Merges the sorted sources into `out`, keeping the events that overlap [from, to).
static int collect(int64_t from, int64_t to, bool with_all_day, cal_event_view_t *out, int max)
{
    int idx[CAL_SRC_COUNT] = {0}, n = 0;
    xSemaphoreTake(s_mx, portMAX_DELAY);
    while (n < max) {
        int best = -1;
        for (int i = 0; i < CAL_SRC_COUNT; i++) {
            while (idx[i] < s_ev_n[i] && s_ev[i][idx[i]].start < to && !wanted(&s_ev[i][idx[i]], from, to, with_all_day)) idx[i]++;
            if (idx[i] < s_ev_n[i] && s_ev[i][idx[i]].start < to &&
                (best < 0 || s_ev[i][idx[i]].start < s_ev[best][idx[best]].start))
                best = i;
        }
        if (best < 0) break;
        fill_view(&out[n++], &s_ev[best][idx[best]++], best);
    }
    xSemaphoreGive(s_mx);
    return n;
}

int calfeed_events(cal_event_view_t *out, int max)
{
    if (!s_mx || !out || max <= 0) return 0;
    struct tm lt;
    if (!timesync_get(&lt)) return 0;
    const int64_t now = time(NULL);
    return collect(local_midnight(now, cal_local_offset(&lt, now)), now + CAL_LEGACY_SPAN_S, false, out, max);
}

int calfeed_events_range(int64_t from, int64_t to, cal_event_view_t *out, int max)
{
    if (!s_mx || !out || max <= 0 || to <= from) return 0;
    const int n = collect(from, to, true, out, max);
    for (int i = 0; i < n; i++) {   // the device fonts are ASCII only
        calfeed_fold_ascii(out[i].title);
        calfeed_fold_ascii(out[i].location);
        calfeed_fold_ascii(out[i].description);
    }
    return n;
}

bool calfeed_coverage(int64_t *from, int64_t *to)
{
    struct tm lt;
    if (!s_mx || !from || !to || !timesync_get(&lt)) return false;
    const int64_t now = time(NULL);
    int64_t cov = 0;
    bool unsynced = false;
    xSemaphoreTake(s_mx, portMAX_DELAY);
    for (int i = 0; i < CAL_SRC_COUNT; i++) {   // the shortest of the sources limits what is known for sure
        if (!s_cfg.url[i][0]) continue;
        if (s_cov_to[i] == 0) unsynced = true;   // a configured source that has not synced knows nothing
        else if (cov == 0 || s_cov_to[i] < cov) cov = s_cov_to[i];
    }
    xSemaphoreGive(s_mx);
    if (cov == 0 || unsynced) return false;
    *from = local_midnight(now, cal_local_offset(&lt, now)) - (int64_t)CAL_PAST_DAYS * CAL_SEC_PER_DAY;
    *to = cov;
    return true;
}

esp_err_t calfeed_test(uint32_t timeout_ms)
{
    if (!s_mx || !s_task) return ESP_ERR_INVALID_STATE;
    if (xSemaphoreTake(s_test_lock, 0) != pdTRUE) return ESP_ERR_INVALID_STATE;   // another test is running
    xSemaphoreTake(s_test_done, 0);   // drop a result left by an earlier timed-out test
    xSemaphoreTake(s_mx, portMAX_DELAY);
    s_test_req = true;
    const uint32_t seq = ++s_test_seq;
    xSemaphoreGive(s_mx);
    wake_task();
    esp_err_t r = ESP_ERR_TIMEOUT;
    const TickType_t t0 = xTaskGetTickCount(), total = pdMS_TO_TICKS(timeout_ms);
    for (TickType_t used = 0; used <= total; used = xTaskGetTickCount() - t0) {
        if (xSemaphoreTake(s_test_done, total - used) != pdTRUE) break;
        xSemaphoreTake(s_mx, portMAX_DELAY);
        const bool mine = s_test_res_seq == seq;   // else it is the late result of an abandoned test: keep waiting
        const bool ok = s_test_ok;
        xSemaphoreGive(s_mx);
        if (mine) { r = ok ? ESP_OK : ESP_FAIL; break; }
        ESP_LOGW(TAG, "test: ignored a stale result (seq %u, waiting for %u)", (unsigned)s_test_res_seq, (unsigned)seq);
    }
    if (r == ESP_ERR_TIMEOUT) {
        xSemaphoreTake(s_mx, portMAX_DELAY);
        strlcpy(s_st.last_error, "download timeout", sizeof(s_st.last_error));
        xSemaphoreGive(s_mx);
    }
    xSemaphoreGive(s_test_lock);
    return r;
}

// ---------- notifications ----------
static bool in_quiet(const cal_cfg_t *c, int hour)
{
    if (!c->quiet_on || c->quiet_from == c->quiet_to) return false;
    if (c->quiet_from < c->quiet_to) return hour >= c->quiet_from && hour < c->quiet_to;
    return hour >= c->quiet_from || hour < c->quiet_to;   // wraps past midnight
}

// Each reminder stage of an event has its own key in the ring (stage 2 flips the bits, so it never equals a stage 1 id).
static uint32_t ring_key(uint32_t id, int stage) { return stage == 2 ? ~id : id; }

static bool ring_has(uint32_t key)
{
    for (int i = 0; i < s_ring_n; i++)
        if (s_ring[i] == key) return true;
    return false;
}

static void ring_add(uint32_t key)
{
    s_ring[s_ring_pos] = key;
    s_ring_pos = (s_ring_pos + 1) % NOTIFIED_RING;
    if (s_ring_n < NOTIFIED_RING) s_ring_n++;
}

// Which reminder of `e` is due now (0 = none), marking it as sent; the caller has checked the lead window. Both lead times
// already passed (event added late, or quiet hours just ended): one notification, both stages marked. Called under s_mx.
static int reminder_stage(const cal_cfg_t *cfg, const cal_event_t *e, int64_t now)
{
    const bool late = cfg->lead2_min > 0 && now >= e->start - cfg->lead2_min * 60;  // the second reminder time has been reached
    if (!ring_has(ring_key(e->id, 1))) {
        ring_add(ring_key(e->id, 1));
        if (!late) return 1;
        ring_add(ring_key(e->id, 2));  // both times passed at once: one notification, the second stage is spent too
        return 2;
    }
    if (late && !ring_has(ring_key(e->id, 2))) {
        ring_add(ring_key(e->id, 2));
        return 2;
    }
    return 0;
}

// Past events stay cached for the Calendar app (month view) for CAL_PAST_DAYS; older ones go.
static void prune_past(int64_t day_start)
{
    const int64_t keep_from = day_start - (int64_t)CAL_PAST_DAYS * CAL_SEC_PER_DAY;
    for (int i = 0; i < CAL_SRC_COUNT; i++) {
        int k = 0;
        for (int j = 0; j < s_ev_n[i]; j++)
            if (s_ev[i][j].end >= keep_from) s_ev[i][k++] = s_ev[i][j];
        if (k != s_ev_n[i]) s_cache_gen++;
        s_ev_n[i] = k;
    }
}

// Keeps an announced meeting for the radar clock chip. One slot per event id (both reminder stages share it); a new event takes
// the oldest expired slot, else the slot with the latest start (the nearest meetings are the ones worth showing).
static void pin_record(uint32_t id, const char *hhmm, const char *title, int64_t start, int64_t now)
{
    xSemaphoreTake(s_mx, portMAX_DELAY);
    int slot = -1;
    for (int i = 0; i < PIN_SLOTS && slot < 0; i++)
        if (s_pins[i].used && s_pins[i].id == id) slot = i;
    for (int i = 0; i < PIN_SLOTS && slot < 0; i++)
        if (!s_pins[i].used) slot = i;
    if (slot < 0) {
        int oldest = -1;   // oldest expired slot
        for (int i = 0; i < PIN_SLOTS; i++)
            if (now > s_pins[i].pin.start + CAL_PIN_AFTER_S && (oldest < 0 || s_pins[i].pin.start < s_pins[oldest].pin.start)) oldest = i;
        slot = oldest;
    }
    if (slot < 0) {
        slot = 0;
        for (int i = 1; i < PIN_SLOTS; i++)
            if (s_pins[i].pin.start > s_pins[slot].pin.start) slot = i;
    }
    s_pins[slot].used = true;
    s_pins[slot].id = id;
    strlcpy(s_pins[slot].pin.hhmm, hhmm, sizeof(s_pins[slot].pin.hhmm));
    strlcpy(s_pins[slot].pin.title, title, sizeof(s_pins[slot].pin.title));
    s_pins[slot].pin.start = start;
    xSemaphoreGive(s_mx);
}

bool calfeed_pinned(cal_pin_t *out)
{
    if (!s_mx || !out) return false;
    const int64_t now = time(NULL);
    int best = -1;
    xSemaphoreTake(s_mx, portMAX_DELAY);
    for (int i = 0; i < PIN_SLOTS; i++) {
        if (!s_pins[i].used) continue;
        if (now > s_pins[i].pin.start + CAL_PIN_AFTER_S) { s_pins[i].used = false; continue; }
        if (best < 0 || s_pins[i].pin.start < s_pins[best].pin.start) best = i;
    }
    if (best >= 0) *out = s_pins[best].pin;
    xSemaphoreGive(s_mx);
    return best >= 0;
}

static void check_notifications(const cal_cfg_t *cfg)
{
    struct tm lt;
    if (!timesync_get(&lt)) return;
    const int64_t now = time(NULL);
    const int32_t off = cal_local_offset(&lt, now);
    const bool quiet = in_quiet(cfg, lt.tm_hour);
    cal_event_t due[MAX_PER_TICK];
    uint8_t due_stage[MAX_PER_TICK];
    int nd = 0;
    xSemaphoreTake(s_mx, portMAX_DELAY);
    prune_past(local_midnight(now, off));
    for (int i = 0; i < CAL_SRC_COUNT && !quiet; i++) {
        for (int j = 0; j < s_ev_n[i] && nd < MAX_PER_TICK; j++) {
            const cal_event_t *e = &s_ev[i][j];
            if (e->all_day) continue;   // a whole-day entry has no start time to announce
            // Only events inside [start - lead, start + grace]: earlier events of today are cached but never announced.
            if (now < e->start - cfg->lead_min * 60 || now > e->start + CAL_PAST_GRACE_S) continue;
            const int stage = reminder_stage(cfg, e, now);
            if (!stage) continue;
            due[nd] = *e;
            due_stage[nd++] = (uint8_t)stage;
        }
    }
    xSemaphoreGive(s_mx);
    for (int k = 0; k < nd; k++) {   // outside the lock: notify has its own
        const time_t local = (time_t)(due[k].start + off);
        struct tm et;
        char hhmm[8] = "--:--";
        if (gmtime_r(&local, &et)) snprintf(hhmm, sizeof(hhmm), "%02d:%02d", et.tm_hour, et.tm_min);
        calfeed_fold_ascii(due[k].title);   // due[] is a private copy; the device fonts are ASCII only
        pin_record(due[k].id, hhmm, due[k].title, due[k].start, now);
        ESP_LOGI(TAG, "reminder %u sent for event %08x, pinned for the radar clock", (unsigned)due_stage[k], (unsigned)due[k].id);
        notify_push(hhmm, due[k].title, cfg->wake_screen);
    }
}

static void calfeed_task(void *arg)
{
    (void)arg;
    int64_t next_sync_us = 0;
    int fails = 0;
    for (;;) {
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(TICK_MS));
        cal_cfg_t cfg;
        xSemaphoreTake(s_mx, portMAX_DELAY);
        cfg = s_cfg;
        const uint32_t gen = s_gen;
        const bool force = s_force;
        s_force = false;
        const bool test = s_test_req;
        const uint32_t test_seq = s_test_seq;
        s_test_req = false;
        xSemaphoreGive(s_mx);
        if (!cfg.enabled && !test) { next_sync_us = 0; fails = 0; continue; }
        if (test) {   // one download of the saved URLs; with the feed off it must not announce anything
            const bool test_ok = sync_all(&cfg, gen);
            xSemaphoreTake(s_mx, portMAX_DELAY);
            s_test_ok = test_ok;
            s_test_res_seq = test_seq;
            xSemaphoreGive(s_mx);
            xSemaphoreGive(s_test_done);
            if (!cfg.enabled) continue;
            next_sync_us = esp_timer_get_time() + (int64_t)cfg.refresh_min * 60 * 1000000;
            fails = 0;
        } else if (force) next_sync_us = 0;
        if (!test && esp_timer_get_time() >= next_sync_us && link_ready()) {
            uint32_t delay_s = (uint32_t)cfg.refresh_min * 60;
            if (sync_all(&cfg, gen)) fails = 0;
            else {
                uint32_t retry = (uint32_t)RETRY_BASE_S << (fails < RETRY_MAX_SHIFT ? fails : RETRY_MAX_SHIFT);
                if (fails < RETRY_MAX_SHIFT) fails++;
                if (retry < delay_s) delay_s = retry;
            }
            next_sync_us = esp_timer_get_time() + (int64_t)delay_s * 1000000;
        }
        check_notifications(&cfg);
    }
}

// Releases everything calfeed_start() created, so that a failed start leaves no half-initialised state behind (s_mx marks "started").
static void start_cleanup(void)
{
    if (s_wtimer) { esp_timer_delete(s_wtimer); s_wtimer = NULL; }
    heap_caps_free(s_ev);
    heap_caps_free(s_stage);
    s_ev = NULL;
    s_stage = NULL;
    if (s_test_lock) vSemaphoreDelete(s_test_lock);
    if (s_test_done) vSemaphoreDelete(s_test_done);
    s_test_lock = s_test_done = NULL;
    if (s_mx) vSemaphoreDelete(s_mx);
    s_mx = NULL;
}

esp_err_t calfeed_start(void)
{
    if (s_mx) return ESP_OK;
    s_mx = xSemaphoreCreateMutex();
    s_test_lock = xSemaphoreCreateMutex();
    s_test_done = xSemaphoreCreateBinary();
    s_ev = heap_caps_calloc(CAL_SRC_COUNT, sizeof(*s_ev), MALLOC_CAP_SPIRAM);
    s_stage = heap_caps_calloc(CAL_MAX_EVENTS, sizeof(cal_event_t), MALLOC_CAP_SPIRAM);
    const esp_timer_create_args_t wa = {.callback = write_cb, .name = "cal_save"};
    esp_err_t e = ESP_ERR_NO_MEM;
    if (s_mx && s_test_lock && s_test_done && s_ev && s_stage) e = esp_timer_create(&wa, &s_wtimer);
    if (e != ESP_OK) {
        ESP_LOGE(TAG, "init failed: %s", esp_err_to_name(e));
        start_cleanup();
        return ESP_ERR_NO_MEM;
    }
    load_config();
    if (xTaskCreatePinnedToCoreWithCaps(calfeed_task, "calfeed", TASK_STACK_BYTES, NULL, TASK_PRIO, &s_task, TASK_CORE,
                                        MALLOC_CAP_SPIRAM) != pdPASS) {
        ESP_LOGE(TAG, "task create failed");
        s_task = NULL;
        start_cleanup();
        return ESP_ERR_NO_MEM;
    }
    ESP_LOGI(TAG, "calendar feed ready (%s)", s_cfg.enabled ? "on" : "off");
    return ESP_OK;
}
