#pragma once
// Internal interfaces between calfeed.c (task/config), fetch.c (HTTP), ics.c (parser) and ics_time.c (calendar math, zones).
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <time.h>
#include "esp_err.h"

#define CAL_MAX_DOWNLOAD (256 * 1024)  // larger feeds are truncated (the earliest part is kept)
#define CAL_MAX_EVENTS 160             // cached occurrences per source (the earliest ones are kept when a feed has more)
#define CAL_EVENT_TITLE 56
#define CAL_EVENT_LOC 40
#define CAL_EVENT_DESC 64
#define CAL_PAST_DAYS 31               // occurrences are kept from this many days before today (month view of the Calendar app)
#define CAL_HORIZON_DAYS 92            // only occurrences starting within this many days from now are kept
#define CAL_HORIZON_S (CAL_HORIZON_DAYS * 86400)
#define CAL_LEGACY_SPAN_S (48 * 3600)  // calfeed_events() keeps its original 48 h look-ahead
#define CAL_MAX_DURATION_S (366 * 86400)
#define CAL_PAST_GRACE_S 120           // an event that started up to this long ago may still be announced

#define CAL_SEC_PER_DAY 86400

typedef struct {
    int64_t start;                     // unix seconds (UTC); all-day: local midnight of the first day
    int64_t end;                       // unix seconds, == start when the feed gave no end; all-day: local midnight after the last day
    uint32_t id;                       // identifies one occurrence for the "already notified" ring
    uint8_t all_day;
    char title[CAL_EVENT_TITLE];
    char location[CAL_EVENT_LOC];
    char description[CAL_EVENT_DESC];
} cal_event_t;

// ---------- ics_time.c ----------
typedef enum { CAL_DST_NONE, CAL_DST_EU, CAL_DST_US, CAL_DST_AU, CAL_DST_NZ } cal_dst_t;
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
void cal_civil_from_days(int64_t days, int *y, int *m, int *d);
int cal_days_in_month(int year, int month);
int64_t cal_floor_div(int64_t a, int64_t b);
int cal_weekday(int64_t day);                              // 0 = Monday
bool cal_parse_dt(const char *v, cal_dt_t *out);           // YYYYMMDD, YYYYMMDDTHHMMSS[Z]
bool cal_zone_by_name(const char *name, cal_zone_t *out);  // IANA or Windows name from the small table
int64_t cal_wall_to_utc(const cal_zone_t *z, int64_t wall);
int32_t cal_local_offset(const struct tm *local, int64_t now);  // device zone offset in seconds, whole minutes

// ---------- ics.c ----------
typedef struct {
    int64_t now;                       // unix seconds
    int64_t start;                     // window start: local midnight of today minus CAL_PAST_DAYS
    int64_t horizon;                   // now + CAL_HORIZON_S
    int32_t local_off_sec;             // device zone, used for floating times and unknown TZIDs
} ics_window_t;

/** Parses `data` (NUL-terminated ICS text, `len` bytes) and fills `out` with occurrences in the window, sorted by start. `skipped` (may be NULL) gets the number of recurring events left out because of an unsupported RRULE. */
int ics_parse(const char *data, size_t len, const ics_window_t *w, cal_event_t *out, int max, int *skipped);

// ---------- fetch.c ----------
typedef struct {
    char *buf;                         // PSRAM, NUL-terminated; release with cal_download_free()
    size_t len;
    bool truncated;
    int status;                        // HTTP status, 0 = no response
} cal_download_t;

esp_err_t cal_fetch(const char *url, cal_download_t *d);
void cal_download_free(cal_download_t *d);
