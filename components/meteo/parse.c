// Open-Meteo JSON -> meteo_data_t. Every field is range-checked through one table per section; a broken answer is refused as a whole.
#include <math.h>
#include <stdio.h>
#include <string.h>
#include "cJSON.h"
#include "meteo_internal.h"

typedef enum { F_I16, F_U8, F_U16, F_I64 } ftype_t;

typedef struct {
    const char *key;
    ftype_t type;
    uint16_t off;       // offset inside the target struct
    float lo, hi;       // allowed range in the API unit
    uint8_t scale;      // stored = round(value * scale)
    bool optional;      // null or missing is stored as 0 (the API leaves probabilities and UV out at times)
} field_t;

#define FIELD(st, member, key, type, lo, hi, scale, opt) {key, type, (uint16_t)offsetof(st, member), lo, hi, scale, opt}

#define TEMP_MIN (-90.0f)
#define TEMP_MAX 60.0f
#define UNIX_MIN 1.0e9f   // sanity range for unix timestamps
#define UNIX_MAX 4.1e9f
#define RAIN_MAX_MM 500.0f
#define DEG_FULL 360

static const field_t k_now[] = {
    FIELD(meteo_now_t, temp_c10, "temperature_2m", F_I16, TEMP_MIN, TEMP_MAX, 10, false),
    FIELD(meteo_now_t, feels_c10, "apparent_temperature", F_I16, TEMP_MIN, TEMP_MAX, 10, false),
    FIELD(meteo_now_t, rh, "relative_humidity_2m", F_U8, 0, 100, 1, false),
    FIELD(meteo_now_t, code, "weather_code", F_U8, 0, 99, 1, false),
    FIELD(meteo_now_t, is_day, "is_day", F_U8, 0, 1, 1, false),
    FIELD(meteo_now_t, wind_kmh10, "wind_speed_10m", F_U16, 0, 400, 10, false),
    FIELD(meteo_now_t, wind_dir, "wind_direction_10m", F_U16, 0, DEG_FULL, 1, false),
    FIELD(meteo_now_t, gust_kmh10, "wind_gusts_10m", F_U16, 0, 500, 10, true),
    FIELD(meteo_now_t, press_hpa10, "pressure_msl", F_U16, 850, 1100, 10, false),
    FIELD(meteo_now_t, cloud, "cloud_cover", F_U8, 0, 100, 1, false),
    FIELD(meteo_now_t, precip_mm10, "precipitation", F_U16, 0, RAIN_MAX_MM, 10, true),
};

static const field_t k_hour[] = {
    FIELD(meteo_hour_t, t, "time", F_I64, UNIX_MIN, UNIX_MAX, 1, false),
    FIELD(meteo_hour_t, temp_c10, "temperature_2m", F_I16, TEMP_MIN, TEMP_MAX, 10, false),
    FIELD(meteo_hour_t, pop, "precipitation_probability", F_U8, 0, 100, 1, true),
    FIELD(meteo_hour_t, code, "weather_code", F_U8, 0, 99, 1, false),
    FIELD(meteo_hour_t, wind_kmh10, "wind_speed_10m", F_U16, 0, 400, 10, false),
};

static const field_t k_day[] = {
    FIELD(meteo_day_t, day, "time", F_I64, UNIX_MIN, UNIX_MAX, 1, false),
    FIELD(meteo_day_t, code, "weather_code", F_U8, 0, 99, 1, false),
    FIELD(meteo_day_t, tmax_c10, "temperature_2m_max", F_I16, TEMP_MIN, TEMP_MAX, 10, false),
    FIELD(meteo_day_t, tmin_c10, "temperature_2m_min", F_I16, TEMP_MIN, TEMP_MAX, 10, false),
    FIELD(meteo_day_t, pop, "precipitation_probability_max", F_U8, 0, 100, 1, true),
    FIELD(meteo_day_t, sunrise, "sunrise", F_I64, UNIX_MIN, UNIX_MAX, 1, true),
    FIELD(meteo_day_t, sunset, "sunset", F_I64, UNIX_MIN, UNIX_MAX, 1, true),
    FIELD(meteo_day_t, uv10, "uv_index_max", F_U8, 0, 25, 10, true),
};

static const field_t k_aqi[] = {
    FIELD(meteo_data_t, aqi, "european_aqi", F_I16, 0, 500, 1, false),
    FIELD(meteo_data_t, pm25_10, "pm2_5", F_U16, 0, 2000, 10, true),
    FIELD(meteo_data_t, pm10_10, "pm10", F_U16, 0, 2000, 10, true),
};

static void fail(char *err, size_t n, const char *section, const char *key)
{
    snprintf(err, n, "Bad data: %s.%s", section, key);
}

// Validates one JSON value and stores it into the struct at base. false = invalid (a null is valid only for optional fields).
static bool store_field(void *base, const field_t *f, const cJSON *it)
{
    double v = 0;
    if (cJSON_IsNumber(it)) {
        v = it->valuedouble;
        if (!(v >= f->lo && v <= f->hi)) return false;  // also rejects NaN
        v = round(v * f->scale);
    } else if (!f->optional || (it && !cJSON_IsNull(it))) {
        return false;
    }
    uint8_t *p = (uint8_t *)base + f->off;
    switch (f->type) {
    case F_I16: { int16_t x = (int16_t)v; memcpy(p, &x, sizeof(x)); break; }
    case F_U8: { uint8_t x = (uint8_t)v; *p = x; break; }
    case F_U16: { uint16_t x = (uint16_t)v; memcpy(p, &x, sizeof(x)); break; }
    case F_I64: { int64_t x = (int64_t)v; memcpy(p, &x, sizeof(x)); break; }
    }
    return true;
}

// One object of scalars ("current").
static bool read_object(const cJSON *obj, const field_t *tab, size_t nf, void *base, const char *section, char *err, size_t en)
{
    for (size_t i = 0; i < nf; i++) {
        if (!store_field(base, &tab[i], cJSON_GetObjectItem(obj, tab[i].key))) { fail(err, en, section, tab[i].key); return false; }
    }
    return true;
}

static const cJSON *time_array(const cJSON *sec, const char *section, char *err, size_t en)
{
    const cJSON *a = cJSON_GetObjectItem(sec, "time");
    if (!cJSON_IsArray(a) || cJSON_GetArraySize(a) < 1) { fail(err, en, section, "time"); return NULL; }
    return a;
}

// First entry whose period has not ended yet at `now`: the hour / quarter / day we are in. A period ends where the next entry
// starts (a day is 23 or 25 h around DST); the last entry is returned when nothing newer exists.
static int first_current(const cJSON *times, int64_t now)
{
    int n = cJSON_GetArraySize(times), i = 0;
    for (; i < n - 1; i++) {
        const cJSON *next = cJSON_GetArrayItem(times, i + 1);
        if (cJSON_IsNumber(next) && (int64_t)next->valuedouble > now) break;
    }
    return i;
}

// A section made of parallel arrays ("hourly", "daily") -> rows of a struct, starting at the current period.
static bool read_rows(const cJSON *sec, const field_t *tab, size_t nf, void *rows, size_t stride, int max_rows, int64_t now,
                      const char *section, uint8_t *n_out, char *err, size_t en)
{
    const cJSON *times = time_array(sec, section, err, en);
    if (!times) return false;
    int len = cJSON_GetArraySize(times), start = first_current(times, now);
    int count = len - start < max_rows ? len - start : max_rows;
    for (size_t k = 0; k < nf; k++) {
        const cJSON *a = cJSON_GetObjectItem(sec, tab[k].key);
        if (!cJSON_IsArray(a) || cJSON_GetArraySize(a) < start + count) {
            if (tab[k].optional && !a) continue;  // an optional array may be absent altogether
            fail(err, en, section, tab[k].key);
            return false;
        }
        for (int i = 0; i < count; i++) {
            if (!store_field((uint8_t *)rows + (size_t)i * stride, &tab[k], cJSON_GetArrayItem(a, start + i))) {
                fail(err, en, section, tab[k].key);
                return false;
            }
        }
    }
    *n_out = (uint8_t)count;
    return true;
}

static bool read_rain15(const cJSON *sec, int64_t now, meteo_rain15_t *r, char *err, size_t en)
{
    static const char *const sect = "minutely_15";
    const cJSON *times = time_array(sec, sect, err, en);
    const cJSON *p = cJSON_GetObjectItem(sec, "precipitation");
    if (!times) return false;
    if (!cJSON_IsArray(p)) { fail(err, en, sect, "precipitation"); return false; }
    int len = cJSON_GetArraySize(times), start = first_current(times, now);
    if (cJSON_GetArraySize(p) < len) { fail(err, en, sect, "precipitation"); return false; }
    static const field_t f_t = FIELD(meteo_rain15_t, t0, "time", F_I64, UNIX_MIN, UNIX_MAX, 1, false);
    static const field_t f_mm = {"precipitation", F_U16, 0, 0, RAIN_MAX_MM, 10, true};
    if (!store_field(r, &f_t, cJSON_GetArrayItem(times, start))) { fail(err, en, sect, "time"); return false; }
    // slots past the end of a clock-skewed answer stay 0 (dry); a shorter answer is better than none
    for (int i = 0; i < METEO_RAIN15 && start + i < len; i++) {
        if (!store_field(&r->mm10[i], &f_mm, cJSON_GetArrayItem(p, start + i))) { fail(err, en, sect, "precipitation"); return false; }
    }
    return true;
}

bool meteo_parse_forecast(const char *json, int64_t now, meteo_data_t *out, char *err, size_t err_n)
{
    memset(out, 0, sizeof(*out));
    out->aqi = METEO_AQI_NONE;
    err[0] = 0;
    cJSON *root = cJSON_Parse(json);
    if (!root) { snprintf(err, err_n, "Bad data: not JSON"); return false; }
    const cJSON *cur = cJSON_GetObjectItem(root, "current"), *hr = cJSON_GetObjectItem(root, "hourly");
    const cJSON *dy = cJSON_GetObjectItem(root, "daily"), *q = cJSON_GetObjectItem(root, "minutely_15");
    bool ok = false;
    if (!cJSON_IsObject(cur)) fail(err, err_n, "current", "object");
    else if (!cJSON_IsObject(hr)) fail(err, err_n, "hourly", "object");
    else if (!cJSON_IsObject(dy)) fail(err, err_n, "daily", "object");
    else if (!cJSON_IsObject(q)) fail(err, err_n, "minutely_15", "object");
    else ok = read_object(cur, k_now, sizeof(k_now) / sizeof(k_now[0]), &out->now, "current", err, err_n) &&
              read_rows(hr, k_hour, sizeof(k_hour) / sizeof(k_hour[0]), out->hour, sizeof(out->hour[0]), METEO_HOURS, now,
                        "hourly", &out->n_hours, err, err_n) &&
              read_rows(dy, k_day, sizeof(k_day) / sizeof(k_day[0]), out->day, sizeof(out->day[0]), METEO_DAYS, now,
                        "daily", &out->n_days, err, err_n) &&
              read_rain15(q, now, &out->rain, err, err_n);
    if (ok) {
        const cJSON *t = cJSON_GetObjectItem(cur, "time");
        out->now.t = cJSON_IsNumber(t) && t->valuedouble > UNIX_MIN && t->valuedouble < UNIX_MAX ? (int64_t)t->valuedouble : now;
        out->now.wind_dir %= DEG_FULL;  // 360 is north again
        out->valid = true;
    }
    cJSON_Delete(root);
    return ok;
}

bool meteo_parse_aqi(const char *json, meteo_data_t *out, char *err, size_t err_n)
{
    err[0] = 0;
    cJSON *root = cJSON_Parse(json);
    if (!root) { snprintf(err, err_n, "Bad data: not JSON"); return false; }
    const cJSON *cur = cJSON_GetObjectItem(root, "current");
    meteo_data_t tmp = {0};
    bool ok = false;
    if (!cJSON_IsObject(cur)) fail(err, err_n, "aqi", "current");
    else ok = read_object(cur, k_aqi, sizeof(k_aqi) / sizeof(k_aqi[0]), &tmp, "aqi", err, err_n);
    if (ok) { out->aqi = tmp.aqi; out->pm25_10 = tmp.pm25_10; out->pm10_10 = tmp.pm10_10; }
    cJSON_Delete(root);
    return ok;
}
