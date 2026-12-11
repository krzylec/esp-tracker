// WMO weather code tables and unit formatters (units come from the config).
#include <stdio.h>
#include "i18n.h"
#include "meteo_internal.h"

typedef struct { uint8_t code; const char *text[LANG_COUNT]; uint8_t icon_day, icon_night; } wmo_entry_t;

static const wmo_entry_t k_wmo[] = {
    {0, I18N_PAIR("Clear sky", "Bezchmurnie"), METEO_ICON_SUN, METEO_ICON_MOON},
    {1, I18N_PAIR("Mainly clear", "Prawie bezchmurnie"), METEO_ICON_SUN, METEO_ICON_MOON},
    {2, I18N_PAIR("Partly cloudy", "Częściowe zachmurzenie"), METEO_ICON_PARTLY_DAY, METEO_ICON_PARTLY_NIGHT},
    {3, I18N_PAIR("Overcast", "Pochmurno"), METEO_ICON_CLOUD, METEO_ICON_CLOUD},
    {45, I18N_PAIR("Fog", "Mgła"), METEO_ICON_FOG, METEO_ICON_FOG},
    {48, I18N_PAIR("Rime fog", "Mgła szronowa"), METEO_ICON_FOG, METEO_ICON_FOG},
    {51, I18N_PAIR("Light drizzle", "Słaba mżawka"), METEO_ICON_DRIZZLE, METEO_ICON_DRIZZLE},
    {53, I18N_PAIR("Drizzle", "Mżawka"), METEO_ICON_DRIZZLE, METEO_ICON_DRIZZLE},
    {55, I18N_PAIR("Dense drizzle", "Gęsta mżawka"), METEO_ICON_DRIZZLE, METEO_ICON_DRIZZLE},
    {56, I18N_PAIR("Freezing drizzle", "Marznąca mżawka"), METEO_ICON_DRIZZLE, METEO_ICON_DRIZZLE},
    {57, I18N_PAIR("Heavy freezing drizzle", "Silna marznąca mżawka"), METEO_ICON_DRIZZLE, METEO_ICON_DRIZZLE},
    {61, I18N_PAIR("Light rain", "Słaby deszcz"), METEO_ICON_RAIN, METEO_ICON_RAIN},
    {63, I18N_PAIR("Rain", "Deszcz"), METEO_ICON_RAIN, METEO_ICON_RAIN},
    {65, I18N_PAIR("Heavy rain", "Silny deszcz"), METEO_ICON_RAIN, METEO_ICON_RAIN},
    {66, I18N_PAIR("Freezing rain", "Marznący deszcz"), METEO_ICON_RAIN, METEO_ICON_RAIN},
    {67, I18N_PAIR("Heavy freezing rain", "Silny marznący deszcz"), METEO_ICON_RAIN, METEO_ICON_RAIN},
    {71, I18N_PAIR("Light snow", "Słaby śnieg"), METEO_ICON_SNOW, METEO_ICON_SNOW},
    {73, I18N_PAIR("Snow", "Śnieg"), METEO_ICON_SNOW, METEO_ICON_SNOW},
    {75, I18N_PAIR("Heavy snow", "Silny śnieg"), METEO_ICON_SNOW, METEO_ICON_SNOW},
    {77, I18N_PAIR("Snow grains", "Śnieg ziarnisty"), METEO_ICON_SNOW, METEO_ICON_SNOW},
    {80, I18N_PAIR("Light showers", "Słabe przelotne opady"), METEO_ICON_RAIN, METEO_ICON_RAIN},
    {81, I18N_PAIR("Showers", "Przelotne opady"), METEO_ICON_RAIN, METEO_ICON_RAIN},
    {82, I18N_PAIR("Violent showers", "Gwałtowne ulewy"), METEO_ICON_RAIN, METEO_ICON_RAIN},
    {85, I18N_PAIR("Snow showers", "Przelotny śnieg"), METEO_ICON_SNOW, METEO_ICON_SNOW},
    {86, I18N_PAIR("Heavy snow showers", "Silny przelotny śnieg"), METEO_ICON_SNOW, METEO_ICON_SNOW},
    {95, I18N_PAIR("Thunderstorm", "Burza"), METEO_ICON_THUNDER, METEO_ICON_THUNDER},
    {96, I18N_PAIR("Thunderstorm with hail", "Burza z gradem"), METEO_ICON_THUNDER, METEO_ICON_THUNDER},
    {99, I18N_PAIR("Severe thunderstorm with hail", "Silna burza z gradem"), METEO_ICON_THUNDER, METEO_ICON_THUNDER},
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
    return e ? e->text[LANG_EN] : "Unknown";
}

const char *meteo_code_label(int wmo)
{
    const wmo_entry_t *e = find_code(wmo);
    return e ? i18n_pick(e->text) : TR("Unknown", "Nieznana");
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
