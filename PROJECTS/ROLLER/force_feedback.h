#ifndef _ROLLER_FORCE_FEEDBACK_H
#define _ROLLER_FORCE_FEEDBACK_H
//-------------------------------------------------------------------------------------------------
#include "types.h"
#include <SDL3/SDL.h>
#include <stdio.h>
//-------------------------------------------------------------------------------------------------

// Controller rumble for the local players' cars. The game state is only read, never written, and
// no random numbers are drawn, so rumble cannot change a race or a network session.

#define FF_LEVEL_MAX     10
#define FF_LEVEL_DEFAULT 7   // an effect level of 7 plays the effect as tuned
#define FF_RUMBLE_DEFAULT 7  // master rumble 0 (off) to 10
#define FF_WHEEL_STRENGTH_DEFAULT 3  // 0..10; 10 is FF_WHEEL_TORQUE_CAP of the device's range
#define FF_WHEEL_CORNERING_DEFAULT 5 // 0..10; 7 is the cornering spring as tuned
#define FF_WHEEL_DAMPING_DEFAULT 3   // 0..10; 7 is the damper as tuned
#define FF_WHEEL_TORQUE_CAP 0.85f    // the sum of all running forces stays at or below this share
                                     // of the device's range at strength 10 (strength / 10 of it);
                                     // tuned on an 8 Nm direct drive base, strength 7 = the 0.60
                                     // that felt right there at strength 10

// Force feedback on wheels and force feedback joysticks exists on desktop only.
#if !defined(IS_WASM) && !defined(IS_ANDROID)
#define FF_WHEEL_SUPPORTED
#endif

typedef enum
{
  FF_EFFECT_IMPACTS,
  FF_EFFECT_LANDINGS,
  FF_EFFECT_ENGINE,
  FF_EFFECT_ROAD,
  FF_EFFECT_TYRES,
  FF_EFFECT_GEARS,
  FF_EFFECT_BOOST,
  FF_EFFECT_COUNT
} eForceFeedbackEffect;

//-------------------------------------------------------------------------------------------------

extern bool g_bForceFeedbackEnabled;  // off: nothing is opened or sent at all
extern int g_iForceFeedbackRumble;
extern int g_aiForceFeedbackEffectLevel[FF_EFFECT_COUNT];
extern bool g_bForceFeedbackWheel;
extern int g_iForceFeedbackWheelStrength;
extern int g_iForceFeedbackWheelCornering;
extern int g_iForceFeedbackWheelDamping;
extern bool g_bForceFeedbackWheelInvert;

//-------------------------------------------------------------------------------------------------

void ForceFeedbackUpdate(SDL_Window *pWindow);
void ForceFeedbackCarSound(int iSampleIdx, int iCarIdx, int iVolume);
void ForceFeedbackInputDevicesClosing(void);
void ForceFeedbackShutdown(void);
int ForceFeedbackParseSetting(const char *szName, const char *szValue);
void ForceFeedbackWriteConfig(FILE *fp);
const char *ForceFeedbackEffectLabel(int iEffect);
void ForceFeedbackTest(void);
bool ForceFeedbackUnavailable(void);
int ForceFeedbackRumbleDeviceCount(void);
bool ForceFeedbackWheelBound(void);
bool ForceFeedbackWheelOpen(void);
void ForceFeedbackGetStatus(char *szOut, int iOutLen);
void ForceFeedbackGetReadout(char *szOut, int iOutLen);

//-------------------------------------------------------------------------------------------------
#endif
