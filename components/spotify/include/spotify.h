#pragma once
#include <stdint.h>
#include <stdbool.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum { SP_CMD_NONE = 0, SP_CMD_TOGGLE, SP_CMD_NEXT, SP_CMD_PREV } spotify_cmd_t;

typedef struct {
    bool configured;        // a Client ID is stored
    bool logged_in;         // a refresh token is stored
    bool playing;
    bool have_item;         // something is loaded in the player
    char title[80];         // ASCII-folded (built-in fonts have no accents)
    char artist[80];
    char album[64];
    int progress_ms;        // progress at the time of the last poll
    int duration_ms;
    uint32_t fetched_ms;    // esp_timer ms of the last poll, for interpolating progress
    char status[64];        // short message for the UI ("Nothing playing", "Premium required", ...)
    char error[64];         // last login error, empty if none
    uint32_t art_gen;       // changes when a new album cover is available
    const uint16_t *art;    // RGB565 little-endian pixels, valid until the second next cover is decoded
    int art_w, art_h;
} spotify_snapshot_t;

/** Starts the Spotify task. Needs NVS and Wi-Fi. Without a Client ID it just idles. */
esp_err_t spotify_start(void);
void spotify_get(spotify_snapshot_t *out);
/** While active (the Spotify app is open) the player is polled every ~2 s. */
void spotify_set_active(bool active);
void spotify_command(spotify_cmd_t cmd);

bool spotify_config_get(char client_id[48], int *host_mode);   // returns true if a Client ID is set
esp_err_t spotify_config_set(const char *client_id, int host_mode);  // host_mode 0 = tracker.local, 1 = IP address
/** Host used in links (QR code, redirect URI): "tracker.local" or the board IP. */
void spotify_link_host(char out[40]);

/** Starts a login: builds the Spotify authorize URL for redirect_uri (PKCE). */
esp_err_t spotify_begin_login(const char *redirect_uri, char *url_out, size_t url_len);
/** Called from the /callback page: queues the code exchange. error may be NULL. */
esp_err_t spotify_callback(const char *code, const char *state, const char *error);
void spotify_logout(void);

#ifdef __cplusplus
}
#endif
