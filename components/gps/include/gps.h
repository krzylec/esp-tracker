#pragma once
#include <stdint.h>
#include <stdbool.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define GPS_RECENT_LINES 6
#define GPS_LINE_MAX 96

typedef struct {
    bool module_present;      // module answers (I2C ACK) or an NMEA sentence arrived in the last 10 s
    bool frames_recent;       // a valid NMEA sentence arrived in the last 10 s
    char link[32];            // link description, e.g. "I2C 0x50/0x54 (LC76G)" or "UART RX18 TX17 115200"
    bool sim;                 // simulation mode (no module)
    int fix;                  // 0 none, 2 = 2D, 3 = 3D
    int sats;                 // satellites used for the fix
    float hdop;
    double lat, lon;
    float alt_m;
    float speed_kn;
    float course;
    char utc[12];             // hh:mm:ss
    uint32_t last_frame_age_ms;
    uint32_t baud;
    int rx_pin, tx_pin;
    uint32_t frames_ok, frames_bad;
    uint32_t pos_rejected;    // sentences with a position out of range (or minutes >= 60) that were ignored
    uint32_t i2c_bad_len;     // I2C length replies above the sanity limit that were ignored
    uint32_t i2c_reprobes;    // times the I2C module was looked for again while the link was UART
} gps_status_t;

/** Starts the GPS task: I2C LC76G or UART autodetect, NMEA parser. Works without a module too. */
esp_err_t gps_start(void);
void gps_get_status(gps_status_t *out);
/** Copies the latest NMEA sentences into `out` (newest last); returns the count. */
int gps_get_recent(char out[][GPS_LINE_MAX], int max);
void gps_set_sim(bool on);

/** Current location per settings: GPS (live -> last known) or manual. src: "gps" / "gps-last" / "manual". */
void location_get(double *lat, double *lon, const char **src);

#ifdef __cplusplus
}
#endif
