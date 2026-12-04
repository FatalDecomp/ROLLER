#ifndef SCENE_RENDER_GPU_INTERNAL_H
#define SCENE_RENDER_GPU_INTERNAL_H

/* Limits and types shared by the GPU scene renderer's source files: the
 * renderer state struct SceneRendererGPU and every type it embeds. Not part
 * of the public API in scene_render_gpu.h. */

#include "scene_render_gpu.h"
#include "crt_filter.h"
#include "debug_overlay.h"
#include <SDL3/SDL.h>
#include <stdbool.h>

/* --------------------------------------------------------------------------
 * Limits
 * -------------------------------------------------------------------------- */
#define SCENE_GPU_MAX_TEXTURE_SLOTS  64
#define SCENE_GPU_MAX_VERTICES       300000
#define SCENE_GPU_MAX_DRAW_CMDS      8192
#define SCENE_GPU_MAX_CAR_DRAWS      32   /* 16 cars × up to 2 draws each (body + shadow) */
#define SCENE_GPU_MAX_PARTICLE_VERTS (576 * 6) /* 18 cars × 32 particles × 6 verts per quad */
#define SCENE_GPU_MAX_TEX_RANGES     (SCENE_GPU_MAX_PARTICLE_VERTS / 6) /* one range per quad worst case */
#define SCENE_GPU_MAX_SECONDARY_VIEWS 2 /* rearview/side mirror uses slot 0; 2-player uses slots 0/1;
                                          * CINEMA cheat letterbox also reuses slot 0 (mutually
                                          * exclusive with mirror/2P per frame, see 3d.c control flow) */
#define SCENE_GPU_MAX_SECONDARY_TARGET_DIMENSION 8192
/* SCENE_GPU_NEAR / SCENE_GPU_FAR defined in scene_render_gpu.h */

/* Mirrors polyf.c's SHADE_PALETTE_LEVELS (5) -- shadow_poly()'s per-pixel
 * palette-darken remap for TRANSPARENT non-textured track quads (glass/
 * divider walls). Levels 0-3 are a straight brightness ramp (see
 * func2.c's shade_palette builder: each level subtracts ~1/5 of the
 * ORIGINAL colour per level, so level k keeps roughly (4-k)/5 brightness);
 * level 4 is a special blend-toward-teal(0xDB) shade that this
 * approximation doesn't replicate exactly -- just uses a similarly dark
 * flat value for it. */
#define SCENE_GPU_SHADE_LEVELS 5

/* --------------------------------------------------------------------------
 * Vertex layouts
 * -------------------------------------------------------------------------- */
typedef struct {
    float x, y, z;
    float u, v;
} SceneGPUVertex;

/* Matches MeshVertex in menu_render_gpu.c / GRHWMeshVertex in game_render_hardware.c
 * (same car pipeline shaders - layout must stay identical). */
typedef struct {
    float position[3];
    float uv[2];
    float color[4];
} SceneGPUMeshVertex;

/* 2D NDC vertex for HUD blit (positions already in NDC [-1,1]). */
typedef struct {
    float x, y;
    float u, v;
} SceneGPUHUDVertex;

/* 2D NDC vertex for screen-space particle quads: position + flat colour. */
typedef struct {
    float x, y, z;
    float r, g, b, a;
} SceneGPUParticleVertex;

/* 2D NDC vertex for screen-space textured particle quads: position + UV + colour tint. */
typedef struct {
    float x, y, z;
    float u, v;
    float r, g, b, a;
} SceneGPUTexParticleVertex;

/* --------------------------------------------------------------------------
 * Per-texture slot - one SDL_GPUTexture per tile rather than one atlas.
 * CLAMP_TO_EDGE sampler prevents anisotropic footprint from bleeding across
 * tile boundaries.  Wall surfaces need tiles N and N+1 side by side, so we
 * also store pair textures (2*tileSize wide) for each valid adjacent pair.
 * -------------------------------------------------------------------------- */
#define SCENE_GPU_MAX_TILES_PER_SLOT 256

/* Cap on SDL_GenerateMipmapsForGPUTexture calls per command buffer submit
 * during texture load -- see the comment above the mipmap generation loop
 * in scene_render_gpu_load_texture for why. */
#define SCENE_GPU_MIPMAP_BATCH_SIZE 16

typedef struct {
    SDL_GPUTexture *tileTextures[SCENE_GPU_MAX_TILES_PER_SLOT];
    /* pairTextures[n] = [tile n | tile n+1]; NULL when n is the last tile. */
    SDL_GPUTexture *pairTextures[SCENE_GPU_MAX_TILES_PER_SLOT];
    int             numTiles;
    int             tileSize;   /* 32 for SVGA, 64 for VGA */
    int             tilesPerRow;
    int             tex_idx;
    int             texHalfRes;
    int             in_use;
    /* Persistent copy of the full converted atlas (RGBA, tightly packed,
     * atlasWidth*atlasHeight*4 bytes) -- kept alive for on-demand PNG export
     * of whatever tile/pair is currently picked (see g_bSaveTexOnPick).
     * Owned by this slot; freed in scene_render_gpu_free_texture and
     * scene_render_gpu_destroy. */
    uint8          *atlasRgbaCopy;
    int             atlasWidth;
    int             atlasHeight;
} SceneGPUTextureSlot;

/* --------------------------------------------------------------------------
 * Deferred draw commands
 * -------------------------------------------------------------------------- */
typedef enum { SCENE_GPU_DRAW_OPAQUE = 0, SCENE_GPU_DRAW_BLEND, SCENE_GPU_DRAW_BUILDING, SCENE_GPU_DRAW_BF_BUILDING, SCENE_GPU_DRAW_SIGN, SCENE_GPU_DRAW_SIGN_BK, SCENE_GPU_DRAW_TREE, SCENE_GPU_DRAW_WALL, SCENE_GPU_DRAW_BF_WALL, SCENE_GPU_DRAW_SHADOW, SCENE_GPU_DRAW_TRACK_DARKEN } SceneGPUDrawKind;

/* Sort key that names a draw command's texture by its source and the game's
 * own numbers, so it is the same on every launch (the SDL_GPUTexture pointer
 * is not). Layout: source in bits 16-23, owner in bits 8-15, index in bits
 * 0-7. Each texture a world quad can use has exactly one key and each key one
 * texture, so grouping by key groups by texture. */
typedef enum {
    SCENE_GPU_TEX_KEY_TILE  = 1, /* owner: texture bank, index: tile number */
    SCENE_GPU_TEX_KEY_PAIR  = 2, /* owner: texture bank, index: first tile of the pair */
    SCENE_GPU_TEX_KEY_SHADE = 3, /* owner: 0, index: shade level */
    SCENE_GPU_TEX_KEY_FLAT  = 4, /* owner: 0, index: palette colour index */
} SceneGPUTextureKeySource;

typedef struct {
    SDL_GPUTexture  *texture;
    uint32_t         textureSortKey; /* scene_gpu_texture_sort_key of texture */
    int              vertexStart;
    int              vertexCount;
    SceneGPUDrawKind kind;
    bool             forceNearest;
} SceneGPUDrawCmd;

typedef struct {
    SDL_GPUBuffer  *vertBuf;
    SDL_GPUBuffer  *idxBuf;
    SDL_GPUTexture *texture;
    int             firstIndex;
    int             idxCount;
    float           mvp[16];
} SceneGPUCarDrawCmd;

/* Queue requests rejected because a fixed capacity was full. Each field
 * counts rejected calls (one world quad, car draw or screen quad each), not
 * vertices. Incremented only on the rejecting branch. */
typedef struct {
    int worldQuadsVertexLimit;       /* SCENE_GPU_MAX_VERTICES */
    int worldQuadsDrawCmdLimit;      /* SCENE_GPU_MAX_DRAW_CMDS */
    int carDraws;                    /* SCENE_GPU_MAX_CAR_DRAWS (carDraws[]) */
    int carShadowDraws;              /* SCENE_GPU_MAX_CAR_DRAWS (carShadowDraws[]) */
    int flatParticleQuads;           /* SCENE_GPU_MAX_PARTICLE_VERTS (particleVerts) */
    int texParticleQuadsVertexLimit; /* SCENE_GPU_MAX_PARTICLE_VERTS (texParticleVerts) */
    int texParticleQuadsRangeLimit;  /* SCENE_GPU_MAX_TEX_RANGES */
} SceneGPUCapacityDrops;

/* --------------------------------------------------------------------------
 * Main renderer struct
 * -------------------------------------------------------------------------- */
struct SceneRendererGPU {
    SDL_GPUDevice  *device;
    SDL_Window     *window;
    SDL_GPUTextureFormat colorTargetFormat;

    /* ---- 3D scene pipeline (SceneGPUVertex: pos[3] + uv[2]) ---- */
    SDL_GPUGraphicsPipeline *opaquePipeline;
    SDL_GPUGraphicsPipeline *blendPipeline;
    SDL_GPUGraphicsPipeline *buildingPipeline;   /* opaque + LESS_OR_EQUAL; for PT and isBuilding surfaces */
    SDL_GPUGraphicsPipeline *bfBuildingPipeline; /* like buildingPipeline + small depth bias; for PT|FLIP_BACKFACE fence panels coplanar with walls */
    SDL_GPUGraphicsPipeline *signPipeline;          /* LESS_OR_EQUAL + neg bias + CULL_BACK: building signs (MSAA fallback) */
    SDL_GPUGraphicsPipeline *signBkPipeline;        /* same + CULL_NONE: gen BK BF sign content (MSAA fallback) */
    SDL_GPUGraphicsPipeline *signDepthPipeline;     /* COMPARE_ALWAYS + no depth write + CULL_BACK + depth-check shader */
    SDL_GPUGraphicsPipeline *signBkDepthPipeline;   /* same + CULL_NONE */
    SDL_GPUGraphicsPipeline *treePipeline;          /* LESS_OR_EQUAL + no depth write + CULL_NONE: tree billboards (bias factors set, bias not enabled) */
    SDL_GPUGraphicsPipeline *wallPipeline;     /* sfBl + LESS_OR_EQUAL; for TEXTURE_PAIR surfaces */
    SDL_GPUGraphicsPipeline *bfWallPipeline;  /* like wallPipeline + small depth bias; for TEXTURE_PAIR|FLIP_BACKFACE surfaces coplanar with adjacent walls */
    SDL_GPUGraphicsPipeline *shadowPipeline;   /* blend + LESS_OR_EQUAL + no depth write + large bias; for car shadow quads coplanar with road */
    SDL_GPUGraphicsPipeline *trackDarkenPipeline; /* multiply blend (DST_COLOR*ZERO) + LESS_OR_EQUAL, no depth write;
                                                    * for TRANSPARENT non-textured TRACK world quads (drawtrk3.c glass/
                                                    * divider walls) -- SW renders these via shadow_poly()'s per-pixel
                                                    * palette-darken remap (polyf.c), not a fixed-alpha blend toward
                                                    * black. This was previously misrouted through shadowTex/SHADOW
                                                    * (a genuine car-shadow-only path that real car shadows never
                                                    * actually reach -- they use carShadowDraws[]/screen quads
                                                    * instead), which under-darkened these track surfaces. */
    SDL_GPUGraphicsPipeline *trackDarkenBorderPipeline; /* optional compatibility shader: same multiply pipeline,
                                                         * but squares the source factor along quad-local edges. */
    SDL_GPUSampler          *sampler;
    SDL_GPUSampler          *samplerNearest; /* always-nearest, mip 0 only: clouds, sky, sign depth copy, HUD */

    SDL_GPUTexture *depthTex;
    SDL_GPUTexture *signDepthCopyTex; /* depth snapshot taken after BUILDING, before SIGN; sampled by sign depth-check shader */
    int             depthTexW, depthTexH;


    SDL_GPUBuffer        *vertexBuf;
    SDL_GPUTransferBuffer *vertexXfer;
    SceneGPUVertex       *vertices;      /* heap-allocated, SCENE_GPU_MAX_VERTICES */
    int                   vertexCount;

    SceneGPUDrawCmd *drawCmds;           /* heap-allocated, SCENE_GPU_MAX_DRAW_CMDS */
    int              drawCmdCount;

    /* Scratch buffers for repack_draw_order(): physically reorders
     * r->vertices into sorted (kind,texture,forceNearest) order so
     * same-texture runs become vertex-contiguous and can be merged into one
     * draw call, instead of just reducing sampler rebinds. Sized the same as
     * vertices/drawCmds since a repack can never produce more of either. */
    SceneGPUVertex  *repackVertices;     /* heap-allocated, SCENE_GPU_MAX_VERTICES */
    SceneGPUDrawCmd *repackDrawCmds;     /* heap-allocated, SCENE_GPU_MAX_DRAW_CMDS */

    /* ---- Perf-investigation counters (see g_bRenderStatsLog) ----
     * Running peaks, never reset -- highest drawCmdCount/vertexCount seen
     * since the renderer was created, to gauge real headroom against
     * SCENE_GPU_MAX_DRAW_CMDS/SCENE_GPU_MAX_VERTICES over a full lap. */
    int              peakDrawCmdCount;
    int              peakVertexCount;
    /* Actual GPU-level SDL_DrawGPUPrimitives/BindGPUFragmentSamplers calls
     * this frame (world-quad geometry only: draw_cmd_kind + the road-shadow
     * pass), reset every begin_frame. drawCmdCount above is just the queued
     * METADATA count -- sorting by texture (compare_draw_order) cut rebinds
     * but not draw-call count, since each metadata entry still got its own
     * draw call regardless. gpuDrawCallsThisFrame is the real number after
     * merging vertex-contiguous same-texture commands in draw_cmd_kind. */
    int              gpuDrawCallsThisFrame;
    int              gpuBindsThisFrame;
    /* Capacity drops in the current frame, reset by begin_frame. Secondary
     * views queue into the same arrays between begin_frame and end_frame,
     * so their drops count in this frame too. */
    SceneGPUCapacityDrops capacityDrops;
    /* True after a frame with drops was logged; cleared by a frame without
     * drops, so the log line is printed once per run of dropping frames. */
    bool             capacityDropLogged;
    /* Render Stats log only: drops summed over the frames since the last
     * RENDER DROPS line, and how many of those frames had drops. */
    SceneGPUCapacityDrops capacityDropsStatsWindow;
    int              capacityDropFramesStatsWindow;

    /* CPU frame-time breakdown (SDL_GetTicksNS deltas, nanoseconds), reset/
     * filled once per frame. queueNs covers everything between begin_frame
     * and end_frame being called (per-quad geometry generation in the game's
     * own render loop) -- captured by stamping frameStartNs in begin_frame
     * and reading it back at the top of end_frame. The rest are phases
     * within end_frame itself. */
    Uint64           frameStartNs;
    Uint64           queueNs;
    Uint64           sortRepackNs;
    Uint64           uploadNs;         /* sum of the 5 sub-phases below */
    Uint64           vertexMapWaitNs;  /* subset of vertexUploadNs: time inside the
                                        * vertex transfer buffer's SDL_MapGPUTransferBuffer
                                        * call alone (cycle=true can block until the
                                        * GPU is done with a previous use of the
                                        * buffer) -- isolates a GPU-availability
                                        * stall from the actual memcpy/copy-pass cost. */
    Uint64           vertexUploadNs;
    Uint64           hudUploadNs;      /* indexed_to_rgba (full hudW*hudH CPU convert,
                                        * same cost every frame regardless of scene
                                        * complexity) + HUD texture upload -- prime
                                        * suspect for uploadNs staying ~flat regardless
                                        * of vertex count. */
    Uint64           hudMapWaitNs;     /* subset of hudUploadNs: HUD transfer buffer's
                                        * own SDL_MapGPUTransferBuffer call alone. */
    Uint64           hudConvertNs;     /* subset of hudUploadNs: indexed_to_rgba call
                                        * alone (CPU palette lookup, hudPixelCount
                                        * iterations) -- isolates the CPU conversion
                                        * cost from the surrounding GPU upload calls. */
    int              hudPixelCount;    /* hudSrcW*hudSrcH last frame HUD was uploaded. */
    Uint64           skyUploadNs;
    Uint64           particleUploadNs;
    Uint64           texParticleUploadNs;
    Uint64           drawNs;
    Uint64           hudPostNs;
    Uint64           submitNs;

    /* ---- Car mesh pipeline (SceneGPUMeshVertex: pos[3]+uv[2]+col[4]) ---- */
    SDL_GPUGraphicsPipeline *carPipeline;
    SDL_GPUGraphicsPipeline *carShadowPipeline; /* LESS_OR_EQUAL + no depth write + bias */

    SceneGPUCarDrawCmd carDraws[SCENE_GPU_MAX_CAR_DRAWS];
    int                carDrawCount;
    SceneGPUCarDrawCmd carShadowDraws[SCENE_GPU_MAX_CAR_DRAWS];
    int                carShadowDrawCount;

    /* ---- HUD overlay pipeline (SceneGPUHUDVertex: NDC pos[2]+uv[2]) ---- */
    SDL_GPUGraphicsPipeline *hudPipeline;
    SDL_GPUBuffer           *hudVertBuf;    /* 6-vertex static quad */
    SDL_GPUTexture          *hudOverlayTex; /* re-uploaded each frame */
    SDL_GPUTransferBuffer   *hudXfer;       /* for the HUD pixel upload */
    int                      hudTexW, hudTexH;

    /* Updated from game_render.c each frame before end_frame. */
    uint8 *hudSrcBuf;
    int    hudSrcW, hudSrcH;

    bool splitScreen; /* when true, HUD pass is scissored to left half only */

    /* ---- Per-frame SDL3 state ---- */
    SDL_GPUCommandBuffer *cmdBuf;
    /* True while SDL_AcquireGPUCommandBuffer keeps failing in begin_frame;
     * the failure is logged only when this goes from false to true. */
    bool                  cmdBufAcquireFailed;
    /* GPU frame failures (render target creation, pass begin): set when any
     * happened in the current frame (reset by begin_frame); the log line is
     * printed only for the first frame of a run of failing frames
     * (gpuFrameFailureLogged is cleared by a frame without failures). */
    bool                  gpuFrameFailedThisFrame;
    bool                  gpuFrameFailureLogged;
    /* True after rebuild_sampler failed to create a sampler (the old one is
     * kept); the failure is logged only when this goes from false to true. */
    bool                  samplerRebuildFailed;
    SDL_GPUTexture       *swapchainTex;
    SDL_GPUTransferBuffer *readbackXfer;
    Uint32                 readbackCapacity;

    /* ---- Texture bank ---- */
    SceneGPUTextureSlot texSlots[SCENE_GPU_MAX_TEXTURE_SLOTS];
    SceneTextureHandle  texIdxToHandle[32];

    /* ---- Camera/projection (set via API, used in draw calls) ---- */
    SceneRenderCamera     camera;
    SceneRenderProjection proj;

    /* ---- Viewport ---- */
    int viewportX, viewportY, viewportW, viewportH;
    int projectionReferenceHeight;

    /* ---- Sky clear color ---- */
    float skyR, skyG, skyB;

    /* ---- Horizon split ---- */
    int   groundColorIdx;  /* palette index for ground clear colour, -1 = disabled */
    bool  skyAnyGround;    /* true when at least one screen corner is on the ground side */
    int   skyPolyN;        /* number of sky polygon vertices (0 = no sky quad) */
    float skyPoly[5][2];   /* sky region polygon in NDC, CCW (max 5 verts from S-H clip) */
    SDL_GPUGraphicsPipeline *skyPipeline;  /* no depth test/write; draws sky quad before 3D */
    SDL_GPUBuffer           *skyVertBuf;
    SDL_GPUTransferBuffer   *skyVertXfer;

    /* Flat-colour texture cache (one 4×4 solid texture per palette index, lazy).
     * paletteCacheHash is a fingerprint of palette[] at the time the cache was last
     * flushed; begin_frame recomputes it and invalidates stale entries on mismatch. */
    SDL_GPUTexture *flatColorCache[256];
    uint32_t        paletteCacheHash;
    SDL_GPUTexture *shadowTex;       /* 50%-transparent black for car shadow quads */
    SDL_GPUTexture *darkenTex;       /* fully-opaque black for the pause-menu darken quad */
    SDL_GPUTexture *shadeLevelTex[SCENE_GPU_SHADE_LEVELS]; /* solid gray, one per shade_palette
                                                             * darkening level (see trackDarkenPipeline) --
                                                             * bound as an opaque source texture for the
                                                             * multiply-blend track-darken pass; RGB =
                                                             * shadeFactor*255 approximating shade_palette's
                                                             * per-level brightness (~80/60/40/20/30%). */

    /* Offscreen colour target rendered at native resolution, blitted to the
     * swapchain with letterbox/pillarbox scaling to fill the window. */
    SDL_GPUTexture *offscreenTex;
    int             offscreenW, offscreenH;

    /* Secondary offscreen views: let another camera's queued draws (produced
     * via the normal camera/projection/draw_car/quad_world API) render to
     * their own small target instead of the main swapchain, then get reset
     * so the next queued scene starts clean. Indexed by slot so multiple
     * secondary views can coexist within one frame without one flush's
     * render pass overwriting another's texture before it's composited --
     * used by the rearview/side mirror (slot 0 only) and 2-player split
     * screen (slot 0 = player 1, slot 1 = player 2). */
    SDL_GPUTexture *secondaryColorTex[SCENE_GPU_MAX_SECONDARY_VIEWS];
    SDL_GPUTexture *secondaryDepthTex[SCENE_GPU_MAX_SECONDARY_VIEWS];
    int             secondaryTexW[SCENE_GPU_MAX_SECONDARY_VIEWS];
    int             secondaryTexH[SCENE_GPU_MAX_SECONDARY_VIEWS];

    /* MSAA render target for the secondary-view pass (only allocated when
     * msaaSampleCount > 1), resolved into secondaryColorTex/DepthTex above --
     * mirrors the main view's msaaTex->offscreenTex pattern (ensure_msaa_
     * textures). Without this, flush_secondary_view was binding the shared
     * scene pipelines (built with sample_count = msaaSampleCount) into a
     * render pass targeting single-sample secondaryColorTex/DepthTex -- a
     * pipeline/render-pass sample-count mismatch that's invalid on Vulkan/
     * D3D12 and can hang the driver instead of erroring cleanly. Tracked with
     * its own W/H (not secondaryTexW/H) so an MSAA level change alone (no
     * resize) still forces a rebuild -- scene_render_gpu_set_msaa resets
     * these to 0 for exactly that reason. */
    SDL_GPUTexture *secondaryMsaaColorTex[SCENE_GPU_MAX_SECONDARY_VIEWS];
    SDL_GPUTexture *secondaryMsaaDepthTex[SCENE_GPU_MAX_SECONDARY_VIEWS];
    int             secondaryMsaaW[SCENE_GPU_MAX_SECONDARY_VIEWS];
    int             secondaryMsaaH[SCENE_GPU_MAX_SECONDARY_VIEWS];

    /* texParticle (textured particle / smoke) counts snapshotted BEFORE a
     * secondary view's draw_road() call queues anything, via
     * scene_render_gpu_secondary_view_will_queue() -- consumed by the next
     * scene_render_gpu_flush_secondary_view() call to discard exactly what
     * that view's own scene contributed (real smoke, which isn't drawn by
     * the trimmed secondary pass) while preserving whatever an EARLIER
     * view's composite quad already added. Taking this snapshot INSIDE the
     * flush itself is too late -- draw_road() has already run by then. */
    int secPreTexParticleVertCount;
    int secPreTexParticleRangeCount;

    /* MSAA: separate multisample colour + depth targets.  The resolved result
     * lands in offscreenTex (or swapchainTex when offscreen isn't available). */
    SDL_GPUTexture     *msaaTex;
    SDL_GPUTexture     *msaaDepthTex;
    int                 msaaW, msaaH;
    SDL_GPUSampleCount  msaaSampleCount; /* SDL_GPU_SAMPLECOUNT_1 = disabled */
    /* Last level passed to scene_render_gpu_set_msaa, before the support
     * clamp; only used to log a clamp once per new request. */
    SDL_GPUSampleCount  msaaRequestedCount;
    /* Set when a frame or secondary view found MSAA on but its multisample
     * targets missing (texture creation failed) and skipped its draws;
     * scene_render_gpu_begin_frame then drops the renderer to 1x. Cleared by
     * every applied scene_render_gpu_set_msaa change. */
    bool                msaaFallbackPending;
    /* Edge-triggered log of failed pipeline builds (scene_gpu_pipelines_build):
     * a failed build logs only when no failure was logged since the last
     * successful build, or when its request (sets, sample count, fill mode,
     * cull mode) differs from the last logged one. */
    bool                pipelineBuildFailureLogged;
    bool                pipelineBuildFailureNew;  /* the last failed build logged its lines */
    unsigned            pipelineBuildFailedSets;
    SDL_GPUSampleCount  pipelineBuildFailedSc;
    SDL_GPUFillMode     pipelineBuildFailedFm;
    int                 pipelineBuildFailedCullMode;

    int   textureFilter;   /* 0=nearest, 1=bilinear, 2=anisotropic */
    bool  trilinear;       /* true = LINEAR mipmap mode; textures always have full mip chain */
    bool  disableMipmaps;  /* true = clamp sampler to mip 0 only (debug: isolates Adreno layout bug) */
    int   anisotropyLevel; /* 0=2x, 1=4x, 2=8x, 3=16x */
    float lodBias;         /* mip LOD bias applied to all texture samples */
    float renderScale;     /* internal render resolution multiplier; 1.0 = native */

    float fogDensity;      /* exponential-squared fog density; 0.0 = off */
    float gamma;           /* output gamma; 1.0 = neutral */
    float fogColor[4];     /* RGBA fog colour (A unused) */
    float fogStart;        /* view-space depth at which fog begins; 0.0 = from camera */
    float saturation;      /* colour saturation; 1.0 = neutral */
    float contrast;        /* contrast; 1.0 = neutral */
    float vigStrength;     /* vignette darkening strength; 0.0 = off */
    float brightness;      /* additive brightness offset; 0.0 = neutral */
    float fovMultiplier;   /* FOV multiplier applied on top of the game camera; 1.0 = native */
    bool  wireframe;       /* render geometry as wireframe */
    int   cullMode;        /* 0=default/none, 1=none, 2=back, 3=front */
    bool  emulateSoftwareTrackDarkenBorder;

    /* Vsync is deferred: SDL_SetGPUSwapchainParameters must be called before
     * SDL_AcquireGPUSwapchainTexture, so changes requested mid-frame are applied
     * at the start of the next begin_frame. */
    bool pendingVsync;
    bool pendingVsyncSet;

    /* Optional debug overlay rendered after the final blit, before submit. */
    DebugOverlay *debugOverlay;

    /* Optional CRT post-process filter applied instead of the plain blit. */
    CRTFilter *crtFilter;

    /* ---- Screen-space particle pass ---- */
    SDL_GPUGraphicsPipeline *particlePipeline;
    SDL_GPUBuffer           *particleVertBuf;
    SDL_GPUTransferBuffer   *particleVertXfer;
    SceneGPUParticleVertex  *particleVerts;  /* CPU-side accumulation buffer */
    int                      particleVertCount;
    float                    particleNdcZ;   /* depth for the next screen_quad_* call only */
    float                    particleNdcZv[4]; /* per-vertex depth override (v0..v3) */
    bool                     useParticleNdcZv; /* true = use particleNdcZv instead of particleNdcZ */

    /* ---- Screen-space textured particle pass ---- */
    SDL_GPUGraphicsPipeline   *texParticlePipeline;
    SDL_GPUBuffer             *texParticleVertBuf;
    SDL_GPUTransferBuffer     *texParticleVertXfer;
    SceneGPUTexParticleVertex *texParticleVerts;
    int                        texParticleVertCount;
    struct {
        SDL_GPUTexture *tex;
        int             start; /* first vertex index in texParticleVerts */
        int             count; /* number of vertices in this range */
    }                          texParticleRanges[SCENE_GPU_MAX_TEX_RANGES];
    int                        texParticleRangeCount;
};

/* --------------------------------------------------------------------------
 * Pipelines (scene_render_gpu_pipelines.c)
 * -------------------------------------------------------------------------- */

/* Rebuild sets: every pipeline member belongs to exactly one. */
enum {
    SCENE_GPU_PIPELINE_SET_SCENE    = 1u << 0, /* world, signs, sky, tree: built at create, rebuilt on wireframe, cull mode and MSAA change */
    SCENE_GPU_PIPELINE_SET_CAR      = 1u << 1, /* car body and car shadow: built at create, rebuilt on wireframe and MSAA change */
    SCENE_GPU_PIPELINE_SET_PARTICLE = 1u << 2, /* flat and textured particles: built at create, rebuilt on MSAA change */
    SCENE_GPU_PIPELINE_SET_HUD      = 1u << 3, /* HUD overlay: built at create only */
    SCENE_GPU_PIPELINE_SET_ALL      = SCENE_GPU_PIPELINE_SET_SCENE | SCENE_GPU_PIPELINE_SET_CAR
                                    | SCENE_GPU_PIPELINE_SET_PARTICLE | SCENE_GPU_PIPELINE_SET_HUD
};

/* Creates every pipeline of `sets` with sample count `sc` and fill mode `fm`
 * (pipelines that hard-code either ignore it). Only when all of them were
 * created are the current members of those sets released and replaced;
 * otherwise each failure is logged, the new pipelines are released, the
 * members stay unchanged and false is returned. Failures are logged only
 * for the first failing build of a request (pipelineBuildFailureLogged);
 * pipelineBuildFailureNew tells the caller whether this call logged. Reads
 * r->device, r->colorTargetFormat and r->cullMode. */
bool scene_gpu_pipelines_build(SceneRendererGPU *r, unsigned sets,
                               SDL_GPUSampleCount sc, SDL_GPUFillMode fm);

/* Releases every pipeline member and sets it to NULL. */
void scene_gpu_pipelines_release_all(SceneRendererGPU *r);

#endif /* SCENE_RENDER_GPU_INTERNAL_H */
