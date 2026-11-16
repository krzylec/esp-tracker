// Behaviour of the pet: wandering while the lamp is on; walking to bed, yawning, lying down and sleeping when it goes off;
// stretching on waking; eating (three bites) and a happy hop. Pure logic: no LVGL, no allocation. pet_app.c draws the pose.
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "pet_skins.h"

#define PET_ACT_CENTER_X 233   // bed spot and home position (screen px, centre of the sprite)

typedef enum { PET_FX_NONE, PET_FX_HEART, PET_FX_ZZ } pet_fx_t;

// What to draw this tick.
typedef struct {
    pet_frame_t frame;
    bool left;           // mirrored frame
    bool moving;         // walking: the app uses the faster frame period
    int x;               // sprite centre x
    int dy;              // hop offset (negative = up)
    pet_fx_t fx;
    uint32_t fx_ms;      // time since the effect began
    int food;            // PET_FOOD_* shown at the mouth, -1 = none
    int food_pct;        // its size, percent of full
    int bite;            // index of the bite being chewed, -1 = none
    uint32_t bite_ms;    // time since that bite began
} pet_pose_t;

enum { PET_EV_BITE = 1, PET_EV_ATE = 2 };  // step() result bits: a bite just happened / the meal is over (happy hop starts)

typedef enum {
    PH_WAIT, PH_WALK, PH_SIT,
    PH_EAT_PREP, PH_EAT, PH_HAPPY,
    PH_TO_BED, PH_YAWN, PH_LIE, PH_SLEEP, PH_STRETCH,
} pet_phase_t;

typedef struct {
    pet_phase_t phase;
    uint32_t t;          // ms in the phase
    uint32_t dur;        // planned length of WAIT / SIT
    uint32_t tick;
    int x, target_x;
    int bite;
    int food;
    bool lamp, hungry, saver, left;
    pet_pose_t pose;
} pet_actor_t;

/** Lamp off starts asleep in bed; lamp on starts in a pause at home. */
void pet_actor_init(pet_actor_t *a, bool lamp_on, bool hungry, bool saver);
void pet_actor_set_lamp(pet_actor_t *a, bool on);
void pet_actor_set_hungry(pet_actor_t *a, bool hungry);
void pet_actor_set_saver(pet_actor_t *a, bool saver);
/** Starts a meal. False (ignored) while the lamp is off or the pet is busy eating, hopping or waking. */
bool pet_actor_feed(pet_actor_t *a, int food);
/** Starts the happy hop. False while asleep, eating or already hopping. */
bool pet_actor_pet(pet_actor_t *a);
/** True once the pet is lying down (the app dims the buttons by the lamp, not by this). */
bool pet_actor_asleep(const pet_actor_t *a);
/** Advances by dt_ms (clamped) and refreshes the pose. Returns PET_EV_* bits. */
uint8_t pet_actor_step(pet_actor_t *a, uint32_t dt_ms);
static inline const pet_pose_t *pet_actor_pose(const pet_actor_t *a) { return &a->pose; }
