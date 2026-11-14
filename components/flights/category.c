// Aircraft category for the radar silhouette: the ADS-B emitter category is the main hint, ICAO type codes refine it
// (business jets, fighters and helicopters are often reported with a generic category or none at all).
#include <string.h>
#include "flights.h"

static bool type_in(const char *type, const char *const *prefixes, size_t n)
{
    for (size_t i = 0; i < n; i++)
        if (!strncmp(type, prefixes[i], strlen(prefixes[i]))) return true;
    return false;
}
#define TYPE_IN(type, list) type_in((type), (list), sizeof(list) / sizeof((list)[0]))

static const char *const BIZJET_TYPES[] = {"C25", "C510", "C525", "C550", "C560", "C56X", "C650", "C680", "C68A", "C700", "C750", "LJ",
                                           "GLF", "GL5T", "GL7T", "GLEX", "FA", "E50P", "E55P", "H25", "PC24", "SF50", "EA50",
                                           "BE40", "CL30", "CL35", "CL60", "F2TH", "F900", "ASTR", "G150", "G280", "HDJT", "LEGA", "PRM1"};
static const char *const FIGHTER_TYPES[] = {"F16", "F15", "F18", "FA18", "F22", "F35", "EUFI", "RFAL", "GRIF", "TORN",
                                            "A10", "HAWK", "T38", "M346", "SU2", "SU3", "MIG", "M2K", "JAGR", "HARR"};
static const char *const HELI_TYPES[] = {"R22", "R44", "R66", "EC", "AS3", "AS5", "B06", "B47", "B407", "B412", "B429", "S76", "S92",
                                         "A109", "A119", "A139", "A189", "H60", "H47", "H500", "MD5", "NH90", "EXPL"};
static const char *const LIGHT_TYPES[] = {"C15", "C17", "C18", "P28", "PA", "SR2", "DA4", "DR4", "AA5", "M20", "TB"};

uint8_t flights_classify(const char *cat, const char *type, uint8_t flags)
{
    const char c0 = cat[0], c1 = c0 ? cat[1] : 0;
    if (c0 == 'C') return AC_CAT_VEHICLE;
    if ((c0 == 'A' && c1 == '7') || TYPE_IN(type, HELI_TYPES)) return AC_CAT_HELI;
    if (c0 == 'B') return c1 == '4' ? AC_CAT_LIGHT : AC_CAT_GLIDER;  // B4 ultralight; glider, balloon, parachutist, UAV: all "other"
    if (TYPE_IN(type, FIGHTER_TYPES) || ((flags & FLIGHT_F_MILITARY) && c0 == 'A' && c1 == '6')) return AC_CAT_MIL;
    if (TYPE_IN(type, BIZJET_TYPES)) return AC_CAT_JET;
    if (c0 == 'A') {
        if (c1 == '1') return AC_CAT_LIGHT;
        if (c1 == '2') return type[0] ? AC_CAT_AIRLINER : AC_CAT_JET;  // small: a known type that is not a business jet is a regional liner
        return AC_CAT_AIRLINER;
    }
    if (TYPE_IN(type, LIGHT_TYPES)) return AC_CAT_LIGHT;
    return type[0] ? AC_CAT_AIRLINER : AC_CAT_UNKNOWN;
}
