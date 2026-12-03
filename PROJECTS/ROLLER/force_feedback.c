#include "force_feedback.h"
#include "3d.h"
#include "car.h"
#include "frontend.h"
#include "func2.h"
#include "loadtrak.h"
#include "moving.h"
#include "net_sim_seam.h"
#include "roller.h"
#include "rollerinput.h"
#include "snapshot.h"
#include "sound.h"
#include <math.h>
#include <stdlib.h>
#include <string.h>
//-------------------------------------------------------------------------------------------------

// Rumble for the local players' cars.
//
// Discrete car events (collisions, walls, landings, explosions) arrive through
// ForceFeedbackCarSound, called at the start of sfxpend() with the car and the impact sized
// volume before sfxpend clamps it. Continuous effects (engine, road, tyre slip, gear shifts, the
// Brazilian MAYTE boost) are read from the player's car once per frame in ForceFeedbackUpdate.
// Nothing here writes game state or draws random numbers.
//
// Every rumble command lasts FF_COMMAND_MS, so a pad stops on its own when the game stops sending,
// as long as SDL still pumps events (SDL applies the expiry in SDL_UpdateJoysticks). A command is
// sent when a level moved by more than FF_CHANGE_EPSILON (at most every FF_SEND_FLOOR_MS), to
// renew a running effect every FF_REFRESH_MS, and a drop to zero at once.
//
// All strengths and durations below are starting values; how they feel is unverified.

#define FF_PLAYERS            2
#define FF_MAX_DEVICES        16
#define FF_MAX_ACTIVE         8
#define FF_COMMAND_MS         150
#define FF_SEND_FLOOR_MS      40
#define FF_REFRESH_MS         100
#define FF_CHANGE_EPSILON     0.02f
#define FF_TICK_TIMEOUT_MS    200   // no simulated tick for this long: the race is not running
#define FF_EXPLOSION_COOLDOWN_MS 2000
#define FF_ROAD_MIN_SPEED     90.0f   // fFinalSpeed units; mph = fFinalSpeed / 3 (func2.c speedometer)
#define FF_SPEED_FULL         300.0f
#define FF_SLIP_THRESHOLD     400     // the skid sound starts above this yaw difference (sound.c enginesound)
#define FF_SLIP_FULL          1600
#define FF_BOOST_JUMP         300.0f  // the Brazilian MAYTE boost adds 400 to fSpeedOverflow (control.c)
#define FF_DAMAGED_HEALTH     66.0f   // the engine sound gets rougher below this health (sound.c enginesound)
#define FF_WHEEL_EFFECT_MS    150     // every wheel effect ends on its own unless the game renews it
#define FF_WHEEL_TRACE_CALLS  24      // effect calls logged per device and run
#define FF_WHEEL_TEST_MS      200     // TEST pushes right, then left, for this long each
#define FF_WHEEL_LEVEL_STEP   655     // a level or coefficient change below this (2 % of 32767) is not resent
#define FF_WHEEL_SAT_STEP     1311    // a saturation change below this (2 % of 65535) is not resent
#define FF_IMPACT_SIDE_SPEED  20.0f   // a sideways velocity change above this gives an impact a side
// The wheel's forces as shares of the torque budget A (ForceFeedbackWheelBudget). All UNVERIFIED
// starting values. The budget scaler keeps the sum at or below A when they add up to more.
#define FF_WHEEL_SHARE_SPRING 0.55f   // cornering spring at Cornering 7
#define FF_WHEEL_SHARE_DAMPER 0.10f   // damper at Damping 7
#define FF_WHEEL_SHARE_IMPACT 0.45f   // impact push, or the shake of an impact without a side
#define FF_WHEEL_SHARE_VIBE   0.10f   // tyre slip and landing vibration
#define FF_WHEEL_DAMPER_COEF  0.10f   // the damper's coefficient, a share of 0x7FFF
// The commanded cornering (speed x steering factor x steering lock, control.c updatecar2) that
// makes a full cornering spring: the full lock of a car with lock 100 at speed 360. UNVERIFIED.
#define FF_WHEEL_A_REF        36000.0f
// The share of the lock at which the cornering spring's force reaches its saturation (the
// coefficient is saturation / knee, at most 1.0 = 0x7FFF, so at large saturations the knee moves
// out to the saturation itself). The game treats the whole axis travel as full lock, so a linear
// spring up to full lock is weak where a wheel is held. UNVERIFIED tuning value.
#define FF_WHEEL_SPRING_KNEE  0.20f
// The smallest cornering spring (as a share of the full one), so the wheel is not completely free
// at standstill and in the air. Comfort, not physics; UNVERIFIED.
#define FF_WHEEL_MIN_SPRING   0.03f
#define FF_WHEEL_SLIP_PERIOD_MS  25   // UNVERIFIED
#define FF_WHEEL_BURST_PERIOD_MS 40   // landings and impacts without a side
// Opening and closing the haptic device (ForceFeedbackWheels).
#define FF_WHEEL_OPEN_TRIES      8    // failed opens before the wheel is given up until a reset
#define FF_WHEEL_RETRY_MS        250  // between two open tries
#define FF_WHEEL_REOPEN_MS       100  // no open sooner than this after a close or a failed open,
#define FF_WHEEL_REOPEN_FRAMES   2    // nor in fewer frames (SDL's joystick poll re-acquires the device)
#define FF_WHEEL_ZERO_CLOSE_MS   1000 // strength or Rumble at 0 this long closes the device
// The first open in a race waits until the race gate has been open this long and for this many
// frames (past the loading, countdown start and fade in), and the input layer's devices have been
// pumped by SDL this many frames since they were last reopened. UNVERIFIED values.
#define FF_WHEEL_SETTLE_FRAMES   10
#define FF_WHEEL_SETTLE_MS       500
#define FF_WHEEL_DEVICES_FRAMES  2

//-------------------------------------------------------------------------------------------------

typedef enum
{
  FF_EVENT_CONTACT,
  FF_EVENT_WALL,
  FF_EVENT_LANDING,
  FF_EVENT_HEAVY,
  FF_EVENT_EXPLOSION,
  FF_EVENT_GEAR,
  FF_EVENT_BOOST,
  FF_EVENT_TEST,
  FF_EVENT_COUNT
} eForceFeedbackEvent;

typedef struct
{
  int iEffect;        // eForceFeedbackEffect, or -1 for the TEST pulse
  float fLowMin;      // low (heavy) motor at magnitude 0
  float fLowMax;      // low motor at magnitude 1
  float fHighMin;     // high (light) motor at magnitude 0
  float fHighMax;
  uint32 uiMsMin;     // duration at magnitude 0
  uint32 uiMsMax;     // duration at magnitude 1
  bool bDecay;        // falls linearly to 0 over the duration, else held
} tForceFeedbackEventInfo;

typedef struct
{
  int iEvent;
  float fLow;
  float fHigh;
  uint64 ullStartMs;
  uint32 uiDurationMs;
} tForceFeedbackActive;

#if defined(FF_WHEEL_SUPPORTED)
// What the wheel reads from the player's car each frame (ForceFeedbackObserveWheel). Sides are
// +1 toward the game's left steering, -1 toward its right, 0 unknown.
typedef struct
{
  float fCoef;                           // cornering spring 0..1, before the minimum; 0 while the
                                         // steering does not move the car
  float fSat;                            // its saturation 0..1 (the grip limit), at most fCoef
  float fSkid;                           // 0..1, the skid sound's volume over its full scale
  int iSlip;                             // nYaw - nActualYaw, -8192..8192 units
  int iJump;                             // iJumpMomentum, the spin after a hit
  bool bLateralKnown;
  float fLastLateral;                    // fFinalSpeed x sin(nActualYaw - nYaw) at the last frame
  int iLateralSide;                      // side of its change since the last frame
  int iPendingWallSide;                  // side of the queued wall hit, read in sfxpend
  int iImpactSide;                       // side of the last contact or wall impact
} tForceFeedbackWheelInput;
#endif

typedef struct
{
  float afPending[FF_EVENT_COUNT];       // magnitude 0..1 of events queued since the last frame
  bool abPending[FF_EVENT_COUNT];
  tForceFeedbackActive aActive[FF_MAX_ACTIVE];
  int iNumActive;
  int iCar;                              // car observed last frame, -1 none
  int iLastGear;
  float fLastSpeedOverflow;
  uint64 ullLastExplosionMs;
  float fLow;                            // levels mixed this frame
  float fHigh;
  // Read from the car this frame (ForceFeedbackObserveCar).
  bool bObserved;
  bool bRoad;
  float fRpm;                            // 0..1, below 0 when the engine is off or the car dead
  float fSlip;
#if defined(FF_WHEEL_SUPPORTED)
  tForceFeedbackWheelInput wheel;
#endif
} tForceFeedbackPlayer;

#if defined(FF_WHEEL_SUPPORTED)
typedef enum
{
  FF_SLOT_SPRING,
  FF_SLOT_DAMPER,
  FF_SLOT_PUSH,
  FF_SLOT_VIBE,
  FF_SLOT_COUNT
} eForceFeedbackSlot;

typedef struct
{
  int iId;                               // the effect's id on the device, -1 none
  int iVariant;                          // the direction encoding it was made with
  bool bRunning;
  bool bUnusable;                        // the device takes no variant of it
  int iA;                                // the parameters last sent
  int iB;
  uint64 ullLastMs;
} tForceFeedbackSlot;

// The forces wanted on a wheel this frame, as shares of the device's range (0..1).
typedef struct
{
  float fSpringSat;                      // the coefficient follows from it (FF_WHEEL_SPRING_KNEE)
  float fDamperSat;
  float fPush;                           // signed: the sign is the device's direction
  float fVibe;
  int iPeriod;                           // ms
} tForceFeedbackWheelForces;

// The live values of player 1's wheel for the overlay readout.
typedef struct
{
  bool bValid;
  float fSpringSat;                      // spring saturation sent, share of the device's range
  float fKnee;                           // share of the lock where the spring force reaches it
  int iSlip;                            // units
  float fPush;                           // share of the budget, + toward the game's left
} tForceFeedbackWheelReadout;

typedef struct
{
  SDL_Haptic *pHaptic;                   // NULL when closed
  SDL_JoystickID joyId;
  uint32 uiFeatures;
  int iCalls;                            // effect calls logged so far
  bool bParked;                          // open, own effects stopped, autocentre back on
  char szName[128];
  tForceFeedbackSlot aSlots[FF_SLOT_COUNT];
} tForceFeedbackWheel;

// What decides a player's next open (ForceFeedbackWheelTryOpen).
typedef struct
{
  SDL_JoystickID joyLastGood;            // the entry that opened last for this player, 0 none
  int iTries;                            // failed opens since the last open or reset
  uint64 ullNextTryMs;                   // no open before this
  bool bGaveUp;                          // FF_WHEEL_OPEN_TRIES failed: no more tries until a reset
  bool bEngaged;                         // the gate was open last frame
  uint32 uiEngagedFrame;                 // frame and time the gate last opened
  uint64 ullEngagedMs;
} tForceFeedbackWheelLife;
#endif

typedef struct
{
  SDL_Joystick *pJoystick;               // the joystick the capability was read for
  bool bCapsKnown;
  bool bRumble;                          // reports rumble and is not a force feedback device
  bool bRunning;
  bool bFailLogged;
  float fLow;
  float fHigh;
  uint64 ullLastMs;
} tForceFeedbackChannel;

//-------------------------------------------------------------------------------------------------

bool g_bForceFeedbackEnabled = false;
int g_iForceFeedbackRumble = FF_RUMBLE_DEFAULT;
int g_aiForceFeedbackEffectLevel[FF_EFFECT_COUNT] = {
  FF_LEVEL_DEFAULT, FF_LEVEL_DEFAULT, FF_LEVEL_DEFAULT, FF_LEVEL_DEFAULT,
  FF_LEVEL_DEFAULT, FF_LEVEL_DEFAULT, FF_LEVEL_DEFAULT
};

bool g_bForceFeedbackWheel = false;
int g_iForceFeedbackWheelStrength = FF_WHEEL_STRENGTH_DEFAULT;
int g_iForceFeedbackWheelCornering = FF_WHEEL_CORNERING_DEFAULT;
int g_iForceFeedbackWheelDamping = FF_WHEEL_DAMPING_DEFAULT;
bool g_bForceFeedbackWheelInvert = false;

static tForceFeedbackPlayer s_aPlayers[FF_PLAYERS];
#if defined(FF_WHEEL_SUPPORTED)
static tForceFeedbackWheel s_aWheels[FF_PLAYERS];
static tForceFeedbackWheelLife s_aWheelLife[FF_PLAYERS];
static bool s_bHapticStarted = false;
static tForceFeedbackWheelReadout s_wheelReadout;
static uint32 s_uiFrame = 0;                 // ForceFeedbackUpdate calls
static bool s_bWheelClosedOnce = false;      // a haptic device was closed (or failed to open)
static uint32 s_uiLastCloseFrame = 0;
static uint64 s_ullLastCloseMs = 0;
static uint64 s_ullWheelZeroSinceMs = 0;     // strength or Rumble at 0 since, 0 when not
static uint32 s_uiHapticStartFrame = 0;      // frame SDL_INIT_HAPTIC was started in
static uint32 s_uiDevicesFrame = 0;          // frame the input layer last closed its devices
#endif
static bool s_bWheelOffForRun = false;
static bool s_bWheelTestActive = false;
static uint64 s_ullWheelTestStartMs = 0;
static tForceFeedbackChannel s_aChannels[FF_MAX_DEVICES];
static tForceFeedbackActive s_test;
static bool s_bTestActive = false;
static bool s_bInitialized = false;
static int s_iLastGameFrame = 0;
static uint64 s_ullLastTickMs = 0;

static const char *s_aszEffectLabels[FF_EFFECT_COUNT] = {
  "Impacts", "Landings", "Engine", "Road", "Tyre slip", "Gear shifts", "Boost"
};

static const char *s_aszEffectKeys[FF_EFFECT_COUNT] = {
  "ForceFeedbackImpacts", "ForceFeedbackLandings", "ForceFeedbackEngine", "ForceFeedbackRoad",
  "ForceFeedbackTyres", "ForceFeedbackGears", "ForceFeedbackBoost"
};

static const tForceFeedbackEventInfo s_aEventInfo[FF_EVENT_COUNT] = {
  // effect               low min/max   high min/max  ms min/max  decay
  { FF_EFFECT_IMPACTS,    0.30f, 1.00f, 0.20f, 0.70f, 120, 250, true  }, // FF_EVENT_CONTACT
  { FF_EFFECT_IMPACTS,    0.25f, 1.00f, 0.20f, 0.60f, 120, 250, true  }, // FF_EVENT_WALL
  { FF_EFFECT_LANDINGS,   0.10f, 0.90f, 0.00f, 0.30f, 150, 250, true  }, // FF_EVENT_LANDING
  { FF_EFFECT_IMPACTS,    0.80f, 0.80f, 0.60f, 0.60f, 300, 300, true  }, // FF_EVENT_HEAVY
  { FF_EFFECT_IMPACTS,    1.00f, 1.00f, 1.00f, 1.00f, 700, 700, true  }, // FF_EVENT_EXPLOSION
  { FF_EFFECT_GEARS,      0.00f, 0.00f, 0.15f, 0.15f,  40,  40, false }, // FF_EVENT_GEAR
  { FF_EFFECT_BOOST,      0.50f, 0.50f, 0.30f, 0.30f, 400, 400, true  }, // FF_EVENT_BOOST
  { -1,                   0.60f, 0.60f, 0.60f, 0.60f, 300, 300, false }  // FF_EVENT_TEST
};

//-------------------------------------------------------------------------------------------------

static float ForceFeedbackClamp01(float fValue)
{
  if (fValue < 0.0f)
    return 0.0f;
  if (fValue > 1.0f)
    return 1.0f;
  return fValue;
}

//-------------------------------------------------------------------------------------------------

static int ForceFeedbackClampLevel(int iLevel)
{
  if (iLevel < 0)
    return 0;
  if (iLevel > FF_LEVEL_MAX)
    return FF_LEVEL_MAX;
  return iLevel;
}

//-------------------------------------------------------------------------------------------------

static float ForceFeedbackMax(float fA, float fB)
{
  return fA > fB ? fA : fB;
}

//-------------------------------------------------------------------------------------------------

static void ForceFeedbackResetPlayer(tForceFeedbackPlayer *pPlayer)
{
  memset(pPlayer, 0, sizeof(*pPlayer));
  pPlayer->iCar = -1;
}

//-------------------------------------------------------------------------------------------------

static void ForceFeedbackInit(void)
{
  if (s_bInitialized)
    return;

  s_bInitialized = true;
  for (int i = 0; i < FF_PLAYERS; ++i)
    ForceFeedbackResetPlayer(&s_aPlayers[i]);
  memset(s_aChannels, 0, sizeof(s_aChannels));
  s_bTestActive = false;
}

//-------------------------------------------------------------------------------------------------

// The local player (0 or 1) driving iCarIdx, or -1 for any other car.
static int ForceFeedbackPlayerForCar(int iCarIdx)
{
  if (iCarIdx < 0 || iCarIdx >= MAX_CARS)
    return -1;
  if (iCarIdx == player1_car)
    return 0;
  if (player_type == 2 && iCarIdx == player2_car)
    return 1;
  return -1;
}

//-------------------------------------------------------------------------------------------------

static int ForceFeedbackPlayerCar(int iPlayer)
{
  int iCar = iPlayer == 0 ? player1_car : player2_car;

  if (iPlayer == 1 && player_type != 2)
    return -1;
  if (iCar < 0 || iCar >= numcars || iCar >= MAX_CARS)
    return -1;
  if (!human_control[iCar])
    return -1;
  return iCar;
}

//-------------------------------------------------------------------------------------------------

static void ForceFeedbackQueue(int iPlayer, int iEvent, float fMagnitude)
{
  tForceFeedbackPlayer *pPlayer = &s_aPlayers[iPlayer];

  fMagnitude = ForceFeedbackClamp01(fMagnitude);
  if (!pPlayer->abPending[iEvent] || fMagnitude > pPlayer->afPending[iEvent])
    pPlayer->afPending[iEvent] = fMagnitude;
  pPlayer->abPending[iEvent] = true;
}

//-------------------------------------------------------------------------------------------------

// Square root of the volume over its full scale, so a small hit is still felt.
static float ForceFeedbackVolumeMagnitude(int iVolume, float fFullScale)
{
  float fRatio = (float)iVolume / fFullScale;

  return sqrtf(ForceFeedbackClamp01(fRatio));
}

//-------------------------------------------------------------------------------------------------

#if defined(FF_WHEEL_SUPPORTED)
// The side a wall hit pushes the wheel (+1 toward the game's left steering, -1 right, 0 unknown),
// read from the car as sfxpend gets the wall sound. hitleft and hitright (control.c) play it
// before they write the car's new travel direction and heading. hitleft (wall on the track's
// left, +y) sounds only while the car moves into that wall in the wall's frame, hitright only while
// fFinalSpeed x sin(nActualYaw) < 0 (VERIFIED in control.c). So the sign of the speed toward the
// track's left gives the wall's side on the track; for a slanted wall the two frames can differ, so
// a wrong side is possible near zero (INFERRED). cos(nYaw) turns the track's left into the car's
// left. Both functions turn the heading toward the reflected travel direction, away from the wall,
// so the push is away from the wall. landontrack plays the same sample for walls hit in the air,
// where the car is not on the ground: no side then. Read only.
static int ForceFeedbackWallPushSide(const tCar *pCar)
{
  float fToTrackLeft;
  float fHeadingX;

  if (pCar->iControlType != 3 || pCar->nCurrChunk < 0)
    return 0;

  fToTrackLeft = pCar->fFinalSpeed * sinf(ANGLE_TO_RADIANS(pCar->nActualYaw & 0x3FFF));
  fHeadingX = cosf(ANGLE_TO_RADIANS(pCar->nYaw & 0x3FFF));
  if (fToTrackLeft == 0.0f || fHeadingX == 0.0f)
    return 0;
  // The wall is on the car's left when both signs agree: push to the right.
  return (fToTrackLeft > 0.0f) == (fHeadingX > 0.0f) ? -1 : 1;
}
#endif

//-------------------------------------------------------------------------------------------------

void ForceFeedbackCarSound(int iSampleIdx, int iCarIdx, int iVolume)
{
  int iPlayer;

  // Queue only: no game state is touched here. Network re-simulation and replay playback
  // repeat sounds that were already felt or never happened to a player.
  if (net_sim_replaying || replaytype == 2)
    return;

  iPlayer = ForceFeedbackPlayerForCar(iCarIdx);
  if (iPlayer < 0)
    return;

  // The raw volumes are the sound sites' own impact scaling (control.c, colision.c).
  switch (iSampleIdx) {
    case SOUND_SAMPLE_FENDER:
    case SOUND_SAMPLE_FENDER2:
      ForceFeedbackQueue(iPlayer, FF_EVENT_CONTACT, ForceFeedbackVolumeMagnitude(iVolume, 65536.0f));
      break;
    case SOUND_SAMPLE_WALL1:
    case SOUND_SAMPLE_BANK: {
      float fMagnitude = ForceFeedbackVolumeMagnitude(iVolume, 98304.0f);
#if defined(FF_WHEEL_SUPPORTED)
      tForceFeedbackPlayer *pPlayer = &s_aPlayers[iPlayer];

      // The side of the strongest wall hit queued this frame.
      if (!pPlayer->abPending[FF_EVENT_WALL] || fMagnitude >= pPlayer->afPending[FF_EVENT_WALL])
        pPlayer->wheel.iPendingWallSide = iSampleIdx == SOUND_SAMPLE_WALL1 ? ForceFeedbackWallPushSide(&Car[iCarIdx]) : 0;
#endif
      ForceFeedbackQueue(iPlayer, FF_EVENT_WALL, fMagnitude);
      break;
    }
    case SOUND_SAMPLE_LIGHTLAN:
    case SOUND_SAMPLE_LANDSKID:
      ForceFeedbackQueue(iPlayer, FF_EVENT_LANDING, ForceFeedbackVolumeMagnitude(iVolume, 65536.0f));
      break;
    case SOUND_SAMPLE_ROOF:
    case SOUND_SAMPLE_BIGCRASH:
      ForceFeedbackQueue(iPlayer, FF_EVENT_HEAVY, 1.0f);
      break;
    case SOUND_SAMPLE_EXPLO:
      ForceFeedbackQueue(iPlayer, FF_EVENT_EXPLOSION, 1.0f);
      break;
    default:
      break;
  }
}

//-------------------------------------------------------------------------------------------------

// The factor an effect is scaled by: its own level / 7 times master rumble / 10.
static float ForceFeedbackEffectFactor(int iEffect)
{
  float fMaster = (float)ForceFeedbackClampLevel(g_iForceFeedbackRumble) / (float)FF_LEVEL_MAX;

  if (iEffect < 0 || iEffect >= FF_EFFECT_COUNT)
    return fMaster;
  return fMaster * (float)ForceFeedbackClampLevel(g_aiForceFeedbackEffectLevel[iEffect]) / (float)FF_LEVEL_DEFAULT;
}

//-------------------------------------------------------------------------------------------------

static void ForceFeedbackMakeActive(tForceFeedbackActive *pActive, int iEvent, float fMagnitude, uint64 ullNowMs)
{
  const tForceFeedbackEventInfo *pInfo = &s_aEventInfo[iEvent];

  fMagnitude = ForceFeedbackClamp01(fMagnitude);
  pActive->iEvent = iEvent;
  pActive->fLow = pInfo->fLowMin + (pInfo->fLowMax - pInfo->fLowMin) * fMagnitude;
  pActive->fHigh = pInfo->fHighMin + (pInfo->fHighMax - pInfo->fHighMin) * fMagnitude;
  pActive->ullStartMs = ullNowMs;
  pActive->uiDurationMs = pInfo->uiMsMin + (uint32)((float)(pInfo->uiMsMax - pInfo->uiMsMin) * fMagnitude);
  if (pActive->uiDurationMs == 0)
    pActive->uiDurationMs = 1;
}

//-------------------------------------------------------------------------------------------------

static void ForceFeedbackStart(tForceFeedbackPlayer *pPlayer, int iEvent, float fMagnitude, uint64 ullNowMs)
{
  int iSlot = pPlayer->iNumActive;

  if (ForceFeedbackEffectFactor(s_aEventInfo[iEvent].iEffect) <= 0.0f)
    return;

  if (iSlot >= FF_MAX_ACTIVE) {
    // The oldest effect makes room.
    memmove(&pPlayer->aActive[0], &pPlayer->aActive[1], sizeof(pPlayer->aActive[0]) * (FF_MAX_ACTIVE - 1));
    iSlot = FF_MAX_ACTIVE - 1;
  } else {
    ++pPlayer->iNumActive;
  }
  ForceFeedbackMakeActive(&pPlayer->aActive[iSlot], iEvent, fMagnitude, ullNowMs);
}

//-------------------------------------------------------------------------------------------------

// The envelope 0..1 of an effect at ullNowMs; below 0 when it has ended.
static float ForceFeedbackEnvelope(const tForceFeedbackActive *pActive, uint64 ullNowMs)
{
  uint64 ullElapsed = ullNowMs - pActive->ullStartMs;

  if (ullElapsed >= (uint64)pActive->uiDurationMs)
    return -1.0f;
  if (!s_aEventInfo[pActive->iEvent].bDecay)
    return 1.0f;
  return 1.0f - (float)ullElapsed / (float)pActive->uiDurationMs;
}

//-------------------------------------------------------------------------------------------------

// Mixes the running effects of a player into its levels (the strongest per motor, a sum would
// only saturate) and drops the ended ones.
static void ForceFeedbackMixActive(tForceFeedbackPlayer *pPlayer, uint64 ullNowMs)
{
  int iKept = 0;

  for (int i = 0; i < pPlayer->iNumActive; ++i) {
    const tForceFeedbackActive *pActive = &pPlayer->aActive[i];
    float fEnvelope = ForceFeedbackEnvelope(pActive, ullNowMs);
    float fFactor;

    if (fEnvelope < 0.0f)
      continue;

    fFactor = fEnvelope * ForceFeedbackEffectFactor(s_aEventInfo[pActive->iEvent].iEffect);
    pPlayer->fLow = ForceFeedbackMax(pPlayer->fLow, pActive->fLow * fFactor);
    pPlayer->fHigh = ForceFeedbackMax(pPlayer->fHigh, pActive->fHigh * fFactor);
    if (iKept != i)
      pPlayer->aActive[iKept] = *pActive;
    ++iKept;
  }
  pPlayer->iNumActive = iKept;
}

//-------------------------------------------------------------------------------------------------

static void ForceFeedbackHold(tForceFeedbackPlayer *pPlayer, int iEffect, float fLow, float fHigh)
{
  float fFactor = ForceFeedbackEffectFactor(iEffect);

  pPlayer->fLow = ForceFeedbackMax(pPlayer->fLow, fLow * fFactor);
  pPlayer->fHigh = ForceFeedbackMax(pPlayer->fHigh, fHigh * fFactor);
}

//-------------------------------------------------------------------------------------------------

// The tyre slip 0..1 from the difference between the car's heading and its direction of travel,
// the same quantity the skid sound uses (sound.c enginesound).
static float ForceFeedbackTyreSlip(const tCar *pCar)
{
  int iYaw = pCar->nYaw;
  int iActualYaw = pCar->nActualYaw;
  int iDifference = iYaw - iActualYaw + (iYaw - iActualYaw < 0 ? 0x4000 : 0);
  float fSlip;

  if (iDifference > 0x2000)
    iDifference -= 0x4000;
  iDifference = abs(iDifference);
  if (iDifference <= FF_SLIP_THRESHOLD)
    return 0.0f;

  fSlip = (float)(iDifference - FF_SLIP_THRESHOLD) / (float)(FF_SLIP_FULL - FF_SLIP_THRESHOLD);
  return ForceFeedbackClamp01(fSlip) * ForceFeedbackClamp01(fabsf(pCar->fFinalSpeed) / FF_SPEED_FULL);
}

//-------------------------------------------------------------------------------------------------

// Reads the player's car: the held effects for this frame and the gear and boost events.
static void ForceFeedbackObserveCar(tForceFeedbackPlayer *pPlayer, int iCar, uint64 ullNowMs)
{
  const tCar *pCar = &Car[iCar];
  bool bAlive = (pCar->byLives & 0x80u) == 0;
  bool bGrounded = pCar->iControlType == 3 && pCar->nCurrChunk != -1;
  int iGear = (char)pCar->byGearAyMax;
  float fSpeed = fabsf(pCar->fFinalSpeed);

  pPlayer->bObserved = true;
  pPlayer->bRoad = bAlive && bGrounded && pCar->iLaneType != 1 && fSpeed > FF_ROAD_MIN_SPEED;
  pPlayer->fRpm = bAlive && pCar->iEngineState > 0 ? ForceFeedbackClamp01(pCar->fRPMRatio) : -1.0f;
  pPlayer->fSlip = bAlive && bGrounded ? ForceFeedbackTyreSlip(pCar) : 0.0f;

  if (pPlayer->iCar != iCar) {
    // First frame on this car: remember its state without events.
    pPlayer->iCar = iCar;
    pPlayer->iLastGear = iGear;
    pPlayer->fLastSpeedOverflow = pCar->fSpeedOverflow;
    return;
  }

  if (bAlive && iGear != pPlayer->iLastGear)
    ForceFeedbackStart(pPlayer, FF_EVENT_GEAR, 1.0f, ullNowMs);
  pPlayer->iLastGear = iGear;

  if (bAlive && g_bBrazilianMayte && pCar->byCarDesignIdx == CAR_DESIGN_MAYTE &&
      pCar->fSpeedOverflow - pPlayer->fLastSpeedOverflow >= FF_BOOST_JUMP)
    ForceFeedbackStart(pPlayer, FF_EVENT_BOOST, 1.0f, ullNowMs);
  pPlayer->fLastSpeedOverflow = pCar->fSpeedOverflow;

  if (!bAlive)
    return;

  if (pPlayer->fRpm >= 0.0f) {
    float fRough = 0.0f;

    // A damaged engine pulses the light motor; the pulse follows the real clock, not the game's
    // random numbers.
    if (pCar->fHealth < FF_DAMAGED_HEALTH && ((ullNowMs / 60u) & 1u))
      fRough = 0.08f * ForceFeedbackClamp01((FF_DAMAGED_HEALTH - pCar->fHealth) / FF_DAMAGED_HEALTH);
    ForceFeedbackHold(pPlayer, FF_EFFECT_ENGINE, 0.03f + 0.07f * pPlayer->fRpm, fRough);
  }

  if (pPlayer->bRoad)
    ForceFeedbackHold(pPlayer, FF_EFFECT_ROAD, 0.12f, 0.08f);

  if (pPlayer->fSlip > 0.0f)
    ForceFeedbackHold(pPlayer, FF_EFFECT_TYRES, 0.0f, 0.05f + 0.20f * pPlayer->fSlip);
}

//-------------------------------------------------------------------------------------------------

#if defined(FF_WHEEL_SUPPORTED)
// The engine table entry of a car, NULL for an index outside the table.
static const tCarEngine *ForceFeedbackCarEngine(const tCar *pCar)
{
  if ((size_t)pCar->byCarDesignIdx >= sizeof(CarEngines.engines) / sizeof(CarEngines.engines[0]))
    return NULL;
  return &CarEngines.engines[pCar->byCarDesignIdx];
}

//-------------------------------------------------------------------------------------------------

// The factor the steering input is multiplied by at fSpeed before it turns the heading, as a
// magnitude (control.c updatecar2: (4500 - 23 |v|) x 0.0004 with the sign flipped when reversing,
// 1 + 6 (360 - |v|) / 3600 below 360, 1 from 360 up). VERIFIED against updatecar2.
static float ForceFeedbackSteerFactor(float fSpeed)
{
  float fAbsSpeed = fabsf(fSpeed);

  if (fSpeed < 0.0f)
    return fabsf((4500.0f - fAbsSpeed * 23.0f) * 0.0004f);
  if (fAbsSpeed >= 360.0f)
    return 1.0f;
  return 1.0f + (360.0f - fAbsSpeed) / 600.0f;
}

//-------------------------------------------------------------------------------------------------

// The grip limit G0 at fSpeed: the most the car's travel direction turns toward its heading per
// tick before the slip factor (1 + 4 sin|slip|) is applied. A copy of the grip formula in
// control.c updatecar2 (health factor, the surface of the lane the car is on, the icy road cheat,
// the cap of 10 while byStatusFlags & 4, the line from 200 x health at standstill to the surface's
// grip at fBaseGrip and on to its secondary grip at fGripMultiplier x health). Constants VERIFIED
// in updatecar2 and the EN assembly; tests/test_force_feedback_hooks.py pins them in both files.
// updatecar2 picks the lane from pos.fY against the track's centre line, the same test that sets
// iLaneType earlier in the tick. Differences, all guards: the chunk and surface indices are
// checked, a zero denominator gives 0, and the result is clamped at 0 (the game can extrapolate
// below 0 at very high speed with low health; whether that is reachable is UNVERIFIED).
static float ForceFeedbackGripLimit(const tCar *pCar, float fSpeed)
{
  const tCarEngine *pEngine = ForceFeedbackCarEngine(pCar);
  const tSurface *pSurface;
  int iChunk = pCar->nCurrChunk;
  int iGrip;
  float fHealth;
  float fDivisor;
  float fLimit;
  float fGrip;
  float fSecondGrip;
  float fGripSpeed;
  float fFadeSpeed;
  float fAbsSpeed = fabsf(fSpeed);
  float fResult;

  if (!pEngine || iChunk < 0 || iChunk >= TRAK_LEN || iChunk >= MAX_TRACK_CHUNKS)
    return 0.0f;

  if (pCar->iLaneType == 0)
    iGrip = localdata[iChunk].iLeftShoulderGrip;
  else if (pCar->iLaneType == 2)
    iGrip = localdata[iChunk].iRightShoulderGrip;
  else
    iGrip = localdata[iChunk].iCenterGrip;
  if ((cheat_mode & CHEAT_MODE_ICY_ROAD) != 0)
    iGrip = 10;
  if (iGrip < 0 || iGrip >= (int)(sizeof(surface) / sizeof(surface[0])))
    return 0.0f;
  pSurface = &surface[iGrip];

  fHealth = (pCar->fHealth + 34.0f) * 0.01f;
  if (fHealth > 1.0f)
    fHealth = 1.0f;
  fDivisor = 2.5f - fHealth * 1.5f;
  if (fDivisor == 0.0f)
    return 0.0f;

  fLimit = (pCar->byStatusFlags & 4) != 0 ? 10.0f : pEngine->fMaxGripLimit;
  fGrip = ((float)pSurface->iGripModifier + pEngine->fGripBonus) / fDivisor;
  if (fGrip > fLimit)
    fGrip = fLimit;
  if (fGrip < 0.0f)
    fGrip = 0.0f;
  fSecondGrip = ((float)pSurface->iSecondaryGrip + pEngine->fGripBonus) / fDivisor;
  if (fSecondGrip > fLimit * 0.5f)
    fSecondGrip = fLimit * 0.5f;
  if (fSecondGrip < 0.0f)
    fSecondGrip = 0.0f;

  fGripSpeed = pSurface->fBaseGrip;
  fFadeSpeed = pSurface->fGripMultiplier * fHealth;
  if (fAbsSpeed <= fGripSpeed) {
    float fStandstill = fHealth * 200.0f;

    if (fGripSpeed <= 0.0f)
      return 0.0f;
    fResult = (fGrip - fStandstill) / fGripSpeed * fAbsSpeed + fStandstill;
  } else {
    if (fGripSpeed == fFadeSpeed)
      return 0.0f;
    fResult = (fAbsSpeed - fFadeSpeed) / (fGripSpeed - fFadeSpeed) * fGrip +
              (fAbsSpeed - fGripSpeed) / (fFadeSpeed - fGripSpeed) * fSecondGrip;
  }
  return fResult > 0.0f ? fResult : 0.0f;
}

//-------------------------------------------------------------------------------------------------

// Reads what the wheel needs from the player's car. Only state of this frame, except the side of
// a sideways knock, which compares the car-frame lateral speed with the last frame's (that
// quantity does not jump when scansection rotates the yaws at a chunk boundary).
static void ForceFeedbackObserveWheel(tForceFeedbackPlayer *pPlayer, int iCar)
{
  const tCar *pCar = &Car[iCar];
  const tCarEngine *pEngine = ForceFeedbackCarEngine(pCar);
  tForceFeedbackWheelInput *pInput = &pPlayer->wheel;
  bool bGrounded = pCar->iControlType == 3 && pCar->nCurrChunk >= 0;
  float fSpeed = pCar->fFinalSpeed;
  float fAbsSpeed = fabsf(fSpeed);
  int iSlip = (pCar->nYaw - pCar->nActualYaw) & 0x3FFF;

  if (iSlip > 0x2000)
    iSlip -= 0x4000;
  pInput->iSlip = iSlip;
  pInput->iJump = pCar->iJumpMomentum;

  // updatecar2 turns the heading by the steering only on the ground, from the engine's
  // iSteeringSpeedLimit up; humancar is not called for a stunned or dead car.
  pInput->fCoef = 0.0f;
  pInput->fSat = 0.0f;
  pInput->fSkid = 0.0f;
  if (pEngine != NULL && bGrounded && !pCar->iStunned && (pCar->byLives & 0x80u) == 0 &&
      fAbsSpeed >= (float)pEngine->iSteeringSpeedLimit) {
    // The cornering the full lock commands, per FF_WHEEL_A_REF; the spring stops growing where
    // the command passes the grip limit (the car slides from there on).
    pInput->fCoef = ForceFeedbackClamp01(fAbsSpeed * ForceFeedbackSteerFactor(fSpeed) *
                                         (float)pEngine->iSteeringSensitivity / FF_WHEEL_A_REF);
    pInput->fSat = ForceFeedbackClamp01(fAbsSpeed * ForceFeedbackGripLimit(pCar, fSpeed) / FF_WHEEL_A_REF);
    if (pInput->fSat > pInput->fCoef)
      pInput->fSat = pInput->fCoef;
    // The skid sound's volume (sound.c enginesound): (|slip| - 400) x 16 x fFinalSpeed x 0.005,
    // up to 0x7FFF, nothing up to a slip of 400.
    if (abs(iSlip) > FF_SLIP_THRESHOLD)
      pInput->fSkid = ForceFeedbackClamp01((float)(abs(iSlip) - FF_SLIP_THRESHOLD) * 16.0f * fSpeed * 0.005f / 32767.0f);
  }

  pInput->iLateralSide = 0;
  if (bGrounded) {
    float fLateral = fSpeed * sinf(ANGLE_TO_RADIANS((pCar->nActualYaw - pCar->nYaw) & 0x3FFF));

    if (pInput->bLateralKnown) {
      // The travel direction left of the heading means moving toward the car's left.
      if (fLateral - pInput->fLastLateral > FF_IMPACT_SIDE_SPEED)
        pInput->iLateralSide = 1;
      else if (fLateral - pInput->fLastLateral < -FF_IMPACT_SIDE_SPEED)
        pInput->iLateralSide = -1;
    }
    pInput->bLateralKnown = true;
    pInput->fLastLateral = fLateral;
  } else {
    pInput->bLateralKnown = false;
  }
}
#endif

//-------------------------------------------------------------------------------------------------

static void ForceFeedbackStartPending(tForceFeedbackPlayer *pPlayer, uint64 ullNowMs)
{
  for (int iEvent = 0; iEvent < FF_EVENT_COUNT; ++iEvent) {
    if (!pPlayer->abPending[iEvent])
      continue;

    pPlayer->abPending[iEvent] = false;
    if (iEvent == FF_EVENT_EXPLOSION) {
      // The explosion sound repeats while the car burns; it is felt once.
      if (pPlayer->ullLastExplosionMs && ullNowMs - pPlayer->ullLastExplosionMs < FF_EXPLOSION_COOLDOWN_MS)
        continue;
      pPlayer->ullLastExplosionMs = ullNowMs;
    }
#if defined(FF_WHEEL_SUPPORTED)
    if (iEvent == FF_EVENT_CONTACT || iEvent == FF_EVENT_WALL) {
      // A wall hit takes the side read in sfxpend; otherwise the sideways knock of this frame.
      int iSide = iEvent == FF_EVENT_WALL ? pPlayer->wheel.iPendingWallSide : 0;

      pPlayer->wheel.iImpactSide = iSide != 0 ? iSide : pPlayer->wheel.iLateralSide;
    }
#endif
    ForceFeedbackStart(pPlayer, iEvent, pPlayer->afPending[iEvent], ullNowMs);
  }
#if defined(FF_WHEEL_SUPPORTED)
  pPlayer->wheel.iPendingWallSide = 0;
#endif
}

//-------------------------------------------------------------------------------------------------

static void ForceFeedbackDropPlayer(tForceFeedbackPlayer *pPlayer)
{
  uint64 ullLastExplosionMs = pPlayer->ullLastExplosionMs;

  ForceFeedbackResetPlayer(pPlayer);
  pPlayer->ullLastExplosionMs = ullLastExplosionMs;
}

//-------------------------------------------------------------------------------------------------

// The Windows WinMM input backend opens no SDL controller, so nothing can rumble there.
bool ForceFeedbackUnavailable(void)
{
  return !InputSDLControllersEnabled();
}

//-------------------------------------------------------------------------------------------------

// Whether this frame belongs to a running race the local players drive (not a menu, the pause,
// a replay, the intro demo or the winner sequence).
static bool ForceFeedbackRaceRunning(uint64 ullNowMs)
{
  if (game_frame != s_iLastGameFrame) {
    s_iLastGameFrame = game_frame;
    s_ullLastTickMs = ullNowMs;
  }

  if (g_bSnapshotMode || net_sim_replaying)
    return false;
  if (eFrontendCurrentState != eFRONTEND_STATE_RACING)
    return false;
  if (frontend_on || game_req || intro || winner_mode || replaytype == 2)
    return false;
  if (!racing || !fadedin || paused || g_bShiftFrozen)
    return false;
  // No simulated tick for a while: the race is held (network wait, a stall).
  return ullNowMs - s_ullLastTickMs < FF_TICK_TIMEOUT_MS;
}

//-------------------------------------------------------------------------------------------------

static bool ForceFeedbackWindowFocused(SDL_Window *pWindow)
{
  SDL_WindowFlags uiFlags;

  if (!pWindow)
    return false;

  uiFlags = SDL_GetWindowFlags(pWindow);
  return (uiFlags & SDL_WINDOW_INPUT_FOCUS) != 0 &&
         (uiFlags & (SDL_WINDOW_MINIMIZED | SDL_WINDOW_HIDDEN)) == 0;
}

//-------------------------------------------------------------------------------------------------

// Reads (once per opened device) whether the device can rumble. A force feedback device (a wheel
// or force feedback stick that is not an SDL gamepad) is left out: SDL's DirectInput rumble on
// such a device is a periodic force, which this module does not send.
static bool ForceFeedbackDeviceCanRumble(int iDevice, const tInputDevice *pDevice)
{
  tForceFeedbackChannel *pChannel = &s_aChannels[iDevice];

  if (!pDevice || !pDevice->pJoystick)
    return false;
#if defined(_WIN32)
  if (pDevice->bWinMM)
    return false;
#endif

  if (!pChannel->bCapsKnown || pChannel->pJoystick != pDevice->pJoystick) {
    SDL_PropertiesID uiProps = SDL_GetJoystickProperties(pDevice->pJoystick);

    pChannel->pJoystick = pDevice->pJoystick;
    pChannel->bCapsKnown = true;
    pChannel->bRumble = uiProps != 0 &&
                        SDL_GetBooleanProperty(uiProps, SDL_PROP_JOYSTICK_CAP_RUMBLE_BOOLEAN, false) &&
                        !SDL_IsJoystickHaptic(pDevice->pJoystick);
  }
  return pChannel->bRumble;
}

//-------------------------------------------------------------------------------------------------

// Whether pDevice is bound to one of a player's actions.
static bool ForceFeedbackDeviceBoundToPlayer(const tInputDevice *pDevice, int iPlayer)
{
  static const int aiPlayer1Actions[] = {
    USERKEY_P1LEFT, USERKEY_P1RIGHT, USERKEY_P1UP, USERKEY_P1DOWN,
    USERKEY_P1UPGEAR, USERKEY_P1DOWNGEAR, USERKEY_P1CHEAT
  };
  static const int aiPlayer2Actions[] = {
    USERKEY_P2LEFT, USERKEY_P2RIGHT, USERKEY_P2UP, USERKEY_P2DOWN,
    USERKEY_P2UPGEAR, USERKEY_P2DOWNGEAR, USERKEY_P2CHEAT
  };
  const int *piActions = iPlayer == 0 ? aiPlayer1Actions : aiPlayer2Actions;
  int iCount = (int)(sizeof(aiPlayer1Actions) / sizeof(aiPlayer1Actions[0]));

  for (int i = 0; i < iCount; ++i) {
    if (InputGetActionDevice(piActions[i]) == pDevice)
      return true;
  }
  return false;
}

//-------------------------------------------------------------------------------------------------

static void ForceFeedbackSendRumble(int iDevice, const tInputDevice *pDevice, float fLow, float fHigh, uint32 uiMs)
{
  tForceFeedbackChannel *pChannel = &s_aChannels[iDevice];
  Uint16 unLow = (Uint16)(ForceFeedbackClamp01(fLow) * 65535.0f + 0.5f);
  Uint16 unHigh = (Uint16)(ForceFeedbackClamp01(fHigh) * 65535.0f + 0.5f);
  bool bOk;

  if (pDevice->pGamepad)
    bOk = SDL_RumbleGamepad(pDevice->pGamepad, unLow, unHigh, uiMs);
  else
    bOk = SDL_RumbleJoystick(pDevice->pJoystick, unLow, unHigh, uiMs);

  if (!bOk && !pChannel->bFailLogged) {
    pChannel->bFailLogged = true;
    SDL_Log("force feedback: rumble on \"%s\" failed: %s", pDevice->szName, SDL_GetError());
  }
}

//-------------------------------------------------------------------------------------------------

// The send rule for one device: a start from silence and a drop to zero at once, a change of more
// than FF_CHANGE_EPSILON at most every FF_SEND_FLOOR_MS, and a renewal every FF_REFRESH_MS.
static void ForceFeedbackOutput(int iDevice, const tInputDevice *pDevice, float fLow, float fHigh, uint64 ullNowMs)
{
  tForceFeedbackChannel *pChannel = &s_aChannels[iDevice];
  uint64 ullSince;
  bool bChanged;

  if (fLow <= 0.0f && fHigh <= 0.0f) {
    if (pChannel->bRunning) {
      ForceFeedbackSendRumble(iDevice, pDevice, 0.0f, 0.0f, 0);
      pChannel->bRunning = false;
      pChannel->fLow = 0.0f;
      pChannel->fHigh = 0.0f;
    }
    return;
  }

  ullSince = ullNowMs - pChannel->ullLastMs;
  bChanged = fabsf(fLow - pChannel->fLow) > FF_CHANGE_EPSILON ||
             fabsf(fHigh - pChannel->fHigh) > FF_CHANGE_EPSILON;
  if (pChannel->bRunning && !(bChanged && ullSince >= FF_SEND_FLOOR_MS) && ullSince < FF_REFRESH_MS)
    return;

  ForceFeedbackSendRumble(iDevice, pDevice, fLow, fHigh, FF_COMMAND_MS);
  pChannel->bRunning = true;
  pChannel->fLow = fLow;
  pChannel->fHigh = fHigh;
  pChannel->ullLastMs = ullNowMs;
}

//-------------------------------------------------------------------------------------------------

static void ForceFeedbackStopAll(void)
{
  int iCount = InputGetDeviceCount();

  if (iCount > FF_MAX_DEVICES)
    iCount = FF_MAX_DEVICES;
  for (int i = 0; i < iCount; ++i) {
    const tInputDevice *pDevice = InputGetDevice(i);

    if (pDevice && s_aChannels[i].bRunning && pDevice->pJoystick)
      ForceFeedbackOutput(i, pDevice, 0.0f, 0.0f, SDL_GetTicks());
  }
}

//-------------------------------------------------------------------------------------------------
// Wheels and force feedback joysticks
//
// The device bound to a player's steering, when it is not an SDL gamepad and SDL reports it as
// haptic, is driven through SDL's haptic API with up to four effects at once: a cornering spring,
// a damper, a constant push and a sine vibration (ForceFeedbackWheelFrame; the forces follow the
// game's steering model in control.c updatecar2, which has a heading rate command and a grip limit
// but no tyres or front wheels, so there is no aligning torque to copy). Every effect lasts FF_WHEEL_EFFECT_MS and is
// renewed by the game; a level of zero stops the effect by its id at once. No effect is endless,
// the effects are never stopped all at once (that can also switch a stick's own centring off),
// and the device's gain is left alone: every force is scaled in software, and the sum of all
// running forces stays at or below FF_WHEEL_TORQUE_CAP x strength / 10 of the device's range
// (ForceFeedbackWheelBudget). SDL turns the device's autocentre off when it opens
// it; it is put back on at close, and right after open when the device has no spring.
//
// On Windows SDL opens the haptic device on the joystick's own DirectInput device, so every
// haptic device is closed before the input layer closes its joysticks
// (ForceFeedbackInputDevicesClosing).
//
// Direction encodings, tried in this order when the device lists the effect type and
// SDL_HapticEffectSupported takes the exact struct: SDL_HAPTIC_STEERING_AXIS (SDL's DirectInput
// backend then makes a one-axis effect on the first axis), cartesian +x, and for the push and the
// vibration polar east. The sign of a constant force's level gives its side; which side is left
// on a given device is unverified, hence "Invert direction". Conditions (spring, damper) set only
// the first axis and do not depend on the sign.
//
// Safety net: any failed create, update, run or stop (other than a variant the device refuses)
// turns wheel force feedback off for the rest of the run, with one warning; the setting is kept.

#if defined(FF_WHEEL_SUPPORTED)

static const uint32 s_auiSlotFeature[FF_SLOT_COUNT] = {
  SDL_HAPTIC_SPRING, SDL_HAPTIC_DAMPER, SDL_HAPTIC_CONSTANT, SDL_HAPTIC_SINE
};
static const int s_aiSlotVariants[FF_SLOT_COUNT] = { 2, 2, 3, 3 };
static const char *s_aszSlotNames[FF_SLOT_COUNT] = { "spring", "damper", "constant", "sine" };
static const char *s_aszVariantNames[3] = { "steering axis", "cartesian", "polar" };

//-------------------------------------------------------------------------------------------------

// Whether the next effect call on a device is logged: the first FF_WHEEL_TRACE_CALLS calls per
// device and run, and every open and close call.
static bool ForceFeedbackCrumb(tForceFeedbackWheel *pWheel, bool bAlways)
{
  if (bAlways)
    return true;
  if (pWheel->iCalls >= FF_WHEEL_TRACE_CALLS)
    return false;
  if (++pWheel->iCalls == FF_WHEEL_TRACE_CALLS)
    SDL_Log("force feedback: the effect calls on \"%s\" after this one are not logged", pWheel->szName);
  return true;
}

//-------------------------------------------------------------------------------------------------

static void ForceFeedbackCrumbResult(bool bLog, const char *szCall, bool bOk)
{
  if (!bLog)
    return;
  if (bOk)
    SDL_Log("force feedback: %s returned ok", szCall);
  else
    SDL_Log("force feedback: %s failed: %s", szCall, SDL_GetError());
}

//-------------------------------------------------------------------------------------------------

static void ForceFeedbackWheelFail(const tForceFeedbackWheel *pWheel, const char *szCall)
{
  if (s_bWheelOffForRun)
    return;
  s_bWheelOffForRun = true;
  SDL_Log("force feedback: %s on \"%s\" failed (%s); wheel force feedback is off for the rest of this run",
          szCall, pWheel->szName, SDL_GetError());
}

//-------------------------------------------------------------------------------------------------

// One effect of a slot with the direction encoding iVariant. iA is the level (constant), the
// magnitude (sine) or the coefficient (spring, damper); iB the sine's period or the condition's
// saturation.
static void ForceFeedbackMakeEffect(SDL_HapticEffect *pEffect, int iSlot, int iVariant, int iA, int iB)
{
  SDL_HapticDirection direction;

  SDL_zerop(pEffect);
  SDL_zero(direction);
  if (iVariant == 1) {
    direction.type = SDL_HAPTIC_CARTESIAN;
    direction.dir[0] = 1;
  } else if (iVariant == 2) {
    direction.type = SDL_HAPTIC_POLAR;
    direction.dir[0] = 9000;
  } else {
    direction.type = SDL_HAPTIC_STEERING_AXIS;
  }

  switch (iSlot) {
    case FF_SLOT_SPRING:
    case FF_SLOT_DAMPER:
      pEffect->condition.type = iSlot == FF_SLOT_SPRING ? SDL_HAPTIC_SPRING : SDL_HAPTIC_DAMPER;
      pEffect->condition.direction = direction;
      pEffect->condition.length = FF_WHEEL_EFFECT_MS;
      pEffect->condition.right_coeff[0] = (Sint16)iA;
      pEffect->condition.left_coeff[0] = (Sint16)iA;
      pEffect->condition.right_sat[0] = (Uint16)iB;
      pEffect->condition.left_sat[0] = (Uint16)iB;
      break;
    case FF_SLOT_PUSH:
      pEffect->constant.type = SDL_HAPTIC_CONSTANT;
      pEffect->constant.direction = direction;
      pEffect->constant.length = FF_WHEEL_EFFECT_MS;
      pEffect->constant.level = (Sint16)iA;
      break;
    default:
      pEffect->periodic.type = SDL_HAPTIC_SINE;
      pEffect->periodic.direction = direction;
      pEffect->periodic.length = FF_WHEEL_EFFECT_MS;
      pEffect->periodic.period = (Uint16)iB;
      pEffect->periodic.magnitude = (Sint16)iA;
      break;
  }
}

//-------------------------------------------------------------------------------------------------

// Creates a slot's effect through its direction encodings; -1 when none was made.
static int ForceFeedbackCreateEffect(tForceFeedbackWheel *pWheel, int iSlot, int iA, int iB)
{
  tForceFeedbackSlot *pSlot = &pWheel->aSlots[iSlot];
  bool bSupported = false;

  if ((pWheel->uiFeatures & s_auiSlotFeature[iSlot]) == 0) {
    pSlot->bUnusable = true;
    return -1;
  }

  for (int iVariant = 0; iVariant < s_aiSlotVariants[iSlot]; ++iVariant) {
    SDL_HapticEffect effect;
    bool bLog = ForceFeedbackCrumb(pWheel, false);
    int iId;

    ForceFeedbackMakeEffect(&effect, iSlot, iVariant, iA, iB);
    if (!SDL_HapticEffectSupported(pWheel->pHaptic, &effect)) {
      SDL_Log("force feedback: \"%s\" refuses a %s effect (%s): %s", pWheel->szName,
              s_aszSlotNames[iSlot], s_aszVariantNames[iVariant], SDL_GetError());
      continue;
    }
    bSupported = true;
    if (bLog)
      SDL_Log("force feedback: call SDL_CreateHapticEffect(%s, %s) on \"%s\"", s_aszSlotNames[iSlot],
              s_aszVariantNames[iVariant], pWheel->szName);
    iId = SDL_CreateHapticEffect(pWheel->pHaptic, &effect);
    ForceFeedbackCrumbResult(bLog, "SDL_CreateHapticEffect", iId >= 0);
    if (iId >= 0) {
      pSlot->iVariant = iVariant;
      return iId;
    }
  }

  if (!bSupported) {
    // The device lists the type but takes none of its encodings: this effect is left out.
    pSlot->bUnusable = true;
    SDL_Log("force feedback: no %s effect on \"%s\"; it is left out", s_aszSlotNames[iSlot], pWheel->szName);
    return -1;
  }
  ForceFeedbackWheelFail(pWheel, "SDL_CreateHapticEffect");
  return -1;
}

//-------------------------------------------------------------------------------------------------

static void ForceFeedbackStopEffect(tForceFeedbackWheel *pWheel, tForceFeedbackSlot *pSlot)
{
  bool bLog;
  bool bOk;

  if (pSlot->iId < 0 || !pSlot->bRunning)
    return;

  bLog = ForceFeedbackCrumb(pWheel, false);
  if (bLog)
    SDL_Log("force feedback: call SDL_StopHapticEffect(%d) on \"%s\"", pSlot->iId, pWheel->szName);
  bOk = SDL_StopHapticEffect(pWheel->pHaptic, pSlot->iId);
  ForceFeedbackCrumbResult(bLog, "SDL_StopHapticEffect", bOk);
  pSlot->bRunning = false;
  if (!bOk)
    ForceFeedbackWheelFail(pWheel, "SDL_StopHapticEffect");
}

//-------------------------------------------------------------------------------------------------

// The regular send rule for a wanted effect: a new effect at once; a change of more than the step
// (FF_WHEEL_LEVEL_STEP for a level or coefficient, FF_WHEEL_SAT_STEP for a saturation, any change of
// a period) or a restart at most every FF_SEND_FLOOR_MS; a renewal every FF_REFRESH_MS.
static bool ForceFeedbackSlotDue(const tForceFeedbackSlot *pSlot, int iSlot, int iA, int iB, uint64 ullNowMs)
{
  uint64 ullSince;
  bool bChanged;

  if (pSlot->iId < 0)
    return true;

  ullSince = ullNowMs - pSlot->ullLastMs;
  bChanged = !pSlot->bRunning || abs(iA - pSlot->iA) > FF_WHEEL_LEVEL_STEP;
  if (iSlot == FF_SLOT_SPRING || iSlot == FF_SLOT_DAMPER)
    bChanged = bChanged || abs(iB - pSlot->iB) > FF_WHEEL_SAT_STEP;
  else
    bChanged = bChanged || iB != pSlot->iB;
  return (bChanged && ullSince >= FF_SEND_FLOOR_MS) || ullSince >= FF_REFRESH_MS;
}

//-------------------------------------------------------------------------------------------------

// Sends one effect: bWanted false stops it at once; bForce sends it now (ForceFeedbackWheelBudget
// forces the effects that get smaller when another one grows); otherwise ForceFeedbackSlotDue.
static void ForceFeedbackSendEffect(tForceFeedbackWheel *pWheel, int iSlot, bool bWanted, int iA, int iB,
                                    bool bForce, uint64 ullNowMs)
{
  tForceFeedbackSlot *pSlot = &pWheel->aSlots[iSlot];
  bool bLog;
  bool bOk;

  if (s_bWheelOffForRun || pSlot->bUnusable)
    return;
  if (!bWanted) {
    ForceFeedbackStopEffect(pWheel, pSlot);
    return;
  }

  if (pSlot->iId < 0) {
    pSlot->iId = ForceFeedbackCreateEffect(pWheel, iSlot, iA, iB);
    if (pSlot->iId < 0)
      return;
  } else {
    SDL_HapticEffect effect;

    if (!bForce && !ForceFeedbackSlotDue(pSlot, iSlot, iA, iB, ullNowMs))
      return;

    ForceFeedbackMakeEffect(&effect, iSlot, pSlot->iVariant, iA, iB);
    bLog = ForceFeedbackCrumb(pWheel, false);
    if (bLog)
      SDL_Log("force feedback: call SDL_UpdateHapticEffect(%d, %s %d %d) on \"%s\"", pSlot->iId,
              s_aszSlotNames[iSlot], iA, iB, pWheel->szName);
    bOk = SDL_UpdateHapticEffect(pWheel->pHaptic, pSlot->iId, &effect);
    ForceFeedbackCrumbResult(bLog, "SDL_UpdateHapticEffect", bOk);
    if (!bOk) {
      ForceFeedbackWheelFail(pWheel, "SDL_UpdateHapticEffect");
      return;
    }
  }

  bLog = ForceFeedbackCrumb(pWheel, false);
  if (bLog)
    SDL_Log("force feedback: call SDL_RunHapticEffect(%d) on \"%s\"", pSlot->iId, pWheel->szName);
  bOk = SDL_RunHapticEffect(pWheel->pHaptic, pSlot->iId, 1);
  ForceFeedbackCrumbResult(bLog, "SDL_RunHapticEffect", bOk);
  if (!bOk) {
    ForceFeedbackWheelFail(pWheel, "SDL_RunHapticEffect");
    return;
  }
  pSlot->bRunning = true;
  pSlot->iA = iA;
  pSlot->iB = iB;
  pSlot->ullLastMs = ullNowMs;
}

//-------------------------------------------------------------------------------------------------

// A close (or a failed open, which SDL also ends with an Unacquire of the joystick's DirectInput
// device): no open before FF_WHEEL_REOPEN_FRAMES frames and FF_WHEEL_REOPEN_MS have passed.
static void ForceFeedbackNoteClose(void)
{
  s_bWheelClosedOnce = true;
  s_uiLastCloseFrame = s_uiFrame;
  s_ullLastCloseMs = SDL_GetTicks();
}

//-------------------------------------------------------------------------------------------------

static bool ForceFeedbackReopenAllowed(uint64 ullNowMs)
{
  if (!s_bWheelClosedOnce)
    return true;
  return s_uiFrame - s_uiLastCloseFrame >= FF_WHEEL_REOPEN_FRAMES && ullNowMs - s_ullLastCloseMs >= FF_WHEEL_REOPEN_MS;
}

//-------------------------------------------------------------------------------------------------

static void ForceFeedbackWheelLifeReset(tForceFeedbackWheelLife *pLife)
{
  pLife->iTries = 0;
  pLife->ullNextTryMs = 0;
  pLife->bGaveUp = false;
}

//-------------------------------------------------------------------------------------------------

// Parks an open wheel while the gate is closed (pause, menus, replay, focus loss, race end, TEST
// over, strength or Rumble at 0): every own running effect is stopped by its id, the effects stay
// loaded, the device's autocentre is put back on, and the device stays open. Nothing is sent to
// a parked wheel until ForceFeedbackWheelEngage.
static void ForceFeedbackWheelPark(tForceFeedbackWheel *pWheel, const char *szReason)
{
  if (!pWheel->pHaptic || pWheel->bParked)
    return;

  SDL_Log("force feedback: \"%s\" (joystick %u) parked: %s, at %llu ms", pWheel->szName,
          (unsigned)pWheel->joyId, szReason, (unsigned long long)SDL_GetTicks());
  for (int iSlot = 0; iSlot < FF_SLOT_COUNT; ++iSlot)
    ForceFeedbackStopEffect(pWheel, &pWheel->aSlots[iSlot]);
  if (pWheel->uiFeatures & SDL_HAPTIC_AUTOCENTER) {
    bool bOk;

    SDL_Log("force feedback: call SDL_SetHapticAutocenter(100) on \"%s\"", pWheel->szName);
    bOk = SDL_SetHapticAutocenter(pWheel->pHaptic, 100);
    ForceFeedbackCrumbResult(true, "SDL_SetHapticAutocenter", bOk);
  }
  pWheel->bParked = true;
}

//-------------------------------------------------------------------------------------------------

// Takes a parked wheel back: the autocentre goes off again when the device has a spring of its
// own (as SDL leaves it right after open); the effects resume through the budget.
static void ForceFeedbackWheelEngage(tForceFeedbackWheel *pWheel, const char *szReason)
{
  if (!pWheel->pHaptic || !pWheel->bParked)
    return;

  SDL_Log("force feedback: \"%s\" (joystick %u) engaged: %s, at %llu ms", pWheel->szName,
          (unsigned)pWheel->joyId, szReason, (unsigned long long)SDL_GetTicks());
  if ((pWheel->uiFeatures & SDL_HAPTIC_SPRING) != 0 && (pWheel->uiFeatures & SDL_HAPTIC_AUTOCENTER) != 0) {
    bool bOk;

    SDL_Log("force feedback: call SDL_SetHapticAutocenter(0) on \"%s\"", pWheel->szName);
    bOk = SDL_SetHapticAutocenter(pWheel->pHaptic, 0);
    ForceFeedbackCrumbResult(true, "SDL_SetHapticAutocenter", bOk);
  }
  pWheel->bParked = false;
}

//-------------------------------------------------------------------------------------------------

// Stops and destroys the own effects, puts the autocentre back on and closes the device. Only for
// the option turned off, strength or Rumble held at 0, a changed device, the input layer closing
// its devices, the safety net and shutdown; a closing gate parks the wheel instead.
static void ForceFeedbackWheelClose(tForceFeedbackWheel *pWheel, const char *szReason)
{
  if (!pWheel->pHaptic)
    return;

  SDL_Log("force feedback: closing \"%s\" (joystick %u): %s, at %llu ms", pWheel->szName,
          (unsigned)pWheel->joyId, szReason, (unsigned long long)SDL_GetTicks());
  for (int iSlot = 0; iSlot < FF_SLOT_COUNT; ++iSlot) {
    tForceFeedbackSlot *pSlot = &pWheel->aSlots[iSlot];

    if (pSlot->iId < 0)
      continue;
    ForceFeedbackStopEffect(pWheel, pSlot);
    SDL_Log("force feedback: call SDL_DestroyHapticEffect(%d) on \"%s\"", pSlot->iId, pWheel->szName);
    SDL_DestroyHapticEffect(pWheel->pHaptic, pSlot->iId);
    pSlot->iId = -1;
  }

  if (pWheel->uiFeatures & SDL_HAPTIC_AUTOCENTER) {
    bool bOk;

    SDL_Log("force feedback: call SDL_SetHapticAutocenter(100) on \"%s\"", pWheel->szName);
    bOk = SDL_SetHapticAutocenter(pWheel->pHaptic, 100);
    ForceFeedbackCrumbResult(true, "SDL_SetHapticAutocenter", bOk);
  }

  SDL_Log("force feedback: call SDL_CloseHaptic on \"%s\"", pWheel->szName);
  SDL_CloseHaptic(pWheel->pHaptic);
  memset(pWheel, 0, sizeof(*pWheel));
  ForceFeedbackNoteClose();
}

//-------------------------------------------------------------------------------------------------

static void ForceFeedbackQuitHaptic(void)
{
  if (!s_bHapticStarted)
    return;
  SDL_Log("force feedback: call SDL_QuitSubSystem(SDL_INIT_HAPTIC)");
  SDL_QuitSubSystem(SDL_INIT_HAPTIC);
  s_bHapticStarted = false;
}

//-------------------------------------------------------------------------------------------------

static void ForceFeedbackCloseWheels(const char *szReason)
{
  for (int i = 0; i < FF_PLAYERS; ++i)
    ForceFeedbackWheelClose(&s_aWheels[i], szReason);
  ForceFeedbackQuitHaptic();
}

//-------------------------------------------------------------------------------------------------

// A device that can be driven with force feedback: opened through SDL, not an SDL gamepad, haptic.
static bool ForceFeedbackDeviceHaptic(const tInputDevice *pDevice)
{
  if (!pDevice || !pDevice->pJoystick || pDevice->pGamepad)
    return false;
  return SDL_IsJoystickHaptic(pDevice->pJoystick);
}

//-------------------------------------------------------------------------------------------------

// The device bound to a player's steering, if it can be driven with force feedback.
static const tInputDevice *ForceFeedbackSteeringDevice(int iPlayer)
{
  const tInputDevice *pDevice = InputGetActionDevice(iPlayer == 0 ? USERKEY_P1LEFT : USERKEY_P2LEFT);

  if (!ForceFeedbackDeviceHaptic(pDevice))
    pDevice = InputGetActionDevice(iPlayer == 0 ? USERKEY_P1RIGHT : USERKEY_P2RIGHT);
  return ForceFeedbackDeviceHaptic(pDevice) ? pDevice : NULL;
}

//-------------------------------------------------------------------------------------------------

static bool ForceFeedbackWheelOpenDevice(tForceFeedbackWheel *pWheel, const tInputDevice *pDevice)
{
  SDL_Haptic *pHaptic;
  uint32 uiFeatures;
  int iAxes;

  SDL_Log("force feedback: call SDL_OpenHapticFromJoystick on \"%s\" (joystick %u)", pDevice->szName,
          (unsigned)pDevice->joyId);
  pHaptic = SDL_OpenHapticFromJoystick(pDevice->pJoystick);
  if (!pHaptic) {
    // SDL replaces the DirectInput step's own error with a generic one, so the log cannot say
    // which step failed. A failed open ends with an Unacquire of the joystick's device.
    SDL_Log("force feedback: \"%s\" (joystick %u) did not open: %s", pDevice->szName,
            (unsigned)pDevice->joyId, SDL_GetError());
    ForceFeedbackNoteClose();
    return false;
  }

  uiFeatures = SDL_GetHapticFeatures(pHaptic);
  iAxes = SDL_GetNumHapticAxes(pHaptic);
  SDL_Log("force feedback: \"%s\" opened: %d axes, spring %s, damper %s, constant %s, sine %s, autocentre %s",
          pDevice->szName, iAxes,
          (uiFeatures & SDL_HAPTIC_SPRING) ? "yes" : "no", (uiFeatures & SDL_HAPTIC_DAMPER) ? "yes" : "no",
          (uiFeatures & SDL_HAPTIC_CONSTANT) ? "yes" : "no", (uiFeatures & SDL_HAPTIC_SINE) ? "yes" : "no",
          (uiFeatures & SDL_HAPTIC_AUTOCENTER) ? "yes" : "no");
  if (iAxes < 1 || (uiFeatures & (SDL_HAPTIC_SPRING | SDL_HAPTIC_DAMPER | SDL_HAPTIC_CONSTANT | SDL_HAPTIC_SINE)) == 0) {
    SDL_Log("force feedback: \"%s\" offers no usable effect; it is left alone", pDevice->szName);
    SDL_CloseHaptic(pHaptic);
    ForceFeedbackNoteClose();
    return false;
  }

  memset(pWheel, 0, sizeof(*pWheel));
  pWheel->pHaptic = pHaptic;
  pWheel->joyId = pDevice->joyId;
  pWheel->uiFeatures = uiFeatures;
  SDL_strlcpy(pWheel->szName, pDevice->szName[0] ? pDevice->szName : "wheel", sizeof(pWheel->szName));
  for (int iSlot = 0; iSlot < FF_SLOT_COUNT; ++iSlot)
    pWheel->aSlots[iSlot].iId = -1;

  // Without a spring of its own the device keeps its own centring.
  if ((uiFeatures & SDL_HAPTIC_SPRING) == 0 && (uiFeatures & SDL_HAPTIC_AUTOCENTER) != 0) {
    bool bOk;

    SDL_Log("force feedback: call SDL_SetHapticAutocenter(100) on \"%s\"", pWheel->szName);
    bOk = SDL_SetHapticAutocenter(pHaptic, 100);
    ForceFeedbackCrumbResult(true, "SDL_SetHapticAutocenter", bOk);
  }
  return true;
}

//-------------------------------------------------------------------------------------------------

// Whether pDevice can stand for the device bound to steering: the bound device itself, or another
// force feedback joystick with the same vendor and product ids (one wheel can be listed twice,
// for example two "FANATEC Wheel" entries).
static bool ForceFeedbackSameWheel(const tInputDevice *pDevice, const tInputDevice *pBound)
{
  if (!ForceFeedbackDeviceHaptic(pDevice) || !pBound)
    return false;
  if (pDevice == pBound)
    return true;
  return pDevice->unVendor == pBound->unVendor && pDevice->unProduct == pBound->unProduct;
}

//-------------------------------------------------------------------------------------------------

// The opened input device with this joystick id, NULL when it is gone.
static const tInputDevice *ForceFeedbackDeviceById(SDL_JoystickID joyId)
{
  int iCount = InputGetDeviceCount();

  if (!joyId)
    return NULL;
  for (int i = 0; i < iCount; ++i) {
    const tInputDevice *pDevice = InputGetDevice(i);

    if (pDevice && pDevice->joyId == joyId)
      return pDevice;
  }
  return NULL;
}

//-------------------------------------------------------------------------------------------------

// The entry the next open tries, by try number: the entry that opened last time for this player
// (if it still stands for the bound device), then the bound device, then the other entries of the
// same wheel, in turn. One entry per try.
static const tInputDevice *ForceFeedbackOpenCandidate(const tForceFeedbackWheelLife *pLife, const tInputDevice *pBound,
                                                      int iTry)
{
  const tInputDevice *apCandidates[FF_MAX_DEVICES];
  const tInputDevice *pLastGood = ForceFeedbackDeviceById(pLife->joyLastGood);
  int iCount = InputGetDeviceCount();
  int iNum = 0;

  if (ForceFeedbackSameWheel(pLastGood, pBound))
    apCandidates[iNum++] = pLastGood;
  if (pBound != pLastGood)
    apCandidates[iNum++] = pBound;
  for (int i = 0; i < iCount && iNum < FF_MAX_DEVICES; ++i) {
    const tInputDevice *pDevice = InputGetDevice(i);

    if (pDevice != pBound && pDevice != pLastGood && ForceFeedbackSameWheel(pDevice, pBound))
      apCandidates[iNum++] = pDevice;
  }
  if (iNum == 0)
    return pBound;
  return apCandidates[iTry % iNum];
}

//-------------------------------------------------------------------------------------------------

// One open try for a player whose gate is open and has settled. Never in the frame of a close and
// not before FF_WHEEL_REOPEN_FRAMES frames and FF_WHEEL_REOPEN_MS after one (a close, and a failed
// open, end with an Unacquire of the joystick's DirectInput device; SDL's joystick poll acquires
// it again on the next event pump). The haptic subsystem is started in a frame of its own. A failed
// try is repeated every FF_WHEEL_RETRY_MS, FF_WHEEL_OPEN_TRIES times in all; then the wheel is
// given up until the option, the devices or the bound device change. True when the wheel opened.
static bool ForceFeedbackWheelTryOpen(int iPlayer, const tInputDevice *pBound, const char *szReason, uint64 ullNowMs)
{
  tForceFeedbackWheel *pWheel = &s_aWheels[iPlayer];
  tForceFeedbackWheelLife *pLife = &s_aWheelLife[iPlayer];

  if (pLife->bGaveUp || ullNowMs < pLife->ullNextTryMs || !ForceFeedbackReopenAllowed(ullNowMs))
    return false;

  if (!s_bHapticStarted) {
    SDL_Log("force feedback: call SDL_InitSubSystem(SDL_INIT_HAPTIC) at %llu ms", (unsigned long long)ullNowMs);
    if (SDL_InitSubSystem(SDL_INIT_HAPTIC)) {
      s_bHapticStarted = true;
      // The first open follows in a later frame.
      s_uiHapticStartFrame = s_uiFrame;
      return false;
    }
    SDL_Log("force feedback: SDL could not start its haptic subsystem: %s", SDL_GetError());
  } else {
    const tInputDevice *pDevice;

    if (s_uiFrame - s_uiHapticStartFrame < FF_WHEEL_REOPEN_FRAMES)
      return false;
    pDevice = ForceFeedbackOpenCandidate(pLife, pBound, pLife->iTries);
    SDL_Log("force feedback: open try %d of %d for player %d (%s) on \"%s\" (joystick %u) at %llu ms",
            pLife->iTries + 1, FF_WHEEL_OPEN_TRIES, iPlayer + 1, szReason, pDevice->szName, (unsigned)pDevice->joyId,
            (unsigned long long)ullNowMs);
    if (ForceFeedbackWheelOpenDevice(pWheel, pDevice)) {
      pLife->joyLastGood = pDevice->joyId;
      ForceFeedbackWheelLifeReset(pLife);
      return true;
    }
  }

  ++pLife->iTries;
  pLife->ullNextTryMs = ullNowMs + FF_WHEEL_RETRY_MS;
  if (pLife->iTries >= FF_WHEEL_OPEN_TRIES) {
    pLife->bGaveUp = true;
    SDL_Log("force feedback: the wheel of player %d did not open in %d tries; no more tries until the wheel option, "
            "the devices or the steering binding change", iPlayer + 1, FF_WHEEL_OPEN_TRIES);
  }
  return false;
}

//-------------------------------------------------------------------------------------------------

// The strongest running event of a player among uiEvents (one bit per event), 0..1: the heavy
// motor's level as mixed for a pad (size, envelope, the event's effect level and Rumble).
static float ForceFeedbackRunningLevel(const tForceFeedbackPlayer *pPlayer, uint32 uiEvents, uint64 ullNowMs)
{
  float fLevel = 0.0f;

  for (int i = 0; i < pPlayer->iNumActive; ++i) {
    const tForceFeedbackActive *pActive = &pPlayer->aActive[i];
    float fEnvelope;

    if ((uiEvents & (1u << pActive->iEvent)) == 0)
      continue;
    fEnvelope = ForceFeedbackEnvelope(pActive, ullNowMs);
    if (fEnvelope > 0.0f)
      fLevel = ForceFeedbackMax(fLevel, pActive->fLow * fEnvelope *
                                        ForceFeedbackEffectFactor(s_aEventInfo[pActive->iEvent].iEffect));
  }
  return ForceFeedbackClamp01(fLevel);
}

//-------------------------------------------------------------------------------------------------

// The largest force an effect can make, as the parameter that bounds it: a condition's saturation
// (0..0xFFFF) or the size of a constant level or sine magnitude (0..0x7FFF). Both scales are
// shares of the device's range.
static float ForceFeedbackEffectShare(int iSlot, int iA, int iB)
{
  if (iSlot == FF_SLOT_SPRING || iSlot == FF_SLOT_DAMPER)
    return (float)iB / 65535.0f;
  return (float)abs(iA) / 32767.0f;
}

//-------------------------------------------------------------------------------------------------

// THE TORQUE BUDGET: the device adds up the effects that run together, so the four effects share
// one budget, fBudget (FF_WHEEL_TORQUE_CAP x strength / 10 of the device's range). The worst case
// of each effect (the spring's and the damper's saturation, the size of the push and of the
// vibration) is summed; when the sum exceeds the budget all four are scaled by budget / sum, so
// the sum of all running forces never exceeds it, whatever the device. The spring's coefficient
// does not enter the sum: a condition's force is at most its saturation (the coefficient only
// sets how soon it gets there). It follows from the scaled saturation: saturation /
// FF_WHEEL_SPRING_KNEE, at most 1.0 (0x7FFF).
//
// Between frames: an effect that grows (or is renewed) is sent only after every effect that gets
// smaller or stops has been sent in this frame. When nothing grows, a smaller effect may wait for
// the regular send rule; every force on the device is then at or below last frame's. So the sum on
// the device never exceeds the budget either.
//
// pReadout, when not NULL, gets the spring saturation sent and the share of the lock where it is
// reached.
static void ForceFeedbackWheelBudget(tForceFeedbackWheel *pWheel, float fBudget, const tForceFeedbackWheelForces *pForces,
                                     tForceFeedbackWheelReadout *pReadout, uint64 ullNowMs)
{
  float fSpringCoef;
  float afShare[FF_SLOT_COUNT];
  bool abWanted[FF_SLOT_COUNT];
  bool abShrinks[FF_SLOT_COUNT];
  int aiA[FF_SLOT_COUNT];
  int aiB[FF_SLOT_COUNT];
  float fSum = 0.0f;
  float fScale = 1.0f;
  bool bGrowthDue = false;

  afShare[FF_SLOT_SPRING] = ForceFeedbackClamp01(pForces->fSpringSat);
  afShare[FF_SLOT_DAMPER] = ForceFeedbackClamp01(pForces->fDamperSat);
  afShare[FF_SLOT_PUSH] = ForceFeedbackClamp01(fabsf(pForces->fPush));
  afShare[FF_SLOT_VIBE] = ForceFeedbackClamp01(pForces->fVibe);

  for (int iSlot = 0; iSlot < FF_SLOT_COUNT; ++iSlot)
    fSum += afShare[iSlot];
  if (fSum > fBudget && fSum > 0.0f)
    fScale = fBudget / fSum;

  // Rounded down, so the scaled shares never add up to more than the budget.
  fSpringCoef = ForceFeedbackClamp01(afShare[FF_SLOT_SPRING] * fScale / FF_WHEEL_SPRING_KNEE);
  aiA[FF_SLOT_SPRING] = (int)(fSpringCoef * 32767.0f);
  aiB[FF_SLOT_SPRING] = (int)(afShare[FF_SLOT_SPRING] * fScale * 65535.0f);
  if (pReadout) {
    pReadout->fSpringSat = afShare[FF_SLOT_SPRING] * fScale;
    pReadout->fKnee = fSpringCoef > 0.0f ? pReadout->fSpringSat / fSpringCoef : FF_WHEEL_SPRING_KNEE;
  }
  aiA[FF_SLOT_DAMPER] = (int)(FF_WHEEL_DAMPER_COEF * 32767.0f);
  aiB[FF_SLOT_DAMPER] = (int)(afShare[FF_SLOT_DAMPER] * fScale * 65535.0f);
  aiA[FF_SLOT_PUSH] = (int)(afShare[FF_SLOT_PUSH] * fScale * 32767.0f) * (pForces->fPush < 0.0f ? -1 : 1);
  aiB[FF_SLOT_PUSH] = 0;
  aiA[FF_SLOT_VIBE] = (int)(afShare[FF_SLOT_VIBE] * fScale * 32767.0f);
  aiB[FF_SLOT_VIBE] = pForces->iPeriod;

  for (int iSlot = 0; iSlot < FF_SLOT_COUNT; ++iSlot) {
    const tForceFeedbackSlot *pSlot = &pWheel->aSlots[iSlot];

    if (iSlot == FF_SLOT_SPRING)
      abWanted[iSlot] = aiA[iSlot] > 0 && aiB[iSlot] > 0;
    else if (iSlot == FF_SLOT_DAMPER)
      abWanted[iSlot] = aiB[iSlot] > 0;
    else
      abWanted[iSlot] = aiA[iSlot] != 0;
    abShrinks[iSlot] = !abWanted[iSlot] ||
                       (pSlot->bRunning && ForceFeedbackEffectShare(iSlot, aiA[iSlot], aiB[iSlot]) <
                                               ForceFeedbackEffectShare(iSlot, pSlot->iA, pSlot->iB));
    if (!abShrinks[iSlot] && !pSlot->bUnusable && ForceFeedbackSlotDue(pSlot, iSlot, aiA[iSlot], aiB[iSlot], ullNowMs))
      bGrowthDue = true;
  }

  // First the effects that stop or get smaller, then the others.
  for (int iPass = 0; iPass < 2; ++iPass) {
    for (int iSlot = 0; iSlot < FF_SLOT_COUNT; ++iSlot) {
      if (abShrinks[iSlot] == (iPass == 0))
        ForceFeedbackSendEffect(pWheel, iSlot, abWanted[iSlot], aiA[iSlot], aiB[iSlot],
                                abShrinks[iSlot] && bGrowthDue, ullNowMs);
    }
  }
}

//-------------------------------------------------------------------------------------------------

// This frame's forces on one wheel, from the state read by ForceFeedbackObserveWheel. bRace: the
// player's car runs; bTest: the TEST push. A = fBudget.
//
// - Cornering spring (device condition effect): saturation A x 0.55 x Cornering / 7 x fSat, the
//   cornering the full lock commands at this speed, capped where that command passes the car's grip
//   limit; at least FF_WHEEL_MIN_SPRING of the full spring (zero steering effect: air, standstill,
//   stunned, dead leaves only that minimum). The force reaches the saturation at FF_WHEEL_SPRING_KNEE
//   of the lock (ForceFeedbackWheelBudget).
// - Damper: device stability, not physics. Saturation A x 0.10 x Damping / 7, whenever the race
//   runs.
// - Impact push (constant): a contact or wall impact with a side, A x 0.45 x its level; the side
//   follows the spin while iJumpMomentum is not 0, else the side taken when the impact started.
//   + is the game's left steering; which way that is on a device is UNVERIFIED (Invert direction).
// - Vibration (sine), the strongest of: an impact without a side (A x 0.45 x level, 40 ms), a
//   landing (A x 0.10 x level, 40 ms), tyre slip (A x 0.10 x the skid sound's share x Tyre slip
//   level, 25 ms). No engine or road vibration on a wheel.
static void ForceFeedbackWheelFrame(tForceFeedbackWheel *pWheel, const tForceFeedbackPlayer *pPlayer, bool bRace,
                                    bool bTest, uint64 ullNowMs)
{
  float fBudget = FF_WHEEL_TORQUE_CAP * (float)ForceFeedbackClampLevel(g_iForceFeedbackWheelStrength) / (float)FF_LEVEL_MAX;
  float fSign = g_bForceFeedbackWheelInvert ? -1.0f : 1.0f;
  bool bReadout = pPlayer == &s_aPlayers[0];
  tForceFeedbackWheelForces forces;

  memset(&forces, 0, sizeof(forces));
  forces.iPeriod = FF_WHEEL_BURST_PERIOD_MS;
  if (bReadout)
    s_wheelReadout.bValid = false;

  if (bRace && pPlayer->bObserved) {
    const tForceFeedbackWheelInput *pInput = &pPlayer->wheel;
    float fCornering = fBudget * FF_WHEEL_SHARE_SPRING *
                       (float)ForceFeedbackClampLevel(g_iForceFeedbackWheelCornering) / (float)FF_LEVEL_DEFAULT;
    float fSat = ForceFeedbackMax(pInput->fSat, FF_WHEEL_MIN_SPRING);
    float fImpact = ForceFeedbackRunningLevel(pPlayer, (1u << FF_EVENT_CONTACT) | (1u << FF_EVENT_WALL), ullNowMs);
    float fBurst = ForceFeedbackRunningLevel(pPlayer, (1u << FF_EVENT_HEAVY) | (1u << FF_EVENT_EXPLOSION), ullNowMs);
    float fLanding = ForceFeedbackRunningLevel(pPlayer, 1u << FF_EVENT_LANDING, ullNowMs);
    int iSide = pInput->iJump > 0 ? 1 : (pInput->iJump < 0 ? -1 : pInput->iImpactSide);
    float fPush = 0.0f;
    float fCandidate;

    forces.fSpringSat = fCornering * fSat;
    forces.fDamperSat = fBudget * FF_WHEEL_SHARE_DAMPER *
                        (float)ForceFeedbackClampLevel(g_iForceFeedbackWheelDamping) / (float)FF_LEVEL_DEFAULT;

    if (fImpact > 0.0f && iSide != 0)
      fPush = (float)iSide * FF_WHEEL_SHARE_IMPACT * fImpact;  // a share of A, + the game's left
    else
      fBurst = ForceFeedbackMax(fBurst, fImpact);
    forces.fPush = fSign * fPush * fBudget;

    forces.fVibe = FF_WHEEL_SHARE_IMPACT * fBurst * fBudget;
    fCandidate = FF_WHEEL_SHARE_VIBE * fLanding * fBudget;
    if (fCandidate > forces.fVibe)
      forces.fVibe = fCandidate;
    fCandidate = FF_WHEEL_SHARE_VIBE * pInput->fSkid * ForceFeedbackEffectFactor(FF_EFFECT_TYRES) * fBudget;
    if (fCandidate > forces.fVibe) {
      forces.fVibe = fCandidate;
      forces.iPeriod = FF_WHEEL_SLIP_PERIOD_MS;
    }

    if (bReadout) {
      s_wheelReadout.bValid = true;
      s_wheelReadout.iSlip = pInput->iSlip;
      s_wheelReadout.fPush = fPush;
    }
  }

  if (bTest) {
    // TEST: a push at 20 % of the torque budget with a positive level, then a negative one.
    uint64 ullElapsed = ullNowMs - s_ullWheelTestStartMs;
    forces.fPush = (ullElapsed < FF_WHEEL_TEST_MS ? 0.2f : -0.2f) * fSign * fBudget;
  }

  ForceFeedbackWheelBudget(pWheel, fBudget, &forces, bReadout && s_wheelReadout.bValid ? &s_wheelReadout : NULL,
                           ullNowMs);
}

//-------------------------------------------------------------------------------------------------

// THE WHEEL LIFECYCLE, per player:
// - Closed: nothing is open. When the gate opens (the race runs for this player with window focus,
//   strength and Rumble above 0) or TEST runs, and the device bound to steering exists, the gate
//   first has to settle (race: FF_WHEEL_SETTLE_FRAMES frames and FF_WHEEL_SETTLE_MS open; TEST: no
//   wait), the input layer's devices must have been pumped FF_WHEEL_DEVICES_FRAMES frames since
//   they were last reopened, and ForceFeedbackWheelTryOpen's own waits apply. Then open tries.
// - Engaged: open and the gate open; the forces of ForceFeedbackWheelFrame are sent.
// - Parked: open and the gate closed (pause, ESC menu, menus, replay, focus loss, race end, TEST
//   over, strength or Rumble at 0): own effects stopped by id, autocentre back on, device open.
// - Closed again only when the master or wheel option is turned off, strength or Rumble stays at 0
//   for FF_WHEEL_ZERO_CLOSE_MS (a slider dragged through 0 does not cycle the device; the forces
//   are already stopped by the park), the bound device changes, the input layer closes its devices
//   (ForceFeedbackInputDevicesClosing), the safety net trips, or at shutdown. Nothing opens in the
//   frame of a close.
// Device choice is stable: an open wheel is kept while its entry is still an opened force feedback
// joystick that is the bound device or has the bound device's vendor and product ids.
static void ForceFeedbackWheels(bool bFocused, bool bRace, uint64 ullNowMs)
{
  bool bTest = s_bWheelTestActive && ullNowMs - s_ullWheelTestStartMs < 2 * FF_WHEEL_TEST_MS;
  bool bAllowed = g_bForceFeedbackEnabled && !ForceFeedbackUnavailable() && g_bForceFeedbackWheel && !s_bWheelOffForRun;
  bool bZero = g_iForceFeedbackWheelStrength <= 0 || g_iForceFeedbackRumble <= 0;
  bool bZeroLong;
  bool bKeepHaptic = false;
  const tInputDevice *pBound0 = NULL;

  if (!bTest)
    s_bWheelTestActive = false;
  s_wheelReadout.bValid = false;

  if (!bZero)
    s_ullWheelZeroSinceMs = 0;
  else if (!s_ullWheelZeroSinceMs)
    s_ullWheelZeroSinceMs = ullNowMs;
  bZeroLong = bZero && ullNowMs - s_ullWheelZeroSinceMs >= FF_WHEEL_ZERO_CLOSE_MS;

  for (int iPlayer = 0; iPlayer < FF_PLAYERS; ++iPlayer) {
    tForceFeedbackWheel *pWheel = &s_aWheels[iPlayer];
    tForceFeedbackWheelLife *pLife = &s_aWheelLife[iPlayer];
    bool bPlayerRace = bRace && ForceFeedbackPlayerCar(iPlayer) >= 0;
    bool bPlayerTest = bTest && iPlayer == 0;
    bool bEngage = bAllowed && bFocused && !bZero && (bPlayerRace || bPlayerTest);
    const tInputDevice *pBound = bAllowed ? ForceFeedbackSteeringDevice(iPlayer) : NULL;

    if (iPlayer == 0)
      pBound0 = pBound;
    else if (pBound && pBound0 && ForceFeedbackSameWheel(pBound, pBound0))
      pBound = NULL;  // both players steer with one wheel: player 1 drives it

    if (!bAllowed && !s_bWheelOffForRun)
      ForceFeedbackWheelLifeReset(pLife);  // turning the option on again starts the tries afresh

    if (bEngage && !pLife->bEngaged) {
      pLife->uiEngagedFrame = s_uiFrame;
      pLife->ullEngagedMs = ullNowMs;
    }
    pLife->bEngaged = bEngage;

    if (pWheel->pHaptic) {
      const tInputDevice *pOpen = ForceFeedbackDeviceById(pWheel->joyId);
      const char *szClose = NULL;

      if (!bAllowed)
        szClose = s_bWheelOffForRun ? "safety net" : "option turned off";
      else if (!pBound || !ForceFeedbackSameWheel(pOpen, pBound))
        szClose = "device changed";
      else if (bZeroLong)
        szClose = "strength or Rumble at 0";
      if (szClose) {
        ForceFeedbackWheelClose(pWheel, szClose);
        if (pBound)
          ForceFeedbackWheelLifeReset(pLife);
        continue;
      }
    }

    if (!pWheel->pHaptic) {
      bool bSettled = bPlayerTest ||
                      (s_uiFrame - pLife->uiEngagedFrame >= FF_WHEEL_SETTLE_FRAMES &&
                       ullNowMs - pLife->ullEngagedMs >= FF_WHEEL_SETTLE_MS);

      bool bOpened = false;

      if (pBound && bEngage && bSettled && s_uiFrame - s_uiDevicesFrame >= FF_WHEEL_DEVICES_FRAMES)
        bOpened = ForceFeedbackWheelTryOpen(iPlayer, pBound, bPlayerRace ? "race gate open" : "test", ullNowMs);
      if (pLife->iTries > 0 && !pLife->bGaveUp)
        bKeepHaptic = true;  // more tries to come
      if (!bOpened)
        continue;
    }

    bKeepHaptic = true;
    if (bEngage) {
      ForceFeedbackWheelEngage(pWheel, bPlayerRace ? "race gate open" : "test");
      ForceFeedbackWheelFrame(pWheel, &s_aPlayers[iPlayer], bPlayerRace, bPlayerTest, ullNowMs);
    } else {
      ForceFeedbackWheelPark(pWheel, !bFocused ? "focus lost" : (bZero ? "strength or Rumble at 0" : "gate closed"));
    }
  }

  if (s_bWheelOffForRun)
    ForceFeedbackCloseWheels("safety net");
  else if (!bKeepHaptic && !s_aWheels[0].pHaptic && !s_aWheels[1].pHaptic &&
           (!s_bHapticStarted || s_uiFrame - s_uiHapticStartFrame >= FF_WHEEL_REOPEN_FRAMES))
    ForceFeedbackQuitHaptic();
}

#endif

//-------------------------------------------------------------------------------------------------

bool ForceFeedbackWheelBound(void)
{
#if defined(FF_WHEEL_SUPPORTED)
  for (int iPlayer = 0; iPlayer < FF_PLAYERS; ++iPlayer) {
    if (ForceFeedbackSteeringDevice(iPlayer))
      return true;
  }
#endif
  return false;
}

//-------------------------------------------------------------------------------------------------

bool ForceFeedbackWheelOpen(void)
{
#if defined(FF_WHEEL_SUPPORTED)
  return s_aWheels[0].pHaptic != NULL || s_aWheels[1].pHaptic != NULL;
#else
  return false;
#endif
}

//-------------------------------------------------------------------------------------------------

void ForceFeedbackUpdate(SDL_Window *pWindow)
{
  uint64 ullNowMs = SDL_GetTicks();
  bool bRace = ForceFeedbackRaceRunning(ullNowMs);
  bool bFocused = ForceFeedbackWindowFocused(pWindow);
  bool bOn = bFocused && g_bForceFeedbackEnabled && !ForceFeedbackUnavailable() && g_iForceFeedbackRumble > 0;
  float fTestLow = 0.0f;
  float fTestHigh = 0.0f;
  int iCount;

  ForceFeedbackInit();
#if defined(FF_WHEEL_SUPPORTED)
  // One call per frame, right after roller.c UpdateSDL pumped SDL's events (and with them the
  // joysticks).
  ++s_uiFrame;
#endif

  for (int iPlayer = 0; iPlayer < FF_PLAYERS; ++iPlayer) {
    tForceFeedbackPlayer *pPlayer = &s_aPlayers[iPlayer];
    int iCar = ForceFeedbackPlayerCar(iPlayer);

    pPlayer->fLow = 0.0f;
    pPlayer->fHigh = 0.0f;
    if (!bOn || !bRace || iCar < 0) {
      // A closed gate drops everything; nothing resumes when it opens again.
      ForceFeedbackDropPlayer(pPlayer);
      continue;
    }

#if defined(FF_WHEEL_SUPPORTED)
    ForceFeedbackObserveWheel(pPlayer, iCar);
#endif
    ForceFeedbackStartPending(pPlayer, ullNowMs);
    ForceFeedbackObserveCar(pPlayer, iCar, ullNowMs);
    ForceFeedbackMixActive(pPlayer, ullNowMs);
  }

#if defined(FF_WHEEL_SUPPORTED)
  ForceFeedbackWheels(bFocused, bRace, ullNowMs);
#endif

  if (s_bTestActive) {
    float fEnvelope = ForceFeedbackEnvelope(&s_test, ullNowMs);

    if (!bOn || fEnvelope < 0.0f) {
      s_bTestActive = false;
    } else {
      float fFactor = ForceFeedbackEffectFactor(-1) * (float)FF_LEVEL_MAX / (float)FF_LEVEL_DEFAULT;

      fTestLow = s_test.fLow * fFactor;
      fTestHigh = s_test.fHigh * fFactor;
    }
  }

  iCount = InputGetDeviceCount();
  if (iCount > FF_MAX_DEVICES)
    iCount = FF_MAX_DEVICES;
  for (int i = 0; i < iCount; ++i) {
    const tInputDevice *pDevice = InputGetDevice(i);
    float fLow = 0.0f;
    float fHigh = 0.0f;

    if (!ForceFeedbackDeviceCanRumble(i, pDevice))
      continue;

    for (int iPlayer = 0; iPlayer < FF_PLAYERS; ++iPlayer) {
      const tForceFeedbackPlayer *pPlayer = &s_aPlayers[iPlayer];

      if ((pPlayer->fLow > 0.0f || pPlayer->fHigh > 0.0f) && ForceFeedbackDeviceBoundToPlayer(pDevice, iPlayer)) {
        fLow = ForceFeedbackMax(fLow, pPlayer->fLow);
        fHigh = ForceFeedbackMax(fHigh, pPlayer->fHigh);
      }
    }
    // TEST reaches every controller that can rumble, bound or not.
    fLow = ForceFeedbackMax(fLow, fTestLow);
    fHigh = ForceFeedbackMax(fHigh, fTestHigh);

    ForceFeedbackOutput(i, pDevice, ForceFeedbackClamp01(fLow), ForceFeedbackClamp01(fHigh), ullNowMs);
  }
}

//-------------------------------------------------------------------------------------------------

void ForceFeedbackInputDevicesClosing(void)
{
  // The input layer is about to close every device (a hotplug refresh, a backend switch or its
  // shutdown); closing a joystick stops its rumble in SDL. The channels are read again from the
  // reopened devices on the next frame. The haptic devices use the joysticks' own devices and
  // are closed first, with the haptic subsystem; a later frame reopens them when wanted.
#if defined(FF_WHEEL_SUPPORTED)
  ForceFeedbackCloseWheels("input devices closing");
  for (int i = 0; i < FF_PLAYERS; ++i)
    ForceFeedbackWheelLifeReset(&s_aWheelLife[i]);
  // The devices reopen after this call, within the same frame: no open until SDL has pumped
  // them FF_WHEEL_DEVICES_FRAMES more frames.
  s_uiDevicesFrame = s_uiFrame + 1;
#endif
  memset(s_aChannels, 0, sizeof(s_aChannels));
}

//-------------------------------------------------------------------------------------------------

void ForceFeedbackShutdown(void)
{
#if defined(FF_WHEEL_SUPPORTED)
  ForceFeedbackCloseWheels("shutdown");
#endif
  ForceFeedbackStopAll();
  for (int i = 0; i < FF_PLAYERS; ++i)
    ForceFeedbackResetPlayer(&s_aPlayers[i]);
  memset(s_aChannels, 0, sizeof(s_aChannels));
  s_bTestActive = false;
}

//-------------------------------------------------------------------------------------------------

void ForceFeedbackTest(void)
{
  if (!g_bForceFeedbackEnabled)
    return;
  ForceFeedbackMakeActive(&s_test, FF_EVENT_TEST, 1.0f, SDL_GetTicks());
  s_bTestActive = true;
  s_ullWheelTestStartMs = SDL_GetTicks();
  s_bWheelTestActive = true;
}

//-------------------------------------------------------------------------------------------------

const char *ForceFeedbackEffectLabel(int iEffect)
{
  if (iEffect < 0 || iEffect >= FF_EFFECT_COUNT)
    return "";
  return s_aszEffectLabels[iEffect];
}

//-------------------------------------------------------------------------------------------------

// A level 0..10; anything that is not a number reads as the default.
static int ForceFeedbackParseLevel(const char *szValue, int iDefault)
{
  char *szEnd;
  long lValue;

  if (!szValue || !*szValue)
    return iDefault;

  lValue = strtol(szValue, &szEnd, 10);
  if (szEnd == szValue)
    return iDefault;
  if (lValue < 0)
    return 0;
  if (lValue > FF_LEVEL_MAX)
    return FF_LEVEL_MAX;
  return (int)lValue;
}

//-------------------------------------------------------------------------------------------------

// On or Off (also 1/0, true/false, yes/no); anything else reads as the default.
static bool ForceFeedbackParseSwitch(const char *szValue, bool bDefault)
{
  if (!szValue)
    return bDefault;
  if (SDL_strcasecmp(szValue, "On") == 0 || SDL_strcasecmp(szValue, "1") == 0 ||
      SDL_strcasecmp(szValue, "true") == 0 || SDL_strcasecmp(szValue, "yes") == 0)
    return true;
  if (SDL_strcasecmp(szValue, "Off") == 0 || SDL_strcasecmp(szValue, "0") == 0 ||
      SDL_strcasecmp(szValue, "false") == 0 || SDL_strcasecmp(szValue, "no") == 0)
    return false;
  return bDefault;
}

//-------------------------------------------------------------------------------------------------

int ForceFeedbackParseSetting(const char *szName, const char *szValue)
{
  if (!szName)
    return 0;

  if (SDL_strcasecmp(szName, "ForceFeedbackEnabled") == 0) {
    g_bForceFeedbackEnabled = ForceFeedbackParseSwitch(szValue, false);
    return 1;
  }

  if (SDL_strcasecmp(szName, "ForceFeedbackRumble") == 0) {
    g_iForceFeedbackRumble = ForceFeedbackParseLevel(szValue, FF_RUMBLE_DEFAULT);
    return 1;
  }

  for (int i = 0; i < FF_EFFECT_COUNT; ++i) {
    if (SDL_strcasecmp(szName, s_aszEffectKeys[i]) == 0) {
      g_aiForceFeedbackEffectLevel[i] = ForceFeedbackParseLevel(szValue, FF_LEVEL_DEFAULT);
      return 1;
    }
  }

  if (SDL_strcasecmp(szName, "ForceFeedbackWheel") == 0) {
    g_bForceFeedbackWheel = ForceFeedbackParseSwitch(szValue, false);
    return 1;
  }
  if (SDL_strcasecmp(szName, "ForceFeedbackWheelStrength") == 0) {
    g_iForceFeedbackWheelStrength = ForceFeedbackParseLevel(szValue, FF_WHEEL_STRENGTH_DEFAULT);
    return 1;
  }
  if (SDL_strcasecmp(szName, "ForceFeedbackWheelCornering") == 0) {
    g_iForceFeedbackWheelCornering = ForceFeedbackParseLevel(szValue, FF_WHEEL_CORNERING_DEFAULT);
    return 1;
  }
  if (SDL_strcasecmp(szName, "ForceFeedbackWheelDamping") == 0) {
    g_iForceFeedbackWheelDamping = ForceFeedbackParseLevel(szValue, FF_WHEEL_DAMPING_DEFAULT);
    return 1;
  }
  if (SDL_strcasecmp(szName, "ForceFeedbackWheelInvert") == 0) {
    g_bForceFeedbackWheelInvert = ForceFeedbackParseSwitch(szValue, false);
    return 1;
  }

  return 0;
}

//-------------------------------------------------------------------------------------------------

void ForceFeedbackWriteConfig(FILE *fp)
{
  if (!fp)
    return;

  fprintf(fp, "ForceFeedbackEnabled=%s\n", g_bForceFeedbackEnabled ? "On" : "Off");
  fprintf(fp, "ForceFeedbackRumble=%d\n", ForceFeedbackClampLevel(g_iForceFeedbackRumble));
  for (int i = 0; i < FF_EFFECT_COUNT; ++i)
    fprintf(fp, "%s=%d\n", s_aszEffectKeys[i], ForceFeedbackClampLevel(g_aiForceFeedbackEffectLevel[i]));
  fprintf(fp, "ForceFeedbackWheel=%s\n", g_bForceFeedbackWheel ? "On" : "Off");
  fprintf(fp, "ForceFeedbackWheelStrength=%d\n", ForceFeedbackClampLevel(g_iForceFeedbackWheelStrength));
  fprintf(fp, "ForceFeedbackWheelCornering=%d\n", ForceFeedbackClampLevel(g_iForceFeedbackWheelCornering));
  fprintf(fp, "ForceFeedbackWheelDamping=%d\n", ForceFeedbackClampLevel(g_iForceFeedbackWheelDamping));
  fprintf(fp, "ForceFeedbackWheelInvert=%s\n", g_bForceFeedbackWheelInvert ? "On" : "Off");
}

//-------------------------------------------------------------------------------------------------

int ForceFeedbackRumbleDeviceCount(void)
{
  int iCount = InputGetDeviceCount();
  int iRumble = 0;

  if (iCount > FF_MAX_DEVICES)
    iCount = FF_MAX_DEVICES;
  for (int i = 0; i < iCount; ++i) {
    if (ForceFeedbackDeviceCanRumble(i, InputGetDevice(i)))
      ++iRumble;
  }
  return iRumble;
}

//-------------------------------------------------------------------------------------------------

void ForceFeedbackGetStatus(char *szOut, int iOutLen)
{
  int iCount;

  if (!szOut || iOutLen <= 0)
    return;

  if (!g_bForceFeedbackEnabled) {
    SDL_snprintf(szOut, (size_t)iOutLen, "Force feedback is off");
    return;
  }
  if (ForceFeedbackUnavailable()) {
    SDL_snprintf(szOut, (size_t)iOutLen, "Not available with the WinMM input backend");
    return;
  }

#if defined(FF_WHEEL_SUPPORTED)
  if (s_aWheels[0].pHaptic) {
    uint32 uiFeatures = s_aWheels[0].uiFeatures;

    SDL_snprintf(szOut, (size_t)iOutLen, "P1: %s (force feedback:%s%s%s%s)", s_aWheels[0].szName,
                 (uiFeatures & SDL_HAPTIC_SPRING) ? " spring" : "", (uiFeatures & SDL_HAPTIC_DAMPER) ? " damper" : "",
                 (uiFeatures & SDL_HAPTIC_CONSTANT) ? " constant" : "", (uiFeatures & SDL_HAPTIC_SINE) ? " sine" : "");
    return;
  }
  if (g_bForceFeedbackWheel && s_aWheelLife[0].bGaveUp) {
    SDL_snprintf(szOut, (size_t)iOutLen, "Wheel did not open (see the log)");
    return;
  }
  if (g_bForceFeedbackWheel && s_aWheelLife[0].iTries > 0) {
    SDL_snprintf(szOut, (size_t)iOutLen, "Wheel opening, try %d of %d", s_aWheelLife[0].iTries + 1, FF_WHEEL_OPEN_TRIES);
    return;
  }
  {
    const tInputDevice *pWheelDevice = ForceFeedbackSteeringDevice(0);

    if (pWheelDevice) {
      SDL_snprintf(szOut, (size_t)iOutLen, "P1: %s (force feedback)",
                   pWheelDevice->szName[0] ? pWheelDevice->szName : "wheel");
      return;
    }
  }
#endif

  iCount = InputGetDeviceCount();
  if (iCount > FF_MAX_DEVICES)
    iCount = FF_MAX_DEVICES;
  for (int i = 0; i < iCount; ++i) {
    const tInputDevice *pDevice = InputGetDevice(i);

    if (ForceFeedbackDeviceCanRumble(i, pDevice) && ForceFeedbackDeviceBoundToPlayer(pDevice, 0)) {
      SDL_snprintf(szOut, (size_t)iOutLen, "P1: %s (rumble)", pDevice->szName[0] ? pDevice->szName : "controller");
      return;
    }
  }

  if (ForceFeedbackRumbleDeviceCount() > 0)
    SDL_snprintf(szOut, (size_t)iOutLen, "No controller of player 1 can rumble");
  else
    SDL_snprintf(szOut, (size_t)iOutLen, "No controller can rumble");
}

//-------------------------------------------------------------------------------------------------

void ForceFeedbackGetReadout(char *szOut, int iOutLen)
{
  float fLow = 0.0f;
  float fHigh = 0.0f;
  bool bRunning = false;

  if (!szOut || iOutLen <= 0)
    return;

  if (s_bWheelOffForRun) {
    SDL_snprintf(szOut, (size_t)iOutLen, "Force feedback off for this run (see log)");
    return;
  }
#if defined(FF_WHEEL_SUPPORTED)
  if (s_aWheels[0].pHaptic) {
    // The live wheel values: the spring's saturation sent (share of the device's range) and the
    // share of the lock where the force reaches it, the slip angle, the push as a share of the
    // budget (+ the game's left steering, before Invert direction).
    if (s_wheelReadout.bValid)
      SDL_snprintf(szOut, (size_t)iOutLen, "Wheel: spring %.1f %% from %d %% lock, slip %d deg, push %+.2f",
                   (double)(s_wheelReadout.fSpringSat * 100.0f), (int)(s_wheelReadout.fKnee * 100.0f + 0.5f),
                   abs(s_wheelReadout.iSlip) * 360 / 16384, (double)s_wheelReadout.fPush);
    else
      SDL_snprintf(szOut, (size_t)iOutLen, "Wheel: open, no race");
    return;
  }
#endif

  for (int i = 0; i < FF_MAX_DEVICES; ++i) {
    if (!s_aChannels[i].bRunning)
      continue;
    bRunning = true;
    fLow = ForceFeedbackMax(fLow, s_aChannels[i].fLow);
    fHigh = ForceFeedbackMax(fHigh, s_aChannels[i].fHigh);
  }

  if (bRunning)
    SDL_snprintf(szOut, (size_t)iOutLen, "Sent: low %.2f high %.2f", (double)fLow, (double)fHigh);
  else
    SDL_snprintf(szOut, (size_t)iOutLen, "Sent: nothing");
}
