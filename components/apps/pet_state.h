#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// Persistent state of the desktop pet. The pet never dies: fullness and mood only
// drift down slowly (real time) to a floor where it is merely sad.
typedef struct {
    uint8_t version;
    uint8_t fullness;   // 10..100
    uint8_t mood;       // 15..100
    uint8_t reserved;
    uint32_t last_ts;   // unix time of the last applied decay step (0 = never)
    uint32_t fed_count;
} pet_state_t;

enum { PET_FOOD_ONIGIRI = 0, PET_FOOD_FISH = 1, PET_FOOD_MOCHI = 2, PET_FOOD_COUNT };

/** Loads the state from NVS. Safe to call repeatedly; other functions call it when needed. */
void pet_state_init(void);
/** Copy of the state with the decay applied up to now. */
void pet_state_get(pet_state_t *out);
/** Feeds the pet (PET_FOOD_*); an unknown value is ignored. */
void pet_state_feed(uint8_t food);
/** Strokes the pet: +mood. */
void pet_state_pet(void);
/** Writes to NVS now when a write is pending. */
void pet_state_flush(void);
/** Serializes the blob for backup. Returns bytes written, 0 on failure. */
size_t pet_state_backup_get(void *buf, size_t cap);
/** Validates, sanitizes and applies a backup blob; schedules the NVS write. */
bool pet_state_backup_restore(const void *buf, size_t len);
/** Factory defaults (fullness 80, mood 70). */
void pet_state_reset(void);
/** Writes the JSON fragment "pet":{...} (no outer braces). Returns its length. */
int pet_state_diag(char *buf, size_t n);
