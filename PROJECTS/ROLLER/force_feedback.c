#include "force_feedback.h"
#include "3d.h"
#include "car.h"
#include "frontend.h"
#include "func2.h"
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
} tForceFeedbackPlayer;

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

static tForceFeedbackPlayer s_aPlayers[FF_PLAYERS];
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
    case SOUND_SAMPLE_BANK:
      ForceFeedbackQueue(iPlayer, FF_EVENT_WALL, ForceFeedbackVolumeMagnitude(iVolume, 98304.0f));
      break;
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

  if (pCar->iEngineState > 0) {
    float fRpm = ForceFeedbackClamp01(pCar->fRPMRatio);
    float fRough = 0.0f;

    // A damaged engine pulses the light motor; the pulse follows the real clock, not the game's
    // random numbers.
    if (pCar->fHealth < FF_DAMAGED_HEALTH && ((ullNowMs / 60u) & 1u))
      fRough = 0.08f * ForceFeedbackClamp01((FF_DAMAGED_HEALTH - pCar->fHealth) / FF_DAMAGED_HEALTH);
    ForceFeedbackHold(pPlayer, FF_EFFECT_ENGINE, 0.03f + 0.07f * fRpm, fRough);
  }

  if (bGrounded && pCar->iLaneType != 1 && fSpeed > FF_ROAD_MIN_SPEED)
    ForceFeedbackHold(pPlayer, FF_EFFECT_ROAD, 0.12f, 0.08f);

  if (bGrounded) {
    float fSlip = ForceFeedbackTyreSlip(pCar);

    if (fSlip > 0.0f)
      ForceFeedbackHold(pPlayer, FF_EFFECT_TYRES, 0.0f, 0.05f + 0.20f * fSlip);
  }
}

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
    ForceFeedbackStart(pPlayer, iEvent, pPlayer->afPending[iEvent], ullNowMs);
  }
}

//-------------------------------------------------------------------------------------------------

static void ForceFeedbackDropPlayer(tForceFeedbackPlayer *pPlayer)
{
  uint64 ullLastExplosionMs = pPlayer->ullLastExplosionMs;

  ForceFeedbackResetPlayer(pPlayer);
  pPlayer->ullLastExplosionMs = ullLastExplosionMs;
}

//-------------------------------------------------------------------------------------------------

bool ForceFeedbackUnavailable(void)
{
#if defined(_WIN32)
  return InputGetWindowsBackend() == INPUT_WINDOWS_BACKEND_WINMM;
#else
  return false;
#endif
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

    ForceFeedbackStartPending(pPlayer, ullNowMs);
    ForceFeedbackObserveCar(pPlayer, iCar, ullNowMs);
    ForceFeedbackMixActive(pPlayer, ullNowMs);
  }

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
  // reopened devices on the next frame.
  memset(s_aChannels, 0, sizeof(s_aChannels));
}

//-------------------------------------------------------------------------------------------------

void ForceFeedbackShutdown(void)
{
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
