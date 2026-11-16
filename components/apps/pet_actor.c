#include "pet_actor.h"
#include <stdlib.h>
#include "esp_random.h"
#include "pet_state.h"

_Static_assert(PET_F_WALK_3 - PET_F_WALK_0 + 1 == PET_WALK_FRAMES, "walk frame count");

#define MIN_WALK_PX 30
#define WALK_PX_S_MAX 36       // cruising speed; ~3 px per 83 ms walking tick (PET_TICK_WALK_MS): fewer, larger steps = fewer display refreshes
#define WALK_PX_S_MIN 12       // first / last steps: slow enough to read as easing, never zero so the walk always ends
#define WALK_RAMP_PX 28        // distance over which the speed ramps up after the start and down before the stop
#define WALK_FRAME_MS 166      // legs advance every second walking tick: 4-frame cycle in 664 ms
#define FP_SHIFT 4             // walking position keeps 1/16 px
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
#define HOP_PX 22
#define HOP_MS 420             // one arc; the pet hops HOP_N times then settles until HAPPY_MS ends
#define HOP_N 2
#define HOP_AIR_FROM 200       // arc position (of 1024) between which the airborne frame shows
#define HOP_AIR_TO 824
#define FOOD_SHRINK_MS 220     // a bite takes this long to bite the food down
#define CHEW_MS 170            // chewing frames alternate this often
#define YAWN_MS 1300
#define LIE_MS 800
#define STRETCH_MS 1300
#define BREATH_MS 1400         // slow breathing: sleep frames alternate this often (half the sleep sine period)

#define FADE_MS 110            // default crossfade between two poses
#define FADE_WALK_MS 100       // idle <-> walk crossfade; leg frames of a walk cycle are cut hard (pet_view.c)
#define FADE_SLEEP_MS 450      // sleep breathing is slow
#define IDLE_BREATH_PX 2
#define IDLE_BREATH_MS 2800
#define SLEEP_BREATH_PX 3
#define SLEEP_BREATH_MS (2 * BREATH_MS)
#define IDLE_HOLD_MIN_MS 700   // tail position hold
#define IDLE_HOLD_MAX_MS 1600
#define HUNGRY_A_MIN_MS 1500
#define HUNGRY_A_MAX_MS 3200
#define HUNGRY_B_MIN_MS 250
#define HUNGRY_B_MAX_MS 450
#define BLINK_MS 220           // longer than the slow tick so a blink is never skipped
#define BLINK_MIN_MS 2200
#define BLINK_MAX_MS 5500

static const uint8_t BITE_PCT[BITE_N] = {66, 33, 0};  // food size left after each bite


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

static uint32_t idle_hold(const pet_actor_t *a)
{
    if (!a->hungry) return rnd_range(IDLE_HOLD_MIN_MS, IDLE_HOLD_MAX_MS);
    return a->idle_alt ? rnd_range(HUNGRY_B_MIN_MS, HUNGRY_B_MAX_MS) : rnd_range(HUNGRY_A_MIN_MS, HUNGRY_A_MAX_MS);
}

static void start_wait(pet_actor_t *a)
{
    enter(a, PH_WAIT);
    a->dur = rnd_range(WAIT_MIN_MS, WAIT_MAX_MS);
    a->idle_alt = false;
    a->idle_next = idle_hold(a);
    a->blink_at = rnd_range(BLINK_MIN_MS, BLINK_MAX_MS);
}

static void start_sit(pet_actor_t *a)
{
    enter(a, PH_SIT);
    a->dur = rnd_range(SIT_MIN_MS, SIT_MAX_MS);
}

static void start_walk(pet_actor_t *a)
{
    const int lo = PET_ACT_CENTER_X - PET_WANDER_HALF_RANGE, hi = PET_ACT_CENTER_X + PET_WANDER_HALF_RANGE;
    int tx = lo + (int)(esp_random() % (uint32_t)(hi - lo + 1));
    if (abs(tx - a->x) < MIN_WALK_PX) tx = a->x + (a->x > PET_ACT_CENTER_X ? -1 : 1) * (MIN_WALK_PX + (int)rnd_range(0, 20));
    tx = tx < lo ? lo : (tx > hi ? hi : tx);
    if (tx == a->x) { start_wait(a); return; }
    a->target_x = tx;
    a->start_x = a->x;
    a->left = tx < a->x;
    enter(a, PH_WALK);
}

// Moves toward target_x; true when it got there. Speed ramps linearly with the distance from the start and to the target,
// which is a quadratic ease-in / ease-out of the position. The saver ticks once a second and keeps constant small steps.
static bool walk_to(pet_actor_t *a, uint32_t dt)
{
    int v = WALK_PX_S_SAVER;
    if (!a->saver) {
        int ramp = abs(a->x - a->start_x);
        const int to_go = abs(a->target_x - a->x);
        if (to_go < ramp) ramp = to_go;
        if (ramp > WALK_RAMP_PX) ramp = WALK_RAMP_PX;
        v = WALK_PX_S_MIN + (WALK_PX_S_MAX - WALK_PX_S_MIN) * ramp / WALK_RAMP_PX;
    }
    int step = (int)(dt * (uint32_t)v * (1u << FP_SHIFT) / 1000);
    if (step < 1) step = 1;
    const int tfp = a->target_x << FP_SHIFT, d = tfp - a->x_fp;
    if (abs(d) <= step) {
        a->x_fp = tfp;
        a->x = a->target_x;
        return true;
    }
    a->x_fp += d > 0 ? step : -step;
    a->x = (a->x_fp + (1 << (FP_SHIFT - 1))) >> FP_SHIFT;
    return false;
}

static void go_to_bed(pet_actor_t *a)
{
    if (a->x == PET_ACT_CENTER_X) { enter(a, PH_YAWN); return; }
    a->target_x = PET_ACT_CENTER_X;
    a->start_x = a->x;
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

// Tail flick and blink at random moments (phase time based, so the cadence does not depend on the tick period).
static pet_frame_t idle_frame(pet_actor_t *a)
{
    if (a->t >= a->idle_next) {
        a->idle_alt = !a->idle_alt;
        a->idle_next = a->t + idle_hold(a);
    }
    if (!a->hungry && a->t >= a->blink_at) {
        if (a->t < a->blink_at + BLINK_MS) return PET_F_BLINK;
        a->blink_at = a->t + rnd_range(BLINK_MIN_MS, BLINK_MAX_MS);
    }
    if (a->hungry) return a->idle_alt ? PET_F_HUNGRY_B : PET_F_HUNGRY_A;
    return a->idle_alt ? PET_F_IDLE_B : PET_F_IDLE_A;
}

// Parabolic arc of HOP_N hops (slow at the top, fast near the ground); u is the position in one hop, 1/1024 units.
static int hop_dy(uint32_t t, bool *airborne)
{
    *airborne = false;
    if (t >= HOP_N * HOP_MS) return 0;
    const int u = (int)(t % HOP_MS * 1024 / HOP_MS);
    *airborne = u > HOP_AIR_FROM && u < HOP_AIR_TO;
    return -(HOP_PX * 4 * u * (1024 - u)) / (1024 * 1024);
}

static void pose_eat(pet_actor_t *a, pet_pose_t *p)
{
    p->frame = (pet_frame_t)(PET_F_EAT_A + ((a->t / CHEW_MS) & 1));
    p->fast = true;
    p->food = a->food;
    p->bite = a->bite;
    if (a->bite < 0) { p->food_pct = 100; return; }
    p->bite_ms = a->t - (uint32_t)a->bite * BITE_MS;
    const int from = a->bite > 0 ? BITE_PCT[a->bite - 1] : 100, to = BITE_PCT[a->bite];
    const int k = (int)(p->bite_ms < FOOD_SHRINK_MS ? p->bite_ms : FOOD_SHRINK_MS);
    p->food_pct = from + (to - from) * k / FOOD_SHRINK_MS;  // the food is bitten down, not swapped
}

static void pose_happy(pet_actor_t *a, pet_pose_t *p)
{
    bool air;
    p->dy = hop_dy(a->t, &air);
    p->frame = air ? PET_F_HAPPY_B : PET_F_HAPPY_A;
    p->fast = a->t < HAPPY_MS;
    p->fx = PET_FX_HEART;
    p->fx_ms = a->t;
}

static void pose_sleep(pet_actor_t *a, pet_pose_t *p)
{
    p->frame = (pet_frame_t)(PET_F_SLEEP_A + ((a->t / BREATH_MS) & 1));
    p->fx = PET_FX_ZZ;
    p->fx_ms = a->t;
    p->breath_px = SLEEP_BREATH_PX;
    p->breath_ms = SLEEP_BREATH_MS;
    p->fade_ms = FADE_SLEEP_MS;
}

static void build_pose(pet_actor_t *a)
{
    pet_pose_t *p = &a->pose;
    *p = (pet_pose_t){.frame = PET_F_IDLE_A, .x = a->x, .fade_ms = FADE_MS, .food = -1, .bite = -1, .phase_ms = a->t, .food_opa = 255};
    switch (a->phase) {
    case PH_WAIT:
        p->frame = idle_frame(a);
        p->left = a->left;
        p->breath_px = IDLE_BREATH_PX;
        p->breath_ms = IDLE_BREATH_MS;
        break;
    case PH_WALK:
    case PH_TO_BED:
        p->frame = (pet_frame_t)(PET_F_WALK_0 + ((a->t / WALK_FRAME_MS) % PET_WALK_FRAMES));
        p->left = a->left;
        p->moving = p->fast = true;
        p->fade_ms = FADE_WALK_MS;
        break;
    case PH_SIT:
        p->frame = PET_F_SIT;
        p->left = a->left;
        p->breath_px = IDLE_BREATH_PX;
        p->breath_ms = IDLE_BREATH_MS;
        break;
    case PH_EAT_PREP:
        p->food = a->food;
        p->food_pct = 100;
        p->food_opa = (uint8_t)(a->t >= EAT_PREP_MS ? 255 : a->t * 255 / EAT_PREP_MS);
        p->fast = true;
        break;
    case PH_EAT:     pose_eat(a, p); break;
    case PH_HAPPY:   pose_happy(a, p); break;
    case PH_YAWN:    p->frame = PET_F_YAWN; break;
    case PH_LIE:     p->frame = PET_F_LIE; break;
    case PH_SLEEP:   pose_sleep(a, p); break;
    case PH_STRETCH: p->frame = PET_F_STRETCH; break;
    }
    if (a->saver) {  // the saver ticks once a second: no bob, no crossfade, just calm frames
        p->breath_px = 0;
        p->fade_ms = 0;
        p->fast = false;
    }
}

void pet_actor_init(pet_actor_t *a, bool lamp_on, bool hungry, bool saver)
{
    *a = (pet_actor_t){.x = PET_ACT_CENTER_X, .x_fp = PET_ACT_CENTER_X << FP_SHIFT, .start_x = PET_ACT_CENTER_X, .target_x = PET_ACT_CENTER_X, .bite = -1, .food = -1,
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
    if (dt_ms > DT_MAX_MS) dt_ms = DT_MAX_MS;
    a->t += dt_ms;
    const uint8_t ev = advance(a, dt_ms);
    build_pose(a);
    return ev;
}
