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
    // Version 2 (appended; a 12-byte version 1 blob is migrated by length):
    uint8_t lamp_on;    // 1 = awake room, 0 = lights out and the pet sleeps
    uint8_t sched_last; // last scheduled lamp value seen: 0 night, 1 day, 2 unknown
    uint8_t skin;       // index into the generated skin table
    uint8_t reserved2;
    // Version 3 (appended; 12- and 16-byte blobs are migrated by length):
    uint8_t bg;         // index into the generated background table
    uint8_t motion_off; // 1 = static background (no parallax, no drift, no timer); 0 = motion on
    uint8_t reserved3;
    uint8_t reserved4;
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
/** Sets the lamp. manual = a touch (kept until the schedule next changes); false = the schedule did it. */
void pet_state_set_lamp(bool on, bool manual);
bool pet_state_lamp(void);
/** Stores the scheduled lamp value (0 night, 1 day; 2 or more = clock unknown, ignored) and returns the previous one. */
uint8_t pet_state_sched_exchange(uint8_t scheduled);
uint8_t pet_state_get_skin(void);
/** Selects a skin; an index outside pet_skin_count() is ignored. Takes effect when the Pet app next opens. */
void pet_state_set_skin(uint8_t skin);
uint8_t pet_state_get_bg(void);
/** Selects a background; an index outside pet_bg_count() is ignored. Takes effect when the Pet app next opens. */
void pet_state_set_bg(uint8_t bg);
/** Background motion (tilt parallax and ambient drift). Takes effect when the Pet app next opens. */
bool pet_state_get_motion(void);
void pet_state_set_motion(bool on);
/** Factory defaults (fullness 80, mood 70, lamp on); the chosen skin, background and motion are kept. */
void pet_state_reset(void);
/** Writes the JSON fragment "pet":{...} (no outer braces). Returns its length. */
int pet_state_diag(char *buf, size_t n);
