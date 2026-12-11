#ifndef CAR_LIGHTS_H
#define CAR_LIGHTS_H

/* Brake light state of the race cars, for the hardware renderer's lit car
 * atlases (the option g_bBrakeLights, off by default, checked by the caller).
 *
 * Render-only: reads Car[] and the race globals, writes only its own per-car
 * state, and uses no random numbers, so the simulation and network play are
 * unaffected. No SDL.
 *
 * Where a car is braking:
 *  - Cars simulated on this machine (a race, legacy network play, and the
 *    host's cars in the modern network mode): the direct flag. Every control
 *    step ends in Accelerate, Decelerate or FreeWheel (control.c humancar and
 *    autocar2), and only Decelerate sets iEngineState to 6.
 *  - Replays and the remote cars of a modern network client (puppets): the
 *    flag is not updated there (replay.c sets it to 8 once; the snapshot of a
 *    puppet does not carry it), so braking is derived from the speed: the
 *    car's speed falls over CAR_LIGHTS_WINDOW_TICKS ticks by at least
 *    CAR_LIGHTS_BRAKE_FRACTION of its braking rate per tick
 *    (pSpds[top] / (fDragCoefficient * 36), control.c Decelerate). Coasting
 *    loses about a seventh of that (FreeWheel divides by 256, not 36).
 * A light stays on CAR_LIGHTS_HOLD_TICKS ticks after the last braking tick,
 * so a single braking tick does not flicker.
 *
 * Ticks are game_frame (one per simulation tick) in a race and the replay
 * frame (currentreplayframe) in a replay. Every view of the same frame (main,
 * mirror, team-mate inset, both 2-player views) gets the same answer: the
 * state is evaluated once per tick and car. A tick count that goes back
 * (replay rewind, a new race, a network rollback) clears the car's state. */

#include <stdbool.h>

#define CAR_LIGHTS_HOLD_TICKS     6
#define CAR_LIGHTS_WINDOW_TICKS   6
#define CAR_LIGHTS_MAX_GAP_TICKS  4      /* larger jumps between samples clear the history */
#define CAR_LIGHTS_BRAKE_FRACTION 0.4f
/* Replay speeds are read with mask 0x2FF (replay.c, as in the original), so a
 * recorded speed of 256-511 comes back 256 too low. A step larger than this
 * between two samples is not a real change and clears the history. */
#define CAR_LIGHTS_MAX_SPEED_STEP 128.0f

/* True when car iCarIdx shows lit brake lights this tick. False on the
 * winner screen, on the grid before the start, after the car has finished,
 * and while it is destroyed or out of the race. The caller checks the option
 * (g_bBrakeLights) first; the state is only updated while it asks. */
bool car_lights_brake_on(int iCarIdx);

/* The derived rule on its own: true when the speed fell from fOldSpeed to
 * fNewSpeed over iTicks ticks by at least CAR_LIGHTS_BRAKE_FRACTION of
 * fBrakeRatePerTick per tick. Speeds are absolute values. */
bool car_lights_speed_says_braking(float fOldSpeed, float fNewSpeed, int iTicks,
                                   float fBrakeRatePerTick);

#endif /* CAR_LIGHTS_H */
