// WMO weather code tables and unit formatters (units come from the config).
#include <stdio.h>
#include "meteo_internal.h"

typedef struct { uint8_t code; const char *text; uint8_t icon_day, icon_night; } wmo_entry_t;

static const wmo_entry_t k_wmo[] = {
    {0, "Clear sky", METEO_ICON_SUN, METEO_ICON_MOON},
    {1, "Mainly clear", METEO_ICON_SUN, METEO_ICON_MOON},
    {2, "Partly cloudy", METEO_ICON_PARTLY_DAY, METEO_ICON_PARTLY_NIGHT},
    {3, "Overcast", METEO_ICON_CLOUD, METEO_ICON_CLOUD},
    {45, "Fog", METEO_ICON_FOG, METEO_ICON_FOG},
    {48, "Rime fog", METEO_ICON_FOG, METEO_ICON_FOG},
    {51, "Light drizzle", METEO_ICON_DRIZZLE, METEO_ICON_DRIZZLE},
    {53, "Drizzle", METEO_ICON_DRIZZLE, METEO_ICON_DRIZZLE},
    {55, "Dense drizzle", METEO_ICON_DRIZZLE, METEO_ICON_DRIZZLE},
    {56, "Freezing drizzle", METEO_ICON_DRIZZLE, METEO_ICON_DRIZZLE},
    {57, "Heavy freezing drizzle", METEO_ICON_DRIZZLE, METEO_ICON_DRIZZLE},
    {61, "Light rain", METEO_ICON_RAIN, METEO_ICON_RAIN},
    {63, "Rain", METEO_ICON_RAIN, METEO_ICON_RAIN},
    {65, "Heavy rain", METEO_ICON_RAIN, METEO_ICON_RAIN},
    {66, "Freezing rain", METEO_ICON_RAIN, METEO_ICON_RAIN},
    {67, "Heavy freezing rain", METEO_ICON_RAIN, METEO_ICON_RAIN},
    {71, "Light snow", METEO_ICON_SNOW, METEO_ICON_SNOW},
    {73, "Snow", METEO_ICON_SNOW, METEO_ICON_SNOW},
    {75, "Heavy snow", METEO_ICON_SNOW, METEO_ICON_SNOW},
    {77, "Snow grains", METEO_ICON_SNOW, METEO_ICON_SNOW},
    {80, "Light showers", METEO_ICON_RAIN, METEO_ICON_RAIN},
    {81, "Showers", METEO_ICON_RAIN, METEO_ICON_RAIN},
    {82, "Violent showers", METEO_ICON_RAIN, METEO_ICON_RAIN},
    {85, "Snow showers", METEO_ICON_SNOW, METEO_ICON_SNOW},
    {86, "Heavy snow showers", METEO_ICON_SNOW, METEO_ICON_SNOW},
    {95, "Thunderstorm", METEO_ICON_THUNDER, METEO_ICON_THUNDER},
    {96, "Thunderstorm with hail", METEO_ICON_THUNDER, METEO_ICON_THUNDER},
    {99, "Severe thunderstorm with hail", METEO_ICON_THUNDER, METEO_ICON_THUNDER},
};

static const wmo_entry_t *find_code(int wmo)
{
    for (size_t i = 0; i < sizeof(k_wmo) / sizeof(k_wmo[0]); i++)
        if (k_wmo[i].code == wmo) return &k_wmo[i];
    return NULL;
}

const char *meteo_code_text(int wmo)
{
    const wmo_entry_t *e = find_code(wmo);
    return e ? e->text : "Unknown";
}

meteo_icon_t meteo_code_icon(int wmo, bool day)
{
    const wmo_entry_t *e = find_code(wmo);
    if (!e) return METEO_ICON_CLOUD;
    return (meteo_icon_t)(day ? e->icon_day : e->icon_night);
}

// ---------- unit formatters ----------
// Integer rounding half away from zero of a value in tenths.
static int round_tenths(int v10) { return v10 >= 0 ? (v10 + 5) / 10 : -((-v10 + 5) / 10); }

int meteo_fmt_temp(char *buf, size_t n, int c10)
{
    meteo_cfg_t c;
    meteo_cfg_get(&c);
    int v10 = c.unit_temp == METEO_TEMP_F ? (c10 * 9 + (c10 >= 0 ? 2 : -2)) / 5 + 320 : c10;
    return snprintf(buf, n, "%d", round_tenths(v10));  // an int never prints "-0"
}

const char *meteo_temp_unit(void)
{
    meteo_cfg_t c;
    meteo_cfg_get(&c);
    return c.unit_temp == METEO_TEMP_F ? "F" : "C";
}

int meteo_fmt_wind(char *buf, size_t n, int kmh10)
{
    meteo_cfg_t c;
    meteo_cfg_get(&c);
    if (kmh10 < 0) kmh10 = 0;
    switch (c.unit_wind) {
    case METEO_WIND_MS: {
        int ms10 = (kmh10 * 5 + 9) / 18;  // km/h / 3.6
        return snprintf(buf, n, "%d.%d m/s", ms10 / 10, ms10 % 10);
    }
    case METEO_WIND_KT: return snprintf(buf, n, "%d kt", (kmh10 * 100 + 926) / 1852);
    case METEO_WIND_MPH: return snprintf(buf, n, "%d mph", (kmh10 * 1000 + 8047) / 16093);
    default: return snprintf(buf, n, "%d km/h", (kmh10 + 5) / 10);
    }
}

int meteo_fmt_press(char *buf, size_t n, int hpa10)
{
    meteo_cfg_t c;
    meteo_cfg_get(&c);
    if (hpa10 < 0) hpa10 = 0;
    if (c.unit_press == METEO_PRESS_INHG) {
        int in100 = (hpa10 * 2953 + 5000) / 10000;  // 0.02953 inHg per hPa, in hundredths
        return snprintf(buf, n, "%d.%02d inHg", in100 / 100, in100 % 100);
    }
    return snprintf(buf, n, "%d hPa", (hpa10 + 5) / 10);
}
