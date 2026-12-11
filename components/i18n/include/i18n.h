#pragma once
// UI language of the device. Texts are written as English / Polish pairs next to their use: TR("Settings", "Ustawienia").
// TR() expands to a conditional of the two literals, so GCC still checks printf formats in both languages, and a translation lives
// where the English text is (no id tables to keep in step). Tables of names use I18N_PAIR rows and i18n_pick().
// The language is a single byte written by the settings component and read on any thread (a torn read is impossible).
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum { LANG_EN = 0, LANG_PL = 1, LANG_COUNT } lang_t;

/** Current UI language; do not write directly, use i18n_set_lang(). */
extern volatile uint8_t g_i18n_lang;

static inline lang_t i18n_lang(void) { return (lang_t)g_i18n_lang; }
static inline bool i18n_is_pl(void) { return g_i18n_lang == LANG_PL; }

/** English / Polish text pair, chosen by the current language. Both arguments must be string literals or valid pointers. */
#define TR(en, pl) (i18n_is_pl() ? (pl) : (en))

/** One row of a name table: `static const char *const NAMES[][LANG_COUNT] = { I18N_PAIR("Off", "Wył."), ... };` */
#define I18N_PAIR(en, pl) { [LANG_EN] = (en), [LANG_PL] = (pl) }
/** Text of a table row in the current language; English when the Polish entry is NULL; "" for a NULL row. */
const char *i18n_pick(const char *const row[LANG_COUNT]);

/** Sets the language (out-of-range values select English). Logs the change once. */
void i18n_set_lang(lang_t lang);
/** Name of a language in that language ("English", "Polski"), for the settings rows. */
const char *i18n_lang_name(lang_t lang);
/** Short code ("en", "pl"), for /api/diag and the panel. */
const char *i18n_lang_code(lang_t lang);

/** True when the UI fonts draw code point `cp` beyond ASCII (the Polish letters of tools/build_fonts.ps1, the degree sign).
 *  Text from outside (calendar feeds, Home Assistant names) keeps these and folds the rest. */
bool i18n_font_has(uint32_t cp);

/** Weekday name, wday as struct tm (0 = Sunday). `abbr`: "Mon" / "Pn". */
const char *i18n_weekday(int wday, bool abbr);
/** Month name for a title ("December", "Grudzień"), mon as struct tm (0 = January). `abbr`: "Dec" / "gru". */
const char *i18n_month(int mon, bool abbr);
/** Month name after a day number ("11 December", "11 grudnia": Polish uses the genitive). */
const char *i18n_month_of_day(int mon);
/** "AM" / "PM" for the 12 h clock (Polish keeps the English marks: there is no common short Polish form). */
const char *i18n_ampm(int hour);

#ifdef __cplusplus
}
#endif
