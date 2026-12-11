/*
 * GPU frame capture for hardware renderer regression checks.
 *
 * Renders real tracks through the editor facade's windowless GPU path (the
 * same path the E1-S8 renderer-switch acceptance uses: draw_road plus
 * scene_render_gpu_end_frame_readback) and writes one PNG per frame plus a
 * manifest line "track camera profile hash". Two output directories are
 * compared with tools/compare_gpu_frames.py.
 *
 * This is a local tool, not a test: it needs a GPU and the retail track files,
 * so it is not part of `zig build test`.
 *
 * Usage:
 *   gpu_frame_capture --assets FATDATA_DIR --out OUTPUT_DIR
 *                     [--tracks 1,5,20] [--profiles default,msaa4x]
 *                     [--views FILE] [--no-auto] [--self-check]
 */

/* The build defines ROLLER_EDITOR_CORE for this tool. It is defined here too so
 * the file also compiles on its own: 3d.h declares main() with another
 * signature unless it is defined. */
#ifndef ROLLER_EDITOR_CORE
#define ROLLER_EDITOR_CORE 1
#endif

#include "3d.h"
#include "editor_api.h"
#include "editor_helpers.h"
#include "game_render.h"
#include "game_render_hw.h"
#include "horizon.h"
#include "loadtrak.h"
#include "png_writer.h"
#include "roller.h"

#define SDL_MAIN_HANDLED 1
#include <SDL3/SDL.h>
#include <SDL3/SDL_main.h>

#include <ctype.h>
#include <math.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CAPTURE_TRACK_COUNT 24
#define CAPTURE_AUTO_CHUNKS 8
/* Camera height above the chunk anchor, in road widths. The anchor is the
 * road centre half way along the chunk (transfrm.c initlocalsection and
 * moving.c store its negation in localdata[].pointAy[3]). */
#define CAPTURE_LIFT_ROAD_WIDTHS 0.25f
/* Where the test car stands, counted from the camera chunk in the viewing
 * direction, so that it is in front of the camera. */
#define CAPTURE_TEST_CAR_CHUNKS_AHEAD 4
/* The PRNG's own start state (roller.c g_uiRandState = 1). Clouds are
 * re-seeded with it after every track load, see capture_reset_clouds(). */
#define CAPTURE_CLOUD_SEED 1u
#define CAPTURE_MAX_WIDTH 1280u
#define CAPTURE_MAX_HEIGHT 800u
#define CAPTURE_NAME_MAX 96
#define CAPTURE_PATH_MAX 1024
#define CAPTURE_PI 3.14159265358979323846

static const float s_afAutoPitch[] = { 0.0f, -15.0f };

typedef struct
{
    const char *szName;
    uint32_t uiWidth;
    uint32_t uiHeight;
    eRollerEdAntiAliasing eAntiAliasing;
    eRollerEdTextureFilter eTextureFilter;
    uint32_t uiEmulateBorders;
    bool bSignsOnTop;
    bool bWireframe;
    int iCullMode;
    bool bTestCar;
} tCaptureProfile;

/*
 * Every profile is a full description: each frame sets every knob, so no
 * profile inherits state from the one before it. The base is the game's own
 * defaults (roller.c: nearest filter, 16x anisotropy level, trilinear on,
 * LOD bias -4, MSAA off, border emulation on, whole-track draw distance).
 * The order matters for the rebuild paths: MSAA, wireframe and cull each
 * switch on and back off between neighbouring frames.
 */
static const tCaptureProfile s_aProfiles[] = {
    { "default",      640u, 400u, ROLLER_ED_ANTI_ALIASING_OFF,
      ROLLER_ED_TEXTURE_FILTER_NEAREST, 1u, false, false, 0, false },
    { "msaa4x",       640u, 400u, ROLLER_ED_ANTI_ALIASING_4X,
      ROLLER_ED_TEXTURE_FILTER_NEAREST, 1u, false, false, 0, false },
    { "bilinear",     640u, 400u, ROLLER_ED_ANTI_ALIASING_OFF,
      ROLLER_ED_TEXTURE_FILTER_BILINEAR, 1u, false, false, 0, false },
    { "aniso16x",     640u, 400u, ROLLER_ED_ANTI_ALIASING_OFF,
      ROLLER_ED_TEXTURE_FILTER_ANISOTROPIC, 1u, false, false, 0, false },
    { "signs_on_top", 640u, 400u, ROLLER_ED_ANTI_ALIASING_OFF,
      ROLLER_ED_TEXTURE_FILTER_NEAREST, 1u, true, false, 0, false },
    { "borders_off",  640u, 400u, ROLLER_ED_ANTI_ALIASING_OFF,
      ROLLER_ED_TEXTURE_FILTER_NEAREST, 0u, false, false, 0, false },
    { "wireframe",    640u, 400u, ROLLER_ED_ANTI_ALIASING_OFF,
      ROLLER_ED_TEXTURE_FILTER_NEAREST, 1u, false, true, 0, false },
    { "cull_back",    640u, 400u, ROLLER_ED_ANTI_ALIASING_OFF,
      ROLLER_ED_TEXTURE_FILTER_NEAREST, 1u, false, false, 2, false },
    { "test_car",     640u, 400u, ROLLER_ED_ANTI_ALIASING_OFF,
      ROLLER_ED_TEXTURE_FILTER_NEAREST, 1u, false, false, 0, true },
    { "hires",       1280u, 800u, ROLLER_ED_ANTI_ALIASING_OFF,
      ROLLER_ED_TEXTURE_FILTER_NEAREST, 1u, false, false, 0, false },
};
#define CAPTURE_PROFILE_COUNT (sizeof(s_aProfiles) / sizeof(s_aProfiles[0]))

/* One hand-picked view from the --views file. */
typedef struct
{
    int iTrack;
    uint32_t uiChunk;
    float fAlong;
    float fSide;
    float fUp;
    float fYaw;
    float fPitch;
    int iLine;
    char szLabel[48];
} tViewSpec;

/* One resolved camera for the loaded track. */
typedef struct
{
    char szName[CAPTURE_NAME_MAX];
    float afPosition[3];
    float fYaw;
    float fPitch;
    uint32_t uiCarChunk;
} tCaptureView;

typedef struct
{
    const char *szAssetRoot;
    const char *szOutDir;
    const char *szViewsPath;
    bool abTrack[CAPTURE_TRACK_COUNT + 1];
    bool abProfile[CAPTURE_PROFILE_COUNT];
    bool bAutoViews;
    bool bSelfCheck;
    tViewSpec *pSpecs;
    int iSpecCount;
    FILE *pManifest;
    uint8_t *pPixels;
    uint8_t *pCheckPixels;
    size_t uiBufferSize;
    int iFrames;
    int iFailures;
    int iSelfCheckMismatches;
    int iResult;
    char szFatal[512];
} tCaptureContext;

/* ------------------------------------------------------------------------- */

static void capture_fail(tCaptureContext *pContext, const char *szFormat, ...)
{
    va_list Args;

    va_start(Args, szFormat);
    fprintf(stderr, "gpu_frame_capture: ");
    vfprintf(stderr, szFormat, Args);
    fprintf(stderr, "\n");
    va_end(Args);
    ++pContext->iFailures;
}

static uint64_t capture_hash_pixels(const uint8_t *pPixels, uint32_t uiWidth,
                                    uint32_t uiHeight)
{
    /* FNV-1a 64 over the dimensions and the tightly packed RGBA rows. */
    uint64_t ullHash = 0xcbf29ce484222325ull;
    uint32_t auiDims[2] = { uiWidth, uiHeight };
    const uint8_t *pDims = (const uint8_t *)auiDims;
    size_t uiSize = (size_t)uiWidth * uiHeight * 4u;

    for (size_t i = 0; i < sizeof(auiDims); ++i) {
        ullHash ^= pDims[i];
        ullHash *= 0x100000001b3ull;
    }
    for (size_t i = 0; i < uiSize; ++i) {
        ullHash ^= pPixels[i];
        ullHash *= 0x100000001b3ull;
    }
    return ullHash;
}

static int capture_parse_track(const char *szText)
{
    char *pEnd = NULL;
    long lTrack;

    if (SDL_strncasecmp(szText, "TRACK", 5) == 0)
        szText += 5;
    lTrack = strtol(szText, &pEnd, 10);
    if (pEnd == szText || (*pEnd != '\0' && SDL_strcasecmp(pEnd, ".TRK") != 0))
        return -1;
    if (lTrack < 1 || lTrack > CAPTURE_TRACK_COUNT)
        return -1;
    return (int)lTrack;
}

static bool capture_parse_track_list(tCaptureContext *pContext,
                                     const char *szList)
{
    char szCopy[512];
    char *pSave = NULL;

    snprintf(szCopy, sizeof(szCopy), "%s", szList);
    memset(pContext->abTrack, 0, sizeof(pContext->abTrack));
    for (const char *pToken = SDL_strtok_r(szCopy, ",", &pSave); pToken;
         pToken = SDL_strtok_r(NULL, ",", &pSave)) {
        int iTrack = capture_parse_track(pToken);
        if (iTrack < 0) {
            fprintf(stderr, "invalid track '%s' (expected 1-%d or TRACKn)\n",
                    pToken, CAPTURE_TRACK_COUNT);
            return false;
        }
        pContext->abTrack[iTrack] = true;
    }
    return true;
}

static bool capture_parse_profile_list(tCaptureContext *pContext,
                                       const char *szList)
{
    char szCopy[512];
    char *pSave = NULL;

    snprintf(szCopy, sizeof(szCopy), "%s", szList);
    memset(pContext->abProfile, 0, sizeof(pContext->abProfile));
    for (const char *pToken = SDL_strtok_r(szCopy, ",", &pSave); pToken;
         pToken = SDL_strtok_r(NULL, ",", &pSave)) {
        bool bFound = false;
        for (size_t i = 0; i < CAPTURE_PROFILE_COUNT; ++i) {
            if (strcmp(pToken, s_aProfiles[i].szName) == 0) {
                pContext->abProfile[i] = true;
                bFound = true;
            }
        }
        if (!bFound) {
            fprintf(stderr, "unknown profile '%s'\n", pToken);
            return false;
        }
    }
    return true;
}

static void capture_sanitize(char *szText)
{
    for (char *p = szText; *p; ++p) {
        if (!isalnum((unsigned char)*p) && *p != '_' && *p != '-')
            *p = '_';
    }
}

/*
 * Views file: one view per line, '#' starts a comment.
 *   TRACKn chunk along side up yaw pitch [label]
 * along/side/up are world units from the chunk anchor: along the chunk
 * heading, along the heading turned +90 degrees, and world +Z. yaw is in
 * degrees relative to the chunk heading (180 looks back down the track);
 * pitch is in degrees, negative looks down.
 */
static bool capture_load_views(tCaptureContext *pContext, const char *szPath)
{
    FILE *pFile = fopen(szPath, "r");
    char szLine[512];
    int iLine = 0;
    int iCapacity = 0;

    if (!pFile) {
        fprintf(stderr, "cannot open views file '%s'\n", szPath);
        return false;
    }
    while (fgets(szLine, sizeof(szLine), pFile)) {
        char szTrack[32];
        char szLabel[48];
        unsigned int uiChunk;
        float afValues[5];
        char *pComment = strchr(szLine, '#');
        int iFields;
        tViewSpec *pSpec;

        ++iLine;
        if (pComment)
            *pComment = '\0';
        szLabel[0] = '\0';
        iFields = sscanf(szLine, "%31s %u %f %f %f %f %f %47s", szTrack,
                         &uiChunk, &afValues[0], &afValues[1], &afValues[2],
                         &afValues[3], &afValues[4], szLabel);
        if (iFields <= 0)
            continue;
        if (iFields < 7 || capture_parse_track(szTrack) < 0) {
            fprintf(stderr, "%s:%d: expected 'TRACKn chunk along side up "
                    "yaw pitch [label]'\n", szPath, iLine);
            fclose(pFile);
            return false;
        }
        if (pContext->iSpecCount == iCapacity) {
            int iNewCapacity = iCapacity ? iCapacity * 2 : 16;
            tViewSpec *pNew = (tViewSpec *)realloc(
                pContext->pSpecs, (size_t)iNewCapacity * sizeof(*pNew));
            if (!pNew) {
                fclose(pFile);
                return false;
            }
            pContext->pSpecs = pNew;
            iCapacity = iNewCapacity;
        }
        pSpec = &pContext->pSpecs[pContext->iSpecCount++];
        memset(pSpec, 0, sizeof(*pSpec));
        pSpec->iTrack = capture_parse_track(szTrack);
        pSpec->uiChunk = uiChunk;
        pSpec->fAlong = afValues[0];
        pSpec->fSide = afValues[1];
        pSpec->fUp = afValues[2];
        pSpec->fYaw = afValues[3];
        pSpec->fPitch = afValues[4];
        pSpec->iLine = iLine;
        snprintf(pSpec->szLabel, sizeof(pSpec->szLabel), "%s", szLabel);
        capture_sanitize(pSpec->szLabel);
    }
    fclose(pFile);
    return true;
}

/* ------------------------------------------------------------------------- */

/*
 * World heading of a chunk in degrees: the direction from its anchor to the
 * next anchor with a horizontal offset. Heading 0 looks along world +X and
 * increases toward +Y, the convention of the editor camera and the test car
 * (editor_test_car.c, tests/editor_track_only_acceptance.c).
 */
static float capture_chunk_heading(uint32_t uiChunk)
{
    for (int iStep = 1; iStep < TRAK_LEN; ++iStep) {
        int iNext = ((int)uiChunk + iStep) % TRAK_LEN;
        double dX = (double)localdata[uiChunk].pointAy[3].fX
                  - (double)localdata[iNext].pointAy[3].fX;
        double dY = (double)localdata[uiChunk].pointAy[3].fY
                  - (double)localdata[iNext].pointAy[3].fY;
        if (dX * dX + dY * dY > 0.000001)
            return (float)(atan2(dY, dX) * 180.0 / CAPTURE_PI);
    }
    return 0.0f;
}

static uint32_t capture_chunk_offset(uint32_t uiChunk, int iOffset)
{
    int iChunk = ((int)uiChunk + iOffset) % TRAK_LEN;

    if (iChunk < 0)
        iChunk += TRAK_LEN;
    return (uint32_t)iChunk;
}

static void capture_make_view(tCaptureView *pView, uint32_t uiChunk,
                              float fAlong, float fSide, float fUp,
                              float fRelativeYaw, float fPitch)
{
    float fHeading = capture_chunk_heading(uiChunk);
    double dRad = (double)fHeading * CAPTURE_PI / 180.0;
    float fCos = (float)cos(dRad);
    float fSin = (float)sin(dRad);
    double dRel = fmod((double)fRelativeYaw, 360.0);
    bool bBackward;

    if (dRel > 180.0)
        dRel -= 360.0;
    if (dRel <= -180.0)
        dRel += 360.0;
    bBackward = fabs(dRel) > 90.0;

    pView->afPosition[0] = -localdata[uiChunk].pointAy[3].fX
                         + fAlong * fCos - fSide * fSin;
    pView->afPosition[1] = -localdata[uiChunk].pointAy[3].fY
                         + fAlong * fSin + fSide * fCos;
    pView->afPosition[2] = -localdata[uiChunk].pointAy[3].fZ + fUp;
    pView->fYaw = fHeading + fRelativeYaw;
    pView->fPitch = fPitch;
    pView->uiCarChunk = capture_chunk_offset(
        uiChunk, bBackward ? -CAPTURE_TEST_CAR_CHUNKS_AHEAD
                           : CAPTURE_TEST_CAR_CHUNKS_AHEAD);
}

/* Returns the number of views written to pViews (capacity iCapacity). */
static int capture_build_views(tCaptureContext *pContext, int iTrack,
                               tCaptureView *pViews, int iCapacity)
{
    int iCount = 0;

    if (TRAK_LEN <= 0)
        return 0;
    if (pContext->bAutoViews) {
        for (int k = 0; k < CAPTURE_AUTO_CHUNKS; ++k) {
            uint32_t uiChunk = (uint32_t)((k * TRAK_LEN) / CAPTURE_AUTO_CHUNKS);
            float fLift = ed_helper_road_width(uiChunk)
                        * CAPTURE_LIFT_ROAD_WIDTHS;
            for (int iDir = 0; iDir < 2; ++iDir) {
                for (size_t p = 0;
                     p < sizeof(s_afAutoPitch) / sizeof(s_afAutoPitch[0]);
                     ++p) {
                    tCaptureView *pView;
                    int iPitch = (int)lroundf(s_afAutoPitch[p]);

                    if (iCount >= iCapacity)
                        return iCount;
                    pView = &pViews[iCount++];
                    capture_make_view(pView, uiChunk, 0.0f, 0.0f, fLift,
                                      iDir ? 180.0f : 0.0f, s_afAutoPitch[p]);
                    snprintf(pView->szName, sizeof(pView->szName),
                             "c%04u_%s_p%s%d", uiChunk, iDir ? "rev" : "fwd",
                             iPitch < 0 ? "m" : "", abs(iPitch));
                }
            }
        }
    }
    for (int i = 0; i < pContext->iSpecCount; ++i) {
        const tViewSpec *pSpec = &pContext->pSpecs[i];
        tCaptureView *pView;

        if (pSpec->iTrack != iTrack)
            continue;
        if (pSpec->uiChunk >= (uint32_t)TRAK_LEN) {
            capture_fail(pContext, "TRACK%d views line %d: chunk %u is not "
                         "below %d", iTrack, pSpec->iLine, pSpec->uiChunk,
                         TRAK_LEN);
            continue;
        }
        if (iCount >= iCapacity)
            break;
        pView = &pViews[iCount++];
        capture_make_view(pView, pSpec->uiChunk, pSpec->fAlong, pSpec->fSide,
                          pSpec->fUp, pSpec->fYaw, pSpec->fPitch);
        snprintf(pView->szName, sizeof(pView->szName), "v%03d%s%s",
                 pSpec->iLine, pSpec->szLabel[0] ? "_" : "", pSpec->szLabel);
    }
    return iCount;
}

/*
 * The editor initialises the clouds once per facade lifetime, from whatever
 * PRNG state the first track load leaves (editor_legacy_scene.c
 * editor_scene_prepare_clouds). That would make the sky depend on which track
 * was captured first. Re-seed and rebuild the cloud table after every load so
 * that the sky depends on nothing but this constant. initclouds() only writes
 * cloud[] from the PRNG and the trig tables (horizon.c).
 */
static void capture_reset_clouds(void)
{
    ROLLERsrand(CAPTURE_CLOUD_SEED);
    initclouds();
}

static bool capture_apply_profile(tCaptureContext *pContext,
                                  const tCaptureProfile *pProfile,
                                  const tCaptureView *pView)
{
    tEdGraphicsSettings Settings = {
        .uiStructSize = sizeof(Settings),
        .uiVersion = ROLLER_ED_GRAPHICS_SETTINGS_VERSION,
        .eRenderer = ROLLER_ED_RENDERER_GPU,
        .eAntiAliasing = pProfile->eAntiAliasing,
        .eAnisotropy = ROLLER_ED_ANISOTROPY_16X,
        .eTextureFilter = pProfile->eTextureFilter,
        .uiTrilinear = 1u,
        .uiEmulateTransparentBorders = pProfile->uiEmulateBorders,
        .fDrawDistanceFraction = 1.0f,
        .fLodBias = -4.0f,
        .eSoftwareDisplay = ROLLER_ED_SOFTWARE_DISPLAY_SVGA
    };
    tEdOverlayState Overlay = {
        .uiStructSize = sizeof(Overlay),
        .uiVersion = ROLLER_ED_OVERLAY_STATE_VERSION,
        .uiFlags = ROLLER_ED_OVERLAY_SHOW_SURFACES,
        .uiFirstSelectedChunk = ROLLER_ED_INVALID_CHUNK_ID,
        .uiLastSelectedChunk = ROLLER_ED_INVALID_CHUNK_ID,
        .uiSurfaceClassMask = ROLLER_ED_OVERLAY_ALL_SURFACE_CLASSES,
        .uiWireframeClassMask = 0u,
        .uiTestCarDesign = 0u,
        .uiTestCarAiLine = 0u
    };

    if (pProfile->bTestCar) {
        Overlay.uiFlags |= ROLLER_ED_OVERLAY_SHOW_TEST_CAR;
        Overlay.uiFirstSelectedChunk = pView->uiCarChunk;
        Overlay.uiLastSelectedChunk = pView->uiCarChunk;
    }
    if (RollerEd_SetGraphicsSettings(&Settings) != ROLLER_ED_RESULT_OK) {
        snprintf(pContext->szFatal, sizeof(pContext->szFatal),
                 "RollerEd_SetGraphicsSettings failed: %s",
                 RollerEd_GetLastError());
        return false;
    }
    /* The GPU backend must exist before the setters below can reach it. The
     * active mode cannot be checked here: game_render_set_mode only records a
     * pending mode, which game_render_begin_frame applies (game_render.c), so
     * the mode is checked after each render instead (capture_render). */
    if (!g_pGameRenderer || !game_render_get_gpu(g_pGameRenderer)) {
        snprintf(pContext->szFatal, sizeof(pContext->szFatal),
                 "no GPU backend after applying profile %s",
                 pProfile->szName);
        return false;
    }
    /* Not part of tEdGraphicsSettings: the game's own renderer globals and
     * setters (roller.h, game_render_hw.h). */
    g_bSignsOnTop = pProfile->bSignsOnTop;
    g_bWireframe = pProfile->bWireframe;
    g_iCullMode = pProfile->iCullMode;
    /* Every profile renders with the brake and hazard lights options off (the
     * game's defaults); this tool never loads ROLLER.INI (InputLoadConfig is
     * called only from the game's main, 3d.c). */
    g_bBrakeLights = false;
    g_bHazardLights = false;
    game_render_set_wireframe(g_pGameRenderer, pProfile->bWireframe);
    game_render_set_cull_mode(g_pGameRenderer, pProfile->iCullMode);
    if (RollerEd_SetOverlayState(&Overlay) != ROLLER_ED_RESULT_OK) {
        snprintf(pContext->szFatal, sizeof(pContext->szFatal),
                 "RollerEd_SetOverlayState failed: %s",
                 RollerEd_GetLastError());
        return false;
    }
    return true;
}

static bool capture_render(tCaptureContext *pContext, uint8_t *pPixels,
                           const tCaptureProfile *pProfile)
{
    uint32_t uiRowPitch = pProfile->uiWidth * 4u;
    uint32_t uiSize = uiRowPitch * pProfile->uiHeight;

    memset(pPixels, 0x5a, uiSize);
    if (RollerEd_RenderFrame(pPixels, uiSize, uiRowPitch, pProfile->uiWidth,
                             pProfile->uiHeight, ROLLER_ED_PIXEL_RGBA8)
            != ROLLER_ED_RESULT_OK) {
        capture_fail(pContext, "RollerEd_RenderFrame failed: %s",
                     RollerEd_GetLastError());
        return false;
    }
    /*
     * A failed GPU selection makes SetGraphicsSettings select software
     * instead (editor_legacy_scene.c), and begin_frame itself falls back to
     * software when the pending GPU mode cannot be honoured (game_render.c).
     * Either way the mode is software after the frame, which is the check the
     * E1-S8 acceptance makes. A silent fallback would make every comparison
     * meaningless, so it stops the run.
     */
    if (game_render_get_mode(g_pGameRenderer) != GAME_RENDER_GPU) {
        snprintf(pContext->szFatal, sizeof(pContext->szFatal),
                 "profile %s rendered in software mode, not GPU",
                 pProfile->szName);
        pContext->iResult = 1;
        return false;
    }
    return true;
}

static void capture_frame(tCaptureContext *pContext, const char *szTrack,
                          const tCaptureView *pView,
                          const tCaptureProfile *pProfile)
{
    tEdCameraState Camera = {
        .uiStructSize = sizeof(Camera),
        .uiVersion = ROLLER_ED_CAMERA_STATE_VERSION,
        .fPosition = { pView->afPosition[0], pView->afPosition[1],
                       pView->afPosition[2] },
        .fYawDegrees = pView->fYaw,
        .fPitchDegrees = pView->fPitch
    };
    char szPath[CAPTURE_PATH_MAX];
    uint64_t ullHash;

    if (!capture_apply_profile(pContext, pProfile, pView)) {
        pContext->iResult = 1;
        return;
    }
    if (RollerEd_SetCamera(&Camera) != ROLLER_ED_RESULT_OK) {
        capture_fail(pContext, "%s %s %s: RollerEd_SetCamera failed: %s",
                     szTrack, pView->szName, pProfile->szName,
                     RollerEd_GetLastError());
        return;
    }
    if (!capture_render(pContext, pContext->pPixels, pProfile))
        return;
    ullHash = capture_hash_pixels(pContext->pPixels, pProfile->uiWidth,
                                  pProfile->uiHeight);
    if (pContext->bSelfCheck) {
        uint64_t ullSecond;

        if (!capture_render(pContext, pContext->pCheckPixels, pProfile))
            return;
        ullSecond = capture_hash_pixels(pContext->pCheckPixels,
                                        pProfile->uiWidth, pProfile->uiHeight);
        if (ullSecond != ullHash) {
            ++pContext->iSelfCheckMismatches;
            fprintf(stderr, "self-check: %s %s %s rendered differently on "
                    "the second render (%016llx vs %016llx)\n", szTrack,
                    pView->szName, pProfile->szName,
                    (unsigned long long)ullHash,
                    (unsigned long long)ullSecond);
            snprintf(szPath, sizeof(szPath), "%s/%s/%s-%s.second.png",
                     pContext->szOutDir, szTrack, pView->szName,
                     pProfile->szName);
            RollerWriteRgbaPng(szPath, pContext->pCheckPixels,
                               (int)pProfile->uiWidth,
                               (int)pProfile->uiHeight);
        }
    }
    snprintf(szPath, sizeof(szPath), "%s/%s/%s-%s.png", pContext->szOutDir,
             szTrack, pView->szName, pProfile->szName);
    if (RollerWriteRgbaPng(szPath, pContext->pPixels, (int)pProfile->uiWidth,
                           (int)pProfile->uiHeight) != 0) {
        capture_fail(pContext, "cannot write %s: %s", szPath, SDL_GetError());
        return;
    }
    fprintf(pContext->pManifest, "%s %s %s %016llx\n", szTrack, pView->szName,
            pProfile->szName, (unsigned long long)ullHash);
    fflush(pContext->pManifest);
    ++pContext->iFrames;
}

static void capture_track(tCaptureContext *pContext, int iTrack)
{
    enum { MAX_VIEWS = 1024 };
    static tCaptureView s_aViews[MAX_VIEWS];
    char szTrack[16];
    char szTrackPath[CAPTURE_PATH_MAX];
    char szTrackDir[CAPTURE_PATH_MAX];
    int iViewCount;
    int iFramesBefore = pContext->iFrames;

    snprintf(szTrack, sizeof(szTrack), "TRACK%d", iTrack);
    snprintf(szTrackPath, sizeof(szTrackPath), "%s/%s.TRK",
             pContext->szAssetRoot, szTrack);
    if (RollerEd_LoadTrackFile(szTrackPath, pContext->szAssetRoot)
            != ROLLER_ED_RESULT_OK) {
        capture_fail(pContext, "%s: RollerEd_LoadTrackFile failed: %s",
                     szTrack, RollerEd_GetLastError());
        return;
    }
    capture_reset_clouds();

    snprintf(szTrackDir, sizeof(szTrackDir), "%s/%s", pContext->szOutDir,
             szTrack);
    if (!SDL_CreateDirectory(szTrackDir)) {
        capture_fail(pContext, "cannot create %s: %s", szTrackDir,
                     SDL_GetError());
        return;
    }

    iViewCount = capture_build_views(pContext, iTrack, s_aViews, MAX_VIEWS);
    for (int v = 0; v < iViewCount && !pContext->iResult; ++v) {
        for (size_t p = 0; p < CAPTURE_PROFILE_COUNT && !pContext->iResult;
             ++p) {
            if (pContext->abProfile[p])
                capture_frame(pContext, szTrack, &s_aViews[v], &s_aProfiles[p]);
        }
    }
    printf("%s: %d chunks, %d views, %d frames\n", szTrack, TRAK_LEN,
           iViewCount, pContext->iFrames - iFramesBefore);
    fflush(stdout);
}

static void capture_write_header(tCaptureContext *pContext)
{
    FILE *pFile = pContext->pManifest;

    fprintf(pFile, "# gpu_frame_capture manifest v1\n");
    fprintf(pFile, "# self_check %s\n", pContext->bSelfCheck ? "on" : "off");
    fprintf(pFile, "# tracks");
    for (int t = 1; t <= CAPTURE_TRACK_COUNT; ++t) {
        if (pContext->abTrack[t])
            fprintf(pFile, " TRACK%d", t);
    }
    fprintf(pFile, "\n# profiles");
    for (size_t p = 0; p < CAPTURE_PROFILE_COUNT; ++p) {
        if (pContext->abProfile[p])
            fprintf(pFile, " %s", s_aProfiles[p].szName);
    }
    fprintf(pFile, "\n# auto_views %s\n", pContext->bAutoViews ? "on" : "off");
    fprintf(pFile, "# views %s\n",
            pContext->szViewsPath ? pContext->szViewsPath : "none");
    fprintf(pFile, "# columns track camera profile hash\n");
    fprintf(pFile, "# png <out>/<track>/<camera>-<profile>.png\n");
    fflush(pFile);
}

static int SDLCALL capture_worker(void *pUserData)
{
    tCaptureContext *pContext = (tCaptureContext *)pUserData;
    tRollerEdInitInfo InitInfo = {
        .uiStructSize = sizeof(InitInfo),
        .uiVersion = ROLLER_ED_INIT_INFO_VERSION,
        .szAssetRoot = pContext->szAssetRoot,
        .ePreferredRenderer = ROLLER_ED_RENDERER_GPU,
        .uiAllowSoftwareFallback = 0u
    };
    bool bDriverWritten = false;

    if (RollerEd_Init(&InitInfo) != ROLLER_ED_RESULT_OK) {
        snprintf(pContext->szFatal, sizeof(pContext->szFatal),
                 "RollerEd_Init failed: %s", RollerEd_GetLastError());
        pContext->iResult = 1;
        return 1;
    }
    if ((RollerEd_GetAvailableRenderers() & ROLLER_ED_RENDERER_GPU) == 0u) {
        snprintf(pContext->szFatal, sizeof(pContext->szFatal),
                 "no windowless GPU renderer is available");
        pContext->iResult = 1;
        goto shutdown;
    }

    for (int t = 1; t <= CAPTURE_TRACK_COUNT && !pContext->iResult; ++t) {
        if (!pContext->abTrack[t])
            continue;
        capture_track(pContext, t);
        /* The GPU device exists once the first track is loaded, so the
         * driver line follows that track's frames. The compare script reads
         * '#' lines wherever they are. */
        if (!bDriverWritten && g_pGameRenderer) {
            SDL_GPUDevice *pDevice = game_render_get_device(g_pGameRenderer);
            const char *szDriver =
                pDevice ? SDL_GetGPUDeviceDriver(pDevice) : NULL;

            fprintf(pContext->pManifest, "# driver %s\n",
                    szDriver ? szDriver : "unknown");
            fflush(pContext->pManifest);
            bDriverWritten = true;
        }
    }

shutdown:
    if (RollerEd_Shutdown() != ROLLER_ED_RESULT_OK && !pContext->iResult) {
        snprintf(pContext->szFatal, sizeof(pContext->szFatal),
                 "RollerEd_Shutdown failed: %s", RollerEd_GetLastError());
        pContext->iResult = 1;
    }
    return pContext->iResult;
}

/* ------------------------------------------------------------------------- */

static void capture_usage(const char *szProgram)
{
    fprintf(stderr,
            "usage: %s --assets FATDATA_DIR --out OUTPUT_DIR [options]\n"
            "  --assets DIR      retail FATDATA directory (TRACKn.TRK and "
            "textures)\n"
            "  --out DIR         new output directory (must not contain a "
            "manifest.txt)\n"
            "  --tracks LIST     comma list, 1-24 or TRACKn (default: all 24)\n"
            "  --profiles LIST   comma list (default: all):",
            szProgram);
    for (size_t p = 0; p < CAPTURE_PROFILE_COUNT; ++p)
        fprintf(stderr, " %s", s_aProfiles[p].szName);
    fprintf(stderr,
            "\n"
            "  --views FILE      hand-picked views: TRACKn chunk along side up "
            "yaw pitch [label]\n"
            "  --no-auto         skip the automatic views\n"
            "  --self-check      render every frame twice and report "
            "differences\n");
}

int main(int argc, char **argv)
{
    tRollerEdBootstrapInfo BootstrapInfo = {
        .uiStructSize = sizeof(BootstrapInfo),
        .uiVersion = ROLLER_ED_BOOTSTRAP_INFO_VERSION,
        .uiFlags = 0u
    };
    static tCaptureContext Context;
    char szManifest[CAPTURE_PATH_MAX];
    SDL_Thread *pWorker;
    int iWorkerResult = 1;
    FILE *pExisting;

    memset(&Context, 0, sizeof(Context));
    Context.bAutoViews = true;
    for (int t = 1; t <= CAPTURE_TRACK_COUNT; ++t)
        Context.abTrack[t] = true;
    for (size_t p = 0; p < CAPTURE_PROFILE_COUNT; ++p)
        Context.abProfile[p] = true;

    for (int i = 1; i < argc; ++i) {
        const char *szArg = argv[i];
        const char *szValue = i + 1 < argc ? argv[i + 1] : NULL;

        if (strcmp(szArg, "--no-auto") == 0) {
            Context.bAutoViews = false;
        } else if (strcmp(szArg, "--self-check") == 0) {
            Context.bSelfCheck = true;
        } else if (!szValue) {
            capture_usage(argv[0]);
            return 2;
        } else if (strcmp(szArg, "--assets") == 0) {
            Context.szAssetRoot = szValue;
            ++i;
        } else if (strcmp(szArg, "--out") == 0) {
            Context.szOutDir = szValue;
            ++i;
        } else if (strcmp(szArg, "--tracks") == 0) {
            if (!capture_parse_track_list(&Context, szValue))
                return 2;
            ++i;
        } else if (strcmp(szArg, "--profiles") == 0) {
            if (!capture_parse_profile_list(&Context, szValue))
                return 2;
            ++i;
        } else if (strcmp(szArg, "--views") == 0) {
            Context.szViewsPath = szValue;
            ++i;
        } else {
            capture_usage(argv[0]);
            return 2;
        }
    }
    if (!Context.szAssetRoot || !Context.szOutDir) {
        capture_usage(argv[0]);
        return 2;
    }
    if (Context.szViewsPath && !capture_load_views(&Context, Context.szViewsPath))
        return 2;

    snprintf(szManifest, sizeof(szManifest), "%s/manifest.txt",
             Context.szOutDir);
    pExisting = fopen(szManifest, "r");
    if (pExisting) {
        fclose(pExisting);
        fprintf(stderr, "%s already exists; use a new output directory\n",
                szManifest);
        return 2;
    }
    if (!SDL_CreateDirectory(Context.szOutDir)) {
        fprintf(stderr, "cannot create %s: %s\n", Context.szOutDir,
                SDL_GetError());
        return 1;
    }
    Context.pManifest = fopen(szManifest, "w+");
    if (!Context.pManifest) {
        fprintf(stderr, "cannot create %s\n", szManifest);
        return 1;
    }
    capture_write_header(&Context);
    Context.uiBufferSize = (size_t)CAPTURE_MAX_WIDTH * CAPTURE_MAX_HEIGHT * 4u;
    Context.pPixels = (uint8_t *)malloc(Context.uiBufferSize);
    Context.pCheckPixels = (uint8_t *)malloc(Context.uiBufferSize);
    if (!Context.pPixels || !Context.pCheckPixels) {
        fprintf(stderr, "pixel buffer allocation failed\n");
        return 1;
    }

    SDL_SetMainReady();
    if (RollerEd_Bootstrap(&BootstrapInfo) != ROLLER_ED_RESULT_OK) {
        fprintf(stderr, "RollerEd_Bootstrap failed: %s\n",
                RollerEd_GetLastError());
        return 1;
    }
    pWorker = SDL_CreateThread(capture_worker, "gpu-frame-capture", &Context);
    if (!pWorker) {
        fprintf(stderr, "worker creation failed: %s\n", SDL_GetError());
        RollerEd_Teardown();
        return 1;
    }
    SDL_WaitThread(pWorker, &iWorkerResult);
    if (RollerEd_Teardown() != ROLLER_ED_RESULT_OK && iWorkerResult == 0) {
        fprintf(stderr, "RollerEd_Teardown failed: %s\n",
                RollerEd_GetLastError());
        iWorkerResult = 1;
    }
    if (Context.pManifest)
        fclose(Context.pManifest);
    free(Context.pPixels);
    free(Context.pCheckPixels);
    free(Context.pSpecs);

    printf("gpu_frame_capture: %d frames, %d failures, %d self-check "
           "mismatches%s%s\n", Context.iFrames, Context.iFailures,
           Context.iSelfCheckMismatches,
           Context.szFatal[0] ? "; stopped: " : "", Context.szFatal);
    if (iWorkerResult != 0 || Context.iFailures != 0
            || Context.iSelfCheckMismatches != 0)
        return 1;
    return 0;
}
