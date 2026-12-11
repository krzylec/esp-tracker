#include "i18n.h"
#include <stddef.h>
#include "esp_log.h"

static const char *TAG = "i18n";

volatile uint8_t g_i18n_lang = LANG_EN;

#define N_WDAYS 7
#define N_MONTHS 12

static const char *const k_lang_name[LANG_COUNT] = { [LANG_EN] = "English", [LANG_PL] = "Polski" };
static const char *const k_lang_code[LANG_COUNT] = { [LANG_EN] = "en", [LANG_PL] = "pl" };

static const char *const k_wday[N_WDAYS][LANG_COUNT] = {
    I18N_PAIR("Sunday", "Niedziela"),  I18N_PAIR("Monday", "Poniedziałek"), I18N_PAIR("Tuesday", "Wtorek"),
    I18N_PAIR("Wednesday", "Środa"),   I18N_PAIR("Thursday", "Czwartek"),   I18N_PAIR("Friday", "Piątek"),
    I18N_PAIR("Saturday", "Sobota"),
};
static const char *const k_wday_abbr[N_WDAYS][LANG_COUNT] = {
    I18N_PAIR("Sun", "Nd"), I18N_PAIR("Mon", "Pn"), I18N_PAIR("Tue", "Wt"), I18N_PAIR("Wed", "Śr"),
    I18N_PAIR("Thu", "Cz"), I18N_PAIR("Fri", "Pt"), I18N_PAIR("Sat", "So"),
};
static const char *const k_month[N_MONTHS][LANG_COUNT] = {
    I18N_PAIR("January", "Styczeń"),   I18N_PAIR("February", "Luty"),     I18N_PAIR("March", "Marzec"),
    I18N_PAIR("April", "Kwiecień"),    I18N_PAIR("May", "Maj"),           I18N_PAIR("June", "Czerwiec"),
    I18N_PAIR("July", "Lipiec"),       I18N_PAIR("August", "Sierpień"),   I18N_PAIR("September", "Wrzesień"),
    I18N_PAIR("October", "Październik"), I18N_PAIR("November", "Listopad"), I18N_PAIR("December", "Grudzień"),
};
static const char *const k_month_of_day[N_MONTHS][LANG_COUNT] = {
    I18N_PAIR("January", "stycznia"),   I18N_PAIR("February", "lutego"),     I18N_PAIR("March", "marca"),
    I18N_PAIR("April", "kwietnia"),     I18N_PAIR("May", "maja"),            I18N_PAIR("June", "czerwca"),
    I18N_PAIR("July", "lipca"),         I18N_PAIR("August", "sierpnia"),     I18N_PAIR("September", "września"),
    I18N_PAIR("October", "października"), I18N_PAIR("November", "listopada"), I18N_PAIR("December", "grudnia"),
};
static const char *const k_month_abbr[N_MONTHS][LANG_COUNT] = {
    I18N_PAIR("Jan", "sty"), I18N_PAIR("Feb", "lut"), I18N_PAIR("Mar", "mar"), I18N_PAIR("Apr", "kwi"),
    I18N_PAIR("May", "maj"), I18N_PAIR("Jun", "cze"), I18N_PAIR("Jul", "lip"), I18N_PAIR("Aug", "sie"),
    I18N_PAIR("Sep", "wrz"), I18N_PAIR("Oct", "paź"), I18N_PAIR("Nov", "lis"), I18N_PAIR("Dec", "gru"),
};

// Non-ASCII code points of the UI fonts: the ranges of tools/build_fonts.ps1 plus the degree sign of the built-in Montserrat.
static const struct { uint16_t lo, hi; } k_font_cp[] = {
    {0xB0, 0xB0}, {0xD3, 0xD3}, {0xF3, 0xF3}, {0x104, 0x107}, {0x118, 0x119}, {0x141, 0x144}, {0x15A, 0x15B}, {0x179, 0x17C},
};

bool i18n_font_has(uint32_t cp)
{
    for (size_t i = 0; i < sizeof(k_font_cp) / sizeof(k_font_cp[0]); i++)
        if (cp >= k_font_cp[i].lo && cp <= k_font_cp[i].hi) return true;
    return false;
}

const char *i18n_pick(const char *const row[LANG_COUNT])
{
    if (!row) return "";
    const lang_t l = i18n_lang();
    if (l < LANG_COUNT && row[l]) return row[l];
    return row[LANG_EN] ? row[LANG_EN] : "";
}

void i18n_set_lang(lang_t lang)
{
    if ((unsigned)lang >= LANG_COUNT) lang = LANG_EN;
    if (g_i18n_lang == (uint8_t)lang) return;
    g_i18n_lang = (uint8_t)lang;
    ESP_LOGI(TAG, "language: %s", k_lang_code[lang]);
}

const char *i18n_lang_name(lang_t lang) { return k_lang_name[(unsigned)lang < LANG_COUNT ? lang : LANG_EN]; }
const char *i18n_lang_code(lang_t lang) { return k_lang_code[(unsigned)lang < LANG_COUNT ? lang : LANG_EN]; }

const char *i18n_weekday(int wday, bool abbr)
{
    if (wday < 0 || wday >= N_WDAYS) return "";
    return i18n_pick(abbr ? k_wday_abbr[wday] : k_wday[wday]);
}

const char *i18n_month(int mon, bool abbr)
{
    if (mon < 0 || mon >= N_MONTHS) return "";
    return i18n_pick(abbr ? k_month_abbr[mon] : k_month[mon]);
}

const char *i18n_month_of_day(int mon)
{
    if (mon < 0 || mon >= N_MONTHS) return "";
    return i18n_pick(k_month_of_day[mon]);
}

const char *i18n_ampm(int hour) { return hour < 12 ? "AM" : "PM"; }
