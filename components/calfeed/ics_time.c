#include <stdio.h>
#include <string.h>
#include <strings.h>
#include "calfeed.h"
#include "calfeed_internal.h"

#define SEC_PER_HOUR 3600
#define SEC_PER_MIN 60
#define DST_SHIFT_SEC SEC_PER_HOUR
#define EU_SWITCH_UTC_SEC SEC_PER_HOUR    // EU zones all switch at 01:00 UTC
#define DEFAULT_SWITCH_SEC (2 * SEC_PER_HOUR)   // POSIX default transition time
#define MIN_YEAR 1970
#define MAX_YEAR 2100
#define DAYS_PER_WEEK 7
#define DATE_DIGITS 8
#define DATE_TIME_LEN 15                  // YYYYMMDDTHHMMSS
#define MAX_SECOND 60                     // leap second
#define POSIX_NAME_MIN 3                  // an unquoted zone abbreviation has at least three letters
#define POSIX_MAX_OFFSET_H 24

typedef struct {
    const char *name;
    int16_t std_min;
    uint8_t dst;
} zone_entry_t;

typedef struct {
    uint8_t month, week, wday;         // week 5 = last, wday 0 = Sunday
    bool utc;                          // time of day is UTC (EU), else the wall clock in force before the switch
    int32_t sec;
} cal_trans_t;

typedef struct {
    int32_t std_s, dst_s;              // offsets from UTC in seconds (east positive)
    bool has_dst;
    cal_trans_t start, end;            // DST starts and ends (the year may start in DST in the southern hemisphere)
} cal_rule_t;

// Zones used by Google Calendar (IANA) and Outlook / Microsoft 365 (Windows names). Anything else falls back to the device zone
// (and is logged once, see ics.c). Zones without DST are listed with CAL_DST_NONE; the rules of the others are in k_dst_rules.
static const zone_entry_t k_zones[] = {
    {"UTC", 0, CAL_DST_NONE}, {"Etc/UTC", 0, CAL_DST_NONE}, {"GMT", 0, CAL_DST_NONE}, {"UTC+00:00", 0, CAL_DST_NONE},
    {"Europe/London", 0, CAL_DST_EU}, {"Europe/Dublin", 0, CAL_DST_EU}, {"Europe/Lisbon", 0, CAL_DST_EU},
    {"Atlantic/Reykjavik", 0, CAL_DST_NONE},
    {"Europe/Warsaw", 60, CAL_DST_EU}, {"Europe/Berlin", 60, CAL_DST_EU}, {"Europe/Paris", 60, CAL_DST_EU},
    {"Europe/Madrid", 60, CAL_DST_EU}, {"Europe/Rome", 60, CAL_DST_EU}, {"Europe/Amsterdam", 60, CAL_DST_EU},
    {"Europe/Brussels", 60, CAL_DST_EU}, {"Europe/Vienna", 60, CAL_DST_EU}, {"Europe/Prague", 60, CAL_DST_EU},
    {"Europe/Budapest", 60, CAL_DST_EU}, {"Europe/Zurich", 60, CAL_DST_EU}, {"Europe/Stockholm", 60, CAL_DST_EU},
    {"Europe/Oslo", 60, CAL_DST_EU}, {"Europe/Copenhagen", 60, CAL_DST_EU}, {"Europe/Belgrade", 60, CAL_DST_EU},
    {"Europe/Zagreb", 60, CAL_DST_EU}, {"Europe/Ljubljana", 60, CAL_DST_EU}, {"Europe/Bratislava", 60, CAL_DST_EU},
    {"Europe/Sarajevo", 60, CAL_DST_EU}, {"Europe/Skopje", 60, CAL_DST_EU}, {"Europe/Tirane", 60, CAL_DST_EU},
    {"Europe/Luxembourg", 60, CAL_DST_EU}, {"Europe/Malta", 60, CAL_DST_EU}, {"Europe/Monaco", 60, CAL_DST_EU},
    {"Europe/Athens", 120, CAL_DST_EU}, {"Europe/Helsinki", 120, CAL_DST_EU}, {"Europe/Kiev", 120, CAL_DST_EU},
    {"Europe/Kyiv", 120, CAL_DST_EU}, {"Europe/Bucharest", 120, CAL_DST_EU}, {"Europe/Sofia", 120, CAL_DST_EU},
    {"Europe/Vilnius", 120, CAL_DST_EU}, {"Europe/Riga", 120, CAL_DST_EU}, {"Europe/Tallinn", 120, CAL_DST_EU},
    {"Europe/Moscow", 180, CAL_DST_NONE}, {"Europe/Istanbul", 180, CAL_DST_NONE}, {"Europe/Minsk", 180, CAL_DST_NONE},
    {"America/New_York", -300, CAL_DST_US}, {"America/Toronto", -300, CAL_DST_US}, {"America/Chicago", -360, CAL_DST_US},
    {"America/Denver", -420, CAL_DST_US}, {"America/Phoenix", -420, CAL_DST_NONE},
    {"America/Los_Angeles", -480, CAL_DST_US}, {"America/Vancouver", -480, CAL_DST_US},
    {"America/Anchorage", -540, CAL_DST_US}, {"Pacific/Honolulu", -600, CAL_DST_NONE},
    {"America/Sao_Paulo", -180, CAL_DST_NONE}, {"America/Argentina/Buenos_Aires", -180, CAL_DST_NONE},
    {"Africa/Johannesburg", 120, CAL_DST_NONE}, {"Africa/Lagos", 60, CAL_DST_NONE}, {"Africa/Nairobi", 180, CAL_DST_NONE},
    {"Asia/Dubai", 240, CAL_DST_NONE}, {"Asia/Karachi", 300, CAL_DST_NONE}, {"Asia/Kolkata", 330, CAL_DST_NONE},
    {"Asia/Dhaka", 360, CAL_DST_NONE}, {"Asia/Bangkok", 420, CAL_DST_NONE}, {"Asia/Jakarta", 420, CAL_DST_NONE},
    {"Asia/Shanghai", 480, CAL_DST_NONE}, {"Asia/Hong_Kong", 480, CAL_DST_NONE}, {"Asia/Singapore", 480, CAL_DST_NONE},
    {"Asia/Manila", 480, CAL_DST_NONE}, {"Australia/Perth", 480, CAL_DST_NONE},
    {"Asia/Tokyo", 540, CAL_DST_NONE}, {"Asia/Seoul", 540, CAL_DST_NONE},
    {"Australia/Brisbane", 600, CAL_DST_NONE}, {"Australia/Sydney", 600, CAL_DST_AU}, {"Australia/Melbourne", 600, CAL_DST_AU},
    {"Australia/Canberra", 600, CAL_DST_AU}, {"Australia/Hobart", 600, CAL_DST_AU}, {"Australia/Adelaide", 570, CAL_DST_AU},
    {"Pacific/Auckland", 720, CAL_DST_NZ},
    {"GMT Standard Time", 0, CAL_DST_EU}, {"W. Europe Standard Time", 60, CAL_DST_EU},
    {"Central Europe Standard Time", 60, CAL_DST_EU}, {"Central European Standard Time", 60, CAL_DST_EU},
    {"Romance Standard Time", 60, CAL_DST_EU}, {"E. Europe Standard Time", 120, CAL_DST_EU},
    {"GTB Standard Time", 120, CAL_DST_EU}, {"FLE Standard Time", 120, CAL_DST_EU},
    {"Russian Standard Time", 180, CAL_DST_NONE}, {"Turkey Standard Time", 180, CAL_DST_NONE},
    {"Eastern Standard Time", -300, CAL_DST_US},
    {"Central Standard Time", -360, CAL_DST_US}, {"Mountain Standard Time", -420, CAL_DST_US},
    {"US Mountain Standard Time", -420, CAL_DST_NONE}, {"Pacific Standard Time", -480, CAL_DST_US},
    {"Alaskan Standard Time", -540, CAL_DST_US}, {"Hawaiian Standard Time", -600, CAL_DST_NONE},
    {"E. South America Standard Time", -180, CAL_DST_NONE}, {"South Africa Standard Time", 120, CAL_DST_NONE},
    {"Arabian Standard Time", 240, CAL_DST_NONE}, {"India Standard Time", 330, CAL_DST_NONE},
    {"SE Asia Standard Time", 420, CAL_DST_NONE}, {"China Standard Time", 480, CAL_DST_NONE},
    {"Singapore Standard Time", 480, CAL_DST_NONE}, {"W. Australia Standard Time", 480, CAL_DST_NONE},
    {"Tokyo Standard Time", 540, CAL_DST_NONE}, {"Korea Standard Time", 540, CAL_DST_NONE},
    {"E. Australia Standard Time", 600, CAL_DST_NONE}, {"AUS Eastern Standard Time", 600, CAL_DST_AU},
    {"Tasmania Standard Time", 600, CAL_DST_AU}, {"Cen. Australia Standard Time", 570, CAL_DST_AU},
    {"New Zealand Standard Time", 720, CAL_DST_NZ},
};

// DST transitions per rule family (month, week 5 = last, weekday 0 = Sunday, time of day, UTC or local clock).
// A start time is read on the standard clock, an end time on the DST clock (POSIX convention).
static const cal_rule_t k_dst_rules[] = {
    [CAL_DST_EU] = {.has_dst = true, .start = {3, 5, 0, true, EU_SWITCH_UTC_SEC}, .end = {10, 5, 0, true, EU_SWITCH_UTC_SEC}},
    [CAL_DST_US] = {.has_dst = true, .start = {3, 2, 0, false, 2 * SEC_PER_HOUR}, .end = {11, 1, 0, false, 2 * SEC_PER_HOUR}},
    [CAL_DST_AU] = {.has_dst = true, .start = {10, 1, 0, false, 2 * SEC_PER_HOUR}, .end = {4, 1, 0, false, 3 * SEC_PER_HOUR}},
    [CAL_DST_NZ] = {.has_dst = true, .start = {9, 5, 0, false, 2 * SEC_PER_HOUR}, .end = {4, 1, 0, false, 3 * SEC_PER_HOUR}},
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

void cal_civil_from_days(int64_t days, int *y, int *m, int *d)
{
    const int64_t z = days + 719468;
    const int64_t era = (z >= 0 ? z : z - 146096) / 146097;
    const int doe = (int)(z - era * 146097);
    const int yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    const int doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    const int mp = (5 * doy + 2) / 153;
    *d = doy - (153 * mp + 2) / 5 + 1;
    *m = mp + (mp < 10 ? 3 : -9);
    *y = (int)(yoe + era * 400) + (*m <= 2);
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

int cal_days_in_month(int year, int month)
{
    const int64_t first = cal_days_from_civil(year, month, 1);
    return (int)((month == 12 ? cal_days_from_civil(year + 1, 1, 1) : cal_days_from_civil(year, month + 1, 1)) - first);
}

// Day number of the `week`-th (5 = last) weekday `wday` (0 = Sunday) of a month.
static int64_t trans_day(int year, const cal_trans_t *t)
{
    const int64_t first = cal_days_from_civil(year, t->month, 1);
    int64_t d = first + ((t->wday + 6) % DAYS_PER_WEEK - cal_weekday(first) + DAYS_PER_WEEK) % DAYS_PER_WEEK +
                (int64_t)(t->week - 1) * DAYS_PER_WEEK;
    if (d >= first + cal_days_in_month(year, t->month)) d -= DAYS_PER_WEEK;
    return d;
}

static bool dst_active(const cal_rule_t *r, int64_t utc)
{
    if (!r->has_dst) return false;
    int year, m, d;
    cal_civil_from_days(cal_floor_div(utc + r->std_s, CAL_SEC_PER_DAY), &year, &m, &d);
    const int64_t start = trans_day(year, &r->start) * CAL_SEC_PER_DAY + r->start.sec - (r->start.utc ? 0 : r->std_s);
    const int64_t end = trans_day(year, &r->end) * CAL_SEC_PER_DAY + r->end.sec - (r->end.utc ? 0 : r->dst_s);
    return start < end ? (utc >= start && utc < end) : (utc >= start || utc < end);
}

static void zone_rule(const cal_zone_t *z, cal_rule_t *r)
{
    *r = k_dst_rules[z->dst];
    r->std_s = z->std_min * SEC_PER_MIN;
    r->dst_s = r->std_s + DST_SHIFT_SEC;
}

int64_t cal_wall_to_utc(const cal_zone_t *z, int64_t wall)
{
    cal_rule_t r;
    zone_rule(z, &r);
    const int64_t guess = wall - r.std_s;
    return wall - (dst_active(&r, guess) ? r.dst_s : r.std_s);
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

// ---------- POSIX TZ strings ("CET-1CEST,M3.5.0,M10.5.0/3", as in the settings zone table) ----------
// Skips a zone abbreviation: letters (at least three) or <...>.
static const char *posix_name(const char *p)
{
    if (*p == '<') {
        while (*p && *p != '>') p++;
        return *p == '>' ? p + 1 : NULL;
    }
    const char *s = p;
    while ((*p >= 'A' && *p <= 'Z') || (*p >= 'a' && *p <= 'z')) p++;
    return p - s >= POSIX_NAME_MIN ? p : NULL;
}

// [+-]hh[:mm[:ss]] in seconds.
static const char *posix_time(const char *p, int32_t *out)
{
    int sign = 1;
    if (*p == '+' || *p == '-') sign = (*p++ == '-') ? -1 : 1;
    int v[3] = {0, 0, 0};
    for (int i = 0; i < 3; i++) {
        if (*p < '0' || *p > '9') { if (i == 0) return NULL; break; }
        while (*p >= '0' && *p <= '9') { v[i] = v[i] * 10 + (*p++ - '0'); if (v[i] > 999) return NULL; }
        if (*p != ':') break;
        p++;
    }
    if (v[0] > POSIX_MAX_OFFSET_H * 7 || v[1] > 59 || v[2] > 59) return NULL;   // transition times may exceed 24 h by the standard
    *out = sign * (v[0] * SEC_PER_HOUR + v[1] * SEC_PER_MIN + v[2]);
    return p;
}

// ,Mm.w.d[/time]
static const char *posix_trans(const char *p, cal_trans_t *t)
{
    int m, w, d, n = 0;
    if (sscanf(p, ",M%d.%d.%d%n", &m, &w, &d, &n) != 3 || m < 1 || m > 12 || w < 1 || w > 5 || d < 0 || d > 6) return NULL;
    p += n;
    t->month = (uint8_t)m;
    t->week = (uint8_t)w;
    t->wday = (uint8_t)d;
    t->utc = false;
    t->sec = DEFAULT_SWITCH_SEC;
    if (*p == '/') return posix_time(p + 1, &t->sec);
    return p;
}

static bool posix_parse(const char *tz, cal_rule_t *r)
{
    memset(r, 0, sizeof(*r));
    const char *p = posix_name(tz);
    int32_t west;
    if (!p || !(p = posix_time(p, &west))) return false;
    r->std_s = -west;
    r->dst_s = r->std_s + DST_SHIFT_SEC;
    if (!*p) return true;
    if (!(p = posix_name(p))) return false;
    r->has_dst = true;
    if (*p != ',' && *p) {
        if (!(p = posix_time(p, &west))) return false;
        r->dst_s = -west;
    }
    if (*p == ',') {
        if (!(p = posix_trans(p, &r->start)) || *p != ',' || !(p = posix_trans(p, &r->end))) return false;
    } else {   // no rule given: POSIX leaves it to the system, the US rule is the traditional default
        r->start = k_dst_rules[CAL_DST_US].start;
        r->end = k_dst_rules[CAL_DST_US].end;
    }
    return true;
}

bool calfeed_tz_offset(const char *posix_tz, int64_t utc, int32_t *off_sec)
{
    cal_rule_t r;
    if (!posix_tz || !off_sec || !posix_parse(posix_tz, &r)) return false;
    *off_sec = dst_active(&r, utc) ? r.dst_s : r.std_s;
    return true;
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
