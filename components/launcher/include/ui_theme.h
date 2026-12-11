#pragma once
// Phosphor radar-scope theme of the on-device UI. Mirrors the dark theme of the web panel (web/index.html, CSS variables in
// the comments): AMOLED black, phosphor green accents, square bracketed panels, uppercase headings.
// Styles are static lv_style_t objects created once by ui_theme_init(); the helpers only attach them (no per-call allocation).
#include <stdbool.h>
#include <stddef.h>
#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

// ---------- colors (0xRRGGBB) ----------
#define UI_COL_BG       0x000000  // --bg    AMOLED black
#define UI_COL_PANEL    0x020604  // --card  panel fill
#define UI_COL_BORDER   0x0d3b22  // --bd    panel border, pressed fill, slider track
#define UI_COL_DIM      0x1f9e55  // --acc   brackets, secondary accents
#define UI_COL_MUTED    0x4fa876  // --mut   hints, secondary text
#define UI_COL_TEXT     0xa8f5c8  // --fg    body text
#define UI_COL_PHOSPHOR 0x39ff88  // --ok    headings, values, active parts
#define UI_COL_AMBER    0xffb000  // --amb   warnings, preview marks
#define UI_COL_BAD      0xff5a4a  // --bad   errors, low battery

// ---------- fonts ----------
// Polish letters only (components/launcher/fonts, tools/build_fonts.ps1), each falling back to the built-in Montserrat of the same
// size for ASCII, the degree sign and the LV_SYMBOL icons. No monospace font.
LV_FONT_DECLARE(ui_font_pl_14)
LV_FONT_DECLARE(ui_font_pl_20)
LV_FONT_DECLARE(ui_font_pl_28)
LV_FONT_DECLARE(ui_font_pl_48)
#define UI_FONT_S  (&ui_font_pl_14)
#define UI_FONT_M  (&ui_font_pl_20)
#define UI_FONT_L  (&ui_font_pl_28)
#define UI_FONT_XL (&ui_font_pl_48)

#define UI_HEAD_SPACE 2   // letter spacing of uppercase headings (stands in for the panel's monospace look)
#define UI_TEXT_MAX 48    // longest heading / label text the uppercase helpers handle

/** Creates the shared styles. LVGL thread, before the first themed widget; later calls do nothing. */
void ui_theme_init(void);

/** Gives a screen or layer the theme font, so widgets without their own font (LVGL default: built-in Montserrat 14, ASCII only)
 *  inherit one with the Polish letters. */
void ui_theme_root(lv_obj_t *o);
/** Square panel: dark fill, thin border, corner brackets; `pressable` adds the pressed look. */
void ui_theme_panel(lv_obj_t *o, bool pressable);
/** Round panel (launcher tiles): dark fill, dim phosphor ring; pressed: brighter ring and fill. */
void ui_theme_disc(lv_obj_t *o);
/** Adds the four corner brackets ("[ ]" frame) to `o`, drawn after its background. Brighter while pressed. */
void ui_theme_brackets(lv_obj_t *o);
/** Sets `label` to the uppercase form of `text` in the heading style (phosphor, letter spacing). */
void ui_theme_heading(lv_obj_t *label, const char *text, const lv_font_t *font);
/** Copies `src` to `dst` (size `n`) with ASCII and Polish letters in uppercase; other UTF-8 sequences stay untouched. */
void ui_theme_upper(const char *src, char *dst, size_t n);
/** Sets `label` to the uppercase form of `text` (no style change). */
void ui_theme_set_upper(lv_obj_t *label, const char *text);
void ui_theme_slider(lv_obj_t *sl);
void ui_theme_switch(lv_obj_t *sw);
/** Square button with an uppercase caption; `primary` is filled phosphor, otherwise outlined. Returns the caption label. */
lv_obj_t *ui_theme_button(lv_obj_t *b, const char *caption, bool primary);
void ui_theme_textarea(lv_obj_t *ta);
void ui_theme_keyboard(lv_obj_t *kb);

#ifdef __cplusplus
}
#endif
