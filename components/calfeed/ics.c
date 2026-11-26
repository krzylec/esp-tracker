// Minimal iCalendar reader: VEVENT with DTSTART, DTEND / DURATION, SUMMARY, LOCATION, DESCRIPTION, STATUS, UID, EXDATE, RECURRENCE-ID
// and RRULE (DAILY, WEEKLY, MONTHLY, YEARLY with INTERVAL, COUNT, UNTIL, BYDAY, BYMONTHDAY, BYMONTH); all-day events (VALUE=DATE) are kept
// with their day span. Rules outside that (BYSETPOS, BYWEEKNO, negative BYMONTHDAY, ...) are counted and skipped, not guessed.
// Pass 1 collects RECURRENCE-ID overrides (they cancel the original occurrence), pass 2 emits the occurrences in the window.
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include "calfeed_internal.h"
#include "esp_log.h"

static const char *TAG = "ics";

#define LINE_MAX_BYTES 512        // longer logical lines are cut: a long DESCRIPTION keeps its head, which is all we show
#define MAX_DURATION_UNITS 1000   // per number in a DURATION value
#define TZID_MAX 64
#define MAX_WARNED_TZIDS 4
#define RRULE_MAX 160
#define BYDAY_MAX 32
#define MAX_EXDATES 16
#define MAX_EXCLUSIONS 16
#define MAX_INTERVAL 52
#define MAX_COUNT 10000
#define MAX_ORDINAL 5             // BYDAY ordinal: 1MO .. 5MO, -1MO .. -5MO
#define MAX_ITER_DAYS 20000       // bounds the scan from an old DTSTART
#define DAYS_PER_WEEK 7
#define MONTHS_PER_YEAR 12
#define FNV_OFFSET 2166136261u
#define FNV_PRIME 16777619u
#define ID_MIX 2654435761u
#define NO_TITLE "(no title)"

typedef enum { FREQ_NONE, FREQ_DAILY, FREQ_WEEKLY, FREQ_MONTHLY, FREQ_YEARLY } freq_t;

typedef struct {
    int64_t start, start_wall;
    int64_t end, dur_s;       // DTEND / DURATION as given; dur_s is the final length once the event is complete
    cal_zone_t zone;
    bool has_start, has_end, has_dur, all_day, cancelled, unsupported;
    char title[CAL_EVENT_TITLE];
    char location[CAL_EVENT_LOC];
    char description[CAL_EVENT_DESC];
    uint32_t uid;
    bool has_rid;
    int64_t rid;
    freq_t freq;
    int interval, count;      // count 0 = unlimited
    uint8_t byday;            // bit 0 = Monday
    int8_t nth;               // MONTHLY / YEARLY BYDAY ordinal: 1..5 from the start of the month, -1..-5 from its end, 0 = every one
    uint32_t bymonthday;      // bit n = day of month n (1..31)
    uint16_t bymonth;         // bit n = month n (1..12)
    int start_y, start_m;     // civil date of DTSTART (MONTHLY / YEARLY interval base)
    int64_t until;            // 0 = none
    int64_t exdate[MAX_EXDATES];
    int nex;
} vevent_t;

typedef struct {
    const ics_window_t *w;
    cal_event_t *out;
    int max, n;
    int pass;
    int unsupported;
    struct { uint32_t uid; int64_t rid; } excl[MAX_EXCLUSIONS];
    int nexcl;
} ics_ctx_t;

typedef struct { char *name; const char *params; char *value; } prop_t;
typedef void (*prop_fn)(ics_ctx_t *c, vevent_t *v, const prop_t *p);

static uint32_t fnv1a(const char *s)
{
    uint32_t h = FNV_OFFSET;
    for (; *s; s++) h = (h ^ (uint8_t)*s) * FNV_PRIME;
    return h;
}

// ---------- lines and properties ----------
// Reads one unfolded logical line (RFC 5545 folding: a following line that starts with space or tab continues it).
static bool next_line(const char **p, const char *end, char *line, size_t cap)
{
    if (*p >= end) return false;
    size_t n = 0;
    const char *s = *p;
    while (s < end) {
        const char *e = s;
        while (e < end && *e != '\n') e++;
        const char *content_end = (e > s && e[-1] == '\r') ? e - 1 : e;
        for (const char *ch = s; ch < content_end && n + 1 < cap; ch++) line[n++] = *ch;
        s = (e < end) ? e + 1 : e;
        if (s < end && (*s == ' ' || *s == '\t')) { s++; continue; }
        break;
    }
    line[n] = 0;
    *p = s;
    return true;
}

static bool split_prop(char *line, prop_t *p)
{
    char *c = line;
    while (*c && *c != ';' && *c != ':') c++;
    if (!*c) return false;
    p->name = line;
    p->params = "";
    if (*c == ';') {
        *c++ = 0;
        p->params = c;
        bool quoted = false;
        while (*c && (quoted || *c != ':')) {
            if (*c == '"') quoted = !quoted;
            c++;
        }
        if (!*c) return false;
    }
    *c = 0;
    p->value = c + 1;
    return true;
}

static bool param_get(const char *params, const char *key, char *out, size_t cap)
{
    const size_t kl = strlen(key);
    const char *s = params;
    while (*s) {
        const bool match = strncasecmp(s, key, kl) == 0 && s[kl] == '=';
        const char *e = s;
        bool quoted = false;
        while (*e && (quoted || *e != ';')) {
            if (*e == '"') quoted = !quoted;
            e++;
        }
        if (match) {
            size_t n = 0;
            for (const char *ch = s + kl + 1; ch < e; ch++)
                if (*ch != '"' && n + 1 < cap) out[n++] = *ch;
            out[n] = 0;
            return true;
        }
        s = *e ? e + 1 : e;
    }
    return false;
}

// ---------- values ----------
typedef struct { int64_t utc, wall; cal_zone_t zone; bool date_only; } when_t;

// A calendar date (the wall value as if UTC) to the local midnight of that date in the device zone. All-day events follow
// the device zone with its DST rules, so the day is right in summer and in winter. DTSTART, DTEND, EXDATE and RECURRENCE-ID
// of an all-day event and the occurrences of expand() all use this basis, so they compare equal.
static int64_t local_midnight_of(int64_t wall)
{
    const time_t d = (time_t)wall;
    struct tm t;
    if (!gmtime_r(&d, &t)) return wall;
    t.tm_hour = t.tm_min = t.tm_sec = 0;
    t.tm_isdst = -1;
    const time_t r = mktime(&t);
    return r == (time_t)-1 ? wall : (int64_t)r;
}

// The feed is re-read every few minutes: each unknown name is logged once (a few are remembered, the rest stay silent).
static void warn_unknown_tzid(const char *tzid)
{
    static char seen[MAX_WARNED_TZIDS][TZID_MAX];
    static int n;
    for (int i = 0; i < n; i++)
        if (strcmp(seen[i], tzid) == 0) return;
    if (n == MAX_WARNED_TZIDS) return;
    strlcpy(seen[n++], tzid, TZID_MAX);
    ESP_LOGW(TAG, "unknown TZID \"%s\": its times are read in the device zone", tzid);
}

// `fallback` is the zone for a value without Z and without a known TZID.
static bool resolve_dt(const char *value, const char *params, const cal_zone_t *fallback, when_t *w)
{
    cal_dt_t dt;
    if (!cal_parse_dt(value, &dt)) return false;
    w->wall = dt.wall;
    w->date_only = dt.date_only;
    char tzid[TZID_MAX];
    if (dt.utc) {
        w->zone = (cal_zone_t){0, CAL_DST_NONE};
    } else if (!param_get(params, "TZID", tzid, sizeof(tzid))) {
        w->zone = *fallback;
    } else if (!cal_zone_by_name(tzid, &w->zone)) {
        warn_unknown_tzid(tzid);
        w->zone = *fallback;
    }
    w->utc = dt.date_only ? local_midnight_of(dt.wall) : cal_wall_to_utc(&w->zone, dt.wall);
    return true;
}

static void unescape_text(const char *s, char *out, size_t cap)
{
    size_t n = 0;
    for (; *s && n + 1 < cap; s++) {
        char ch = *s;
        if (ch == '\\' && s[1]) {
            s++;
            ch = (*s == 'n' || *s == 'N') ? ' ' : *s;   // the texts are shown on one line
        }
        out[n++] = ((uint8_t)ch < ' ') ? ' ' : ch;
    }
    if (*s) {  // cut: do not leave half of a UTF-8 sequence
        while (n > 0 && ((uint8_t)out[n - 1] & 0xC0) == 0x80) n--;
        if (n > 0 && ((uint8_t)out[n - 1] & 0x80)) n--;
    }
    out[n] = 0;
}

// ISO 8601 duration (P1DT2H30M, PT45M, P2W) in seconds. Negative or malformed values are rejected.
static bool parse_duration(const char *s, int64_t *out)
{
    static const struct { char c; int64_t sec; bool time_part; } k_units[] = {
        {'W', 7 * CAL_SEC_PER_DAY, false}, {'D', CAL_SEC_PER_DAY, false}, {'H', 3600, true}, {'M', 60, true}, {'S', 1, true},
    };
    if (*s == '+') s++;
    if (*s++ != 'P') return false;
    int64_t total = 0;
    bool in_time = false, any = false;
    while (*s) {
        if (*s == 'T') { in_time = true; s++; continue; }
        char *end;
        const long n = strtol(s, &end, 10);
        if (end == s || n < 0 || n > MAX_DURATION_UNITS) return false;
        size_t i = 0;
        while (i < sizeof(k_units) / sizeof(k_units[0]) && (k_units[i].c != *end || k_units[i].time_part != in_time)) i++;
        if (i == sizeof(k_units) / sizeof(k_units[0])) return false;
        total += n * k_units[i].sec;
        any = true;
        s = end + 1;
    }
    *out = total;
    return any;
}

// ---------- RRULE ----------
static bool rr_freq(vevent_t *v, const char *val)
{
    static const struct { const char *name; freq_t freq; } k_freqs[] = {
        {"DAILY", FREQ_DAILY}, {"WEEKLY", FREQ_WEEKLY}, {"MONTHLY", FREQ_MONTHLY}, {"YEARLY", FREQ_YEARLY},
    };
    for (size_t i = 0; i < sizeof(k_freqs) / sizeof(k_freqs[0]); i++) {
        if (strcasecmp(val, k_freqs[i].name) == 0) { v->freq = k_freqs[i].freq; return true; }
    }
    return false;
}

static bool rr_number(const char *val, int max, int *out)
{
    char *end;
    const long n = strtol(val, &end, 10);
    if (*end || n < 1 || n > max) return false;
    *out = (int)n;
    return true;
}

static bool rr_interval(vevent_t *v, const char *val) { return rr_number(val, MAX_INTERVAL, &v->interval); }
static bool rr_count(vevent_t *v, const char *val) { return rr_number(val, MAX_COUNT, &v->count); }
static bool rr_ignore(vevent_t *v, const char *val) { (void)v; (void)val; return true; }

static bool rr_byday(vevent_t *v, const char *val)
{
    static const char *const k_days[DAYS_PER_WEEK] = {"MO", "TU", "WE", "TH", "FR", "SA", "SU"};
    char tmp[BYDAY_MAX], *save;
    if (strlcpy(tmp, val, sizeof(tmp)) >= sizeof(tmp)) return false;
    v->byday = 0;
    v->nth = 0;
    int tokens = 0;
    for (char *tok = strtok_r(tmp, ",", &save); tok; tok = strtok_r(NULL, ",", &save), tokens++) {
        int nth = 0;
        if (*tok == '+' || *tok == '-' || (*tok >= '0' && *tok <= '9')) {   // "2TU", "-1FR": only for MONTHLY / YEARLY (checked later)
            char *end;
            const long n = strtol(tok, &end, 10);
            if (n == 0 || n < -MAX_ORDINAL || n > MAX_ORDINAL) return false;
            nth = (int)n;
            tok = end;
        }
        int i = 0;
        while (i < DAYS_PER_WEEK && strcasecmp(tok, k_days[i]) != 0) i++;
        if (i == DAYS_PER_WEEK) return false;
        if (tokens > 0 && (nth || v->nth)) return false;   // an ordinal weekday must stand alone
        v->nth = (int8_t)nth;
        v->byday |= (uint8_t)(1u << i);
    }
    return v->byday != 0;
}

// Comma list of numbers 1..max as a bit mask (bit n = n).
static bool rr_mask(const char *val, int max, uint32_t *mask)
{
    char tmp[BYDAY_MAX], *save;
    if (strlcpy(tmp, val, sizeof(tmp)) >= sizeof(tmp)) return false;
    *mask = 0;
    for (char *tok = strtok_r(tmp, ",", &save); tok; tok = strtok_r(NULL, ",", &save)) {   // negative days (-1 = last) are not supported
        int n;
        if (!rr_number(tok, max, &n)) return false;
        *mask |= 1u << n;
    }
    return *mask != 0;
}

static bool rr_bymonthday(vevent_t *v, const char *val) { return rr_mask(val, 31, &v->bymonthday); }

static bool rr_bymonth(vevent_t *v, const char *val)
{
    uint32_t m;
    if (!rr_mask(val, 12, &m)) return false;
    v->bymonth = (uint16_t)m;
    return true;
}

static bool rr_until(vevent_t *v, const char *val)
{
    cal_dt_t dt;
    if (!cal_parse_dt(val, &dt)) return false;
    v->until = dt.utc ? dt.wall : cal_wall_to_utc(&v->zone, dt.wall);
    if (dt.date_only) v->until += CAL_SEC_PER_DAY - 1;   // the whole last day
    return true;
}

static const struct { const char *key; bool (*fn)(vevent_t *, const char *); } k_rrule_keys[] = {
    {"FREQ", rr_freq}, {"INTERVAL", rr_interval}, {"COUNT", rr_count}, {"UNTIL", rr_until}, {"BYDAY", rr_byday}, {"WKST", rr_ignore},
    {"BYMONTHDAY", rr_bymonthday}, {"BYMONTH", rr_bymonth},
};

// ---------- property handlers ----------
static void on_dtstart(ics_ctx_t *c, vevent_t *v, const prop_t *p)
{
    const cal_zone_t dev = {(int16_t)(c->w->local_off_sec / 60), CAL_DST_NONE};
    when_t w;
    if (!resolve_dt(p->value, p->params, &dev, &w)) return;
    v->start = w.utc;
    v->start_wall = w.wall;
    v->zone = w.zone;
    v->all_day = w.date_only;
    v->has_start = true;
}

static void on_dtend(ics_ctx_t *c, vevent_t *v, const prop_t *p)
{
    const cal_zone_t dev = {(int16_t)(c->w->local_off_sec / 60), CAL_DST_NONE};
    when_t w;
    if (!resolve_dt(p->value, p->params, v->has_start ? &v->zone : &dev, &w)) return;
    v->end = w.utc;   // DTEND of an all-day event is exclusive
    v->has_end = true;
}

static void on_duration(ics_ctx_t *c, vevent_t *v, const prop_t *p)
{
    (void)c;
    v->has_dur = parse_duration(p->value, &v->dur_s);
}

static void on_summary(ics_ctx_t *c, vevent_t *v, const prop_t *p) { (void)c; unescape_text(p->value, v->title, sizeof(v->title)); }
static void on_location(ics_ctx_t *c, vevent_t *v, const prop_t *p) { (void)c; unescape_text(p->value, v->location, sizeof(v->location)); }
static void on_description(ics_ctx_t *c, vevent_t *v, const prop_t *p) { (void)c; unescape_text(p->value, v->description, sizeof(v->description)); }
static void on_status(ics_ctx_t *c, vevent_t *v, const prop_t *p) { (void)c; v->cancelled = strcasecmp(p->value, "CANCELLED") == 0; }
static void on_uid(ics_ctx_t *c, vevent_t *v, const prop_t *p) { (void)c; v->uid = fnv1a(p->value); }

static void on_rid(ics_ctx_t *c, vevent_t *v, const prop_t *p)
{
    const cal_zone_t dev = {(int16_t)(c->w->local_off_sec / 60), CAL_DST_NONE};
    when_t w;
    if (!resolve_dt(p->value, p->params, &dev, &w)) return;
    v->rid = w.utc;
    v->has_rid = true;
}

static void on_exdate(ics_ctx_t *c, vevent_t *v, const prop_t *p)
{
    (void)c;
    char *save;
    for (char *tok = strtok_r(p->value, ",", &save); tok && v->nex < MAX_EXDATES; tok = strtok_r(NULL, ",", &save)) {
        when_t w;
        if (resolve_dt(tok, p->params, &v->zone, &w)) v->exdate[v->nex++] = w.utc;
    }
}

static void on_rrule(ics_ctx_t *c, vevent_t *v, const prop_t *p)
{
    (void)c;
    char rule[RRULE_MAX], *save;
    if (strlcpy(rule, p->value, sizeof(rule)) >= sizeof(rule)) { v->unsupported = true; return; }
    for (char *part = strtok_r(rule, ";", &save); part; part = strtok_r(NULL, ";", &save)) {
        char *eq = strchr(part, '=');
        bool ok = false;
        if (eq) {
            *eq++ = 0;
            for (size_t i = 0; i < sizeof(k_rrule_keys) / sizeof(k_rrule_keys[0]); i++)
                if (strcasecmp(part, k_rrule_keys[i].key) == 0) { ok = k_rrule_keys[i].fn(v, eq); break; }
        }
        if (!ok) { v->unsupported = true; return; }   // BYSETPOS, BYWEEKNO, BYYEARDAY, negative BYMONTHDAY, ...
    }
    if (v->freq == FREQ_NONE) v->unsupported = true;
}

static const struct { const char *name; prop_fn fn; } k_props[] = {
    {"DTSTART", on_dtstart}, {"DTEND", on_dtend}, {"DURATION", on_duration}, {"SUMMARY", on_summary},
    {"LOCATION", on_location}, {"DESCRIPTION", on_description}, {"STATUS", on_status}, {"UID", on_uid},
    {"RECURRENCE-ID", on_rid}, {"EXDATE", on_exdate}, {"RRULE", on_rrule},
};

// ---------- occurrences ----------
static void ev_add(ics_ctx_t *c, const vevent_t *v, int64_t start)
{
    cal_event_t e = {.start = start, .end = start + v->dur_s, .id = v->uid ^ ((uint32_t)(start / 60) * ID_MIX), .all_day = v->all_day};
    strlcpy(e.title, v->title, sizeof(e.title));
    strlcpy(e.location, v->location, sizeof(e.location));
    strlcpy(e.description, v->description, sizeof(e.description));
    int i;
    if (c->n < c->max) i = c->n++;
    else if (start < c->out[c->n - 1].start) i = c->n - 1;   // full: the latest one makes room
    else return;
    for (; i > 0 && c->out[i - 1].start > start; i--) c->out[i] = c->out[i - 1];
    c->out[i] = e;
}

static void emit(ics_ctx_t *c, const vevent_t *v, int64_t t)
{
    if (t > c->w->horizon || t + v->dur_s < c->w->start) return;   // starts in the window or spans into it
    if (!v->has_rid) {
        for (int i = 0; i < v->nex; i++)
            if (v->exdate[i] == t) return;
        for (int i = 0; i < c->nexcl; i++)
            if (c->excl[i].uid == v->uid && c->excl[i].rid == t) return;   // replaced by an override
    }
    ev_add(c, v, t);
}

// MONTHLY / YEARLY: the month (or year) must be on the INTERVAL grid from DTSTART, then BYMONTHDAY or BYDAY (with its ordinal) decides.
static bool day_matches_calendar(const vevent_t *v, int64_t d)
{
    int y, m, dom;
    cal_civil_from_days(d, &y, &m, &dom);
    if (v->freq == FREQ_MONTHLY) {
        if (((y - v->start_y) * MONTHS_PER_YEAR + (m - v->start_m)) % v->interval != 0) return false;
    } else if ((y - v->start_y) % v->interval != 0 || !((v->bymonth >> m) & 1)) {
        return false;
    }
    if (v->bymonthday) return (v->bymonthday >> dom) & 1;
    if (!((v->byday >> cal_weekday(d)) & 1)) return false;
    if (!v->nth) return true;
    const int n = v->nth > 0 ? (dom - 1) / DAYS_PER_WEEK + 1 : -((cal_days_in_month(y, m) - dom) / DAYS_PER_WEEK + 1);
    return n == v->nth;
}

static bool day_matches(const vevent_t *v, int64_t day0, int64_t d)
{
    if (d < day0) return false;
    if (v->freq == FREQ_DAILY) return (d - day0) % v->interval == 0;
    if (v->freq != FREQ_WEEKLY) return day_matches_calendar(v, d);
    const int64_t weeks = ((d - cal_weekday(d)) - (day0 - cal_weekday(day0))) / DAYS_PER_WEEK;
    return weeks % v->interval == 0 && ((v->byday >> cal_weekday(d)) & 1);
}

// Walks wall-clock days so that the local time of day survives DST changes.
static void expand(ics_ctx_t *c, const vevent_t *v)
{
    const int64_t day0 = cal_floor_div(v->start_wall, CAL_SEC_PER_DAY);
    const int64_t tod = v->start_wall - day0 * CAL_SEC_PER_DAY;
    const int64_t lo = cal_floor_div(c->w->start, CAL_SEC_PER_DAY) - 1;
    const int64_t hi = cal_floor_div(c->w->horizon, CAL_SEC_PER_DAY) + 1;
    int64_t d = (v->count || lo < day0) ? day0 : lo;   // COUNT needs every occurrence from the start
    int matched = 0;
    for (int iter = 0; d <= hi && iter < MAX_ITER_DAYS; d++, iter++) {
        if (!day_matches(v, day0, d)) continue;
        if (v->count && ++matched > v->count) break;
        const int64_t t = v->all_day ? local_midnight_of(d * CAL_SEC_PER_DAY) : cal_wall_to_utc(&v->zone, d * CAL_SEC_PER_DAY + tod);
        if (v->until && t > v->until) break;
        emit(c, v, t);
    }
}

// Length of one occurrence: DTEND or DURATION when the feed has one, a day for all-day events, else zero.
static int64_t event_length(const vevent_t *v)
{
    int64_t len = v->has_end ? v->end - v->start : v->has_dur ? v->dur_s : v->all_day ? CAL_SEC_PER_DAY : 0;
    if (len < 0) len = 0;
    return len > CAL_MAX_DURATION_S ? CAL_MAX_DURATION_S : len;
}

// Fills the defaults that RFC 5545 takes from DTSTART and rejects combinations that are not implemented (they are counted, not guessed).
static bool rule_prepare(vevent_t *v)
{
    int dom;
    cal_civil_from_days(cal_floor_div(v->start_wall, CAL_SEC_PER_DAY), &v->start_y, &v->start_m, &dom);
    const bool monthly = v->freq == FREQ_MONTHLY, yearly = v->freq == FREQ_YEARLY;
    if (!monthly && !yearly) {
        if (v->nth || v->bymonthday || v->bymonth) return false;
        if (!v->byday) v->byday = (uint8_t)(1u << cal_weekday(cal_floor_div(v->start_wall, CAL_SEC_PER_DAY)));
        return true;
    }
    if (v->byday && v->bymonthday) return false;
    if (monthly && v->bymonth) return false;
    if (yearly && v->byday && (!v->nth || !v->bymonth)) return false;   // "every Monday of the year" is not supported
    if (yearly && !v->bymonth) v->bymonth = (uint16_t)(1u << v->start_m);
    if (!v->byday && !v->bymonthday) v->bymonthday = 1u << dom;
    return true;
}

static void finish_event(ics_ctx_t *c, vevent_t *v)
{
    if (!v->uid) v->uid = fnv1a(v->title);
    if (c->pass == 1) {
        if (v->has_rid && c->nexcl < MAX_EXCLUSIONS) {
            c->excl[c->nexcl].uid = v->uid;
            c->excl[c->nexcl++].rid = v->rid;
        }
        return;
    }
    if (!v->has_start || v->cancelled) return;
    if (v->unsupported) { c->unsupported++; return; }
    v->dur_s = event_length(v);
    if (!v->title[0]) strlcpy(v->title, NO_TITLE, sizeof(v->title));
    if (v->freq == FREQ_NONE) { emit(c, v, v->start); return; }
    if (!rule_prepare(v)) { c->unsupported++; return; }
    expand(c, v);
}

static void dispatch_prop(ics_ctx_t *c, vevent_t *v, const prop_t *p)
{
    for (size_t i = 0; i < sizeof(k_props) / sizeof(k_props[0]); i++) {
        if (strcasecmp(p->name, k_props[i].name) == 0) { k_props[i].fn(c, v, p); return; }
    }
}

static void run_pass(ics_ctx_t *c, const char *data, size_t len)
{
    char line[LINE_MAX_BYTES];
    const char *p = data, *end = data + len;
    vevent_t ve = {0};
    bool in_event = false;
    int sub = 0;   // nested components (VALARM) inside the event
    while (next_line(&p, end, line, sizeof(line))) {
        prop_t pr;
        if (!split_prop(line, &pr)) continue;
        if (strcasecmp(pr.name, "BEGIN") == 0) {
            if (in_event) sub++;
            else if (strcasecmp(pr.value, "VEVENT") == 0) {
                memset(&ve, 0, sizeof(ve));
                ve.interval = 1;
                in_event = true;
            }
        } else if (strcasecmp(pr.name, "END") == 0) {
            if (!in_event) continue;
            if (sub > 0) sub--;
            else { in_event = false; finish_event(c, &ve); }
        } else if (in_event && sub == 0) {
            dispatch_prop(c, &ve, &pr);
        }
    }
}

int ics_parse(const char *data, size_t len, const ics_window_t *w, cal_event_t *out, int max, int *skipped)
{
    static int s_logged_skipped;   // the feed is re-read every few minutes: log only when the number changes
    ics_ctx_t c = {.w = w, .out = out, .max = max};
    for (c.pass = 1; c.pass <= 2; c.pass++) run_pass(&c, data, len);
    if (c.unsupported != s_logged_skipped) {
        s_logged_skipped = c.unsupported;
        ESP_LOGW(TAG, "%d recurring event(s) with unsupported rules skipped", c.unsupported);
    }
    if (skipped) *skipped = c.unsupported;
    return c.n;
}
