// Wi-Fi manager: several saved networks, connects to the strongest one in range, falls back to a WPA2 setup access point.
//
// Flow:  start -> scan -> pick the strongest known network -> connect (3 attempts) -> next candidate / rescan.
//        Nothing usable in range -> the "Tracker-Setup" access point comes up and a rescan runs every 30 s.
//        While a phone is joined to that access point all background scans and retries pause, because scanning moves the
//        radio off the access point's channel and would drop the phone in the middle of the setup.
#include <string.h>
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

void dns_server_start(void);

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
static SemaphoreHandle_t s_mx;
static esp_timer_handle_t s_timer, s_ap_off_timer, s_setup_timer;

static net_t s_nets[MAX_NETS];
static int s_n;
static uint8_t s_fail[MAX_NETS];
static int s_cur = -1;             // network being connected to / connected
static char s_target[33];
static bool s_connected, s_ap, s_user_setup, s_failed;
static bool s_my_scan, s_panel_scan, s_force, s_ignore_disc;
static int s_next;
static int s_ap_clients;
static char s_last_ssid[33];       // network of the last association and its channel (0 = unknown), see apply_sta
static uint8_t s_last_chan;
static bool s_had_link;            // an IP was obtained since boot
static int64_t s_lost_us;          // when the last working link dropped
static uint32_t s_drops;           // link losses since boot (diagnostics)
static char s_ip[16];
static bool s_mdns_up;
static char s_ap_pw[16];
static wifi_scan_entry_t s_cache[SCAN_MAX];
static int s_cache_n;

#define LOCK() xSemaphoreTake(s_mx, portMAX_DELAY)
#define UNLOCK() xSemaphoreGive(s_mx)

// ---------- persistence ----------
static void nets_save(void)  // caller holds the lock
{
    nets_blob_t b = {.version = BLOB_VERSION, .count = (uint8_t)s_n};
    memcpy(b.n, s_nets, sizeof(s_nets));
    nvs_handle_t h;
    if (nvs_open("tracker", NVS_READWRITE, &h) != ESP_OK) return;
    nvs_set_blob(h, "wnets", &b, sizeof(b));
    nvs_commit(h);
    nvs_close(h);
}

static void nets_load(void)
{
    nvs_handle_t h;
    bool have_blob = false;
    s_n = 0;
    if (nvs_open("tracker", NVS_READONLY, &h) == ESP_OK) {
        nets_blob_t b;
        size_t len = sizeof(b);
        if (nvs_get_blob(h, "wnets", &b, &len) == ESP_OK && len == sizeof(b) && b.version == BLOB_VERSION && b.count <= MAX_NETS) {
            have_blob = true;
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
    }
    if (!have_blob) {  // first run with this firmware: seed from the single network of the old settings (or the build default)
        settings_t s;
        settings_get(&s);
        if (s.wifi_ssid[0]) {
            strlcpy(s_nets[0].ssid, s.wifi_ssid, sizeof(s_nets[0].ssid));
            strlcpy(s_nets[0].pass, s.wifi_pass, sizeof(s_nets[0].pass));
            s_n = 1;
        }
        LOCK();
        nets_save();
        UNLOCK();
    }
    if (!s_ap_pw[0]) {  // random per device, no look-alike characters
        static const char alphabet[] = "abcdefghjkmnpqrstuvwxyz23456789";
        for (int i = 0; i < 8; i++) s_ap_pw[i] = alphabet[esp_random() % (sizeof(alphabet) - 1)];
        s_ap_pw[8] = 0;
        if (nvs_open("tracker", NVS_READWRITE, &h) == ESP_OK) {
            nvs_set_str(h, "appw", s_ap_pw);
            nvs_commit(h);
            nvs_close(h);
        }
    }
}

static int find_net(const char *ssid)  // caller holds the lock
{
    for (int i = 0; i < s_n; i++)
        if (!strcmp(s_nets[i].ssid, ssid)) return i;
    return -1;
}

// ---------- access point ----------
static void start_ap(void)
{
    if (s_ap) return;
    wifi_config_t ap = {0};
    strlcpy((char *)ap.ap.ssid, WIFI_MGR_AP_SSID, sizeof(ap.ap.ssid));
    ap.ap.ssid_len = strlen(WIFI_MGR_AP_SSID);
    strlcpy((char *)ap.ap.password, s_ap_pw, sizeof(ap.ap.password));
    ap.ap.channel = 1;
    ap.ap.max_connection = 4;
    ap.ap.authmode = WIFI_AUTH_WPA2_PSK;
    esp_wifi_set_mode(WIFI_MODE_APSTA);
    esp_wifi_set_config(WIFI_IF_AP, &ap);
    s_ap = true;
    dns_server_start();
    ESP_LOGW(TAG, "setup AP \"%s\" enabled - panel at http://192.168.4.1", WIFI_MGR_AP_SSID);
}

static void stop_ap_now(void)
{
    if (!s_ap) return;
    esp_wifi_set_mode(WIFI_MODE_STA);
    s_ap = false;
    s_user_setup = false;
    s_ap_clients = 0;
    ESP_LOGI(TAG, "setup AP disabled");
}

static void ap_off_cb(void *arg)  // 60 s after a successful connection: the phone has had time to read the new address
{
    if (s_connected) stop_ap_now();
}

static void setup_timeout_cb(void *arg)  // on-demand setup that nobody used
{
    if (!s_user_setup) return;
    if (s_connected && s_ap_clients == 0) stop_ap_now();
    else esp_timer_start_once(s_setup_timer, 60 * 1000000LL);
}

// ---------- scanning and connecting ----------
static void schedule(int what, int ms)
{
    s_next = what;
    esp_timer_stop(s_timer);
    esp_timer_start_once(s_timer, (int64_t)ms * 1000);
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
    esp_wifi_set_config(WIFI_IF_STA, &sta);
}

static void start_scan(void)
{
    if (s_n == 0) {
        start_ap();
        return;
    }
    if (s_ap_clients > 0 || s_panel_scan) {  // never pull the radio away from a phone that is configuring us
        schedule(NEXT_SCAN, 8000);
        return;
    }
    // the default dwell (about 120 ms per channel) misses an AP at -80 dBm or weaker; a longer one hears its beacons / probe responses
    wifi_scan_config_t sc = {.scan_time.active = {.min = SCAN_DWELL_MIN_MS, .max = SCAN_DWELL_MAX_MS}};
    s_my_scan = true;
    if (esp_wifi_scan_start(&sc, false) != ESP_OK) {
        s_my_scan = false;
        schedule(NEXT_SCAN, 5000);
    }
}

static void timer_cb(void *arg)
{
    int what = s_next;
    s_next = NEXT_NONE;
    if (what == NEXT_SCAN) {
        start_scan();
    } else if (what == NEXT_CONNECT) {
        if (!s_force && s_ap_clients > 0 && !s_connected) {
            schedule(NEXT_CONNECT, 8000);
            return;
        }
        s_force = false;
        esp_wifi_connect();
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
    if (!s_my_scan) return;  // a scan started from the panel is handled by wifi_mgr_scan()
    s_my_scan = false;
    static wifi_ap_record_t rec[SCAN_MAX];  // static: the system event task has a small stack (runs on that task only)
    uint16_t n = SCAN_MAX;
    if (esp_wifi_scan_get_ap_records(&n, rec) != ESP_OK) n = 0;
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
        esp_wifi_connect();
    } else if (hold_back_setup_ap()) {
        ESP_LOGW(TAG, "known network not seen in the scan - rescanning (setup AP held back)");
        schedule(NEXT_SCAN, LOST_RESCAN_MS);
    } else {
        ESP_LOGW(TAG, "no usable known network in range -> setup AP");
        start_ap();
        schedule(NEXT_SCAN, RESCAN_MS);
    }
}

static void on_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_CONNECTED) {
        const wifi_event_sta_connected_t *c = data;
        strlcpy(s_last_ssid, (const char *)c->ssid, sizeof(s_last_ssid));
        s_last_chan = c->channel;
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        if (s_n > 0) schedule(NEXT_SCAN, 200);
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_SCAN_DONE) {
        on_scan_done();
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_AP_STACONNECTED) {
        s_ap_clients++;
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_AP_STADISCONNECTED) {
        if (s_ap_clients > 0) s_ap_clients--;
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        const wifi_event_sta_disconnected_t *d = data;
        if (s_connected) {
            s_lost_us = esp_timer_get_time();
            s_drops++;
            ESP_LOGW(TAG, "link lost (reason %d, rssi %d, drop #%u)", d->reason, d->rssi, (unsigned)s_drops);
        } else {
            ESP_LOGW(TAG, "connect attempt failed (reason %d)", d->reason);
        }
        s_connected = false;
        s_ip[0] = 0;
        if (s_ignore_disc) {  // we disconnected on purpose to switch network
            s_ignore_disc = false;
            return;
        }
        int cur, fails = 0;
        LOCK();
        cur = s_cur;
        if (cur >= 0) fails = ++s_fail[cur];
        UNLOCK();
        if (cur < 0) {
            schedule(NEXT_SCAN, 1000);
        } else if (fails < TRIES_PER_NETWORK) {
            schedule(NEXT_CONNECT, s_ap_clients ? 8000 : 3000);
        } else {
            LOCK();
            s_cur = -1;
            s_failed = true;
            UNLOCK();
            s_last_chan = 0;  // the router may have moved to another channel: the next connect scans them all
            ESP_LOGW(TAG, "giving up on \"%s\" for now", s_target);
            schedule(NEXT_SCAN, 1000);
        }
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *e = data;
        snprintf(s_ip, sizeof(s_ip), IPSTR, IP2STR(&e->ip_info.ip));
        s_connected = true;
        s_had_link = true;
        LOCK();
        if (s_cur >= 0) s_fail[s_cur] = 0;
        s_failed = false;
        UNLOCK();
        ESP_LOGI(TAG, "connected, IP %s", s_ip);
        if (!s_mdns_up && mdns_init() == ESP_OK) {
            mdns_hostname_set("tracker");
            mdns_instance_name_set("ESP Tracker");
            mdns_service_add(NULL, "_http", "_tcp", 80, NULL, 0);
            s_mdns_up = true;
        }
        if (s_ap) {  // give the phone time to read the new address
            esp_timer_stop(s_ap_off_timer);
            esp_timer_start_once(s_ap_off_timer, 60 * 1000000LL);
        }
    }
}

// ---------- public API ----------
esp_err_t wifi_mgr_start(void)
{
    s_mx = xSemaphoreCreateMutex();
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

    nets_load();
    ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_RAM));
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_start());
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
    out->sta_connected = s_connected;
    out->ap_active = s_ap;
    out->setup_mode = s_ap && (!s_connected || s_user_setup);
    out->ap_clients = (uint8_t)s_ap_clients;
    out->failed = s_failed;
    strlcpy(out->ip, s_ip, sizeof(out->ip));
    LOCK();
    out->saved_count = (uint8_t)s_n;
    strlcpy(out->target, s_target, sizeof(out->target));
    UNLOCK();
    wifi_ap_record_t ap;
    if (s_connected && esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
        out->rssi = ap.rssi;
        strlcpy(out->ssid, (char *)ap.ssid, sizeof(out->ssid));
    }
}

esp_err_t wifi_mgr_add_network(const char *ssid, const char *pass)
{
    if (!ssid || !ssid[0] || strlen(ssid) > 32) return ESP_ERR_INVALID_ARG;
    if (pass && pass[0] && (strlen(pass) < 8 || strlen(pass) > 63)) return ESP_ERR_INVALID_ARG;  // WPA rules
    net_t chosen;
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
    nets_save();
    chosen = s_nets[i];
    UNLOCK();
    apply_sta(&chosen, NULL);
    s_force = true;
    if (esp_wifi_disconnect() == ESP_OK) s_ignore_disc = true;
    schedule(NEXT_CONNECT, 500);
    ESP_LOGI(TAG, "network \"%s\" saved, connecting", ssid);
    return ESP_OK;
}

esp_err_t wifi_mgr_forget(const char *ssid)
{
    if (!ssid) return ESP_ERR_INVALID_ARG;
    bool was_current = false;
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
    if (was_current) s_cur = -1;
    else if (s_cur > i) s_cur--;
    nets_save();
    UNLOCK();
    if (was_current) {
        if (esp_wifi_disconnect() == ESP_OK) s_ignore_disc = true;
        schedule(NEXT_SCAN, 500);  // may bring up the setup AP when nothing else is available
    }
    return ESP_OK;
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
    if (!s_my_scan) {
        wifi_scan_config_t sc = {0};
        s_panel_scan = true;
        if (esp_wifi_scan_start(&sc, true) == ESP_OK) {
            wifi_ap_record_t rec[SCAN_MAX];
            uint16_t n = SCAN_MAX;
            if (esp_wifi_scan_get_ap_records(&n, rec) == ESP_OK) {
                LOCK();
                cache_store(rec, n);
                UNLOCK();
            }
        }
        s_panel_scan = false;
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
    s_user_setup = true;
    start_ap();
    esp_timer_stop(s_setup_timer);
    esp_timer_start_once(s_setup_timer, (int64_t)SETUP_AP_TIMEOUT_MS * 1000);
}

bool wifi_mgr_ap_password(char out[16])
{
    strlcpy(out, s_ap_pw, 16);
    return out[0] != 0;
}

esp_err_t wifi_mgr_set_credentials(const char *ssid, const char *pass)
{
    return wifi_mgr_add_network(ssid, pass ? pass : "");
}
