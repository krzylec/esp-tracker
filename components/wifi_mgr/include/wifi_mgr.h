#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define WIFI_MGR_MAX_NETWORKS 5
#define WIFI_MGR_AP_SSID "Tracker-Setup"

typedef struct {
    bool sta_connected;
    bool ap_active;          // setup access point is on
    bool setup_mode;         // setup is needed or was requested: AP on and (not connected or the user asked for it)
    uint8_t ap_clients;      // phones currently joined to the setup access point
    uint8_t saved_count;     // known networks
    bool failed;             // the last connection attempts to the chosen network failed (wrong password / out of range)
    char ssid[33];           // connected network
    char target[33];         // network being connected to (empty if none)
    char ip[16];
    int8_t rssi;
} wifi_status_t;

typedef struct {
    char ssid[33];
    int8_t rssi;
    bool open;
    bool saved;
} wifi_scan_entry_t;

typedef struct {
    char ssid[33];
    bool current;            // connected right now
    bool visible;            // seen in the last scan
    int8_t rssi;             // valid when visible
} wifi_saved_t;

/** Needs settings_init(). Loads the saved networks (seeded from the settings on first run), connects to the strongest
 *  known network in range and falls back to the WPA2 setup access point "Tracker-Setup" when none is available. */
esp_err_t wifi_mgr_start(void);
void wifi_mgr_get_status(wifi_status_t *out);

/** Adds (or updates) a network and connects to it now. pass == NULL keeps the stored password of a known network. */
esp_err_t wifi_mgr_add_network(const char *ssid, const char *pass);
/** Removes a saved network. */
esp_err_t wifi_mgr_forget(const char *ssid);
/** Saved networks (no passwords). Returns the count. */
int wifi_mgr_list_saved(wifi_saved_t *out, int max);
/** Scans for networks (blocking, a few seconds). Falls back to the last result when a background scan is running. */
int wifi_mgr_scan(wifi_scan_entry_t *out, int max);

/** Starts the setup access point on demand (for adding a network somewhere new). It closes itself after a while. */
void wifi_mgr_request_setup(void);
/** Password of the setup access point (random per device, stored in NVS). Shown on screen and in the QR code only. */
bool wifi_mgr_ap_password(char out[16]);

/** Diagnostics for /api/status: STA connect attempts since boot (esp_wifi_connect calls), STA link losses since boot, and the last
 *  disconnect reason (esp wifi_err_reason_t, 0 = none yet). */
uint32_t wifi_mgr_connect_attempts(void);
uint32_t wifi_mgr_link_drops(void);
int wifi_mgr_last_disc_reason(void);

/** Compatibility wrapper: add_network(ssid, pass). */
esp_err_t wifi_mgr_set_credentials(const char *ssid, const char *pass);

#ifdef __cplusplus
}
#endif
