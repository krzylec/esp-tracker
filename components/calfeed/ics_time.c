#include <string.h>
#include <strings.h>
#include "calfeed_internal.h"

#define SEC_PER_HOUR 3600
#define SEC_PER_MIN 60
#define DST_SHIFT_MIN 60
#define EU_SWITCH_UTC_SEC SEC_PER_HOUR    // EU zones all switch at 01:00 UTC
#define US_SWITCH_LOCAL_SEC (2 * SEC_PER_HOUR)
#define MIN_YEAR 1970
#define MAX_YEAR 2100
#define DAYS_PER_WEEK 7
#define SUNDAY 6                          // cal_weekday(): Monday = 0
#define DATE_DIGITS 8
#define DATE_TIME_LEN 15                  // YYYYMMDDTHHMMSS
#define MAX_SECOND 60                     // leap second

typedef struct {
    const char *name;
    int16_t std_min;
    uint8_t dst;
} zone_entry_t;

// Zones used by Google Calendar (IANA) and Outlook / Microsoft 365 (Windows names). Anything else falls back to the device zone.
static const zone_entry_t k_zones[] = {
    {"UTC", 0, CAL_DST_NONE}, {"Etc/UTC", 0, CAL_DST_NONE}, {"GMT", 0, CAL_DST_NONE}, {"UTC+00:00", 0, CAL_DST_NONE},
    {"Europe/London", 0, CAL_DST_EU}, {"Europe/Dublin", 0, CAL_DST_EU}, {"Europe/Lisbon", 0, CAL_DST_EU},
    {"Europe/Warsaw", 60, CAL_DST_EU}, {"Europe/Berlin", 60, CAL_DST_EU}, {"Europe/Paris", 60, CAL_DST_EU},
    {"Europe/Madrid", 60, CAL_DST_EU}, {"Europe/Rome", 60, CAL_DST_EU}, {"Europe/Amsterdam", 60, CAL_DST_EU},
    {"Europe/Brussels", 60, CAL_DST_EU}, {"Europe/Vienna", 60, CAL_DST_EU}, {"Europe/Prague", 60, CAL_DST_EU},
    {"Europe/Budapest", 60, CAL_DST_EU}, {"Europe/Zurich", 60, CAL_DST_EU}, {"Europe/Stockholm", 60, CAL_DST_EU},
    {"Europe/Oslo", 60, CAL_DST_EU}, {"Europe/Copenhagen", 60, CAL_DST_EU},
    {"Europe/Athens", 120, CAL_DST_EU}, {"Europe/Helsinki", 120, CAL_DST_EU}, {"Europe/Kiev", 120, CAL_DST_EU},
    {"Europe/Kyiv", 120, CAL_DST_EU}, {"Europe/Bucharest", 120, CAL_DST_EU},
    {"Europe/Moscow", 180, CAL_DST_NONE}, {"Europe/Istanbul", 180, CAL_DST_NONE},
    {"America/New_York", -300, CAL_DST_US}, {"America/Chicago", -360, CAL_DST_US},
    {"America/Denver", -420, CAL_DST_US}, {"America/Los_Angeles", -480, CAL_DST_US},
    {"Asia/Dubai", 240, CAL_DST_NONE}, {"Asia/Kolkata", 330, CAL_DST_NONE}, {"Asia/Shanghai", 480, CAL_DST_NONE},
    {"Asia/Tokyo", 540, CAL_DST_NONE},
    {"GMT Standard Time", 0, CAL_DST_EU}, {"W. Europe Standard Time", 60, CAL_DST_EU},
    {"Central Europe Standard Time", 60, CAL_DST_EU}, {"Central European Standard Time", 60, CAL_DST_EU},
    {"Romance Standard Time", 60, CAL_DST_EU}, {"E. Europe Standard Time", 120, CAL_DST_EU},
    {"GTB Standard Time", 120, CAL_DST_EU}, {"FLE Standard Time", 120, CAL_DST_EU},
    {"Russian Standard Time", 180, CAL_DST_NONE}, {"Eastern Standard Time", -300, CAL_DST_US},
    {"Central Standard Time", -360, CAL_DST_US}, {"Mountain Standard Time", -420, CAL_DST_US},
    {"Pacific Standard Time", -480, CAL_DST_US}, {"Tokyo Standard Time", 540, CAL_DST_NONE},
};

int64_t cal_days_from_civil(int y, int m, int d)
{
    y -= m <= 2;
    const int64_t era = (y >= 0 ? y : y - 399) / 400;
    const int yoe = (int)(y - era * 400);
    const int doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    const int doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + doe - 719468;
}

static int civil_year(int64_t days)
{
    const int64_t z = days + 719468;
    const int64_t era = (z >= 0 ? z : z - 146096) / 146097;
    const int doe = (int)(z - era * 146097);
    const int yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    const int doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    const int mp = (5 * doy + 2) / 153;
    const int m = mp + (mp < 10 ? 3 : -9);
    return (int)(yoe + era * 400) + (m <= 2);
}

int64_t cal_floor_div(int64_t a, int64_t b)
{
    int64_t q = a / b;
    return (a % b < 0) ? q - 1 : q;
}

int cal_weekday(int64_t day)
{
    return (int)(((day % DAYS_PER_WEEK) + DAYS_PER_WEEK + 3) % DAYS_PER_WEEK);  // 1970-01-01 was a Thursday
}

static int64_t last_sunday_31(int year, int month)   // March and October have 31 days
{
    const int64_t last = cal_days_from_civil(year, month, 31);
    return last - (cal_weekday(last) + 1) % DAYS_PER_WEEK;
}

static int64_t nth_sunday(int year, int month, int n)
{
    const int64_t first = cal_days_from_civil(year, month, 1);
    return first + (SUNDAY - cal_weekday(first) + DAYS_PER_WEEK) % DAYS_PER_WEEK + (int64_t)(n - 1) * DAYS_PER_WEEK;
}

static bool dst_active(const cal_zone_t *z, int64_t utc)
{
    if (z->dst == CAL_DST_NONE) return false;
    const int year = civil_year(cal_floor_div(utc, CAL_SEC_PER_DAY));
    int64_t start, end;
    if (z->dst == CAL_DST_EU) {
        start = last_sunday_31(year, 3) * CAL_SEC_PER_DAY + EU_SWITCH_UTC_SEC;
        end = last_sunday_31(year, 10) * CAL_SEC_PER_DAY + EU_SWITCH_UTC_SEC;
    } else {
        start = nth_sunday(year, 3, 2) * CAL_SEC_PER_DAY + US_SWITCH_LOCAL_SEC - z->std_min * SEC_PER_MIN;
        end = nth_sunday(year, 11, 1) * CAL_SEC_PER_DAY + US_SWITCH_LOCAL_SEC - (z->std_min + DST_SHIFT_MIN) * SEC_PER_MIN;
    }
    return utc >= start && utc < end;
}

int64_t cal_wall_to_utc(const cal_zone_t *z, int64_t wall)
{
    const int64_t guess = wall - z->std_min * SEC_PER_MIN;
    const int off_min = z->std_min + (dst_active(z, guess) ? DST_SHIFT_MIN : 0);
    return wall - off_min * SEC_PER_MIN;
}

bool cal_zone_by_name(const char *name, cal_zone_t *out)
{
    for (size_t i = 0; i < sizeof(k_zones) / sizeof(k_zones[0]); i++) {
        if (strcasecmp(name, k_zones[i].name) == 0) {
            out->std_min = k_zones[i].std_min;
            out->dst = k_zones[i].dst;
            return true;
        }
    }
    return false;
}

int32_t cal_local_offset(const struct tm *local, int64_t now)
{
    const int64_t wall = cal_days_from_civil(local->tm_year + 1900, local->tm_mon + 1, local->tm_mday) * CAL_SEC_PER_DAY +
                         local->tm_hour * SEC_PER_HOUR + local->tm_min * SEC_PER_MIN + local->tm_sec;
    const int64_t diff = wall - now;
    return (int32_t)(cal_floor_div(diff + SEC_PER_MIN / 2, SEC_PER_MIN) * SEC_PER_MIN);  // the two clocks differ by sub-minute jitter
}

static int read_digits(const char *p, int n)
{
    int v = 0;
    for (int i = 0; i < n; i++) {
        if (p[i] < '0' || p[i] > '9') return -1;
        v = v * 10 + (p[i] - '0');
    }
    return v;
}

bool cal_parse_dt(const char *v, cal_dt_t *out)
{
    const size_t n = strlen(v);
    if (n != DATE_DIGITS && n != DATE_TIME_LEN && n != DATE_TIME_LEN + 1) return false;
    const int y = read_digits(v, 4), mo = read_digits(v + 4, 2), d = read_digits(v + 6, 2);
    if (y < MIN_YEAR || y > MAX_YEAR || mo < 1 || mo > 12 || d < 1 || d > 31) return false;
    int h = 0, mi = 0, s = 0;
    out->utc = false;
    out->date_only = (n == DATE_DIGITS);
    if (!out->date_only) {
        if (v[DATE_DIGITS] != 'T') return false;
        h = read_digits(v + 9, 2);
        mi = read_digits(v + 11, 2);
        s = read_digits(v + 13, 2);
        if (h < 0 || h > 23 || mi < 0 || mi > 59 || s < 0 || s > MAX_SECOND) return false;
        if (n == DATE_TIME_LEN + 1) {
            if (v[DATE_TIME_LEN] != 'Z') return false;
            out->utc = true;
        }
    }
    out->wall = cal_days_from_civil(y, mo, d) * CAL_SEC_PER_DAY + h * SEC_PER_HOUR + mi * SEC_PER_MIN + s;
    return true;
}
