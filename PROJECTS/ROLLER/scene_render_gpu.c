#include "scene_render_gpu.h"
#include "crt_filter.h"
#include "debug_overlay.h"
#include "polytex.h"              /* startsx, startsy */
#include "sound.h"                /* pal_addr */
#include "menu_shaders.h"         /* menu_mesh_* — reused for car pipeline */
#include "3d.h"                   /* wide_on */
#include "roller.h"               /* ROLLERTryAcquireGPUSwapchainTexture */
#include <SDL3/SDL.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <stdbool.h>
#include <limits.h>

/* palette[256]: correctly filled by setpal(); use instead of pal_addr
 * (pal_addr is the raw 3-byte-per-entry file buffer, which gives wrong G/B
 * channels when read as tColor* because byB and byG are swapped in memory
 * relative to the raw R,G,B file order). */
extern tColor palette[256];

#include "scene_render_gpu_internal.h"

/* ==========================================================================
 * Internal helpers
 * ========================================================================== */

static SDL_GPUSampleCount level_to_sample_count(int level)
{
    if (level == 1) return SDL_GPU_SAMPLECOUNT_2;
    if (level == 2) return SDL_GPU_SAMPLECOUNT_4;
    if (level == 3) return SDL_GPU_SAMPLECOUNT_8;
    return SDL_GPU_SAMPLECOUNT_1;
}

/* Highest sample count <= sc that the device supports for both formats every
 * MSAA target pair uses: the colour target format and D32_FLOAT depth
 * (ensure_msaa_textures, ensure_secondary_textures). SAMPLECOUNT_1 needs no
 * query. The SDL_GPUSampleCount values 1x..8x are consecutive (0..3). */
static SDL_GPUSampleCount clamp_supported_sample_count(SceneRendererGPU *r, SDL_GPUSampleCount sc)
{
    while (sc > SDL_GPU_SAMPLECOUNT_1
           && !(SDL_GPUTextureSupportsSampleCount(r->device, r->colorTargetFormat, sc)
                && SDL_GPUTextureSupportsSampleCount(r->device, SDL_GPU_TEXTUREFORMAT_D32_FLOAT, sc)))
        sc = (SDL_GPUSampleCount)((int)sc - 1);
    return sc;
}

/* Build column-major 4×4 VP (= MVP for world-space geometry with identity model).
 *
 * Software renderer (drawtrk3.c) equations:
 *   fV       = proj.view * (world - cam.pos)
 *   xp       = cam.fovScale * fV.x / fV.z + proj.centerX
 *   yp       = cam.fovScale * fV.y / fV.z + proj.centerY   (in 0-199 Y-up units)
 *   screen.x = (scr_size/64) * xp
 *   screen.y = (scr_size/64) * (199 - yp)                  (flips to Y-down; horizon at ss*(199-centerY))
 *
 * GPU NDC (Vulkan: y-down, z ∈ [0,1]):
 *   NDC.x =  fovX * fV.x / fV.z
 *   NDC.y = -fovY * fV.y / fV.z  (shader negates Y once)
 *   screen.y = (1 - fovY*fV.y/fV.z) * vpH/2  → horizon at vpH/2 without correction
 *
 * To match SW, add a constant clip.y shift so horizon lands at ss*(199-centerY):
 *   shift_y = (vpH/2 - ss*(199-centerY)) / (vpH/2)
 *   clip.y += shift_y * fV.z  →  each column j: mvp[j*4+1] += shift_y * mvp[j*4+3]
 */
float effective_screen_scale(const SceneRendererGPU *r, int viewportHeight)
{
    float screenScale = (float)r->proj.screenScale / 64.0f;

    if (r->projectionReferenceHeight > 0 && viewportHeight > 0)
        screenScale *= (float)viewportHeight
                     / (float)r->projectionReferenceHeight;
    return screenScale;
}

static void build_mvp(float mvp[16],
                      const SceneRenderCamera *cam,
                      const SceneRenderProjection *proj,
                      int vpW, int vpH,
                      float fovMult,
                      float screenScale)
{
    float ss   = screenScale;
    float fovX = (2.0f * cam->fovScale * fovMult * ss) / (float)vpW;
    float fovY = (2.0f * cam->fovScale * fovMult * ss) / (float)vpH;
    float zF   = SCENE_GPU_FAR  / (SCENE_GPU_FAR - SCENE_GPU_NEAR);
    float zB   = -(SCENE_GPU_FAR * SCENE_GPU_NEAR) / (SCENE_GPU_FAR - SCENE_GPU_NEAR);

    const float (*R)[3] = proj->view;   /* view[col][row] */
    float cx = cam->viewX, cy = cam->viewY, cz = cam->viewZ;
    float tx = -(R[0][0]*cx + R[1][0]*cy + R[2][0]*cz);
    float ty = -(R[0][1]*cx + R[1][1]*cy + R[2][1]*cz);
    float tz = -(R[0][2]*cx + R[1][2]*cy + R[2][2]*cz);

    /* shadercross (HLSL→SPIR-V) negates gl_Position.y once.
     * We must NOT pre-negate Y here; let the single shader-compiler
     * negation convert from D3D (y-up) to Vulkan (y-down) convention. */
    for (int j = 0; j < 3; j++) {
        mvp[j*4+0] =  fovX * R[j][0];
        mvp[j*4+1] =  fovY * R[j][1];
        mvp[j*4+2] =  zF   * R[j][2];
        mvp[j*4+3] =         R[j][2];
    }
    mvp[12] =  fovX * tx;
    mvp[13] =  fovY * ty;
    mvp[14] =  zF   * tz + zB;
    mvp[15] =  tz;

    /* Vertical center correction: SW horizon is at ss*(199-centerY) screen rows from top;
     * GPU default puts it at vpH/2.  Add shift_y*fV.z to clip.y so horizons coincide. */
    float horizon_y = ss * (199.0f - (float)proj->centerY);
    float shift_y   = ((float)vpH * 0.5f - horizon_y) / ((float)vpH * 0.5f);
    for (int j = 0; j < 4; j++)
        mvp[j*4+1] += shift_y * mvp[j*4+3];
}

void scene_render_gpu_build_vp(const SceneRendererGPU *r, float vp[16])
{
    int vpW = r->viewportW > 0 ? r->viewportW : 640;
    int vpH = r->viewportH > 0 ? r->viewportH : 400;
    build_mvp(vp, &r->camera, &r->proj, vpW, vpH, r->fovMultiplier,
              effective_screen_scale(r, vpH));
}

bool scene_render_gpu_project_to_ndc(const SceneRendererGPU *r,
                                     double fvx, double fvy, double fvz,
                                     float *outNdcX, float *outNdcY)
{
    if (!r || fvz <= 0.0) return false;
    int vpW = r->viewportW > 0 ? r->viewportW : 640;
    int vpH = r->viewportH > 0 ? r->viewportH : 400;
    /* Exactly mirrors build_mvp's per-vertex math (see its comment for the
     * derivation) for a single already-camera-space point (fvx,fvy,fvz --
     * same R·(world-cam) coordinates the SW vk1-9 transform produces, see
     * callers), instead of going through a SW-pixel-space (scrX/scrY)
     * intermediate: that intermediate bakes in the SW-implied FOV, which
     * only matches the GPU's own FOV when vpW/vpH equal winw/winh exactly --
     * false in "Render Scale (native)" mode, which widens vpW independent of
     * winw to show a genuinely wider FOV, not just more pixels for the same
     * content. Projecting straight from camera-space is correct in every mode. */
    float ss   = effective_screen_scale(r, vpH);
    float fovX = (2.0f * r->camera.fovScale * r->fovMultiplier * ss) / (float)vpW;
    float fovY = (2.0f * r->camera.fovScale * r->fovMultiplier * ss) / (float)vpH;
    float horizon_y = ss * (199.0f - (float)r->proj.centerY);
    float shift_y   = ((float)vpH * 0.5f - horizon_y) / ((float)vpH * 0.5f);
    *outNdcX = (float)(fovX * fvx / fvz);
    /* NOT negated here -- matches build_mvp exactly (see its own comment):
     * the shader-compiler's automatic D3D-Y-up -> Vulkan-Y-down negation is
     * applied uniformly to every vertex shader's output, including the
     * particle/HUD shaders screen_quad_textured/flat use, so this function
     * (like build_mvp, and like the working ndcY = 1 - y/wh*2 pattern used
     * elsewhere for these same quads) must supply pre-negation "D3D-style" Y
     * and let that one automatic negation do its job. Adding an explicit '-'
     * here double-negates and flips the result upside-down. */
    *outNdcY = (float)(fovY * fvy / fvz + (double)shift_y);
    return true;
}

/* ==========================================================================
 * Public API
 * ========================================================================== */

SceneRendererGPU *scene_render_gpu_create(SDL_GPUDevice *device, SDL_Window *window)
{
    if (!device) return NULL;
    SceneRendererGPU *r = calloc(1, sizeof(*r));
    if (!r) return NULL;
    r->device = device;
    r->window = window;
    /* F-S1 deliberately preserves the established windowed format while the
     * new windowless path uses its fixed editor-facing RGBA8 target.  The
     * readback API normalizes either format before comparison. */
    r->colorTargetFormat = window
        ? SDL_GetGPUSwapchainTextureFormat(device, window)
        : SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM;
    r->anisotropyLevel = 3;   /* default 16x, matches old hardcoded value */
    r->renderScale     = 1.0f;
    r->gamma           = 1.0f;
    r->fogColor[0]     = 0.70f;  /* light sky-grey fog */
    r->fogColor[1]     = 0.75f;
    r->fogColor[2]     = 0.80f;
    r->fogColor[3]     = 1.0f;
    r->saturation      = 1.0f;
    r->contrast        = 1.0f;
    r->fovMultiplier   = 1.0f;
    r->skyR = 0.25f; r->skyG = 0.45f; r->skyB = 0.75f;

    scene_gpu_textures_create(r, device);

    /* ---- Shaders + pipelines (scene_render_gpu_pipelines.c) ---- */
    if (!scene_gpu_pipelines_build(r, SCENE_GPU_PIPELINE_SET_ALL,
                                   SDL_GPU_SAMPLECOUNT_1, SDL_GPU_FILLMODE_FILL)) {
        SDL_Log("scene_render_gpu: pipeline creation failed for colour target format %d",
                (int)r->colorTargetFormat);
        goto fail;
    }

    /* ---- Static HUD full-screen quad (6 verts) ----
     * shadercross (HLSL→SPIR-V) negates SV_Position.y to convert from D3D
     * convention (y=+1 top) to Vulkan (y=-1 top).  Supply D3D-convention Y so
     * after the implicit flip the top-left lands at Vulkan NDC (-1,-1). */
    SceneGPUHUDVertex hudVerts[6] = {
        {-1,  1, 0, 0}, { 1,  1, 1, 0}, { 1, -1, 1, 1},
        {-1,  1, 0, 0}, { 1, -1, 1, 1}, {-1, -1, 0, 1}
    };
    r->hudVertBuf = scene_render_gpu_upload_buffer(device, SDL_GPU_BUFFERUSAGE_VERTEX,
                                      hudVerts, sizeof(hudVerts));
    if (!r->hudVertBuf) goto fail;

    /* ---- CPU-side vertex + draw-cmd arrays ---- */
    r->vertices  = malloc(SCENE_GPU_MAX_VERTICES * sizeof(SceneGPUVertex));
    r->drawCmds  = malloc(SCENE_GPU_MAX_DRAW_CMDS * sizeof(SceneGPUDrawCmd));
    r->repackVertices = malloc(SCENE_GPU_MAX_VERTICES * sizeof(SceneGPUVertex));
    r->repackDrawCmds = malloc(SCENE_GPU_MAX_DRAW_CMDS * sizeof(SceneGPUDrawCmd));
    if (!r->vertices || !r->drawCmds || !r->repackVertices || !r->repackDrawCmds) goto fail;

    /* ---- Scene vertex buffer ---- */
    Uint32 vbufSize = (Uint32)(SCENE_GPU_MAX_VERTICES * sizeof(SceneGPUVertex));
    SDL_GPUBufferCreateInfo bi = {
        .usage = SDL_GPU_BUFFERUSAGE_VERTEX, .size = vbufSize
    };
    r->vertexBuf = SDL_CreateGPUBuffer(device, &bi);
    SDL_GPUTransferBufferCreateInfo tbi = {
        .usage = SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD, .size = vbufSize
    };
    r->vertexXfer = SDL_CreateGPUTransferBuffer(device, &tbi);
    if (!r->vertexBuf || !r->vertexXfer) goto fail;

    /* ---- Ground strip vertex buffer (6 verts, constant size) ---- */
    {
        Uint32 gvSize = 9 * sizeof(SceneGPUVertex);  /* max 3 triangles for 5-vertex polygon */
        SDL_GPUBufferCreateInfo gbi = { .usage = SDL_GPU_BUFFERUSAGE_VERTEX, .size = gvSize };
        r->skyVertBuf = SDL_CreateGPUBuffer(device, &gbi);
        SDL_GPUTransferBufferCreateInfo gtbi = { .usage = SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD, .size = gvSize };
        r->skyVertXfer = SDL_CreateGPUTransferBuffer(device, &gtbi);
        if (!r->skyVertBuf || !r->skyVertXfer) goto fail;
    }

    /* ---- Particle vertex buffer ---- */
    {
        Uint32 pvSize = (Uint32)(SCENE_GPU_MAX_PARTICLE_VERTS * (int)sizeof(SceneGPUParticleVertex));
        SDL_GPUBufferCreateInfo pbi = { .usage = SDL_GPU_BUFFERUSAGE_VERTEX, .size = pvSize };
        r->particleVertBuf  = SDL_CreateGPUBuffer(device, &pbi);
        SDL_GPUTransferBufferCreateInfo ptbi = { .usage = SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD, .size = pvSize };
        r->particleVertXfer = SDL_CreateGPUTransferBuffer(device, &ptbi);
        r->particleVerts    = malloc(pvSize);
        if (!r->particleVertBuf || !r->particleVertXfer || !r->particleVerts) goto fail;
    }

    /* ---- Textured particle vertex buffer ---- */
    {
        Uint32 tpvSize = (Uint32)(SCENE_GPU_MAX_PARTICLE_VERTS * (int)sizeof(SceneGPUTexParticleVertex));
        SDL_GPUBufferCreateInfo tpbi = { .usage = SDL_GPU_BUFFERUSAGE_VERTEX, .size = tpvSize };
        r->texParticleVertBuf  = SDL_CreateGPUBuffer(device, &tpbi);
        SDL_GPUTransferBufferCreateInfo tptbi = { .usage = SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD, .size = tpvSize };
        r->texParticleVertXfer = SDL_CreateGPUTransferBuffer(device, &tptbi);
        r->texParticleVerts    = malloc(tpvSize);
        if (!r->texParticleVertBuf || !r->texParticleVertXfer || !r->texParticleVerts) goto fail;
    }

    r->groundColorIdx = -1;

    return r;
fail:
    scene_render_gpu_destroy(r);
    return NULL;
}

SceneRendererGPU *scene_render_gpu_create_windowless(SDL_GPUDevice *device)
{
    return scene_render_gpu_create(device, NULL);
}

void scene_render_gpu_destroy(SceneRendererGPU *r)
{
    if (!r) return;
    scene_gpu_textures_release_all(r);
    if (r->offscreenTex)  SDL_ReleaseGPUTexture(r->device, r->offscreenTex);
    if (r->readbackXfer)  SDL_ReleaseGPUTransferBuffer(r->device, r->readbackXfer);
    for (int i = 0; i < SCENE_GPU_MAX_SECONDARY_VIEWS; i++) {
        if (r->secondaryColorTex[i]) SDL_ReleaseGPUTexture(r->device, r->secondaryColorTex[i]);
        if (r->secondaryDepthTex[i]) SDL_ReleaseGPUTexture(r->device, r->secondaryDepthTex[i]);
        if (r->secondaryMsaaColorTex[i]) SDL_ReleaseGPUTexture(r->device, r->secondaryMsaaColorTex[i]);
        if (r->secondaryMsaaDepthTex[i]) SDL_ReleaseGPUTexture(r->device, r->secondaryMsaaDepthTex[i]);
    }
    if (r->depthTex)          SDL_ReleaseGPUTexture(r->device, r->depthTex);
    if (r->signDepthCopyTex)  SDL_ReleaseGPUTexture(r->device, r->signDepthCopyTex);
    if (r->msaaTex)           SDL_ReleaseGPUTexture(r->device, r->msaaTex);
    if (r->msaaDepthTex)  SDL_ReleaseGPUTexture(r->device, r->msaaDepthTex);
    if (r->hudOverlayTex) SDL_ReleaseGPUTexture(r->device, r->hudOverlayTex);
    if (r->hudXfer)       SDL_ReleaseGPUTransferBuffer(r->device, r->hudXfer);
    if (r->hudVertBuf)    SDL_ReleaseGPUBuffer(r->device, r->hudVertBuf);
    if (r->skyVertBuf) SDL_ReleaseGPUBuffer(r->device, r->skyVertBuf);
    if (r->skyVertXfer) SDL_ReleaseGPUTransferBuffer(r->device, r->skyVertXfer);
    if (r->vertexBuf)     SDL_ReleaseGPUBuffer(r->device, r->vertexBuf);
    if (r->vertexXfer)    SDL_ReleaseGPUTransferBuffer(r->device, r->vertexXfer);
    free(r->vertices);
    free(r->drawCmds);
    free(r->repackVertices);
    free(r->repackDrawCmds);
    scene_gpu_pipelines_release_all(r);
    if (r->particleVertBuf)     SDL_ReleaseGPUBuffer(r->device, r->particleVertBuf);
    if (r->particleVertXfer)    SDL_ReleaseGPUTransferBuffer(r->device, r->particleVertXfer);
    free(r->particleVerts);
    if (r->texParticleVertBuf)  SDL_ReleaseGPUBuffer(r->device, r->texParticleVertBuf);
    if (r->texParticleVertXfer) SDL_ReleaseGPUTransferBuffer(r->device, r->texParticleVertXfer);
    free(r->texParticleVerts);
    if (r->sampler)          SDL_ReleaseGPUSampler(r->device, r->sampler);
    if (r->samplerNearest) SDL_ReleaseGPUSampler(r->device, r->samplerNearest);
    free(r);
}

void scene_render_gpu_begin_frame(SceneRendererGPU *r)
{
    if (!r) return;

    r->frameStartNs = SDL_GetTicksNS();

    scene_gpu_textures_begin_frame(r);

    /* MSAA fallback: an earlier frame or secondary view found MSAA on but its
     * multisample targets missing and skipped its draws. Drop to 1x here,
     * before this frame's command buffer is acquired. One log line per event
     * (the flag is cleared by set_msaa). The caller's saved MSAA level is not
     * touched; a later scene_render_gpu_set_msaa call with a higher level
     * tries the multisample targets again. */
    if (r->msaaFallbackPending) {
        r->msaaFallbackPending = false;
        if (r->msaaSampleCount > SDL_GPU_SAMPLECOUNT_1) {
            /* When the 1x pipeline build of an earlier fallback failed, this
             * retries every frame; log only the first attempt. */
            bool bFallbackFailedBefore = r->pipelineBuildFailureLogged
                && r->pipelineBuildFailedSc == SDL_GPU_SAMPLECOUNT_1
                && r->pipelineBuildFailedSets == (SCENE_GPU_PIPELINE_SET_SCENE | SCENE_GPU_PIPELINE_SET_CAR
                                                  | SCENE_GPU_PIPELINE_SET_PARTICLE);
            if (!bFallbackFailedBefore)
                SDL_Log("scene_render_gpu: MSAA %dx render targets could not be created; "
                        "falling back to 1x (MSAA off)", 1 << (int)r->msaaSampleCount);
            scene_render_gpu_set_msaa(r, 0);
        }
    }

    r->cmdBuf      = NULL;
    r->swapchainTex = NULL;
    if (r->window && r->pendingVsyncSet) {
        bool supportsMailbox = SDL_WindowSupportsGPUPresentMode(r->device, r->window,
                                   SDL_GPU_PRESENTMODE_MAILBOX);
        SDL_GPUPresentMode mode = r->pendingVsync
            ? (supportsMailbox ? SDL_GPU_PRESENTMODE_MAILBOX : SDL_GPU_PRESENTMODE_VSYNC)
            : SDL_GPU_PRESENTMODE_IMMEDIATE;
        if (!SDL_SetGPUSwapchainParameters(r->device, r->window,
                SDL_GPU_SWAPCHAINCOMPOSITION_SDR, mode))
            SDL_Log("scene_render_gpu: SDL_SetGPUSwapchainParameters failed: %s",
                    SDL_GetError());
        r->pendingVsyncSet = false;
    }
    r->vertexCount       = 0;
    r->drawCmdCount      = 0;
    r->gpuDrawCallsThisFrame = 0;
    r->gpuBindsThisFrame     = 0;
    r->capacityDrops         = (SceneGPUCapacityDrops){0};
    r->carDrawCount      = 0;
    r->carShadowDrawCount = 0;
    r->particleVertCount    = 0;
    r->particleNdcZ         = 0.0f;
    r->useParticleNdcZv     = false;
    r->texParticleVertCount  = 0;
    r->texParticleRangeCount = 0;
    r->hudSrcBuf         = NULL;
    scene_gpu_debug_begin_frame();
    r->gpuFrameFailedThisFrame = false;
    r->cmdBuf = SDL_AcquireGPUCommandBuffer(r->device);
    /* Without a command buffer every flush and end_frame returns early, so
     * the frame is not drawn. Logged once per run of failed acquires. */
    if (!r->cmdBuf) {
        if (!r->cmdBufAcquireFailed)
            SDL_Log("scene_render_gpu: SDL_AcquireGPUCommandBuffer failed (%s); "
                    "frame not drawn", SDL_GetError());
        r->cmdBufAcquireFailed = true;
    } else {
        r->cmdBufAcquireFailed = false;
    }
}

void scene_render_gpu_discard_queued(SceneRendererGPU *r)
{
    if (!r) return;
    r->vertexCount  = 0;
    r->drawCmdCount = 0;
    r->carDrawCount = 0;
    r->carShadowDrawCount = 0;
}

/* --------------------------------------------------------------------------
 * State setters
 * -------------------------------------------------------------------------- */

void scene_render_gpu_set_debug_overlay(SceneRendererGPU *r, DebugOverlay *overlay)
{
    if (r) r->debugOverlay = overlay;
}

void scene_render_gpu_set_crt_filter(SceneRendererGPU *r, CRTFilter *filter)
{
    if (r) r->crtFilter = filter;
}

void scene_render_gpu_set_viewport(SceneRendererGPU *r, int x, int y, int w, int h)
{
    if (!r) return;
    r->viewportX = x; r->viewportY = y;
    r->viewportW = w; r->viewportH = h;
}

void scene_render_gpu_set_projection_reference_height(SceneRendererGPU *r,
                                                       int height)
{
    if (!r) return;
    r->projectionReferenceHeight = height > 0 ? height : 0;
}

void scene_render_gpu_set_camera(SceneRendererGPU *r, const SceneRenderCamera *cam)
{
    if (r && cam) r->camera = *cam;
}

int scene_render_gpu_get_render_chunk(const SceneRendererGPU *r)
{
    return r ? r->camera.renderChunkIdx : -1;
}

void scene_render_gpu_set_projection(SceneRendererGPU *r, const SceneRenderProjection *proj)
{
    if (r && proj) r->proj = *proj;
}

void scene_render_gpu_set_sky_color(SceneRendererGPU *r, float red, float green, float blue)
{
    if (r) { r->skyR = red; r->skyG = green; r->skyB = blue; }
}

void scene_render_gpu_set_horizon(SceneRendererGPU *r, int colorIdx, bool anyGround,
                                  const float (*skyPoly)[2], int n_verts)
{
    if (!r) return;
    r->groundColorIdx = colorIdx;
    r->skyAnyGround   = anyGround;
    r->skyPolyN       = (n_verts > 5) ? 5 : n_verts;
    for (int i = 0; i < r->skyPolyN; i++) {
        r->skyPoly[i][0] = skyPoly[i][0];
        r->skyPoly[i][1] = skyPoly[i][1];
    }
}

void scene_render_gpu_set_vsync(SceneRendererGPU *r, bool enabled)
{
    if (!r) return;
    r->pendingVsync    = enabled;
    r->pendingVsyncSet = true;
}

void scene_render_gpu_set_render_scale(SceneRendererGPU *r, float scale)
{
    if (!r) return;
    r->renderScale = (scale > 0.25f) ? scale : 1.0f;
}

void scene_render_gpu_set_fog_density(SceneRendererGPU *r, float density)
{
    if (!r) return;
    r->fogDensity = (density > 0.0f) ? density : 0.0f;
}

void scene_render_gpu_set_fog_color(SceneRendererGPU *r, float fr, float fg, float fb)
{
    if (!r) return;
    r->fogColor[0] = fr;
    r->fogColor[1] = fg;
    r->fogColor[2] = fb;
}

void scene_render_gpu_set_gamma(SceneRendererGPU *r, float gamma)
{
    if (!r) return;
    r->gamma = (gamma > 0.0f) ? gamma : 1.0f;
}

void scene_render_gpu_set_fog_start(SceneRendererGPU *r, float start)
{
    if (!r) return;
    r->fogStart = (start > 0.0f) ? start : 0.0f;
}

void scene_render_gpu_set_saturation(SceneRendererGPU *r, float saturation)
{
    if (!r) return;
    r->saturation = (saturation >= 0.0f) ? saturation : 1.0f;
}

void scene_render_gpu_set_contrast(SceneRendererGPU *r, float contrast)
{
    if (!r) return;
    r->contrast = (contrast >= 0.0f) ? contrast : 1.0f;
}

void scene_render_gpu_set_vignette(SceneRendererGPU *r, float strength)
{
    if (!r) return;
    r->vigStrength = (strength >= 0.0f) ? strength : 0.0f;
}

void scene_render_gpu_set_brightness(SceneRendererGPU *r, float brightness)
{
    if (!r) return;
    r->brightness = brightness;
}

void scene_render_gpu_set_fov_multiplier(SceneRendererGPU *r, float mult)
{
    if (!r) return;
    r->fovMultiplier = (mult > 0.1f) ? mult : 1.0f;
}

void scene_render_gpu_set_emulate_software_track_darken_border(SceneRendererGPU *r, bool enabled)
{
    if (!r) return;
    r->emulateSoftwareTrackDarkenBorder = enabled;
}

void scene_render_gpu_set_wireframe(SceneRendererGPU *r, bool enabled)
{
    if (!r || r->wireframe == enabled) return;
    r->wireframe = enabled;

    SDL_WaitForGPUIdle(r->device);

    SDL_GPUFillMode fm = enabled ? SDL_GPU_FILLMODE_LINE : SDL_GPU_FILLMODE_FILL;
    SDL_GPUSampleCount sc = r->msaaSampleCount;

    if (!scene_gpu_pipelines_build(r, SCENE_GPU_PIPELINE_SET_SCENE | SCENE_GPU_PIPELINE_SET_CAR,
                                   sc, fm)) {
        /* The previous pipelines stay in use, so the flag keeps their fill
         * mode and the next call with the same value tries again. */
        r->wireframe = !enabled;
        if (r->pipelineBuildFailureNew)
            SDL_Log("scene_render_gpu: wireframe %s not applied; keeping the previous pipelines",
                    enabled ? "on" : "off");
    }
}

void scene_render_gpu_set_cull_mode(SceneRendererGPU *r, int mode)
{
    if (!r || r->cullMode == mode) return;
    int iPreviousMode = r->cullMode;
    r->cullMode = mode;

    SDL_WaitForGPUIdle(r->device);

    SDL_GPUFillMode fm = r->wireframe ? SDL_GPU_FILLMODE_LINE : SDL_GPU_FILLMODE_FILL;
    SDL_GPUSampleCount sc = r->msaaSampleCount;

    if (!scene_gpu_pipelines_build(r, SCENE_GPU_PIPELINE_SET_SCENE, sc, fm)) {
        /* make_scene_pipeline reads r->cullMode, so it is set before the
         * build and restored when the previous pipelines stay in use. */
        r->cullMode = iPreviousMode;
        if (r->pipelineBuildFailureNew)
            SDL_Log("scene_render_gpu: cull mode %d not applied; keeping cull mode %d",
                    mode, iPreviousMode);
    }
}

void scene_render_gpu_set_msaa(SceneRendererGPU *r, int level)
{
    if (!r) return;
    SDL_GPUSampleCount scRequested = level_to_sample_count(level);
    SDL_GPUSampleCount sc = clamp_supported_sample_count(r, scRequested);
    /* Log a clamp once per new request: callers re-apply the saved level
     * (race start, settings apply), which would otherwise repeat the line. */
    if (sc != scRequested && scRequested != r->msaaRequestedCount)
        SDL_Log("scene_render_gpu: MSAA %dx not supported for colour target format %d "
                "and D32_FLOAT depth; using %dx",
                1 << (int)scRequested, (int)r->colorTargetFormat, 1 << (int)sc);
    r->msaaRequestedCount = scRequested;
    if (sc == r->msaaSampleCount) return;
    r->msaaFallbackPending = false;

    SDL_WaitForGPUIdle(r->device);

    /* Pipelines must be rebuilt with the new sample count. When that fails,
     * the previous pipelines, MSAA textures and sample count stay in use, and
     * the next call with the same level tries again. */
    SDL_GPUFillMode fm = r->wireframe ? SDL_GPU_FILLMODE_LINE : SDL_GPU_FILLMODE_FILL;
    if (!scene_gpu_pipelines_build(r, SCENE_GPU_PIPELINE_SET_SCENE | SCENE_GPU_PIPELINE_SET_CAR
                                      | SCENE_GPU_PIPELINE_SET_PARTICLE, sc, fm)) {
        if (r->pipelineBuildFailureNew)
            SDL_Log("scene_render_gpu: MSAA %dx not applied; keeping %dx",
                    1 << (int)sc, 1 << (int)r->msaaSampleCount);
        return;
    }

    /* Release MSAA textures — recreated in the next end_frame at the right size. */
    if (r->msaaTex)      { SDL_ReleaseGPUTexture(r->device, r->msaaTex);      r->msaaTex      = NULL; }
    if (r->msaaDepthTex) { SDL_ReleaseGPUTexture(r->device, r->msaaDepthTex); r->msaaDepthTex = NULL; }
    r->msaaW = 0; r->msaaH = 0;

    /* Same for the secondary-view (mirror/2P) MSAA intermediates -- recreated
     * (or left absent, if the new level is off) in the next
     * ensure_secondary_textures call at the right sample count. */
    for (int i = 0; i < SCENE_GPU_MAX_SECONDARY_VIEWS; i++) {
        if (r->secondaryMsaaColorTex[i]) { SDL_ReleaseGPUTexture(r->device, r->secondaryMsaaColorTex[i]); r->secondaryMsaaColorTex[i] = NULL; }
        if (r->secondaryMsaaDepthTex[i]) { SDL_ReleaseGPUTexture(r->device, r->secondaryMsaaDepthTex[i]); r->secondaryMsaaDepthTex[i] = NULL; }
        r->secondaryMsaaW[i] = 0; r->secondaryMsaaH[i] = 0;
    }

    r->msaaSampleCount = sc;
}

void scene_render_gpu_set_hud_buffer(SceneRendererGPU *r, uint8 *buf, int w, int h)
{
    if (!r) return;
    r->hudSrcBuf = buf;
    r->hudSrcW   = w;
    r->hudSrcH   = h;
}

void scene_render_gpu_set_split_screen(SceneRendererGPU *r, bool split)
{
    if (r) r->splitScreen = split;
}

/* --------------------------------------------------------------------------
 * Car draw command enqueue (called from game_render_hardware.c)
 * -------------------------------------------------------------------------- */
void scene_render_gpu_queue_car_draw(SceneRendererGPU *r,
                                      SDL_GPUBuffer *vertBuf,
                                      SDL_GPUBuffer *idxBuf,
                                      SDL_GPUTexture *texture,
                                      int firstIndex,
                                      int idxCount,
                                      const float mvp[16])
{
    if (!r) return;
    if (r->carDrawCount >= SCENE_GPU_MAX_CAR_DRAWS) {
        r->capacityDrops.carDraws++;
        return;
    }
    SceneGPUCarDrawCmd *cmd = &r->carDraws[r->carDrawCount++];
    cmd->vertBuf    = vertBuf;
    cmd->idxBuf     = idxBuf;
    cmd->texture    = texture;
    cmd->firstIndex = firstIndex;
    cmd->idxCount   = idxCount;
    memcpy(cmd->mvp, mvp, 16 * sizeof(float));
}

void scene_render_gpu_queue_car_shadow_draw(SceneRendererGPU *r,
                                            SDL_GPUBuffer *vertBuf,
                                            SDL_GPUBuffer *idxBuf,
                                            SDL_GPUTexture *texture,
                                            int firstIndex,
                                            int idxCount,
                                            const float mvp[16])
{
    if (!r) return;
    if (r->carShadowDrawCount >= SCENE_GPU_MAX_CAR_DRAWS) {
        r->capacityDrops.carShadowDraws++;
        return;
    }
    SceneGPUCarDrawCmd *cmd = &r->carShadowDraws[r->carShadowDrawCount++];
    cmd->vertBuf    = vertBuf;
    cmd->idxBuf     = idxBuf;
    cmd->texture    = texture;
    cmd->firstIndex = firstIndex;
    cmd->idxCount   = idxCount;
    memcpy(cmd->mvp, mvp, 16 * sizeof(float));
}
