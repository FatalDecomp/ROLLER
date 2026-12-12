#include "car_lights.h"
#include "car.h"           /* Car[], finished_car[] */
#include "3d.h"            /* game_frame, winner_mode */
#include "control.h"       /* race_started */
#include "engines.h"       /* CarEngines */
#include "moving.h"        /* replaytype */
#include "replay.h"        /* currentreplayframe */
#include "net_sim_seam.h"  /* net_puppet_car[] */

#include <math.h>
#include <string.h>

#define CAR_LIGHTS_NUM_CARS 16
/* Speed samples kept per car: one window plus the largest gap. */
#define CAR_LIGHTS_HISTORY  (CAR_LIGHTS_WINDOW_TICKS + CAR_LIGHTS_MAX_GAP_TICKS + 2)

typedef enum {
    CAR_LIGHTS_SOURCE_NONE = 0,   /* no state yet */
    CAR_LIGHTS_SOURCE_FLAG,       /* iEngineState == 6 */
    CAR_LIGHTS_SOURCE_SPEED       /* derived from the speed */
} eCarLightsSource;

typedef struct {
    int   iTick;
    float fSpeed;
} tCarLightsSample;

typedef struct {
    int              iSource;        /* eCarLightsSource of the state below */
    int              iLastTick;      /* tick of the last evaluation */
    bool             bHaveBrake;
    int              iLastBrakeTick; /* last tick the car was braking */
    bool             bOn;            /* answer of iLastTick */
    int              iSamples;
    tCarLightsSample aSamples[CAR_LIGHTS_HISTORY];  /* oldest first */
} tCarLightsState;

static tCarLightsState s_aState[CAR_LIGHTS_NUM_CARS];

bool car_lights_speed_says_braking(float fOldSpeed, float fNewSpeed, int iTicks,
                                   float fBrakeRatePerTick)
{
    if (iTicks <= 0 || !(fBrakeRatePerTick > 0.0f))
        return false;
    return fOldSpeed - fNewSpeed >= CAR_LIGHTS_BRAKE_FRACTION * fBrakeRatePerTick * (float)iTicks;
}

/* Speed lost per tick by Decelerate on a level track (control.c: base speed
 * minus pSpds[top gear] / (fDragCoefficient * 36) per call). */
static float car_lights_brake_rate(const tCar *pCar)
{
    int iDesign = pCar->byCarDesignIdx;
    if (iDesign < 0 || iDesign >= (int)(sizeof(CarEngines.engines) / sizeof(CarEngines.engines[0])))
        return 0.0f;
    const tCarEngine *pEngine = &CarEngines.engines[iDesign];
    if (pEngine->iNumGears <= 0 || !pEngine->pSpds || !(pEngine->fDragCoefficient > 0.0f))
        return 0.0f;
    return pEngine->pSpds[pEngine->iNumGears - 1] / (pEngine->fDragCoefficient * 36.0f);
}

/* Adds this tick's speed and applies the derived rule over the newest sample
 * that is at least CAR_LIGHTS_WINDOW_TICKS old. */
static bool car_lights_speed_sample(tCarLightsState *pState, int iTick, float fSpeed,
                                    float fBrakeRate)
{
    if (pState->iSamples > 0) {
        float fStep = fSpeed - pState->aSamples[pState->iSamples - 1].fSpeed;
        if (fStep > CAR_LIGHTS_MAX_SPEED_STEP || fStep < -CAR_LIGHTS_MAX_SPEED_STEP)
            pState->iSamples = 0;
    }
    if (pState->iSamples == CAR_LIGHTS_HISTORY) {
        memmove(&pState->aSamples[0], &pState->aSamples[1],
                (CAR_LIGHTS_HISTORY - 1) * sizeof(pState->aSamples[0]));
        --pState->iSamples;
    }
    pState->aSamples[pState->iSamples].iTick = iTick;
    pState->aSamples[pState->iSamples].fSpeed = fSpeed;
    ++pState->iSamples;

    for (int i = pState->iSamples - 2; i >= 0; i--) {
        int iSpan = iTick - pState->aSamples[i].iTick;
        if (iSpan >= CAR_LIGHTS_WINDOW_TICKS)
            return car_lights_speed_says_braking(pState->aSamples[i].fSpeed, fSpeed,
                                                 iSpan, fBrakeRate);
    }
    return false;
}

/* False where no light is shown (brake or hazard): the winner screen, the
 * grid before the start (race_started is set at game_frame 145, control.c;
 * replays are not gated on it), a finished car, a destroyed or exploding car
 * (byStatusFlags 4 set by dodamage, 2 when exploded), a car out of the race
 * (byLives negative). */
static bool car_lights_car_in_race(int iCarIdx, const tCar *pCar, bool bReplay)
{
    if (winner_mode)
        return false;
    if (!bReplay && !race_started)
        return false;
    if (finished_car[iCarIdx])
        return false;
    if ((pCar->byStatusFlags & 6) != 0 || (pCar->byLives & 0x80) != 0)
        return false;
    return true;
}

bool car_lights_hazard_phase_on(int iTick)
{
    int iPhase = iTick % CAR_LIGHTS_HAZARD_PERIOD_TICKS;
    if (iPhase < 0)
        iPhase += CAR_LIGHTS_HAZARD_PERIOD_TICKS;
    return iPhase < CAR_LIGHTS_HAZARD_PERIOD_TICKS / 2;
}

bool car_lights_hazard_on(int iCarIdx)
{
    if (iCarIdx < 0 || iCarIdx >= CAR_LIGHTS_NUM_CARS)
        return false;
    const tCar *pCar = &Car[iCarIdx];
    bool bReplay = replaytype == 2;
    if (!car_lights_car_in_race(iCarIdx, pCar, bReplay))
        return false;
    if (!(pCar->fHealth > 0.0f && pCar->fHealth < CAR_LIGHTS_HAZARD_HEALTH))
        return false;
    return car_lights_hazard_phase_on(bReplay ? currentreplayframe : game_frame);
}

bool car_lights_brake_on(int iCarIdx)
{
    if (iCarIdx < 0 || iCarIdx >= CAR_LIGHTS_NUM_CARS)
        return false;
    const tCar *pCar = &Car[iCarIdx];
    bool bReplay = replaytype == 2;
    if (!car_lights_car_in_race(iCarIdx, pCar, bReplay))
        return false;

    int iSource = (bReplay || net_puppet_car[iCarIdx]) ? CAR_LIGHTS_SOURCE_SPEED
                                                         : CAR_LIGHTS_SOURCE_FLAG;
    int iTick = bReplay ? currentreplayframe : game_frame;
    tCarLightsState *pState = &s_aState[iCarIdx];

    if (pState->iSource != iSource || iTick < pState->iLastTick ||
        iTick - pState->iLastTick > CAR_LIGHTS_MAX_GAP_TICKS) {
        memset(pState, 0, sizeof(*pState));
        pState->iSource = iSource;
    } else if (iTick == pState->iLastTick) {
        return pState->bOn;  /* already evaluated this tick (other views) */
    }

    bool bBraking;
    if (iSource == CAR_LIGHTS_SOURCE_FLAG)
        bBraking = pCar->iEngineState == 6;  /* set only by Decelerate */
    else
        bBraking = car_lights_speed_sample(pState, iTick, fabsf(pCar->fFinalSpeed),
                                           car_lights_brake_rate(pCar));
    if (bBraking) {
        pState->bHaveBrake = true;
        pState->iLastBrakeTick = iTick;
    }
    pState->bOn = pState->bHaveBrake && iTick - pState->iLastBrakeTick < CAR_LIGHTS_HOLD_TICKS;
    pState->iLastTick = iTick;
    return pState->bOn;
}
