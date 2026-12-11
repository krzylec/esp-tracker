// UTF-8 folding for the device fonts: ASCII and the letters the fonts draw (i18n_font_has: Polish) stay, other Latin letters
// lose their accents, everything else is dropped.
#include <stddef.h>
#include <stdint.h>
#include "calfeed.h"
#include "i18n.h"

typedef struct {
    uint16_t cp;
    const char *ascii;
} fold_t;

// Latin-1 Supplement, Latin Extended-A (without the Polish letters, which the fonts draw) and a few typographic characters.
static const fold_t FOLD[] = {
    {0xC0, "A"}, {0xC1, "A"}, {0xC2, "A"}, {0xC3, "A"}, {0xC4, "A"}, {0xC5, "A"}, {0xC6, "AE"}, {0xC7, "C"},
    {0xC8, "E"}, {0xC9, "E"}, {0xCA, "E"}, {0xCB, "E"}, {0xCC, "I"}, {0xCD, "I"}, {0xCE, "I"}, {0xCF, "I"},
    {0xD0, "D"}, {0xD1, "N"}, {0xD2, "O"}, {0xD4, "O"}, {0xD5, "O"}, {0xD6, "O"}, {0xD8, "O"},
    {0xD9, "U"}, {0xDA, "U"}, {0xDB, "U"}, {0xDC, "U"}, {0xDD, "Y"}, {0xDF, "ss"},
    {0xE0, "a"}, {0xE1, "a"}, {0xE2, "a"}, {0xE3, "a"}, {0xE4, "a"}, {0xE5, "a"}, {0xE6, "ae"}, {0xE7, "c"},
    {0xE8, "e"}, {0xE9, "e"}, {0xEA, "e"}, {0xEB, "e"}, {0xEC, "i"}, {0xED, "i"}, {0xEE, "i"}, {0xEF, "i"},
    {0xF0, "d"}, {0xF1, "n"}, {0xF2, "o"}, {0xF4, "o"}, {0xF5, "o"}, {0xF6, "o"}, {0xF8, "o"},
    {0xF9, "u"}, {0xFA, "u"}, {0xFB, "u"}, {0xFC, "u"}, {0xFD, "y"}, {0xFF, "y"},
    {0x100, "A"}, {0x101, "a"}, {0x102, "A"}, {0x103, "a"},
    {0x10C, "C"}, {0x10D, "c"}, {0x10E, "D"}, {0x10F, "d"}, {0x110, "D"}, {0x111, "d"},
    {0x112, "E"}, {0x113, "e"}, {0x11A, "E"}, {0x11B, "e"},
    {0x11E, "G"}, {0x11F, "g"}, {0x12A, "I"}, {0x12B, "i"}, {0x130, "I"}, {0x131, "i"},
    {0x147, "N"}, {0x148, "n"},
    {0x14C, "O"}, {0x14D, "o"}, {0x150, "O"}, {0x151, "o"}, {0x152, "OE"}, {0x153, "oe"},
    {0x158, "R"}, {0x159, "r"}, {0x15E, "S"}, {0x15F, "s"}, {0x160, "S"}, {0x161, "s"},
    {0x164, "T"}, {0x165, "t"}, {0x16A, "U"}, {0x16B, "u"}, {0x16E, "U"}, {0x16F, "u"}, {0x170, "U"}, {0x171, "u"},
    {0x178, "Y"}, {0x17D, "Z"}, {0x17E, "z"},
    {0x2013, "-"}, {0x2014, "-"}, {0x2018, "'"}, {0x2019, "'"}, {0x201C, "\""}, {0x201D, "\""},
};

static const char *fold_lookup(uint32_t cp)
{
    for (size_t i = 0; i < sizeof(FOLD) / sizeof(FOLD[0]); i++)
        if (FOLD[i].cp == cp) return FOLD[i].ascii;
    return NULL;
}

void calfeed_fold_ascii(char *s)
{
    if (!s) return;
    const unsigned char *r = (const unsigned char *)s;
    char *w = s;
    while (*r) {
        if (*r < 0x80) { *w++ = (char)*r++; continue; }
        // Sequence length from the lead byte; a malformed tail is dropped byte by byte.
        int len = (*r >= 0xF0) ? 4 : (*r >= 0xE0) ? 3 : (*r >= 0xC0) ? 2 : 1;
        uint32_t cp = (len == 2) ? (*r & 0x1Fu) : (len == 3) ? (*r & 0x0Fu) : (len == 4) ? (*r & 0x07u) : 0;
        int got = 1;
        while (got < len && (r[got] & 0xC0) == 0x80) { cp = (cp << 6) | (r[got] & 0x3Fu); got++; }
        const bool whole = len > 1 && got == len;
        if (whole && i18n_font_has(cp)) {  // drawn as is: copy the sequence unchanged
            for (int k = 0; k < got; k++) *w++ = (char)r[k];
            r += got;
            continue;
        }
        const char *a = whole ? fold_lookup(cp) : NULL;
        r += got;
        // Output never grows past the consumed input (2-byte sequence -> at most 2 chars), so the in-place write is safe.
        while (a && *a) *w++ = *a++;
    }
    *w = '\0';
}
