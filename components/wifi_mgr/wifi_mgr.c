// Wi-Fi manager: several saved networks, connects to the strongest one in range, falls back to a WPA2 setup access point.
//
// Flow:  start -> scan -> pick the strongest known network -> connect (3 attempts) -> next candidate / rescan.
//        Nothing usable in range -> the "Tracker-Setup" access point comes up and a rescan runs every 30 s.
//        While a phone is joined to that access point all background scans and retries pause, because scanning moves the
//        radio off the access point's channel and would drop the phone in the middle of the setup.
#include <string.h>
#include <stdatomic.h>
#include "wifi_mgr.h"
#include "settings.h"
#include "esp_wifi.h"
#include "esp_event.h"
#include "esp_netif.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_random.h"
#include "mdns.h"
#include "nvs.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "wifi_mgr_internal.h"

#define MAX_NETS WIFI_MGR_MAX_NETWORKS
#define SCAN_MAX 20
#define BLOB_VERSION 1
#define TRIES_PER_NETWORK 3
#define RESCAN_MS 30000
#define SETUP_AP_TIMEOUT_MS (5 * 60 * 1000)
// After a link that worked is lost, keep rescanning for this long before the setup AP comes up: on a weak signal (about -80 dBm)
// a short dropout fails a few reconnects in a row, and the AP would pull the radio away and look like "asks to connect again".
#define LINK_LOSS_GRACE_US (3 * 60 * 1000000LL)
#define LOST_RESCAN_MS 4000
#define STA_INACTIVE_S 20      // seconds without a beacon before the link counts as lost
#define SCAN_DWELL_MIN_MS 150  // per channel, active scan (13 channels: a scan takes about 2-5 s)
#define SCAN_DWELL_MAX_MS 400
// The first scan after a reset often misses a weak network (and the router may still hold the old association): the same hold-back
// applies to the first minute after boot, so a saved network is retried before the setup AP appears.
#define BOOT_GRACE_US (60 * 1000000LL)
#define BUSY_RETRY_MS 8000          // a phone is configuring us / a panel scan runs: try again later
#define CONNECT_RETRY_MS 3000
#define FIRST_SCAN_DELAY_MS 200
#define SCAN_FAIL_RETRY_MS 5000
#define NO_TARGET_RESCAN_MS 1000
#define SWITCH_DELAY_MS 500         // after an intentional disconnect (new / forgotten network)
#define AP_OFF_DELAY_US (60 * 1000000LL)       // phone needs time to read the new address
#define SETUP_RECHECK_US (60 * 1000000LL)
#define IGNORE_DISC_WINDOW_US (3 * 1000000LL)  // an intentional disconnect reports its event within this time or never
#define AP_PW_LEN 8

typedef struct {
    char ssid[33];
    char pass[65];
} net_t;

typedef struct {
    uint8_t version;
    uint8_t count;
    net_t n[MAX_NETS];
} nets_blob_t;

enum { NEXT_NONE = 0, NEXT_SCAN, NEXT_CONNECT };

static const char *TAG = "wifi";
static SemaphoreHandle_t s_mx;        // saved networks and connection bookkeeping (short holds only: the LVGL thread reads the status)
static SemaphoreHandle_t s_nvs_mx;    // serialises NVS writes, so a slow commit never blocks s_mx
static SemaphoreHandle_t s_sched_mx;  // makes "set s_next + restart the timer" atomic
static SemaphoreHandle_t s_ap_mx;     // serialises every AP start / stop (event task, esp_timer task); never taken with s_mx held
static esp_timer_handle_t s_timer, s_ap_off_timer, s_setup_timer, s_setup_start_timer;

static net_t s_nets[MAX_NETS];
static int s_n;
static uint8_t s_fail[MAX_NETS];
static int s_cur = -1;             // network being connected to / connected
static char s_target[33];
static bool s_failed;                                // under s_mx
static atomic_bool s_connected, s_ap, s_user_setup;  // s_ap / s_user_setup change under s_ap_mx; readable from any task
static atomic_bool s_my_scan, s_panel_scan;  // background scan in flight / a blocking panel scan in flight (only one of the latter)
static atomic_bool s_force;
static atomic_bool s_connecting;             // esp_wifi_connect() accepted and no result event yet
static atomic_llong s_ignore_disc_until_us;  // 0 = none; an intentional disconnect's event is swallowed until this time
static _Atomic int s_next;
static atomic_uint s_attempts;               // esp_wifi_connect calls since boot (diagnostics)
static atomic_int s_last_reason;             // last STA disconnect reason (diagnostics)
static uint32_t s_nets_seq, s_nets_written_seq;  // snapshot numbering: s_nets_seq under s_mx, s_nets_written_seq under s_nvs_mx
static atomic_int s_ap_clients;
static char s_last_ssid[33];       // network of the last association and its channel (0 = unknown), see apply_sta
static uint8_t s_last_chan;
static bool s_had_link;            // an IP was obtained since boot
static int64_t s_lost_us;          // when the last working link dropped
static uint32_t s_drops;           // link losses since boot (diagnostics)
static char s_ip[16];              // under s_mx
static bool s_mdns_up;
static char s_ap_pw[16];
static wifi_scan_entry_t s_cache[SCAN_MAX];
static int s_cache_n;

#define LOCK() xSemaphoreTake(s_mx, portMAX_DELAY)
#define UNLOCK() xSemaphoreGive(s_mx)

// ---------- persistence ----------
// Two steps so the slow flash commit never happens under s_mx: snapshot under it, write under the NVS mutex.
static uint32_t nets_snapshot(nets_blob_t *b)  // caller holds s_mx
{
    memset(b, 0, sizeof(*b));
    b->version = BLOB_VERSION;
    b->count = (uint8_t)s_n;
    memcpy(b->n, s_nets, sizeof(s_nets));
    return ++s_nets_seq;
}

static esp_err_t nets_write(const nets_blob_t *b, uint32_t seq)  // call WITHOUT s_mx
{
    esp_err_t err = ESP_OK;
    xSemaphoreTake(s_nvs_mx, portMAX_DELAY);
    if (seq >= s_nets_written_seq) {  // an older snapshot must not overwrite a newer one that was written first
        nvs_handle_t h;
        err = nvs_open("tracker", NVS_READWRITE, &h);
        if (err == ESP_OK) {
            err = nvs_set_blob(h, "wnets", b, sizeof(*b));
            if (err == ESP_OK) err = nvs_commit(h);
            nvs_close(h);
        }
        if (err == ESP_OK) s_nets_written_seq = seq;
        else ESP_LOGE(TAG, "saving the network list failed: %s", esp_err_to_name(err));
    }
    xSemaphoreGive(s_nvs_mx);
    return err;
}

static esp_err_t nets_save(void)  // call WITHOUT s_mx
{
    nets_blob_t b;
    xSemaphoreTake(s_mx, portMAX_DELAY);
    uint32_t seq = nets_snapshot(&b);
    xSemaphoreGive(s_mx);
    return nets_write(&b, seq);
}

static void nets_load(void)
{
    nvs_handle_t h;
    bool seed = false;  // only a fresh board (blob / namespace missing) is seeded; any other read problem must not overwrite the flash
    s_n = 0;
    esp_err_t oerr = nvs_open("tracker", NVS_READONLY, &h);
    if (oerr == ESP_OK) {
        nets_blob_t b;
        size_t len = sizeof(b);
        esp_err_t gerr = nvs_get_blob(h, "wnets", &b, &len);
        if (gerr == ESP_ERR_NVS_NOT_FOUND) {
            seed = true;
        } else if (gerr != ESP_OK || len != sizeof(b) || b.version != BLOB_VERSION || b.count > MAX_NETS) {
            ESP_LOGW(TAG, "saved network list not usable (%s, size %u): left in flash untouched, empty list in RAM",
                     esp_err_to_name(gerr), (unsigned)len);
        } else {
            s_n = b.count;
            memcpy(s_nets, b.n, sizeof(s_nets));
            for (int i = 0; i < s_n; i++) {
                s_nets[i].ssid[sizeof(s_nets[i].ssid) - 1] = 0;
                s_nets[i].pass[sizeof(s_nets[i].pass) - 1] = 0;
            }
        }
        char pw[16];
        size_t pl = sizeof(pw);
        if (nvs_get_str(h, "appw", pw, &pl) == ESP_OK && strlen(pw) >= 8) strlcpy(s_ap_pw, pw, sizeof(s_ap_pw));
        nvs_close(h);
    } else if (oerr == ESP_ERR_NVS_NOT_FOUND) {
        seed = true;  // namespace not created yet
    } else {
        ESP_LOGW(TAG, "cannot open NVS to read the network list: %s (stored list not touched)", esp_err_to_name(oerr));
    }
    if (seed) {  // first run with this firmware: seed from the single network of the old settings (or the build default)
        settings_t s;
        settings_get(&s);
        if (s.wifi_ssid[0]) {
            strlcpy(s_nets[0].ssid, s.wifi_ssid, sizeof(s_nets[0].ssid));
            strlcpy(s_nets[0].pass, s.wifi_pass, sizeof(s_nets[0].pass));
            s_n = 1;
        }
        nets_save();  // failure is logged inside
    }
}

// Called after esp_wifi_start(): with the radio running esp_random() is backed by hardware entropy (before that it is only a PRNG
// seeded from weak sources). The password is persisted, so it stays stable across reboots; only its first generation moves here.
static void ap_password_ensure(void)
{
    if (s_ap_pw[0]) return;
    static const char alphabet[] = "abcdefghjkmnpqrstuvwxyz23456789";  // no look-alike characters
    for (int i = 0; i < AP_PW_LEN; i++) s_ap_pw[i] = alphabet[esp_random() % (sizeof(alphabet) - 1)];
    s_ap_pw[AP_PW_LEN] = 0;
    nvs_handle_t h;
    xSemaphoreTake(s_nvs_mx, portMAX_DELAY);
    esp_err_t err = nvs_open("tracker", NVS_READWRITE, &h);
    if (err == ESP_OK) {
        err = nvs_set_str(h, "appw", s_ap_pw);
        if (err == ESP_OK) err = nvs_commit(h);
        nvs_close(h);
    }
    xSemaphoreGive(s_nvs_mx);
    if (err != ESP_OK) ESP_LOGE(TAG, "saving the setup AP password failed: %s (it will change on the next boot)", esp_err_to_name(err));
}

static int find_net(const char *ssid)  // caller holds the lock
{
    for (int i = 0; i < s_n; i++)
        if (!strcmp(s_nets[i].ssid, ssid)) return i;
    return -1;
}

// ---------- access point ----------
static bool start_ap(void)  // true when the AP is up afterwards
{
    xSemaphoreTake(s_ap_mx, portMAX_DELAY);
    bool up = s_ap;
    if (!up) {
        wifi_config_t ap = {0};
        strlcpy((char *)ap.ap.ssid, WIFI_MGR_AP_SSID, sizeof(ap.ap.ssid));
        ap.ap.ssid_len = strlen(WIFI_MGR_AP_SSID);
        strlcpy((char *)ap.ap.password, s_ap_pw, sizeof(ap.ap.password));
        ap.ap.channel = 1;
        ap.ap.max_connection = 4;
        ap.ap.authmode = WIFI_AUTH_WPA2_PSK;
        esp_err_t err = esp_wifi_set_mode(WIFI_MODE_APSTA);
        if (err == ESP_OK) err = esp_wifi_set_config(WIFI_IF_AP, &ap);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "setup AP not started: %s", esp_err_to_name(err));
        } else {
            atomic_store(&s_ap, true);
            dns_server_start();
            up = true;
            ESP_LOGW(TAG, "setup AP \"%s\" enabled - panel at http://192.168.4.1", WIFI_MGR_AP_SSID);
        }
    }
    xSemaphoreGive(s_ap_mx);
    return up;
}

static void stop_ap_now(void)
{
    xSemaphoreTake(s_ap_mx, portMAX_DELAY);
    if (s_ap) {
        dns_server_stop();
        esp_err_t err = esp_wifi_set_mode(WIFI_MODE_STA);
        if (err != ESP_OK) ESP_LOGW(TAG, "leaving AP mode failed: %s", esp_err_to_name(err));
        atomic_store(&s_ap, false);
        atomic_store(&s_user_setup, false);
        atomic_store(&s_ap_clients, 0);
        ESP_LOGI(TAG, "setup AP disabled");
    }
    xSemaphoreGive(s_ap_mx);
}

static void ap_off_cb(void *arg)  // 60 s after a successful connection: the phone has had time to read the new address
{
    if (s_connected && !s_user_setup) stop_ap_now();  // an on-demand setup is closed by setup_timeout_cb instead
}

// Runs on the esp_timer task like the callbacks above, so a request from the LVGL thread never blocks on the radio and cannot
// interleave with a stop. The flag is set only once the AP really exists.
static void setup_start_cb(void *arg)
{
    if (!start_ap()) {
        ESP_LOGW(TAG, "on-demand setup requested but the AP could not be started");
        return;
    }
    atomic_store(&s_user_setup, true);
    esp_timer_stop(s_setup_timer);
    esp_timer_start_once(s_setup_timer, (int64_t)SETUP_AP_TIMEOUT_MS * 1000);
}

static void setup_timeout_cb(void *arg)  // on-demand setup that nobody used
{
    if (!s_user_setup) return;
    if (s_connected && s_ap_clients == 0) stop_ap_now();
    else esp_timer_start_once(s_setup_timer, SETUP_RECHECK_US);
}

// ---------- scanning and connecting ----------
// Called from the event task, the esp_timer task and HTTP handlers: the pair (what to do, restart the timer) must not interleave.
static void schedule(int what, int ms)
{
    xSemaphoreTake(s_sched_mx, portMAX_DELAY);
    atomic_store(&s_next, what);
    esp_timer_stop(s_timer);
    esp_err_t err = esp_timer_start_once(s_timer, (int64_t)ms * 1000);
    xSemaphoreGive(s_sched_mx);
    if (err != ESP_OK) ESP_LOGE(TAG, "cannot schedule the next Wi-Fi step: %s", esp_err_to_name(err));
}

// Every esp_wifi_connect() goes through here. A failure must not leave the device without network and without AP: rescan instead.
static void do_connect(void)
{
    atomic_store(&s_ignore_disc_until_us, 0);  // a new attempt: the disconnect event we waited for (if any) is history
    atomic_fetch_add(&s_attempts, 1);
    esp_err_t err = esp_wifi_connect();
    if (err == ESP_OK) {
        atomic_store(&s_connecting, true);
    } else if (err == ESP_ERR_WIFI_CONN) {
        ESP_LOGW(TAG, "connect requested while a connection is already in progress");
    } else {
        ESP_LOGE(TAG, "esp_wifi_connect failed: %s - rescanning", esp_err_to_name(err));
        schedule(NEXT_SCAN, SCAN_FAIL_RETRY_MS);
    }
}

// Disconnect on purpose (switch / forget). Only when a link or an attempt exists will an event follow, so only then arm the filter;
// otherwise the flag would swallow the next real failure and the state machine would stall.
static void disconnect_on_purpose(void)
{
    const bool event_follows = s_connected || atomic_load(&s_connecting);
    esp_err_t err = esp_wifi_disconnect();
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "esp_wifi_disconnect failed: %s", esp_err_to_name(err));
        return;
    }
    if (event_follows) atomic_store(&s_ignore_disc_until_us, esp_timer_get_time() + IGNORE_DISC_WINDOW_US);
}

static void apply_sta(const net_t *n, const wifi_ap_record_t *seen)
{
    wifi_config_t sta = {0};
    strlcpy((char *)sta.sta.ssid, n->ssid, sizeof(sta.sta.ssid));
    strlcpy((char *)sta.sta.password, n->pass, sizeof(sta.sta.password));
    sta.sta.threshold.authmode = n->pass[0] ? WIFI_AUTH_WPA_PSK : WIFI_AUTH_OPEN;
    sta.sta.pmf_cfg.capable = true;
    // The connect makes its own short scan and misses an AP that our longer scan just heard (reason 201 for minutes at -80 dBm after
    // a reset). So pin what is known: the channel and BSSID of the scan result, else the channel of the last association. With both
    // set the stack goes straight to that AP.
    if (seen) {
        sta.sta.channel = seen->primary;
        memcpy(sta.sta.bssid, seen->bssid, sizeof(sta.sta.bssid));
        sta.sta.bssid_set = true;
    } else if (s_last_chan && !strcmp(n->ssid, s_last_ssid)) {
        sta.sta.channel = s_last_chan;
    }
    esp_err_t err = esp_wifi_set_config(WIFI_IF_STA, &sta);
    if (err != ESP_OK) ESP_LOGE(TAG, "esp_wifi_set_config(STA) failed: %s", esp_err_to_name(err));
}

static void start_scan(void)
{
    if (s_n == 0) {
        start_ap();
        return;
    }
    if (s_ap_clients > 0 || atomic_load(&s_panel_scan)) {  // never pull the radio away from a phone that is configuring us
        schedule(NEXT_SCAN, BUSY_RETRY_MS);
        return;
    }
    // the default dwell (about 120 ms per channel) misses an AP at -80 dBm or weaker; a longer one hears its beacons / probe responses
    wifi_scan_config_t sc = {.scan_time.active = {.min = SCAN_DWELL_MIN_MS, .max = SCAN_DWELL_MAX_MS}};
    atomic_store(&s_my_scan, true);
    esp_err_t err = esp_wifi_scan_start(&sc, false);
    if (err != ESP_OK) {
        atomic_store(&s_my_scan, false);
        ESP_LOGW(TAG, "background scan not started: %s", esp_err_to_name(err));
        schedule(NEXT_SCAN, SCAN_FAIL_RETRY_MS);
    }
}

static void timer_cb(void *arg)
{
    const int what = atomic_exchange(&s_next, NEXT_NONE);
    if (what == NEXT_SCAN) {
        start_scan();
    } else if (what == NEXT_CONNECT) {
        if (!atomic_load(&s_force) && s_ap_clients > 0 && !s_connected) {
            schedule(NEXT_CONNECT, BUSY_RETRY_MS);
            return;
        }
        atomic_store(&s_force, false);
        do_connect();
    }
}

static void cache_store(const wifi_ap_record_t *rec, int n)  // caller holds the lock
{
    s_cache_n = 0;
    for (int i = 0; i < n && s_cache_n < SCAN_MAX; i++) {
        if (!rec[i].ssid[0]) continue;
        wifi_scan_entry_t *e = &s_cache[s_cache_n++];
        strlcpy(e->ssid, (const char *)rec[i].ssid, sizeof(e->ssid));
        e->rssi = rec[i].rssi;
        e->open = rec[i].authmode == WIFI_AUTH_OPEN;
        e->saved = find_net(e->ssid) >= 0;
    }
}

// A network that was good before (or a fresh boot) is more likely a missed scan than a changed environment, so the setup AP waits:
// the AP would pull the radio off the channel and the user sees "asks to connect again". The scan itself dwells longer per channel
// (see start_scan), which is the actual fix for a weak signal; this only covers what it still misses.
static bool hold_back_setup_ap(void)
{
    if (s_ap) return false;
    const int64_t now = esp_timer_get_time();
    return now < BOOT_GRACE_US || (s_had_link && now - s_lost_us < LINK_LOSS_GRACE_US);
}

static void on_scan_done(void)
{
    if (!atomic_load(&s_my_scan)) return;  // a scan started from the panel is handled by wifi_mgr_scan()
    atomic_store(&s_my_scan, false);
    static wifi_ap_record_t rec[SCAN_MAX];  // static: the system event task has a small stack (runs on that task only)
    uint16_t n = SCAN_MAX;
    esp_err_t err = esp_wifi_scan_get_ap_records(&n, rec);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "reading scan results failed: %s", esp_err_to_name(err));
        n = 0;
    }
    int best = -1, best_rec = 0, best_rssi = -1000;
    net_t chosen = {0};
    LOCK();
    cache_store(rec, n);
    for (int i = 0; i < n; i++) {
        int k = find_net((const char *)rec[i].ssid);
        if (k < 0 || s_fail[k] >= TRIES_PER_NETWORK) continue;
        if (rec[i].rssi > best_rssi) {
            best_rssi = rec[i].rssi;
            best = k;
            best_rec = i;
        }
    }
    if (best >= 0) {
        s_cur = best;
        chosen = s_nets[best];
        strlcpy(s_target, chosen.ssid, sizeof(s_target));
    } else {
        s_cur = -1;
        memset(s_fail, 0, sizeof(s_fail));  // the round is over: every network gets another chance next time
    }
    UNLOCK();
    if (best >= 0) {
        ESP_LOGI(TAG, "connecting to \"%s\" (%d dBm)", chosen.ssid, best_rssi);
        apply_sta(&chosen, &rec[best_rec]);
        do_connect();
    } else if (hold_back_setup_ap()) {
        ESP_LOGW(TAG, "known network not seen in the scan - rescanning (setup AP held back)");
        schedule(NEXT_SCAN, LOST_RESCAN_MS);
    } else {
        ESP_LOGW(TAG, "no usable known network in range -> setup AP");
        start_ap();
        schedule(NEXT_SCAN, RESCAN_MS);
    }
}

static void on_sta_connected(const wifi_event_sta_connected_t *c)
{
    strlcpy(s_last_ssid, (const char *)c->ssid, sizeof(s_last_ssid));
    s_last_chan = c->channel;
}

static void on_sta_disconnected(const wifi_event_sta_disconnected_t *d)
{
    atomic_store(&s_last_reason, d->reason);
    atomic_store(&s_connecting, false);
    if (s_connected) {
        s_lost_us = esp_timer_get_time();
        s_drops++;
        ESP_LOGW(TAG, "link lost (reason %d, rssi %d, drop #%u)", d->reason, d->rssi, (unsigned)s_drops);
    } else {
        ESP_LOGW(TAG, "connect attempt failed (reason %d, attempt #%u)", d->reason, (unsigned)atomic_load(&s_attempts));
    }
    LOCK();
    atomic_store(&s_connected, false);
    s_ip[0] = 0;
    UNLOCK();
    const int64_t ignore_until = atomic_exchange(&s_ignore_disc_until_us, 0);
    if (ignore_until && esp_timer_get_time() < ignore_until) return;  // we disconnected on purpose to switch network
    int cur, fails = 0;
    LOCK();
    cur = s_cur;
    if (cur >= 0) fails = ++s_fail[cur];
    UNLOCK();
    if (cur < 0) {
        schedule(NEXT_SCAN, NO_TARGET_RESCAN_MS);
    } else if (fails < TRIES_PER_NETWORK) {
        schedule(NEXT_CONNECT, s_ap_clients ? BUSY_RETRY_MS : CONNECT_RETRY_MS);
    } else {
        LOCK();
        s_cur = -1;
        s_failed = true;
        UNLOCK();
        s_last_chan = 0;  // the router may have moved to another channel: the next connect scans them all
        ESP_LOGW(TAG, "giving up on \"%s\" for now", s_target);
        schedule(NEXT_SCAN, NO_TARGET_RESCAN_MS);
    }
}

static void on_got_ip(const ip_event_got_ip_t *e)
{
    atomic_store(&s_connecting, false);
    s_had_link = true;
    LOCK();
    snprintf(s_ip, sizeof(s_ip), IPSTR, IP2STR(&e->ip_info.ip));
    atomic_store(&s_connected, true);
    if (s_cur >= 0) s_fail[s_cur] = 0;
    s_failed = false;
    UNLOCK();
    ESP_LOGI(TAG, "connected, IP " IPSTR, IP2STR(&e->ip_info.ip));
    if (!s_mdns_up) {
        esp_err_t err = mdns_init();
        if (err == ESP_OK) {
            mdns_hostname_set("tracker");
            mdns_instance_name_set("ESP Tracker");
            mdns_service_add(NULL, "_http", "_tcp", 80, NULL, 0);
            s_mdns_up = true;
        } else {
            ESP_LOGW(TAG, "mDNS start failed: %s (tracker.local will not resolve)", esp_err_to_name(err));
        }
    }
    if (s_ap) {  // give the phone time to read the new address
        esp_timer_stop(s_ap_off_timer);
        esp_timer_start_once(s_ap_off_timer, AP_OFF_DELAY_US);
    }
}

static void on_wifi_event(int32_t id, void *data)
{
    switch (id) {
    case WIFI_EVENT_STA_CONNECTED: on_sta_connected(data); break;
    case WIFI_EVENT_STA_START:
        if (s_n > 0) schedule(NEXT_SCAN, FIRST_SCAN_DELAY_MS);
        break;
    case WIFI_EVENT_SCAN_DONE: on_scan_done(); break;
    case WIFI_EVENT_AP_STACONNECTED: atomic_fetch_add(&s_ap_clients, 1); break;
    case WIFI_EVENT_AP_STADISCONNECTED:
        if (s_ap_clients > 0) atomic_fetch_sub(&s_ap_clients, 1);
        break;
    case WIFI_EVENT_STA_DISCONNECTED: on_sta_disconnected(data); break;
    default: break;
    }
}

static void on_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (base == WIFI_EVENT) on_wifi_event(id, data);
    else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) on_got_ip(data);
}

// ---------- public API ----------
esp_err_t wifi_mgr_start(void)
{
    s_mx = xSemaphoreCreateMutex();
    s_nvs_mx = xSemaphoreCreateMutex();
    s_sched_mx = xSemaphoreCreateMutex();
    s_ap_mx = xSemaphoreCreateMutex();
    if (!s_mx || !s_nvs_mx || !s_sched_mx || !s_ap_mx) {
        ESP_LOGE(TAG, "mutex allocation failed");
        return ESP_ERR_NO_MEM;
    }
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_create_default_wifi_sta();
    esp_netif_create_default_wifi_ap();
    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));
    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, on_event, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, on_event, NULL));

    esp_timer_create_args_t a = {.callback = timer_cb, .name = "wifi_next"};
    ESP_ERROR_CHECK(esp_timer_create(&a, &s_timer));
    esp_timer_create_args_t b = {.callback = ap_off_cb, .name = "ap_off"};
    ESP_ERROR_CHECK(esp_timer_create(&b, &s_ap_off_timer));
    esp_timer_create_args_t c = {.callback = setup_timeout_cb, .name = "setup_to"};
    ESP_ERROR_CHECK(esp_timer_create(&c, &s_setup_timer));
    esp_timer_create_args_t d = {.callback = setup_start_cb, .name = "setup_start"};
    ESP_ERROR_CHECK(esp_timer_create(&d, &s_setup_start_timer));

    nets_load();
    ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_RAM));
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_start());
    ap_password_ensure();  // radio is up: hardware entropy for esp_random()
    // Mains-powered and the signal is weak: modem sleep misses beacons (bcn_timeout) and drops the link, so keep the radio awake.
    if (esp_wifi_set_ps(WIFI_PS_NONE) != ESP_OK) ESP_LOGW(TAG, "could not disable Wi-Fi power save");
    // Weak signal: 20 MHz channels hear further, and a few missed beacons must not end the link (default timeout is 6 s: the
    // "link lost, reason 200 (beacon timeout)" drops seen at about -75 dBm).
    if (esp_wifi_set_bandwidth(WIFI_IF_STA, WIFI_BW_HT20) != ESP_OK) ESP_LOGW(TAG, "could not set 20 MHz bandwidth");
    if (esp_wifi_set_inactive_time(WIFI_IF_STA, STA_INACTIVE_S) != ESP_OK) ESP_LOGW(TAG, "could not set the beacon timeout");
    if (s_n == 0) start_ap();  // nothing saved: straight to setup
    ESP_LOGI(TAG, "%d saved network(s)", s_n);
    return ESP_OK;
}

void wifi_mgr_get_status(wifi_status_t *out)
{
    memset(out, 0, sizeof(*out));
    if (!s_mx) return;  // the launcher polls this before wifi_mgr_start() has run
    LOCK();  // one short hold copies everything, so the IP is never read half written
    const bool connected = s_connected, ap_on = s_ap, user_setup = s_user_setup;
    out->sta_connected = connected;
    out->ap_active = ap_on;
    out->setup_mode = ap_on && (!connected || user_setup);
    out->ap_clients = (uint8_t)s_ap_clients;
    out->failed = s_failed;
    strlcpy(out->ip, s_ip, sizeof(out->ip));
    out->saved_count = (uint8_t)s_n;
    strlcpy(out->target, s_target, sizeof(out->target));
    UNLOCK();
    wifi_ap_record_t ap;
    if (connected &&esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
        out->rssi = ap.rssi;
        strlcpy(out->ssid, (char *)ap.ssid, sizeof(out->ssid));
    }
}

esp_err_t wifi_mgr_add_network(const char *ssid, const char *pass)
{
    if (!ssid || !ssid[0] || strlen(ssid) > 32) return ESP_ERR_INVALID_ARG;
    if (pass && pass[0] && (strlen(pass) < 8 || strlen(pass) > 63)) return ESP_ERR_INVALID_ARG;  // WPA rules
    net_t chosen;
    nets_blob_t blob;
    LOCK();
    int i = find_net(ssid);
    if (i < 0) {
        if (s_n == MAX_NETS) {  // full: drop the oldest
            memmove(&s_nets[0], &s_nets[1], sizeof(net_t) * (MAX_NETS - 1));
            memmove(&s_fail[0], &s_fail[1], MAX_NETS - 1);
            s_n--;
        }
        i = s_n++;
        memset(&s_nets[i], 0, sizeof(net_t));
        strlcpy(s_nets[i].ssid, ssid, sizeof(s_nets[i].ssid));
    }
    if (pass) strlcpy(s_nets[i].pass, pass, sizeof(s_nets[i].pass));
    memset(s_fail, 0, sizeof(s_fail));
    s_cur = i;
    s_failed = false;
    strlcpy(s_target, ssid, sizeof(s_target));
    const uint32_t seq = nets_snapshot(&blob);
    chosen = s_nets[i];
    UNLOCK();
    const esp_err_t save_err = nets_write(&blob, seq);  // the connection below works from RAM even when the write failed
    apply_sta(&chosen, NULL);
    atomic_store(&s_force, true);
    disconnect_on_purpose();
    schedule(NEXT_CONNECT, SWITCH_DELAY_MS);
    ESP_LOGI(TAG, "network \"%s\" %s, connecting", ssid, save_err == ESP_OK ? "saved" : "NOT persisted");
    return save_err;
}

esp_err_t wifi_mgr_forget(const char *ssid)
{
    if (!ssid) return ESP_ERR_INVALID_ARG;
    bool was_current = false;
    nets_blob_t blob;
    LOCK();
    int i = find_net(ssid);
    if (i < 0) {
        UNLOCK();
        return ESP_ERR_NOT_FOUND;
    }
    was_current = (s_cur == i);
    memmove(&s_nets[i], &s_nets[i + 1], sizeof(net_t) * (s_n - i - 1));
    memmove(&s_fail[i], &s_fail[i + 1], s_n - i - 1);
    s_n--;
    memset(&s_nets[s_n], 0, sizeof(net_t));  // do not keep the forgotten password in the stored blob
    if (was_current) s_cur = -1;
    else if (s_cur > i) s_cur--;
    const uint32_t seq = nets_snapshot(&blob);
    UNLOCK();
    const esp_err_t save_err = nets_write(&blob, seq);
    if (was_current) {
        disconnect_on_purpose();
        schedule(NEXT_SCAN, SWITCH_DELAY_MS);  // may bring up the setup AP when nothing else is available
    }
    return save_err;
}

int wifi_mgr_list_saved(wifi_saved_t *out, int max)
{
    int n = 0;
    if (!s_mx) return 0;
    LOCK();
    for (int i = 0; i < s_n && n < max; i++) {
        wifi_saved_t *e = &out[n++];
        memset(e, 0, sizeof(*e));
        strlcpy(e->ssid, s_nets[i].ssid, sizeof(e->ssid));
        e->current = s_connected && s_cur == i;
        for (int k = 0; k < s_cache_n; k++) {
            if (!strcmp(s_cache[k].ssid, e->ssid)) {
                e->visible = true;
                e->rssi = s_cache[k].rssi;
                break;
            }
        }
    }
    UNLOCK();
    return n;
}

int wifi_mgr_scan(wifi_scan_entry_t *out, int max)
{
    // One scan at a time: a second caller (or a background scan) gets the cached list instead of clearing the first one's protection flag.
    bool expected = false;
    if (!atomic_load(&s_my_scan) && atomic_compare_exchange_strong(&s_panel_scan, &expected, true)) {
        wifi_scan_config_t sc = {0};
        esp_err_t err = esp_wifi_scan_start(&sc, true);
        if (err == ESP_OK) {
            wifi_ap_record_t rec[SCAN_MAX];
            uint16_t n = SCAN_MAX;
            err = esp_wifi_scan_get_ap_records(&n, rec);
            if (err == ESP_OK) {
                LOCK();
                cache_store(rec, n);
                UNLOCK();
            }
        }
        if (err != ESP_OK) ESP_LOGW(TAG, "panel scan failed: %s (cached list returned)", esp_err_to_name(err));
        atomic_store(&s_panel_scan, false);
    }
    int n;
    LOCK();
    n = s_cache_n < max ? s_cache_n : max;
    memcpy(out, s_cache, n * sizeof(wifi_scan_entry_t));
    UNLOCK();
    return n;
}

void wifi_mgr_request_setup(void)
{
    // Called from the LVGL thread: only trigger the esp_timer task, which owns the AP transitions (setup_start_cb).
    if (!s_setup_start_timer) return;  // wifi_mgr_start() has not run
    esp_timer_stop(s_setup_start_timer);
    esp_err_t err = esp_timer_start_once(s_setup_start_timer, 0);
    if (err != ESP_OK) ESP_LOGW(TAG, "cannot schedule the setup AP: %s", esp_err_to_name(err));
}

bool wifi_mgr_ap_password(char out[16])
{
    strlcpy(out, s_ap_pw, 16);
    return out[0] != 0;
}

uint32_t wifi_mgr_connect_attempts(void) { return atomic_load(&s_attempts); }
uint32_t wifi_mgr_link_drops(void) { return s_drops; }
int wifi_mgr_last_disc_reason(void) { return atomic_load(&s_last_reason); }
