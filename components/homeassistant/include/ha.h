#pragma once
// Home Assistant client (plain HTTP on the LAN): control favorite entities (light, fan, switch, humidifier, vacuum,
// scene, script, button) and read their state. The domain is the part of the entity id before the dot.
// All network work runs in one worker task; the UI never blocks on the network.
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define HA_MAX_LIGHTS 8

typedef struct {
    char id[64];    // entity id, e.g. light.living_room or fan.xiaomi_air_purifier
    char name[24];  // display name on the board
} ha_fav_t;

typedef struct {
    char url[64];   // e.g. http://192.168.1.10:8123
    bool token_set; // the token itself is write-only: it is never returned or logged
    ha_fav_t fav[HA_MAX_LIGHTS];
    int nfav;
} ha_cfg_view_t;

typedef struct {
    bool known;      // a state was received
    bool on;         // light/fan/switch/humidifier: state on; vacuum: cleaning/returning (not docked/idle)
    bool unavailable;// HA reports "unavailable" / "unknown" (device offline)
    int brightness;  // level in percent 0..100: light brightness, fan speed percentage, humidifier target humidity; -1 if none
    uint32_t age_ms; // time since the state was read
} ha_state_t;

/** Loads the config from NVS and starts the worker task (needs settings_init() / NVS). */
esp_err_t ha_start(void);
/** True when URL and token are set. */
bool ha_configured(void);
void ha_cfg_get(ha_cfg_view_t *out);
/** Saves the config. token == NULL keeps the stored token, "" clears it; a changed url without a non-empty token clears the stored token (it must never be sent to a new host). url is validated (http://host[:port], no path). */
esp_err_t ha_cfg_set(const char *url, const char *token, const ha_fav_t *fav, int nfav);

/** Asynchronous commands (queued, return immediately). */
/** Toggle by domain: light/fan/switch/humidifier -> <domain>/toggle, vacuum -> start (when docked/idle) or return_to_base, scene/script -> turn_on, button -> press. */
void ha_toggle(const char *entity_id);
/** Level in percent: light brightness_pct, fan percentage, humidifier humidity (0 turns lights/fans off). Ignored for other domains. */
void ha_set_brightness(const char *entity_id, int percent);
/** While enabled the worker re-reads the favorites' states every ~5 s (call with true when the Home app opens, false when it closes). */
void ha_poll(bool enable);
/** Cached state of one entity. */
bool ha_get_state(const char *entity_id, ha_state_t *out);
/** Short status for the UI: "Not set up", "Connecting...", "Connected", "Unreachable", "Bad token", ... */
const char *ha_status(void);

/** Blocking helpers for the web panel (called from a short-lived job task of the webui, 7 s at most). */
esp_err_t ha_test(char *msg, size_t msg_len);                                  // GET /api/ with the stored config (the token always belongs to the stored url, see ha_cfg_set)
int ha_discover(ha_fav_t *out, int max, char *err, size_t err_len);           // lists controllable entities (light, fan, switch, humidifier, vacuum, scene, script) via POST /api/template, up to max; < 0 on error

#ifdef __cplusplus
}
#endif
