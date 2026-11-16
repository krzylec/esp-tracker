#include "pet_actor.h"
#include <stdlib.h>
#include "esp_random.h"
#include "pet_state.h"

#define WANDER_HALF_RANGE 55   // the pet is large (6x sprite), so it only strolls along the middle of the rug
#define MIN_WALK_PX 30
#define WALK_PX_S 40           // 5 px per 125 ms frame
#define WALK_PX_S_SAVER 10     // the saver ticks once a second: small calm steps
#define DT_MAX_MS 1000         // a stalled UI must not teleport the pet

#define WAIT_MIN_MS 1500
#define WAIT_MAX_MS 4000
#define SIT_MIN_MS 3000
#define SIT_MAX_MS 6000
#define P_WALK 60              // after a pause: percent walk, then percent sit, the rest pauses again
#define P_SIT 20

#define EAT_PREP_MS 350
#define BITE_MS 500
#define BITE_N 3
#define HAPPY_MS 1500
#define HOP_PX 18
#define YAWN_MS 1300
#define LIE_MS 800
#define STRETCH_MS 1300
#define BREATH_MS 1400         // slow breathing: sleep frames alternate this often

static const uint8_t BITE_PCT[BITE_N] = {66, 33, 0};  // food size left after each bite

static const uint8_t IDLE_SEQ[] = {PET_F_IDLE_A, PET_F_IDLE_A, PET_F_IDLE_A, PET_F_IDLE_A, PET_F_IDLE_B, PET_F_IDLE_B, PET_F_IDLE_B,
                                   PET_F_IDLE_B, PET_F_IDLE_A, PET_F_IDLE_A, PET_F_IDLE_A, PET_F_IDLE_A, PET_F_IDLE_B, PET_F_IDLE_B,
                                   PET_F_IDLE_B, PET_F_IDLE_B, PET_F_IDLE_A, PET_F_IDLE_A, PET_F_IDLE_A, PET_F_BLINK};
static const uint8_t HUNGRY_SEQ[] = {PET_F_HUNGRY_A, PET_F_HUNGRY_A, PET_F_HUNGRY_A, PET_F_HUNGRY_A, PET_F_HUNGRY_A,
                                     PET_F_HUNGRY_A, PET_F_HUNGRY_A, PET_F_HUNGRY_A, PET_F_HUNGRY_A, PET_F_HUNGRY_B};

static uint32_t rnd_range(uint32_t lo, uint32_t hi) { return lo + esp_random() % (hi - lo + 1); }

static void enter(pet_actor_t *a, pet_phase_t ph)
{
    a->phase = ph;
    a->t = 0;
}

static bool interruptible(const pet_actor_t *a)
{
    return a->phase == PH_WAIT || a->phase == PH_WALK || a->phase == PH_SIT;
}

static bool in_bed_sequence(const pet_actor_t *a)
{
    return a->phase == PH_TO_BED || a->phase == PH_YAWN || a->phase == PH_LIE || a->phase == PH_SLEEP;
}

static void start_wait(pet_actor_t *a)
{
    enter(a, PH_WAIT);
    a->dur = rnd_range(WAIT_MIN_MS, WAIT_MAX_MS);
}

static void start_sit(pet_actor_t *a)
{
    enter(a, PH_SIT);
    a->dur = rnd_range(SIT_MIN_MS, SIT_MAX_MS);
}

static void start_walk(pet_actor_t *a)
{
    const int lo = PET_ACT_CENTER_X - WANDER_HALF_RANGE, hi = PET_ACT_CENTER_X + WANDER_HALF_RANGE;
    int tx = lo + (int)(esp_random() % (uint32_t)(hi - lo + 1));
    if (abs(tx - a->x) < MIN_WALK_PX) tx = a->x + (a->x > PET_ACT_CENTER_X ? -1 : 1) * (MIN_WALK_PX + (int)rnd_range(0, 20));
    tx = tx < lo ? lo : (tx > hi ? hi : tx);
    if (tx == a->x) { start_wait(a); return; }
    a->target_x = tx;
    a->left = tx < a->x;
    enter(a, PH_WALK);
}

// Moves toward target_x; true when it got there.
static bool walk_to(pet_actor_t *a, uint32_t dt)
{
    int step = (int)(dt * (a->saver ? WALK_PX_S_SAVER : WALK_PX_S) / 1000);
    if (step < 1) step = 1;
    const int d = a->target_x - a->x;
    if (abs(d) <= step) { a->x = a->target_x; return true; }
    a->x += d > 0 ? step : -step;
    return false;
}

static void go_to_bed(pet_actor_t *a)
{
    if (a->x == PET_ACT_CENTER_X) { enter(a, PH_YAWN); return; }
    a->target_x = PET_ACT_CENTER_X;
    a->left = a->target_x < a->x;
    enter(a, PH_TO_BED);
}

static void wake_up(pet_actor_t *a)
{
    if (a->phase == PH_LIE || a->phase == PH_SLEEP) {
        a->left = false;
        enter(a, PH_STRETCH);
    } else {
        start_wait(a);  // never lay down: no stretch needed
    }
}

static void after_pause(pet_actor_t *a)
{
    const uint32_t r = esp_random() % 100;
    if (r < P_WALK) start_walk(a);
    else if (r < P_WALK + P_SIT) start_sit(a);
    else start_wait(a);
}

static uint8_t step_eat(pet_actor_t *a)
{
    const int b = (int)(a->t / BITE_MS);
    if (b >= BITE_N) { enter(a, PH_HAPPY); return PET_EV_ATE; }
    if (b == a->bite) return 0;
    a->bite = b;
    return PET_EV_BITE;
}

// One phase's progress. Lamp changes are honoured wherever the pet is not busy with a meal or a hop.
static uint8_t advance(pet_actor_t *a, uint32_t dt)
{
    if (a->lamp && in_bed_sequence(a)) { wake_up(a); return 0; }
    if (!a->lamp && interruptible(a)) { go_to_bed(a); return 0; }
    switch (a->phase) {
    case PH_WAIT:  if (a->t >= a->dur) after_pause(a); break;
    case PH_WALK:  if (walk_to(a, dt)) { if (esp_random() % 100 < P_SIT) start_sit(a); else start_wait(a); } break;
    case PH_SIT:   if (a->t >= a->dur) start_wait(a); break;
    case PH_EAT_PREP: if (a->t >= EAT_PREP_MS) { enter(a, PH_EAT); a->bite = -1; return step_eat(a); } break;
    case PH_EAT:   return step_eat(a);
    case PH_HAPPY: if (a->t >= HAPPY_MS) start_wait(a); break;
    case PH_TO_BED: if (walk_to(a, dt)) enter(a, PH_YAWN); break;
    case PH_YAWN:  if (a->t >= YAWN_MS) enter(a, PH_LIE); break;
    case PH_LIE:   if (a->t >= LIE_MS) enter(a, PH_SLEEP); break;
    case PH_STRETCH: if (a->t >= STRETCH_MS) start_wait(a); break;
    case PH_SLEEP: break;
    }
    return 0;
}

static pet_frame_t seq_frame(const pet_actor_t *a)
{
    return a->hungry ? (pet_frame_t)HUNGRY_SEQ[a->tick % sizeof(HUNGRY_SEQ)] : (pet_frame_t)IDLE_SEQ[a->tick % sizeof(IDLE_SEQ)];
}

static void build_pose(pet_actor_t *a)
{
    pet_pose_t *p = &a->pose;
    *p = (pet_pose_t){.frame = PET_F_IDLE_A, .x = a->x, .food = -1, .bite = -1};
    switch (a->phase) {
    case PH_WAIT:  p->frame = seq_frame(a); break;
    case PH_WALK:
    case PH_TO_BED: p->frame = (pet_frame_t)(PET_F_WALK_0 + (a->tick & 3)); p->left = a->left; p->moving = true; break;
    case PH_SIT:   p->frame = PET_F_SIT; p->left = a->left; break;
    case PH_EAT_PREP: p->food = a->food; p->food_pct = 100; break;
    case PH_EAT:
        p->frame = (pet_frame_t)(PET_F_EAT_A + (a->tick & 1));
        p->food = a->food;
        p->food_pct = a->bite >= 0 ? BITE_PCT[a->bite] : 100;
        p->bite = a->bite;
        p->bite_ms = a->bite >= 0 ? a->t - (uint32_t)a->bite * BITE_MS : 0;
        break;
    case PH_HAPPY:
        p->frame = (pet_frame_t)(PET_F_HAPPY_A + (a->tick & 1));
        p->dy = (a->tick & 1) ? -HOP_PX : 0;
        p->fx = PET_FX_HEART;
        p->fx_ms = a->t;
        break;
    case PH_YAWN:  p->frame = PET_F_YAWN; break;
    case PH_LIE:   p->frame = PET_F_LIE; break;
    case PH_SLEEP:
        p->frame = (pet_frame_t)(PET_F_SLEEP_A + ((a->t / BREATH_MS) & 1));
        p->fx = PET_FX_ZZ;
        p->fx_ms = a->t;
        break;
    case PH_STRETCH: p->frame = PET_F_STRETCH; break;
    }
}

void pet_actor_init(pet_actor_t *a, bool lamp_on, bool hungry, bool saver)
{
    *a = (pet_actor_t){.x = PET_ACT_CENTER_X, .target_x = PET_ACT_CENTER_X, .bite = -1, .food = -1,
                       .lamp = lamp_on, .hungry = hungry, .saver = saver};
    if (lamp_on) start_wait(a);
    else enter(a, PH_SLEEP);
    build_pose(a);
}

void pet_actor_set_lamp(pet_actor_t *a, bool on) { a->lamp = on; }
void pet_actor_set_hungry(pet_actor_t *a, bool hungry) { a->hungry = hungry; }
void pet_actor_set_saver(pet_actor_t *a, bool saver) { a->saver = saver; }

bool pet_actor_feed(pet_actor_t *a, int food)
{
    if (!a->lamp || !interruptible(a) || food < 0 || food >= PET_FOOD_COUNT) return false;
    a->food = food;
    a->bite = -1;
    a->left = false;
    enter(a, PH_EAT_PREP);
    return true;
}

bool pet_actor_pet(pet_actor_t *a)
{
    if (!a->lamp || !interruptible(a)) return false;
    a->left = false;
    enter(a, PH_HAPPY);
    return true;
}

bool pet_actor_asleep(const pet_actor_t *a) { return a->phase == PH_LIE || a->phase == PH_SLEEP; }

uint8_t pet_actor_step(pet_actor_t *a, uint32_t dt_ms)
{
    a->t += dt_ms > DT_MAX_MS ? DT_MAX_MS : dt_ms;
    a->tick++;
    const uint8_t ev = advance(a, dt_ms > DT_MAX_MS ? DT_MAX_MS : dt_ms);
    build_pose(a);
    return ev;
}
