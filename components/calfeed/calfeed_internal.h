#pragma once
// Internal interfaces between calfeed.c (task/config), fetch.c (HTTP), ics.c (parser) and ics_time.c (calendar math, zones).
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <time.h>
#include "esp_err.h"

#define CAL_MAX_DOWNLOAD (256 * 1024)  // larger feeds are truncated (the earliest part is kept)
#define CAL_MAX_EVENTS 64              // cached occurrences per source
#define CAL_EVENT_TITLE 56
#define CAL_HORIZON_S (48 * 3600)      // only occurrences starting within this time are kept
#define CAL_PAST_GRACE_S 120           // an event that started up to this long ago may still be announced

#define CAL_SEC_PER_DAY 86400

typedef struct {
    int64_t start;                     // unix seconds (UTC)
    uint32_t id;                       // identifies one occurrence for the "already notified" ring
    char title[CAL_EVENT_TITLE];
} cal_event_t;

// ---------- ics_time.c ----------
typedef enum { CAL_DST_NONE, CAL_DST_EU, CAL_DST_US } cal_dst_t;
typedef struct {
    int16_t std_min;                   // standard time offset from UTC in minutes
    uint8_t dst;                       // cal_dst_t
} cal_zone_t;

typedef struct {
    int64_t wall;                      // wall-clock date/time as if it were UTC
    bool utc;                          // the value carried a trailing Z
    bool date_only;                    // VALUE=DATE (all-day)
} cal_dt_t;

int64_t cal_days_from_civil(int y, int m, int d);
int64_t cal_floor_div(int64_t a, int64_t b);
int cal_weekday(int64_t day);                              // 0 = Monday
bool cal_parse_dt(const char *v, cal_dt_t *out);           // YYYYMMDD, YYYYMMDDTHHMMSS[Z]
bool cal_zone_by_name(const char *name, cal_zone_t *out);  // IANA or Windows name from the small table
int64_t cal_wall_to_utc(const cal_zone_t *z, int64_t wall);
int32_t cal_local_offset(const struct tm *local, int64_t now);  // device zone offset in seconds, whole minutes

// ---------- ics.c ----------
typedef struct {
    int64_t now;                       // unix seconds
    int64_t start;                     // window start: local midnight of today
    int64_t horizon;                   // now + CAL_HORIZON_S
    int32_t local_off_sec;             // device zone, used for floating times and unknown TZIDs
} ics_window_t;

/** Parses `data` (NUL-terminated ICS text, `len` bytes) and fills `out` with occurrences in the window, sorted by start. */
int ics_parse(const char *data, size_t len, const ics_window_t *w, cal_event_t *out, int max);

// ---------- fetch.c ----------
typedef struct {
    char *buf;                         // PSRAM, NUL-terminated; release with cal_download_free()
    size_t len;
    bool truncated;
    int status;                        // HTTP status, 0 = no response
} cal_download_t;

esp_err_t cal_fetch(const char *url, cal_download_t *d);
void cal_download_free(cal_download_t *d);
