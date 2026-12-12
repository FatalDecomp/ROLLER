/* Frame passes of the GPU scene renderer: the render targets (depth, offscreen,
 * secondary view and MSAA textures) and the readback helpers, the draw order
 * sort and repack, draw_cmd_kind, the sky helpers, the secondary view flush,
 * the capacity drop log and end_frame (main pass with the sign split, HUD
 * pass, readback, present), with its public wrappers and cancel_frame. */

#include "scene_render_gpu_internal.h"
#include "roller.h"               /* ROLLERTryAcquireGPUSwapchainTexture */
#include <SDL3/SDL.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <stdbool.h>
#include <limits.h>

/* Filled by setpal() (see the same declaration in scene_render_gpu_textures.c). */
extern tColor palette[256];

static bool readback_format_supported(SDL_GPUTextureFormat format)
{
    return format == SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM
        || format == SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM_SRGB
        || format == SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM
        || format == SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM_SRGB;
}

static void copy_readback_to_rgba(uint8 *pbyDst, Uint32 uiDstPitch,
                                  const uint8 *pbySrc, int iWidth, int iHeight,
                                  SDL_GPUTextureFormat format)
{
    const Uint32 uiSrcPitch = (Uint32)iWidth * 4u;
    bool bSwapRedBlue = format == SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM
                     || format == SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM_SRGB;

    for (int iY = 0; iY < iHeight; iY++) {
        uint8 *pbyDstRow = pbyDst + (size_t)iY * uiDstPitch;
        const uint8 *pbySrcRow = pbySrc + (size_t)iY * uiSrcPitch;
        if (!bSwapRedBlue) {
            memcpy(pbyDstRow, pbySrcRow, uiSrcPitch);
            continue;
        }
        for (int iX = 0; iX < iWidth; iX++) {
            pbyDstRow[iX * 4 + 0] = pbySrcRow[iX * 4 + 2];
            pbyDstRow[iX * 4 + 1] = pbySrcRow[iX * 4 + 1];
            pbyDstRow[iX * 4 + 2] = pbySrcRow[iX * 4 + 0];
            pbyDstRow[iX * 4 + 3] = pbySrcRow[iX * 4 + 3];
        }
    }
}


/* Records a GPU failure in the current frame and logs it once per run of
 * failing frames (see gpuFrameFailureLogged). `what` names the failed call,
 * `effect` what the renderer does instead. */
static void note_gpu_frame_failure(SceneRendererGPU *r, const char *what, const char *effect)
{
    r->gpuFrameFailedThisFrame = true;
    if (r->gpuFrameFailureLogged) return;
    r->gpuFrameFailureLogged = true;
    SDL_Log("scene_render_gpu: %s failed (%s); %s", what, SDL_GetError(), effect);
}

/* Returns false when depthTex could not be created. The size is stored only
 * after depthTex was created, so a failed depthTex is retried on the next
 * call. signDepthCopyTex is optional: when its creation fails it stays NULL
 * until the next size change (no per-frame retry, so a device that cannot
 * create it does not rebuild depthTex every frame), and end_frame then uses
 * the bias sign pipelines instead of the depth-copy split. */
static bool ensure_depth_texture(SceneRendererGPU *r, int w, int h)
{
    if (r->depthTex && r->depthTexW == w && r->depthTexH == h)
        return true;
    if (r->depthTex) {
        SDL_ReleaseGPUTexture(r->device, r->depthTex);
        r->depthTex = NULL;
    }
    if (r->signDepthCopyTex) {
        SDL_ReleaseGPUTexture(r->device, r->signDepthCopyTex);
        r->signDepthCopyTex = NULL;
    }
    r->depthTexW = 0;
    r->depthTexH = 0;
    SDL_GPUTextureCreateInfo ti = {
        .type = SDL_GPU_TEXTURETYPE_2D,
        .format = SDL_GPU_TEXTUREFORMAT_D32_FLOAT,
        .width = (Uint32)w, .height = (Uint32)h,
        .layer_count_or_depth = 1, .num_levels = 1,
        .usage = SDL_GPU_TEXTUREUSAGE_DEPTH_STENCIL_TARGET
    };
    r->depthTex  = SDL_CreateGPUTexture(r->device, &ti);
    if (!r->depthTex)
        return false;
    r->depthTexW = w;
    r->depthTexH = h;
    /* Depth snapshot used by the sign depth-check shader; same format as depthTex
     * for copy compatibility.  DEPTH_STENCIL_TARGET enables use as copy destination;
     * SAMPLER lets the shader Load() from it. */
    ti.usage = SDL_GPU_TEXTUREUSAGE_DEPTH_STENCIL_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER;
    r->signDepthCopyTex = SDL_CreateGPUTexture(r->device, &ti);
    if (!r->signDepthCopyTex)
        SDL_Log("scene_render_gpu: sign depth copy texture creation failed (%s); "
                "signs use the bias pipelines at %dx%d", SDL_GetError(), w, h);
    return true;
}

static void ensure_offscreen_texture(SceneRendererGPU *r, int w, int h)
{
    if (r->offscreenTex && r->offscreenW == w && r->offscreenH == h)
        return;
    if (r->offscreenTex)
        SDL_ReleaseGPUTexture(r->device, r->offscreenTex);
    SDL_GPUTextureCreateInfo ti = {
        .type   = SDL_GPU_TEXTURETYPE_2D,
        .format = r->colorTargetFormat,
        .width  = (Uint32)w, .height = (Uint32)h,
        .layer_count_or_depth = 1, .num_levels = 1,
        .usage  = SDL_GPU_TEXTUREUSAGE_COLOR_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER
    };
    r->offscreenTex = SDL_CreateGPUTexture(r->device, &ti);
    r->offscreenW   = w;
    r->offscreenH   = h;
}

static void ensure_secondary_textures(SceneRendererGPU *r, int slot, int w, int h)
{
    /* MSAA intermediate target, checked/rebuilt independently of the resolve
     * target below (its own w/h tracking) since an MSAA level change with no
     * resize must still trigger a rebuild -- see the struct comment. Each
     * pair's size is stored only when both of its textures were created, so
     * a failed creation is retried on the next call; the caller checks the
     * texture pointers. */
    SDL_GPUSampleCount sc = r->msaaSampleCount;
    if (!(r->secondaryMsaaColorTex[slot] && r->secondaryMsaaDepthTex[slot]
          && r->secondaryMsaaW[slot] == w && r->secondaryMsaaH[slot] == h)) {
        if (r->secondaryMsaaColorTex[slot]) { SDL_ReleaseGPUTexture(r->device, r->secondaryMsaaColorTex[slot]); r->secondaryMsaaColorTex[slot] = NULL; }
        if (r->secondaryMsaaDepthTex[slot]) { SDL_ReleaseGPUTexture(r->device, r->secondaryMsaaDepthTex[slot]); r->secondaryMsaaDepthTex[slot] = NULL; }
        r->secondaryMsaaW[slot] = 0; r->secondaryMsaaH[slot] = 0;
        if (sc > SDL_GPU_SAMPLECOUNT_1) {
            SDL_GPUTextureCreateInfo mci = {
                .type = SDL_GPU_TEXTURETYPE_2D,
                .format = r->colorTargetFormat,
                .width = (Uint32)w, .height = (Uint32)h,
                .layer_count_or_depth = 1, .num_levels = 1,
                .sample_count = sc,
                .usage = SDL_GPU_TEXTUREUSAGE_COLOR_TARGET
            };
            r->secondaryMsaaColorTex[slot] = SDL_CreateGPUTexture(r->device, &mci);
            SDL_GPUTextureCreateInfo mdi = {
                .type = SDL_GPU_TEXTURETYPE_2D,
                .format = SDL_GPU_TEXTUREFORMAT_D32_FLOAT,
                .width = (Uint32)w, .height = (Uint32)h,
                .layer_count_or_depth = 1, .num_levels = 1,
                .sample_count = sc,
                .usage = SDL_GPU_TEXTUREUSAGE_DEPTH_STENCIL_TARGET
            };
            r->secondaryMsaaDepthTex[slot] = SDL_CreateGPUTexture(r->device, &mdi);
            if (r->secondaryMsaaColorTex[slot] && r->secondaryMsaaDepthTex[slot]) {
                r->secondaryMsaaW[slot] = w; r->secondaryMsaaH[slot] = h;
            }
        }
    }

    if (r->secondaryColorTex[slot] && r->secondaryDepthTex[slot]
            && r->secondaryTexW[slot] == w && r->secondaryTexH[slot] == h)
        return;
    if (r->secondaryColorTex[slot]) { SDL_ReleaseGPUTexture(r->device, r->secondaryColorTex[slot]); r->secondaryColorTex[slot] = NULL; }
    if (r->secondaryDepthTex[slot]) { SDL_ReleaseGPUTexture(r->device, r->secondaryDepthTex[slot]); r->secondaryDepthTex[slot] = NULL; }
    r->secondaryTexW[slot] = 0;
    r->secondaryTexH[slot] = 0;
    SDL_GPUTextureCreateInfo ci = {
        .type   = SDL_GPU_TEXTURETYPE_2D,
        .format = r->colorTargetFormat,
        .width  = (Uint32)w, .height = (Uint32)h,
        .layer_count_or_depth = 1, .num_levels = 1,
        .usage  = SDL_GPU_TEXTUREUSAGE_COLOR_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER
    };
    r->secondaryColorTex[slot] = SDL_CreateGPUTexture(r->device, &ci);
    SDL_GPUTextureCreateInfo di = {
        .type   = SDL_GPU_TEXTURETYPE_2D,
        .format = SDL_GPU_TEXTUREFORMAT_D32_FLOAT,
        .width  = (Uint32)w, .height = (Uint32)h,
        .layer_count_or_depth = 1, .num_levels = 1,
        .usage  = SDL_GPU_TEXTUREUSAGE_DEPTH_STENCIL_TARGET
    };
    r->secondaryDepthTex[slot] = SDL_CreateGPUTexture(r->device, &di);
    if (r->secondaryColorTex[slot] && r->secondaryDepthTex[slot]) {
        r->secondaryTexW[slot] = w;
        r->secondaryTexH[slot] = h;
    }
}

static void ensure_msaa_textures(SceneRendererGPU *r, int w, int h)
{
    SDL_GPUSampleCount sc = r->msaaSampleCount;
    if (r->msaaTex && r->msaaDepthTex && r->msaaW == w && r->msaaH == h) return;
    if (r->msaaTex)      { SDL_ReleaseGPUTexture(r->device, r->msaaTex);      r->msaaTex      = NULL; }
    if (r->msaaDepthTex) { SDL_ReleaseGPUTexture(r->device, r->msaaDepthTex); r->msaaDepthTex = NULL; }
    /* The size is stored only when both targets were created, so a failed
     * creation is retried on the next call; the caller checks the pointers. */
    r->msaaW = 0; r->msaaH = 0;
    if (sc <= SDL_GPU_SAMPLECOUNT_1) return;
    SDL_GPUTextureCreateInfo ci = {
        .type = SDL_GPU_TEXTURETYPE_2D,
        .format = r->colorTargetFormat,
        .width = (Uint32)w, .height = (Uint32)h,
        .layer_count_or_depth = 1, .num_levels = 1,
        .sample_count = sc,
        .usage = SDL_GPU_TEXTUREUSAGE_COLOR_TARGET
    };
    r->msaaTex = SDL_CreateGPUTexture(r->device, &ci);
    SDL_GPUTextureCreateInfo di = {
        .type = SDL_GPU_TEXTURETYPE_2D,
        .format = SDL_GPU_TEXTUREFORMAT_D32_FLOAT,
        .width = (Uint32)w, .height = (Uint32)h,
        .layer_count_or_depth = 1, .num_levels = 1,
        .sample_count = sc,
        .usage = SDL_GPU_TEXTUREUSAGE_DEPTH_STENCIL_TARGET
    };
    r->msaaDepthTex = SDL_CreateGPUTexture(r->device, &di);
    if (r->msaaTex && r->msaaDepthTex) {
        r->msaaW = w; r->msaaH = h;
    }
}

/* Computes the fog-blended sky/ground clear colour (skyClear, the render
 * target's clear colour) and the sky fragment-uniform colour (skyFColor,
 * passed to the sky pipeline's fogColor uniform) for this frame. Identical
 * logic shared between scene_render_gpu_flush_secondary_view() and
 * scene_render_gpu_end_frame() -- kept as one function specifically so a
 * future fog fix can't be applied to one call site and missed in the other.
 * Both the sky-side and ground-side clear colours blend toward r->fogColor
 * by the same skyFog factor so distant background fades correctly with fog
 * density. */
static void compute_sky_colors(SceneRendererGPU *r, SDL_FColor *outSkyClear, SDL_FColor *outSkyFColor)
{
    float skyFog = 1.0f - expf(-r->fogDensity * 100000.0f);
    if (skyFog < 0.0f) skyFog = 0.0f;
    if (skyFog > 1.0f) skyFog = 1.0f;
    SDL_FColor skyFColor = {
        r->skyR + (r->fogColor[0] - r->skyR) * skyFog,
        r->skyG + (r->fogColor[1] - r->skyG) * skyFog,
        r->skyB + (r->fogColor[2] - r->skyB) * skyFog,
        1.0f
    };
    SDL_FColor skyClear = skyFColor;
    if (r->groundColorIdx >= 0 && r->skyAnyGround) {
        const tColor *gc = &palette[r->groundColorIdx];
        float groundR = gc->byR / 63.0f;
        float groundG = gc->byG / 63.0f;
        float groundB = gc->byB / 63.0f;
        skyClear.r = groundR + (r->fogColor[0] - groundR) * skyFog;
        skyClear.g = groundG + (r->fogColor[1] - groundG) * skyFog;
        skyClear.b = groundB + (r->fogColor[2] - groundB) * skyFog;
    }
    *outSkyClear  = skyClear;
    *outSkyFColor = skyFColor;
}

/* Fans the S-H clipped sky polygon (r->skyPoly, 3-5 verts, set by
 * game_render_draw_sky()) into triangles and uploads them to r->skyVertBuf.
 * Returns false (with *outVertCount left at 0) if there's nothing to draw or
 * the upload failed -- caller should then skip the sky draw for this pass.
 * *outPassFailed is set only when SDL_BeginGPUCopyPass failed; the caller
 * then drops its frame or view like for its own failed passes.
 * Identical logic shared between scene_render_gpu_flush_secondary_view() and
 * scene_render_gpu_end_frame(). */
static bool upload_sky_polygon(SceneRendererGPU *r, int *outVertCount, bool *outPassFailed)
{
    *outVertCount = 0;
    *outPassFailed = false;
    if (!(r->groundColorIdx >= 0 && r->skyPolyN >= 3 && r->skyPipeline && r->skyVertBuf))
        return false;

    int n_tris = r->skyPolyN - 2;
    SceneGPUVertex gv[9];
    int gi = 0;
    for (int t = 0; t < n_tris; t++) {
        gv[gi++] = (SceneGPUVertex){r->skyPoly[0][0],   r->skyPoly[0][1],   0.f, 0.5f, 0.5f};
        gv[gi++] = (SceneGPUVertex){r->skyPoly[t+1][0], r->skyPoly[t+1][1], 0.f, 0.5f, 0.5f};
        gv[gi++] = (SceneGPUVertex){r->skyPoly[t+2][0], r->skyPoly[t+2][1], 0.f, 0.5f, 0.5f};
    }
    /* cycle=true: this transfer buffer is reused for every secondary view
     * flushed within the same frame (2-player: once per player, both
     * sharing one not-yet-submitted command buffer). With cycle=false a
     * later view's write can clobber an earlier view's source bytes before
     * the GPU has consumed the earlier copy, so the earlier view's sky
     * quad renders with the later view's polygon data. Matches the scene
     * vertex upload, which cycles too. */
    SceneGPUVertex *gvMapped = SDL_MapGPUTransferBuffer(r->device, r->skyVertXfer, true);
    if (!gvMapped) return false;
    memcpy(gvMapped, gv, (size_t)gi * sizeof(SceneGPUVertex));
    SDL_UnmapGPUTransferBuffer(r->device, r->skyVertXfer);
    SDL_GPUCopyPass *cp = SDL_BeginGPUCopyPass(r->cmdBuf);
    if (!cp) {
        *outPassFailed = true;
        return false;
    }
    SDL_GPUTransferBufferLocation gsrc = {.transfer_buffer = r->skyVertXfer};
    SDL_GPUBufferRegion gdst = {.buffer = r->skyVertBuf,
                                .size = (Uint32)(gi * (int)sizeof(SceneGPUVertex))};
    SDL_UploadToGPUBuffer(cp, &gsrc, &gdst, false);
    SDL_EndGPUCopyPass(cp);
    *outVertCount = gi;
    return true;
}

/* BLEND relies on its queued order for correct back-to-front alpha
 * compositing. Every
 * other kind is opaque and depth tested, so it is reordered by texture. That
 * is not free of visible effect: where two surfaces of one kind tie in depth
 * (a LESS compare keeps the first one drawn, LESS_OR_EQUAL the last) or
 * overlap without writing depth (make_tree_pipeline: no depth write, so the
 * last tree drawn wins where two trees overlap), the order inside the kind
 * decides which one shows. compare_draw_order
 * therefore uses a fixed order that does not change between launches; that
 * order is a choice, not something the original renderer prescribes. */
static bool draw_kind_is_order_sensitive(SceneGPUDrawKind kind)
{
    return kind == SCENE_GPU_DRAW_BLEND;
}

/* qsort has no user-data parameter in portable C; single-threaded renderer,
 * so a scratch static pointer for the duration of one sort call is safe. */
static const SceneRendererGPU *s_drawOrderSortCtx;

static int compare_draw_order(const void *pa, const void *pb)
{
    int ia = *(const int *)pa, ib = *(const int *)pb;
    const SceneGPUDrawCmd *a = &s_drawOrderSortCtx->drawCmds[ia];
    const SceneGPUDrawCmd *b = &s_drawOrderSortCtx->drawCmds[ib];
    if (a->kind != b->kind) return (int)a->kind - (int)b->kind;
    if (!draw_kind_is_order_sensitive(a->kind)) {
        /* Stable key, never the texture pointer: GPU texture addresses
         * change between launches, and so would the winner of a depth tie. */
        uint32_t ka = a->textureSortKey, kb = b->textureSortKey;
        if (ka != kb) return (ka < kb) ? -1 : 1;
        /* draw_cmd_kind also rebinds when forceNearest changes (different
         * sampler), so group by it too -- otherwise same-texture commands
         * with mixed forceNearest can still alternate instead of grouping,
         * causing avoidable rebinds within a texture run. */
        if (a->forceNearest != b->forceNearest) return a->forceNearest ? 1 : -1;
    }
    /* Total order: equal keys keep their queue order, so the result never
     * depends on how qsort treats equal elements. */
    return ia - ib;
}

/* Fills and sorts a draw-command index array (grouped by kind, then by
 * textureSortKey and forceNearest within reorderable kinds, then by queue
 * index) so that draw_cmd_kind's per-kind scan
 * encounters same-texture commands adjacently far more often -- track tiles
 * vary constantly chunk-to-chunk in queue order, and the same-texture
 * queue-time batching in scene_render_gpu_quad_world_legacy only merges
 * consecutively-queued polygons. Sorts metadata only (lightweight indices into
 * r->drawCmds), never touches the underlying vertex data, so this is safe
 * regardless of how large r->drawCmds is. order must have room for at least
 * r->drawCmdCount ints. */
static void build_draw_order(SceneRendererGPU *r, int *order)
{
    for (int i = 0; i < r->drawCmdCount; i++) order[i] = i;
    s_drawOrderSortCtx = r;
    qsort(order, (size_t)r->drawCmdCount, sizeof(int), compare_draw_order);
}

/* Physically reorders r->vertices into the order given by `order` (from
 * build_draw_order), so that runs of same-(kind,texture,forceNearest)
 * commands -- already grouped in `order` for reduced sampler rebinds -- also
 * become vertex-CONTIGUOUS, and merges them into one draw command each while
 * repacking. Sorting alone only reduces rebinds (draw_cmd_kind would still
 * give every command its own SDL_DrawGPUPrimitives call, since two commands
 * that happen to share a texture are essentially never vertex-adjacent:
 * the render queue is Z-sorted, not texture-grouped, so anything not merged
 * at queue time by scene_render_gpu_quad_world_legacy stays scattered
 * throughout the buffer). Moving the data closes that gap.
 *
 * MUST run before the vertex buffer is uploaded to the GPU this frame (the
 * upload just copies r->vertices as-is) -- callers call this immediately
 * after build_draw_order, both before the upload step.
 *
 * Order-sensitive kinds (BLEND) are copied
 * through unmerged, in their original relative order (build_draw_order's own
 * stable fallback for those kinds already preserves it) -- reordering their
 * vertex data doesn't apply since they're never merged.
 *
 * Overwrites r->vertices/r->drawCmds/r->vertexCount/r->drawCmdCount in
 * place via the repackVertices/repackDrawCmds scratch buffers. Resets
 * `order` to the identity afterward, since r->drawCmds is now already in
 * final sorted+merged order and needs no further indirection. */
static void repack_draw_order(SceneRendererGPU *r, int *order)
{
    if (r->drawCmdCount <= 0) return;

    int outVert = 0, outCmd = 0;
    for (int oi = 0; oi < r->drawCmdCount; oi++) {
        SceneGPUDrawCmd *cmd = &r->drawCmds[order[oi]];

        memcpy(&r->repackVertices[outVert], &r->vertices[cmd->vertexStart],
               (size_t)cmd->vertexCount * sizeof(SceneGPUVertex));

        bool mergeable = !draw_kind_is_order_sensitive(cmd->kind);
        bool sameBatch = mergeable && outCmd > 0
                       && r->repackDrawCmds[outCmd-1].kind         == cmd->kind
                       && r->repackDrawCmds[outCmd-1].texture      == cmd->texture
                       && r->repackDrawCmds[outCmd-1].forceNearest == cmd->forceNearest;
        if (sameBatch) {
            r->repackDrawCmds[outCmd-1].vertexCount += cmd->vertexCount;
        } else {
            r->repackDrawCmds[outCmd] = (SceneGPUDrawCmd){
                .texture        = cmd->texture,
                .textureSortKey = cmd->textureSortKey,
                .vertexStart    = outVert,
                .vertexCount    = cmd->vertexCount,
                .kind           = cmd->kind,
                .forceNearest   = cmd->forceNearest,
            };
            outCmd++;
        }
        outVert += cmd->vertexCount;
    }

    memcpy(r->vertices,  r->repackVertices,  (size_t)outVert * sizeof(SceneGPUVertex));
    memcpy(r->drawCmds,  r->repackDrawCmds,  (size_t)outCmd  * sizeof(SceneGPUDrawCmd));
    r->vertexCount  = outVert;
    r->drawCmdCount = outCmd;

    for (int i = 0; i < outCmd; i++) order[i] = i;
}

/* Draws every queued command of the given kind from r->drawCmds; used by both
 * scene_render_gpu_flush_secondary_view and scene_render_gpu_end_frame. tsb
 * is reused/mutated by the caller between calls (its .sampler/.texture fields
 * get overwritten here).
 *
 * tsb2: optional second fragment sampler slot (e.g. the sign depth-copy
 * pass's depth-copy texture, bound at slot 1) -- pass NULL for the common
 * single-texture case. When non-NULL, tsb2's contents are assumed constant
 * across the whole call (the caller sets it once beforehand) since only
 * slot 0 (tsb) varies per draw command. */
static void draw_cmd_kind(SceneRendererGPU *r, SDL_GPURenderPass *rp,
                          SDL_GPUTextureSamplerBinding *tsb,
                          SDL_GPUTextureSamplerBinding *tsb2,
                          const int *order,
                          SceneGPUDrawKind kind_filter)
{
    SDL_GPUTexture *lastTex = NULL;
    bool lastForceNearest = false;
    bool haveLast = false;

    /* Real draw-call merging: two commands sharing the CURRENT texture/
     * sampler binding whose vertex ranges are physically CONTIGUOUS in the
     * vertex buffer (this command starts exactly where the accumulated
     * batch ends) get issued as ONE SDL_DrawGPUPrimitives call instead of
     * two. Sorting by texture (compare_draw_order) alone only reduces
     * sampler rebinds, not the draw-call count. Contiguity is common here
     * because scene_render_gpu_quad_world_legacy already merges same-texture quads queued back-to-back into one
     * command; sorting can then place several of THOSE already-merged,
     * texture-grouped commands next to each other too when they happen to
     * have been queued in a run.
     * Never applied to BLEND (order-sensitive -- see
     * draw_kind_is_order_sensitive). */
    bool mergeable = (kind_filter != SCENE_GPU_DRAW_BLEND);
    int  mergedStart = -1, mergedCount = 0;

    for (int oi = 0; oi < r->drawCmdCount; oi++) {
        SceneGPUDrawCmd *cmd = &r->drawCmds[order[oi]];
        if (cmd->kind != kind_filter) continue;

        if (!haveLast || cmd->texture != lastTex || cmd->forceNearest != lastForceNearest) {
            if (mergedStart >= 0) {
                r->gpuDrawCallsThisFrame++;
                SDL_DrawGPUPrimitives(rp, (Uint32)mergedCount, 1, (Uint32)mergedStart, 0);
                mergedStart = -1; mergedCount = 0;
            }
            tsb->texture = cmd->texture;
            tsb->sampler = cmd->forceNearest ? r->samplerNearest : r->sampler;
            if (tsb2) {
                SDL_GPUTextureSamplerBinding combined[2] = { *tsb, *tsb2 };
                SDL_BindGPUFragmentSamplers(rp, 0, combined, 2);
            } else {
                SDL_BindGPUFragmentSamplers(rp, 0, tsb, 1);
            }
            r->gpuBindsThisFrame++;
            lastTex = cmd->texture;
            lastForceNearest = cmd->forceNearest;
            haveLast = true;
        }

        if (!mergeable) {
            r->gpuDrawCallsThisFrame++;
            SDL_DrawGPUPrimitives(rp, (Uint32)cmd->vertexCount, 1, (Uint32)cmd->vertexStart, 0);
            continue;
        }

        if (mergedStart >= 0 && cmd->vertexStart == mergedStart + mergedCount) {
            mergedCount += cmd->vertexCount;
        } else {
            if (mergedStart >= 0) {
                r->gpuDrawCallsThisFrame++;
                SDL_DrawGPUPrimitives(rp, (Uint32)mergedCount, 1, (Uint32)mergedStart, 0);
            }
            mergedStart = cmd->vertexStart;
            mergedCount = cmd->vertexCount;
        }
    }

    if (mergedStart >= 0) {
        r->gpuDrawCallsThisFrame++;
        SDL_DrawGPUPrimitives(rp, (Uint32)mergedCount, 1, (Uint32)mergedStart, 0);
    }
}

static SDL_GPUGraphicsPipeline *track_darken_pipeline_for_draw(SceneRendererGPU *r)
{
    if (!r) return NULL;
    if (r->emulateSoftwareTrackDarkenBorder && r->trackDarkenBorderPipeline)
        return r->trackDarkenBorderPipeline;
    return r->trackDarkenPipeline;
}

/* Drops a secondary view's queued scene without drawing it: the same state
 * reset as after a drawn view (texParticle counts back to the snapshot taken
 * before this view's draw_road, so an earlier view's pending composite
 * survives). The caller then returns NULL, for which no composite is queued. */
static void discard_secondary_view(SceneRendererGPU *r, int savedTexParticleVertCount,
                                   int savedTexParticleRangeCount)
{
    r->vertexCount = 0; r->drawCmdCount = 0;
    r->carDrawCount = 0; r->carShadowDrawCount = 0;
    r->particleVertCount = 0;
    r->texParticleVertCount = savedTexParticleVertCount;
    r->texParticleRangeCount = savedTexParticleRangeCount;
    r->groundColorIdx = -1;
}

/* Render whatever has been queued (via the normal camera/projection/draw_car/
 * quad_world API, called with a secondary camera already set) into a small
 * dedicated offscreen target instead of the main swapchain, then reset the
 * shared per-frame vertex/draw-command state so the NEXT queued scene (the
 * main view, or another secondary view) starts clean.
 *
 * This is a trimmed-down copy of scene_render_gpu_end_frame's Pass 1: it
 * supports MSAA but has no letterbox present blit or HUD, and signs always
 * use the simple bias-based pipeline (no depth-copy split) -- acceptable
 * simplifications for a small secondary view. Everything else (opaque/wall/
 * building/tree/blend geometry, cars, car shadows, sky) is drawn with the
 * same pipelines as the main pass; the order differs in that the signs are
 * drawn before the cars here, not last, and flat particles are not drawn. */
SDL_GPUTexture *scene_render_gpu_flush_secondary_view(SceneRendererGPU *r, int slot, int texW, int texH)
{
    if (!r || !r->cmdBuf) return NULL;
    if (slot < 0 || slot >= SCENE_GPU_MAX_SECONDARY_VIEWS) return NULL;
    if (texW < 1) texW = 1;
    if (texH < 1) texH = 1;

    /* Scale only the raster target. The logical viewport set by the caller
     * remains unchanged so projection/FOV stays identical at every scale. */
    float fScale = r->renderScale > 0.25f ? r->renderScale : 1.0f;
    float fTargetW = (float)texW * fScale + 0.5f;
    float fTargetH = (float)texH * fScale + 0.5f;
    int iTargetW = fTargetW < (float)SCENE_GPU_MAX_SECONDARY_TARGET_DIMENSION
        ? (int)fTargetW : SCENE_GPU_MAX_SECONDARY_TARGET_DIMENSION;
    int iTargetH = fTargetH < (float)SCENE_GPU_MAX_SECONDARY_TARGET_DIMENSION
        ? (int)fTargetH : SCENE_GPU_MAX_SECONDARY_TARGET_DIMENSION;
    if (iTargetW < 1) iTargetW = 1;
    if (iTargetH < 1) iTargetH = 1;

    /* texParticleVertCount/RangeCount are shared with the composite quad a
     * caller queues right after THIS call returns (game_render_flush_player_
     * view / game_render_composite_mirror_pass) -- and, when there are
     * multiple secondary views in one frame (2-player split screen), an
     * EARLIER view's caller may have already queued its own composite quad
     * into these same arrays. This flush must only discard whatever ITS OWN
     * scene (this slot's draw_road call) contributed -- e.g. real smoke/
     * explosion particles, which use this same texParticle path and aren't
     * drawn by the trimmed pass below -- not an earlier view's still-pending
     * composite. The snapshot MUST be taken before draw_road() ran (via
     * scene_render_gpu_secondary_view_will_queue(), called by the game_render
     * begin_2p_pass/begin_mirror_pass callers) -- taking it here, now, would
     * be too late: draw_road() has already queued this view's own smoke by
     * the time this function runs. */
    int savedTexParticleVertCount  = r->secPreTexParticleVertCount;
    int savedTexParticleRangeCount = r->secPreTexParticleRangeCount;

    ensure_secondary_textures(r, slot, iTargetW, iTargetH);
    /* MSAA on but this slot's multisample targets missing (creation failed):
     * the shared pipelines are built at msaaSampleCount and must not be bound
     * to the single-sample targets, so skip this view (no composite is queued
     * for a NULL return) and let the next begin_frame drop to 1x. */
    bool bSecMsaaMissing = r->msaaSampleCount > SDL_GPU_SAMPLECOUNT_1
        && (!r->secondaryMsaaColorTex[slot] || !r->secondaryMsaaDepthTex[slot]);
    if (bSecMsaaMissing)
        r->msaaFallbackPending = true;
    if (!r->secondaryColorTex[slot] || !r->secondaryDepthTex[slot] || bSecMsaaMissing) {
        note_gpu_frame_failure(r, "secondary view render target creation", "view skipped");
        discard_secondary_view(r, savedTexParticleVertCount, savedTexParticleRangeCount);
        return NULL;
    }

    /* Sort + physically repack BEFORE uploading -- see repack_draw_order's
     * own comment for why sorting alone (build_draw_order) doesn't reduce
     * draw-call count by itself. */
    int drawOrder[SCENE_GPU_MAX_DRAW_CMDS];
    build_draw_order(r, drawOrder);
    repack_draw_order(r, drawOrder);

    /* ---- Vertex upload (same pattern as the main scene flush) ---- */
    if (r->vertexCount > 0) {
        void *mapped = SDL_MapGPUTransferBuffer(r->device, r->vertexXfer, true);
        if (mapped) {
            memcpy(mapped, r->vertices, (size_t)r->vertexCount * sizeof(SceneGPUVertex));
            SDL_UnmapGPUTransferBuffer(r->device, r->vertexXfer);
            SDL_GPUCopyPass *cp = SDL_BeginGPUCopyPass(r->cmdBuf);
            if (!cp) {
                note_gpu_frame_failure(r, "secondary view vertex copy pass", "view skipped");
                discard_secondary_view(r, savedTexParticleVertCount, savedTexParticleRangeCount);
                return NULL;
            }
            SDL_GPUTransferBufferLocation srcl = {.transfer_buffer = r->vertexXfer};
            SDL_GPUBufferRegion dstr = {.buffer = r->vertexBuf,
                                        .size = (Uint32)((size_t)r->vertexCount * sizeof(SceneGPUVertex))};
            SDL_UploadToGPUBuffer(cp, &srcl, &dstr, false);
            SDL_EndGPUCopyPass(cp);
        }
    }

    /* ---- Sky polygon vertex upload ---- */
    int skyVertCount = 0;
    bool bSkyPassFailed = false;
    bool drawSky = upload_sky_polygon(r, &skyVertCount, &bSkyPassFailed);
    if (bSkyPassFailed) {
        note_gpu_frame_failure(r, "secondary view sky copy pass", "view skipped");
        discard_secondary_view(r, savedTexParticleVertCount, savedTexParticleRangeCount);
        return NULL;
    }

    /* ---- Real smoke/spray/firework particles: draw THIS view's own delta ----
     * Real smoke (game_render_hw_draw_car_smoke) and spray/firework particles
     * (func2.c draw_smoke) are queued into the same texParticle arrays
     * used for the composite quad (see the comment above savedTexParticleVertCount).
     * They're NOT drawn by the trimmed draw_cmd_kind pass below. Left alone,
     * they would survive the discard/restore below and be drawn by the shared
     * main end_frame pass, which targets the FULL screen, so their NDC
     * coordinates (computed against THIS view's own half-height winw/winh at
     * queue time) would be wildly mis-scaled/positioned there. So this view's
     * own newly-queued ranges (from the saved snapshot to the current count)
     * are drawn here, inside this view's own render pass -- the scaled target
     * still covers the same full NDC range, and the same depth buffer the rest
     * of this view's 3D geometry uses, so smoke correctly occludes behind scene
     * geometry like it does in single-player. Do NOT touch anything before the
     * snapshot (an earlier secondary view's still-pending composite quad). */
    int secOwnTexRangeStart  = savedTexParticleRangeCount;
    bool drawSecTexParticles = (r->texParticleRangeCount > secOwnTexRangeStart
                                && r->texParticlePipeline && r->texParticleVerts
                                && r->texParticleVertBuf);
    if (drawSecTexParticles) {
        SceneGPUTexParticleVertex *tpm = SDL_MapGPUTransferBuffer(r->device, r->texParticleVertXfer, true);
        if (tpm) {
            memcpy(tpm, r->texParticleVerts,
                   (size_t)r->texParticleVertCount * sizeof(SceneGPUTexParticleVertex));
            SDL_UnmapGPUTransferBuffer(r->device, r->texParticleVertXfer);
            SDL_GPUCopyPass *cp = SDL_BeginGPUCopyPass(r->cmdBuf);
            if (!cp) {
                note_gpu_frame_failure(r, "secondary view textured particle copy pass", "view skipped");
                discard_secondary_view(r, savedTexParticleVertCount, savedTexParticleRangeCount);
                return NULL;
            }
            SDL_GPUTransferBufferLocation tpsrc = {.transfer_buffer = r->texParticleVertXfer};
            SDL_GPUBufferRegion tpdst = {.buffer = r->texParticleVertBuf,
                                         .size = (Uint32)(r->texParticleVertCount * (int)sizeof(SceneGPUTexParticleVertex))};
            SDL_UploadToGPUBuffer(cp, &tpsrc, &tpdst, true);
            SDL_EndGPUCopyPass(cp);
        } else {
            drawSecTexParticles = false;
        }
    }

    /* Flat particles (car name-tag triangle markers, car.c's own legacy SW
     * shadow screen-quad, and possibly other sources not yet identified --
     * game_render_quad_screen's TEXTURE_HANDLE_INVALID -> scene_render_gpu_
     * screen_quad_flat path has no per-source tag to filter on) are
     * intentionally NOT drawn in this secondary-view pass. Both of these
     * produce a stray black bar artifact:
     *   1. Drawing all flat particles unconditionally.
     *   2. Filtering to opaque-only (alpha>=0.99): car.c's transparent
     *      (alpha=0.5) legacy shadow quad is not the only source; something
     *      else opaque (visible only for certain cars) also produces a
     *      full-width bar, still un-identified.
     * Drawing them here needs that source identified first (dump each
     * quad's screen-space source/coordinates in a debugger). Unlike
     * texParticles above, flat particles have no known-safe path drawn
     * here, so all of them are discarded. */
    r->particleVertCount = 0;

    /* ---- Clear colour (same logic as the main pass) ---- */
    SDL_FColor skyClear, skyFColor;
    compute_sky_colors(r, &skyClear, &skyFColor);

    /* MSAA: render into secondaryMsaaColorTex/DepthTex (sample count matching
     * the shared pipelines, which are always built at r->msaaSampleCount) and
     * resolve into secondaryColorTex[slot] -- the texture everything else
     * (compositing) already expects. Without this, the shared pipelines
     * (sample_count = msaaSampleCount) would be bound into a render pass
     * targeting single-sample textures whenever MSAA is on -- an invalid
     * pipeline/render-pass sample-count combination that can hang the GPU
     * driver. See the secondaryMsaaColorTex struct comment. */
    bool useSecMSAA = r->msaaSampleCount > SDL_GPU_SAMPLECOUNT_1
                      && r->secondaryMsaaColorTex[slot] && r->secondaryMsaaDepthTex[slot];
    SDL_GPUColorTargetInfo colorInfo;
    if (useSecMSAA) {
        colorInfo = (SDL_GPUColorTargetInfo){
            .texture         = r->secondaryMsaaColorTex[slot],
            .load_op         = SDL_GPU_LOADOP_CLEAR,
            .store_op        = SDL_GPU_STOREOP_RESOLVE,
            .resolve_texture = r->secondaryColorTex[slot],
            .clear_color     = skyClear
        };
    } else {
        colorInfo = (SDL_GPUColorTargetInfo){
            .texture     = r->secondaryColorTex[slot],
            .load_op     = SDL_GPU_LOADOP_CLEAR,
            .store_op    = SDL_GPU_STOREOP_STORE,
            .clear_color = skyClear
        };
    }
    SDL_GPUDepthStencilTargetInfo depthInfo = {
        .texture     = useSecMSAA ? r->secondaryMsaaDepthTex[slot] : r->secondaryDepthTex[slot],
        .load_op     = SDL_GPU_LOADOP_CLEAR,
        .store_op    = SDL_GPU_STOREOP_DONT_CARE,
        .clear_depth = 1.0f
    };
    SDL_GPURenderPass *rp = SDL_BeginGPURenderPass(r->cmdBuf, &colorInfo, 1, &depthInfo);
    if (!rp) {
        note_gpu_frame_failure(r, "secondary view render pass", "view skipped");
        discard_secondary_view(r, savedTexParticleVertCount, savedTexParticleRangeCount);
        return NULL;
    }
    SDL_GPUViewport vp = { .x = 0, .y = 0, .w = (float)iTargetW, .h = (float)iTargetH,
                           .min_depth = 0.0f, .max_depth = 1.0f };
    SDL_SetGPUViewport(rp, &vp);

    if (drawSky) {
        SDL_GPUTexture *gTex = scene_gpu_get_flat_color_texture(r, r->groundColorIdx);
        if (gTex) {
            SDL_BindGPUGraphicsPipeline(rp, r->skyPipeline);
            float identMVP[16] = {1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1};
            SDL_PushGPUVertexUniformData(r->cmdBuf, 0, identMVP, sizeof(identMVP));
            struct { float fogDensity, gamma, fogStart, saturation;
                     float fogColor[4]; float contrast, brightness; float _pad[2]; } skyU = {
                1e9f, 1.0f, 0.0f, 1.0f,
                {skyFColor.r, skyFColor.g, skyFColor.b, 1.0f},
                1.0f, 0.0f, {0, 0}
            };
            SDL_PushGPUFragmentUniformData(r->cmdBuf, 0, &skyU, sizeof(skyU));
            SDL_GPUBufferBinding gvbb = {.buffer = r->skyVertBuf};
            SDL_BindGPUVertexBuffers(rp, 0, &gvbb, 1);
            SDL_GPUTextureSamplerBinding gtsb = {.texture = gTex, .sampler = r->samplerNearest};
            SDL_BindGPUFragmentSamplers(rp, 0, &gtsb, 1);
            SDL_DrawGPUPrimitives(rp, skyVertCount, 1, 0, 0);
        }
    }

    SDL_GPUBufferBinding vbb = {.buffer = r->vertexBuf};
    SDL_BindGPUVertexBuffers(rp, 0, &vbb, 1);
    SDL_GPUTextureSamplerBinding tsb = {0};
    /* drawOrder was already sorted + physically repacked before the vertex
     * upload above (see repack_draw_order) -- r->drawCmds is now itself in
     * final sorted+merged order, and drawOrder was reset to the identity to
     * match. */

    struct {
        float fogDensity, gamma, fogStart, saturation;
        float fogColor[4];
        float contrast, brightness;
        float _pad[2];
    } pfu = {
        r->fogDensity,
        (r->gamma > 0.0f)       ? r->gamma       : 1.0f,
        (r->fogStart > 0.0f)    ? r->fogStart     : 0.0f,
        (r->saturation > 0.0f)  ? r->saturation   : 1.0f,
        {r->fogColor[0], r->fogColor[1], r->fogColor[2], r->fogColor[3]},
        (r->contrast > 0.0f)    ? r->contrast     : 1.0f,
        r->brightness,
        {0}
    };
    SDL_PushGPUFragmentUniformData(r->cmdBuf, 0, &pfu, sizeof(pfu));

    /* World-space quads (SceneGPUDrawCmd) share one VP (no per-object model
     * matrix) for the whole view -- push it once instead of once per quad.
     * Cars/car-shadows below push their own per-object MVP and are unaffected. */
    float viewVP[16];
    scene_render_gpu_build_vp(r, viewVP);
    SDL_PushGPUVertexUniformData(r->cmdBuf, 0, viewVP, sizeof(viewVP));

    if (r->opaquePipeline)     { SDL_BindGPUGraphicsPipeline(rp, r->opaquePipeline);     draw_cmd_kind(r, rp, &tsb, NULL, drawOrder, SCENE_GPU_DRAW_OPAQUE); }
    if (r->wallPipeline)       { SDL_BindGPUGraphicsPipeline(rp, r->wallPipeline);       draw_cmd_kind(r, rp, &tsb, NULL, drawOrder, SCENE_GPU_DRAW_WALL); }
    if (r->bfWallPipeline)     { SDL_BindGPUGraphicsPipeline(rp, r->bfWallPipeline);     draw_cmd_kind(r, rp, &tsb, NULL, drawOrder, SCENE_GPU_DRAW_BF_WALL); }
    if (r->buildingPipeline)   { SDL_BindGPUGraphicsPipeline(rp, r->buildingPipeline);   draw_cmd_kind(r, rp, &tsb, NULL, drawOrder, SCENE_GPU_DRAW_BUILDING); }
    if (r->bfBuildingPipeline) { SDL_BindGPUGraphicsPipeline(rp, r->bfBuildingPipeline); draw_cmd_kind(r, rp, &tsb, NULL, drawOrder, SCENE_GPU_DRAW_BF_BUILDING); }
    /* Signs: always the simple bias-based pipeline here (no depth-copy split) --
     * an acceptable simplification for this secondary, lower-detail view. */
    if (r->signPipeline)   { SDL_BindGPUGraphicsPipeline(rp, r->signPipeline);   draw_cmd_kind(r, rp, &tsb, NULL, drawOrder, SCENE_GPU_DRAW_SIGN); }
    if (r->signBkPipeline) { SDL_BindGPUGraphicsPipeline(rp, r->signBkPipeline); draw_cmd_kind(r, rp, &tsb, NULL, drawOrder, SCENE_GPU_DRAW_SIGN_BK); }

    /* Cars come before TREE, TRACK_DARKEN and BLEND, as in the main pass (see
     * the comment there).
     *
     * Car shadows are drawn BEFORE the car bodies: the shadow writes no depth,
     * so a body drawn afterwards paints over it, whatever depth bias the shadow
     * pipeline uses. */
    if (r->carShadowDrawCount > 0 && r->carShadowPipeline) {
        SDL_BindGPUGraphicsPipeline(rp, r->carShadowPipeline);
        SDL_PushGPUFragmentUniformData(r->cmdBuf, 0, &pfu, sizeof(pfu));
        for (int i = 0; i < r->carShadowDrawCount; i++) {
            SceneGPUCarDrawCmd *cmd = &r->carShadowDraws[i];
            if (!cmd->texture) continue;
            SDL_PushGPUVertexUniformData(r->cmdBuf, 0, cmd->mvp, sizeof(cmd->mvp));
            SDL_GPUBufferBinding cvbb = {.buffer = cmd->vertBuf};
            SDL_BindGPUVertexBuffers(rp, 0, &cvbb, 1);
            SDL_GPUBufferBinding cibb = {.buffer = cmd->idxBuf};
            SDL_BindGPUIndexBuffer(rp, &cibb, SDL_GPU_INDEXELEMENTSIZE_32BIT);
            tsb.texture = cmd->texture;
            tsb.sampler = r->sampler;
            SDL_BindGPUFragmentSamplers(rp, 0, &tsb, 1);
            SDL_DrawGPUIndexedPrimitives(rp, (Uint32)cmd->idxCount, 1, (Uint32)cmd->firstIndex, 0, 0);
        }
    }

    if (r->carDrawCount > 0 && r->carPipeline) {
        SDL_BindGPUGraphicsPipeline(rp, r->carPipeline);
        SDL_PushGPUFragmentUniformData(r->cmdBuf, 0, &pfu, sizeof(pfu));
        for (int i = 0; i < r->carDrawCount; i++) {
            SceneGPUCarDrawCmd *cmd = &r->carDraws[i];
            if (!cmd->texture) continue;
            SDL_PushGPUVertexUniformData(r->cmdBuf, 0, cmd->mvp, sizeof(cmd->mvp));
            SDL_GPUBufferBinding cvbb = {.buffer = cmd->vertBuf};
            SDL_BindGPUVertexBuffers(rp, 0, &cvbb, 1);
            SDL_GPUBufferBinding cibb = {.buffer = cmd->idxBuf};
            SDL_BindGPUIndexBuffer(rp, &cibb, SDL_GPU_INDEXELEMENTSIZE_32BIT);
            tsb.texture = cmd->texture;
            tsb.sampler = r->sampler;
            SDL_BindGPUFragmentSamplers(rp, 0, &tsb, 1);
            SDL_DrawGPUIndexedPrimitives(rp, (Uint32)cmd->idxCount, 1, (Uint32)cmd->firstIndex, 0, 0);
        }
    }

    /* Restore the scene vertex buffer and the shared view VP after the car
     * loops' own bindings, before resuming SceneGPUDrawCmd draws. */
    SDL_BindGPUVertexBuffers(rp, 0, &vbb, 1);
    SDL_PushGPUVertexUniformData(r->cmdBuf, 0, viewVP, sizeof(viewVP));

    if (r->treePipeline)   { SDL_BindGPUGraphicsPipeline(rp, r->treePipeline);   draw_cmd_kind(r, rp, &tsb, NULL, drawOrder, SCENE_GPU_DRAW_TREE); }
    /* Multiply-blend darken pass for TRANSPARENT non-textured track quads (glass/
     * divider walls) -- must run after opaque/wall/building/sign/cars/tree so
     * there's real colour underneath to darken; see trackDarkenPipeline comment. */
    SDL_GPUGraphicsPipeline *trackDarkenPipeline = track_darken_pipeline_for_draw(r);
    if (trackDarkenPipeline) { SDL_BindGPUGraphicsPipeline(rp, trackDarkenPipeline); draw_cmd_kind(r, rp, &tsb, NULL, drawOrder, SCENE_GPU_DRAW_TRACK_DARKEN); }
    if (r->blendPipeline)  { SDL_BindGPUGraphicsPipeline(rp, r->blendPipeline);  draw_cmd_kind(r, rp, &tsb, NULL, drawOrder, SCENE_GPU_DRAW_BLEND); }

    /* Real smoke/spray/firework particles queued by THIS view's own draw_road()
     * (see drawSecTexParticles above) -- draw only the new ranges, leaving an
     * earlier secondary view's still-pending composite quad range untouched. */
    if (drawSecTexParticles) {
        SDL_BindGPUGraphicsPipeline(rp, r->texParticlePipeline);
        SDL_GPUBufferBinding tpvbb = {.buffer = r->texParticleVertBuf};
        SDL_BindGPUVertexBuffers(rp, 0, &tpvbb, 1);
        for (int ri = secOwnTexRangeStart; ri < r->texParticleRangeCount; ri++) {
            SDL_GPUTextureSamplerBinding tptsb = {
                .texture = r->texParticleRanges[ri].tex,
                .sampler = r->sampler
            };
            SDL_BindGPUFragmentSamplers(rp, 0, &tptsb, 1);
            SDL_DrawGPUPrimitives(rp,
                (Uint32)r->texParticleRanges[ri].count,
                1,
                (Uint32)r->texParticleRanges[ri].start,
                0);
        }
    }

    SDL_EndGPURenderPass(rp);

    /* Reset shared per-frame draw state so the next queued scene (main view,
     * or another secondary view) starts clean. Scene-input fields (vertex/
     * draw-cmd/car arrays) are fully consumed by the render pass above, so
     * they always reset to 0 -- flat particles too, discarded rather than
     * drawn (see the comment above where particleVertCount is zeroed).
     * texParticle fields restore to the snapshot taken at entry -- see the
     * comment above it -- so an earlier secondary view's still-pending
     * composite quad survives this flush. */
    r->vertexCount           = 0;
    r->drawCmdCount          = 0;
    r->carDrawCount           = 0;
    r->carShadowDrawCount     = 0;
    r->particleVertCount     = 0;
    r->texParticleVertCount  = savedTexParticleVertCount;
    r->texParticleRangeCount = savedTexParticleRangeCount;
    /* Sky/horizon state is set once per draw_road() call via
     * game_render_draw_sky() and otherwise never reset -- if left alone,
     * the NEXT consumer of it (another secondary view, or -- worse -- the
     * final main pass, which draws a sky quad/clear regardless of whether
     * it has any of its own geometry queued) would draw this view's own
     * horizon geometry again, in the wrong place. Disabling it here is
     * enough: the main pass's `drawSky` check short-circuits on
     * groundColorIdx < 0. */
    r->groundColorIdx = -1;

    return r->secondaryColorTex[slot];
}

static void append_capacity_drop(char *pszBuf, size_t uSize, const char *pszWhat,
                                 int iCount, int iLimit, const char *pszUnit)
{
    if (iCount <= 0) return;
    size_t uLen = SDL_strlen(pszBuf);
    if (uLen + 1 >= uSize) return;
    SDL_snprintf(pszBuf + uLen, uSize - uLen, " %s=%d (limit %d %s)",
                 pszWhat, iCount, iLimit, pszUnit);
}

/* Called once per frame at the start of end_frame, after every view of the
 * frame was queued. Logs one line for the first frame of a run of frames
 * that dropped queued draws at a capacity limit, whether or not the Render
 * Stats log is on; a frame without drops ends the run. With the Render Stats
 * log on, the drops are also summed for its RENDER DROPS line. */
static void note_capacity_drops(SceneRendererGPU *r)
{
    const SceneGPUCapacityDrops *d = &r->capacityDrops;
    bool bAny = d->worldQuadsVertexLimit || d->worldQuadsDrawCmdLimit
             || d->carDraws || d->carShadowDraws || d->flatParticleQuads
             || d->texParticleQuadsVertexLimit || d->texParticleQuadsRangeLimit;
    if (!bAny) {
        r->capacityDropLogged = false;
        return;
    }
    scene_gpu_debug_stats_add_capacity_drops(r);
    if (r->capacityDropLogged) return;
    r->capacityDropLogged = true;
    char szDrops[512];
    szDrops[0] = '\0';
    append_capacity_drop(szDrops, sizeof(szDrops), "worldQuads/vertices",
                         d->worldQuadsVertexLimit, SCENE_GPU_MAX_VERTICES, "vertices");
    append_capacity_drop(szDrops, sizeof(szDrops), "worldQuads/drawcmds",
                         d->worldQuadsDrawCmdLimit, SCENE_GPU_MAX_DRAW_CMDS, "draw commands");
    append_capacity_drop(szDrops, sizeof(szDrops), "carDraws",
                         d->carDraws, SCENE_GPU_MAX_CAR_DRAWS, "car draws");
    append_capacity_drop(szDrops, sizeof(szDrops), "carShadowDraws",
                         d->carShadowDraws, SCENE_GPU_MAX_CAR_DRAWS, "car shadow draws");
    append_capacity_drop(szDrops, sizeof(szDrops), "flatParticleQuads",
                         d->flatParticleQuads, SCENE_GPU_MAX_PARTICLE_VERTS, "vertices");
    append_capacity_drop(szDrops, sizeof(szDrops), "texParticleQuads/vertices",
                         d->texParticleQuadsVertexLimit, SCENE_GPU_MAX_PARTICLE_VERTS, "vertices");
    append_capacity_drop(szDrops, sizeof(szDrops), "texParticleQuads/ranges",
                         d->texParticleQuadsRangeLimit, SCENE_GPU_MAX_TEX_RANGES, "ranges");
    SDL_Log("scene_render_gpu: queued draws dropped at capacity limits this frame:%s; "
            "logged again only after a frame without drops", szDrops);
}

static bool scene_render_gpu_end_frame_internal(SceneRendererGPU *r,
                                                 uint8 *pbyPixels,
                                                 Uint32 uiBufferSize,
                                                 Uint32 uiRowPitch,
                                                 Uint32 uiReadbackWidth,
                                                 Uint32 uiReadbackHeight)
{
    if (!r || !r->cmdBuf) return false;

    Uint64 tQueueEnd = SDL_GetTicksNS();
    r->queueNs = tQueueEnd - r->frameStartNs;

    /* Before any exit below, so a dropped frame still reports its drops. */
    note_capacity_drops(r);

    scene_gpu_debug_pick_report(r);

    bool bReadback = pbyPixels != NULL;
    int nativeW = 0;
    int nativeH = 0;
    float rs = 1.0f;
    int renderW;
    int renderH;
    if (bReadback) {
        if (uiReadbackWidth == 0 || uiReadbackHeight == 0
                || uiReadbackWidth > INT_MAX
                || uiReadbackHeight > INT_MAX) {
            scene_render_gpu_cancel_frame(r);
            return false;
        }
        renderW = (int)uiReadbackWidth;
        renderH = (int)uiReadbackHeight;
    } else {
        nativeW = r->viewportW > 0 ? r->viewportW : 640;
        nativeH = r->viewportH > 0 ? r->viewportH : 400;
        rs = r->renderScale > 0.25f ? r->renderScale : 1.0f;
        renderW = (int)(nativeW * rs + 0.5f);
        renderH = (int)(nativeH * rs + 0.5f);
        if (renderW < 1) renderW = 1;
        if (renderH < 1) renderH = 1;
    }
    Uint64 ullPackedSize = (Uint64)(Uint32)renderW * (Uint64)(Uint32)renderH * 4u;
    Uint64 ullCallerSize = (Uint64)uiRowPitch * (Uint64)(Uint32)renderH;
    if (bReadback && (uiRowPitch < (Uint32)renderW * 4u
                   || ullCallerSize > uiBufferSize
                   || ullPackedSize > UINT32_MAX
                   || !readback_format_supported(r->colorTargetFormat))) {
        scene_render_gpu_cancel_frame(r);
        return false;
    }
    bool bDepthOk = ensure_depth_texture(r, renderW, renderH);
    ensure_offscreen_texture(r, renderW, renderH);
    if (!r->offscreenTex) {
        note_gpu_frame_failure(r, "offscreen texture creation", "frame dropped");
        scene_render_gpu_cancel_frame(r);
        return false;
    }
    if (bReadback && (!r->readbackXfer || r->readbackCapacity < (Uint32)ullPackedSize)) {
        if (r->readbackXfer)
            SDL_ReleaseGPUTransferBuffer(r->device, r->readbackXfer);
        SDL_GPUTransferBufferCreateInfo tbi = {
            .usage = SDL_GPU_TRANSFERBUFFERUSAGE_DOWNLOAD,
            .size  = (Uint32)ullPackedSize
        };
        r->readbackXfer = SDL_CreateGPUTransferBuffer(r->device, &tbi);
        r->readbackCapacity = r->readbackXfer ? (Uint32)ullPackedSize : 0;
        if (!r->readbackXfer) {
            scene_render_gpu_cancel_frame(r);
            return false;
        }
    }
    bool useMSAA = r->msaaSampleCount > SDL_GPU_SAMPLECOUNT_1;
    if (useMSAA) {
        ensure_msaa_textures(r, renderW, renderH);
        if (!r->msaaTex || !r->msaaDepthTex) {
            /* The scene pipelines are built at msaaSampleCount; drawing them
             * into the single-sample targets instead is an invalid
             * pipeline/target sample-count pairing (driver hang risk). Drop
             * this frame (no swapchain texture is acquired yet, so the
             * command buffer can be cancelled) and let the next begin_frame
             * fall back to 1x. */
            r->msaaFallbackPending = true;
            note_gpu_frame_failure(r, "MSAA render target creation", "frame dropped");
            scene_render_gpu_cancel_frame(r);
            return false;
        }
    }
    /* Without MSAA the scene pass renders into depthTex; binding a NULL depth
     * target is invalid, so drop the frame. ensure_depth_texture retries the
     * creation on the next frame. */
    if (!useMSAA && !bDepthOk) {
        note_gpu_frame_failure(r, "depth texture creation", "frame dropped");
        scene_render_gpu_cancel_frame(r);
        return false;
    }

    /* Sort + physically repack BEFORE uploading -- the upload below just
     * copies r->vertices as-is, so reordering it afterward would be too
     * late. See repack_draw_order's own comment for why sorting alone
     * (build_draw_order) doesn't reduce draw-call count by itself. */
    int drawOrder[SCENE_GPU_MAX_DRAW_CMDS];
    build_draw_order(r, drawOrder);
    repack_draw_order(r, drawOrder);

    Uint64 tSortRepack = SDL_GetTicksNS();
    r->sortRepackNs = tSortRepack - tQueueEnd;

    r->vertexMapWaitNs = 0;
    if (r->vertexCount > 0) {
        Uint64 tMapStart = SDL_GetTicksNS();
        void *mapped = SDL_MapGPUTransferBuffer(r->device, r->vertexXfer, true);
        r->vertexMapWaitNs = SDL_GetTicksNS() - tMapStart;
        if (mapped) {
            memcpy(mapped, r->vertices, (size_t)r->vertexCount * sizeof(SceneGPUVertex));
            SDL_UnmapGPUTransferBuffer(r->device, r->vertexXfer);

            SDL_GPUCopyPass *cp = SDL_BeginGPUCopyPass(r->cmdBuf);
            if (!cp) {
                note_gpu_frame_failure(r, "vertex copy pass", "frame dropped");
                scene_render_gpu_cancel_frame(r);
                return false;
            }
            SDL_GPUTransferBufferLocation srcl = {.transfer_buffer = r->vertexXfer};
            SDL_GPUBufferRegion dstr = {.buffer = r->vertexBuf,
                                        .size = (Uint32)((size_t)r->vertexCount * sizeof(SceneGPUVertex))};
            SDL_UploadToGPUBuffer(cp, &srcl, &dstr, false);
            SDL_EndGPUCopyPass(cp);
        }
    }

    Uint64 tVertexUpload = SDL_GetTicksNS();
    r->vertexUploadNs = tVertexUpload - tSortRepack;

    bool drawHUD = false;
    r->hudMapWaitNs = 0;
    r->hudConvertNs = 0;
    r->hudPixelCount = 0;
    if (r->hudSrcBuf && r->hudSrcW > 0 && r->hudSrcH > 0) {
        int hw = r->hudSrcW, hh = r->hudSrcH;
        Uint32 sz = (Uint32)(hw * hh * 4);

        if (!r->hudOverlayTex || r->hudTexW != hw || r->hudTexH != hh) {
            if (r->hudOverlayTex) {
                SDL_ReleaseGPUTexture(r->device, r->hudOverlayTex);
                r->hudOverlayTex = NULL;
            }
            if (r->hudXfer) {
                SDL_ReleaseGPUTransferBuffer(r->device, r->hudXfer);
                r->hudXfer = NULL;
            }
            SDL_GPUTextureCreateInfo ti = {
                .type = SDL_GPU_TEXTURETYPE_2D,
                .format = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM,
                .width = (Uint32)hw, .height = (Uint32)hh,
                .layer_count_or_depth = 1, .num_levels = 1,
                .usage = SDL_GPU_TEXTUREUSAGE_SAMPLER
            };
            r->hudOverlayTex = SDL_CreateGPUTexture(r->device, &ti);
            SDL_GPUTransferBufferCreateInfo tbi = {
                .usage = SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD, .size = sz
            };
            r->hudXfer = SDL_CreateGPUTransferBuffer(r->device, &tbi);
            r->hudTexW = hw;
            r->hudTexH = hh;
        }

        if (r->hudOverlayTex && r->hudXfer) {
            Uint64 tHudMapStart = SDL_GetTicksNS();
            uint8 *mapped = SDL_MapGPUTransferBuffer(r->device, r->hudXfer, true);
            r->hudMapWaitNs = SDL_GetTicksNS() - tHudMapStart;
            if (mapped) {
                Uint64 tHudConvertStart = SDL_GetTicksNS();
                scene_gpu_indexed_to_rgba(r->hudSrcBuf, palette, mapped, hw * hh);
                r->hudConvertNs = SDL_GetTicksNS() - tHudConvertStart;

                SDL_UnmapGPUTransferBuffer(r->device, r->hudXfer);

                SDL_GPUCopyPass *cp = SDL_BeginGPUCopyPass(r->cmdBuf);
                if (!cp) {
                    note_gpu_frame_failure(r, "HUD copy pass", "frame dropped");
                    scene_render_gpu_cancel_frame(r);
                    return false;
                }
                SDL_GPUTextureTransferInfo srcl = {.transfer_buffer = r->hudXfer};
                SDL_GPUTextureRegion dstr = {
                    .texture = r->hudOverlayTex,
                    .w = (Uint32)hw, .h = (Uint32)hh, .d = 1
                };
                SDL_UploadToGPUTexture(cp, &srcl, &dstr, false);
                SDL_EndGPUCopyPass(cp);
                drawHUD = true;
            }
        }
        r->hudPixelCount = hw * hh;
    }

    /* "HUD to screen edges" panel and minimap layers; each is set only on
     * frames that drew into it (scene_render_gpu_hud_panel.c). */
    bool drawHudPanel = false;
    bool drawHudMinimap = false;
    if (drawHUD && !scene_gpu_hud_panel_upload(r, &drawHudPanel, &drawHudMinimap)) {
        note_gpu_frame_failure(r, "HUD panel copy pass", "frame dropped");
        scene_render_gpu_cancel_frame(r);
        return false;
    }

    Uint64 tHudUpload = SDL_GetTicksNS();
    r->hudUploadNs = tHudUpload - tVertexUpload;

    /* ---- Sky polygon vertex upload ---- */
    int skyVertCount = 0;
    bool bSkyPassFailed = false;
    bool drawSky = upload_sky_polygon(r, &skyVertCount, &bSkyPassFailed);
    if (bSkyPassFailed) {
        note_gpu_frame_failure(r, "sky copy pass", "frame dropped");
        scene_render_gpu_cancel_frame(r);
        return false;
    }

    Uint64 tSkyUpload = SDL_GetTicksNS();
    r->skyUploadNs = tSkyUpload - tHudUpload;

    /* ---- Particle vertex upload ----
     * cycle=true: not currently written more than once per frame (flat
     * particles aren't drawn inside secondary-view render passes yet), but
     * matches every other shared per-frame transfer buffer in this file so
     * this doesn't become a latent trap the moment that changes -- see the
     * cycle=true comment on the sky vertex buffer for why an un-cycled
     * shared buffer written more than once per frame corrupts an earlier,
     * not-yet-GPU-consumed write. */
    bool drawParticles = (r->particleVertCount > 0
                          && r->particlePipeline && r->particleVerts && r->particleVertBuf);
    if (drawParticles) {
        SceneGPUParticleVertex *pm = SDL_MapGPUTransferBuffer(r->device, r->particleVertXfer, true);
        if (pm) {
            memcpy(pm, r->particleVerts, (size_t)r->particleVertCount * sizeof(SceneGPUParticleVertex));
            SDL_UnmapGPUTransferBuffer(r->device, r->particleVertXfer);
            SDL_GPUCopyPass *cp = SDL_BeginGPUCopyPass(r->cmdBuf);
            if (!cp) {
                note_gpu_frame_failure(r, "particle copy pass", "frame dropped");
                scene_render_gpu_cancel_frame(r);
                return false;
            }
            SDL_GPUTransferBufferLocation psrc = {.transfer_buffer = r->particleVertXfer};
            SDL_GPUBufferRegion pdst = {.buffer = r->particleVertBuf,
                                        .size = (Uint32)(r->particleVertCount * (int)sizeof(SceneGPUParticleVertex))};
            SDL_UploadToGPUBuffer(cp, &psrc, &pdst, false);
            SDL_EndGPUCopyPass(cp);
        } else {
            drawParticles = false;
        }
    }

    Uint64 tParticleUpload = SDL_GetTicksNS();
    r->particleUploadNs = tParticleUpload - tSkyUpload;

    /* ---- Textured particle vertex upload ----
     * cycle=true: in 2-player mode, scene_render_gpu_flush_secondary_view()
     * already wrote this same transfer buffer once per player earlier in this
     * frame's still-unsubmitted command buffer (to draw each view's own real
     * smoke) -- see the cycle=true comment on the sky vertex buffer above for
     * why reusing the same memory without cycling corrupts an earlier,
     * not-yet-GPU-consumed write. */
    bool drawTexParticles = (r->texParticleRangeCount > 0
                             && r->texParticlePipeline && r->texParticleVerts
                             && r->texParticleVertBuf);
    if (drawTexParticles) {
        SceneGPUTexParticleVertex *tpm = SDL_MapGPUTransferBuffer(r->device, r->texParticleVertXfer, true);
        if (tpm) {
            memcpy(tpm, r->texParticleVerts,
                   (size_t)r->texParticleVertCount * sizeof(SceneGPUTexParticleVertex));
            SDL_UnmapGPUTransferBuffer(r->device, r->texParticleVertXfer);
            SDL_GPUCopyPass *cp = SDL_BeginGPUCopyPass(r->cmdBuf);
            if (!cp) {
                note_gpu_frame_failure(r, "textured particle copy pass", "frame dropped");
                scene_render_gpu_cancel_frame(r);
                return false;
            }
            SDL_GPUTransferBufferLocation tpsrc = {.transfer_buffer = r->texParticleVertXfer};
            SDL_GPUBufferRegion tpdst = {.buffer = r->texParticleVertBuf,
                                         .size = (Uint32)(r->texParticleVertCount * (int)sizeof(SceneGPUTexParticleVertex))};
            SDL_UploadToGPUBuffer(cp, &tpsrc, &tpdst, false);
            SDL_EndGPUCopyPass(cp);
        } else {
            drawTexParticles = false;
        }
    }

    Uint64 tUpload = SDL_GetTicksNS();
    r->texParticleUploadNs = tUpload - tParticleUpload;
    r->uploadNs = tUpload - tSortRepack;

    /* Render to the selected offscreen target.  With MSAA, msaaTex is the
     * render target and offscreenTex is the resolve target. */
    SDL_GPUTexture *resolveTarget = r->offscreenTex;

    /* ====================================================================
     * Pass 1: 3D scene + car meshes → offscreen (with optional MSAA resolve)
     * ==================================================================== */
    /* Fog-blended sky/ground clear colour (sky is at infinity, so fog factor
     * → 1 as density rises); clear colour selection mirrors SW DrawHorizon
     * logic (ground visible → clear=ground, else clear=sky). */
    SDL_FColor skyClear, skyFColor;
    compute_sky_colors(r, &skyClear, &skyFColor);

    SDL_GPUColorTargetInfo colorInfo;
    if (useMSAA) {
        colorInfo = (SDL_GPUColorTargetInfo){
            .texture         = r->msaaTex,
            .load_op         = SDL_GPU_LOADOP_CLEAR,
            .store_op        = SDL_GPU_STOREOP_RESOLVE,
            .resolve_texture = resolveTarget,
            .clear_color     = skyClear
        };
    } else {
        colorInfo = (SDL_GPUColorTargetInfo){
            .texture     = resolveTarget,
            .load_op     = SDL_GPU_LOADOP_CLEAR,
            .store_op    = SDL_GPU_STOREOP_STORE,
            .clear_color = skyClear
        };
    }
    SDL_GPUDepthStencilTargetInfo depthInfo = {
        .texture     = useMSAA ? r->msaaDepthTex : r->depthTex,
        .load_op     = SDL_GPU_LOADOP_CLEAR,
        /* Non-MSAA: STORE so we can copy the depth snapshot for the sign shader. */
        .store_op    = (!useMSAA) ? SDL_GPU_STOREOP_STORE : SDL_GPU_STOREOP_DONT_CARE,
        .clear_depth = 1.0f
    };
    SDL_GPURenderPass *rp = SDL_BeginGPURenderPass(r->cmdBuf, &colorInfo, 1, &depthInfo);
    if (!rp) {
        note_gpu_frame_failure(r, "scene render pass", "frame dropped");
        scene_render_gpu_cancel_frame(r);
        return false;
    }

    SDL_GPUViewport vp = {
        .x = 0, .y = 0,
        .w = (float)renderW, .h = (float)renderH,
        .min_depth = 0.0f, .max_depth = 1.0f
    };
    SDL_SetGPUViewport(rp, &vp);

    /* Sky quad: overdraw the upper portion with sky colour so 3D geometry
     * renders on top of it.  skyPipeline has depth test/write disabled.
     * Fog overdrive (huge density) collapses the fog lerp to 1 → pure skyFColor. */
    if (drawSky) {
        SDL_GPUTexture *gTex = scene_gpu_get_flat_color_texture(r, r->groundColorIdx);
        if (gTex) {
            SDL_BindGPUGraphicsPipeline(rp, r->skyPipeline);
            float identMVP[16] = {1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1};
            SDL_PushGPUVertexUniformData(r->cmdBuf, 0, identMVP, sizeof(identMVP));
            struct { float fogDensity, gamma, fogStart, saturation;
                     float fogColor[4]; float contrast, brightness; float _pad[2]; } skyU = {
                1e9f, 1.0f, 0.0f, 1.0f,
                {skyFColor.r, skyFColor.g, skyFColor.b, 1.0f},
                1.0f, 0.0f, {0, 0}
            };
            SDL_PushGPUFragmentUniformData(r->cmdBuf, 0, &skyU, sizeof(skyU));
            SDL_GPUBufferBinding gvbb = {.buffer = r->skyVertBuf};
            SDL_BindGPUVertexBuffers(rp, 0, &gvbb, 1);
            SDL_GPUTextureSamplerBinding gtsb = {.texture = gTex, .sampler = r->samplerNearest};
            SDL_BindGPUFragmentSamplers(rp, 0, &gtsb, 1);
            SDL_DrawGPUPrimitives(rp, skyVertCount, 1, 0, 0);
        }
    }

    SDL_GPUBufferBinding vbb = {.buffer = r->vertexBuf};
    SDL_BindGPUVertexBuffers(rp, 0, &vbb, 1);
    SDL_GPUTextureSamplerBinding tsb = {0};
    /* drawOrder was already sorted + physically repacked before the vertex
     * upload above (see repack_draw_order) -- r->drawCmds is now itself in
     * final sorted+merged order, and drawOrder was reset to the identity to
     * match. */

    /* Push scene pixel uniforms (fog, gamma, saturation, contrast, brightness) once for all draws. */
    struct {
        float fogDensity, gamma, fogStart, saturation;
        float fogColor[4];
        float contrast, brightness;
        float _pad[2];
    } pfu = {
        r->fogDensity,
        (r->gamma > 0.0f)       ? r->gamma       : 1.0f,
        (r->fogStart > 0.0f)    ? r->fogStart     : 0.0f,
        (r->saturation > 0.0f)  ? r->saturation   : 1.0f,
        {r->fogColor[0], r->fogColor[1], r->fogColor[2], r->fogColor[3]},
        (r->contrast > 0.0f)    ? r->contrast     : 1.0f,
        r->brightness,
        {0}
    };
    SDL_PushGPUFragmentUniformData(r->cmdBuf, 0, &pfu, sizeof(pfu));

    /* World-space quads (SceneGPUDrawCmd) share one VP (no per-object model
     * matrix) for the whole view -- push it once instead of once per quad.
     * Cars/car-shadows below push their own per-object MVP and are unaffected. */
    float viewVP[16];
    scene_render_gpu_build_vp(r, viewVP);
    SDL_PushGPUVertexUniformData(r->cmdBuf, 0, viewVP, sizeof(viewVP));

    /* Draw order: OPAQUE → WALL → BF_WALL → BUILDING → BF_BUILDING → car shadows →
     * CARS → TREE → TRACK_DARKEN → BLEND → PARTICLES → SIGN (last, in its own
     * post-copy pass without MSAA).
     * Opaque and wall establish the depth buffer for solid track geometry.
     * Building polygons follow (LESS_OR_EQUAL; BF_BUILDING adds a depth bias for
     * coplanar decals).
     * Everything else that needs to test against real scene depth (car
     * shadows, cars, trees, track-darken, translucent blend, particles) draws next,
     * all still inside this one continuous render pass -- see #258 below for
     * why cars in particular must never cross the sign depth-copy's pass
     * boundary. Signs come last of all, in their own pass, so the full depth
     * buffer (now including cars/trees/everything) is owned before they test. */
    if (r->opaquePipeline) {
        SDL_BindGPUGraphicsPipeline(rp, r->opaquePipeline);
        draw_cmd_kind(r, rp, &tsb, NULL, drawOrder, SCENE_GPU_DRAW_OPAQUE);
    }
    if (r->wallPipeline) {
        SDL_BindGPUGraphicsPipeline(rp, r->wallPipeline);
        draw_cmd_kind(r, rp, &tsb, NULL, drawOrder, SCENE_GPU_DRAW_WALL);
    }
    if (r->bfWallPipeline) {
        SDL_BindGPUGraphicsPipeline(rp, r->bfWallPipeline);
        draw_cmd_kind(r, rp, &tsb, NULL, drawOrder, SCENE_GPU_DRAW_BF_WALL);
    }
    if (r->buildingPipeline) {
        SDL_BindGPUGraphicsPipeline(rp, r->buildingPipeline);
        draw_cmd_kind(r, rp, &tsb, NULL, drawOrder, SCENE_GPU_DRAW_BUILDING);
    }
    if (r->bfBuildingPipeline) {
        SDL_BindGPUGraphicsPipeline(rp, r->bfBuildingPipeline);
        draw_cmd_kind(r, rp, &tsb, NULL, drawOrder, SCENE_GPU_DRAW_BF_BUILDING);
    }

    /* Cars come before TREE, TRACK_DARKEN and BLEND: those three test depth
     * but write none, so a car drawn after them painted over any of them that
     * lies in front of it. Drawn first, the car's depth makes a nearer tree,
     * glass or blend surface draw over the car (as the software renderer's
     * back-to-front order does) and a farther one fail the depth test.
     *
     * Car shadows are drawn BEFORE the car bodies: the shadow writes no depth,
     * so a body drawn afterwards paints over it, whatever depth bias the shadow
     * pipeline uses. */
    if (r->carShadowDrawCount > 0 && r->carShadowPipeline) {
        SDL_BindGPUGraphicsPipeline(rp, r->carShadowPipeline);
        SDL_PushGPUFragmentUniformData(r->cmdBuf, 0, &pfu, sizeof(pfu));
        for (int i = 0; i < r->carShadowDrawCount; i++) {
            SceneGPUCarDrawCmd *cmd = &r->carShadowDraws[i];
            if (!cmd->texture) continue;
            SDL_PushGPUVertexUniformData(r->cmdBuf, 0, cmd->mvp, sizeof(cmd->mvp));
            SDL_GPUBufferBinding cvbb = {.buffer = cmd->vertBuf};
            SDL_BindGPUVertexBuffers(rp, 0, &cvbb, 1);
            SDL_GPUBufferBinding cibb = {.buffer = cmd->idxBuf};
            SDL_BindGPUIndexBuffer(rp, &cibb, SDL_GPU_INDEXELEMENTSIZE_32BIT);
            tsb.texture = cmd->texture;
            tsb.sampler = r->sampler;
            SDL_BindGPUFragmentSamplers(rp, 0, &tsb, 1);
            SDL_DrawGPUIndexedPrimitives(rp, (Uint32)cmd->idxCount, 1, (Uint32)cmd->firstIndex, 0, 0);
        }
    }

    if (r->carDrawCount > 0 && r->carPipeline) {
        SDL_BindGPUGraphicsPipeline(rp, r->carPipeline);
        SDL_PushGPUFragmentUniformData(r->cmdBuf, 0, &pfu, sizeof(pfu));
        for (int i = 0; i < r->carDrawCount; i++) {
            SceneGPUCarDrawCmd *cmd = &r->carDraws[i];
            if (!cmd->texture) continue;
            SDL_PushGPUVertexUniformData(r->cmdBuf, 0, cmd->mvp, sizeof(cmd->mvp));
            SDL_GPUBufferBinding cvbb = {.buffer = cmd->vertBuf};
            SDL_BindGPUVertexBuffers(rp, 0, &cvbb, 1);
            SDL_GPUBufferBinding cibb = {.buffer = cmd->idxBuf};
            SDL_BindGPUIndexBuffer(rp, &cibb, SDL_GPU_INDEXELEMENTSIZE_32BIT);
            tsb.texture = cmd->texture;
            tsb.sampler = r->sampler;
            SDL_BindGPUFragmentSamplers(rp, 0, &tsb, 1);
            SDL_DrawGPUIndexedPrimitives(rp, (Uint32)cmd->idxCount, 1, (Uint32)cmd->firstIndex, 0, 0);
        }
    }

    /* The car loops above bound their own vertex buffers and pushed per-object
     * MVPs into the same uniform slot: restore the scene vertex buffer and the
     * shared view VP before resuming SceneGPUDrawCmd draws. */
    SDL_BindGPUVertexBuffers(rp, 0, &vbb, 1);
    SDL_PushGPUVertexUniformData(r->cmdBuf, 0, viewVP, sizeof(viewVP));

    if (r->treePipeline) {
        SDL_BindGPUGraphicsPipeline(rp, r->treePipeline);
        draw_cmd_kind(r, rp, &tsb, NULL, drawOrder, SCENE_GPU_DRAW_TREE);
    }
    /* Multiply-blend darken pass for TRANSPARENT non-textured track quads (glass/
     * divider walls) -- must run after opaque/wall/building/cars/tree so there's
     * real colour underneath to darken; see trackDarkenPipeline comment. */
    SDL_GPUGraphicsPipeline *trackDarkenPipeline = track_darken_pipeline_for_draw(r);
    if (trackDarkenPipeline) {
        SDL_BindGPUGraphicsPipeline(rp, trackDarkenPipeline);
        draw_cmd_kind(r, rp, &tsb, NULL, drawOrder, SCENE_GPU_DRAW_TRACK_DARKEN);
    }
    if (r->blendPipeline) {
        SDL_BindGPUGraphicsPipeline(rp, r->blendPipeline);
        draw_cmd_kind(r, rp, &tsb, NULL, drawOrder, SCENE_GPU_DRAW_BLEND);
    }

    /* Particles: depth-tested against scene geometry, drawn inside the same
     * render pass so they share the live depth buffer without needing STORE. */
    if (drawParticles) {
        SDL_BindGPUGraphicsPipeline(rp, r->particlePipeline);
        SDL_GPUBufferBinding pvbb = {.buffer = r->particleVertBuf};
        SDL_BindGPUVertexBuffers(rp, 0, &pvbb, 1);
        SDL_DrawGPUPrimitives(rp, (Uint32)r->particleVertCount, 1, 0, 0);
    }
    if (drawTexParticles) {
        SDL_BindGPUGraphicsPipeline(rp, r->texParticlePipeline);
        SDL_GPUBufferBinding tpvbb = {.buffer = r->texParticleVertBuf};
        SDL_BindGPUVertexBuffers(rp, 0, &tpvbb, 1);
        for (int ri = 0; ri < r->texParticleRangeCount; ri++) {
            SDL_GPUTextureSamplerBinding tptsb = {
                .texture = r->texParticleRanges[ri].tex,
                .sampler = r->sampler
            };
            SDL_BindGPUFragmentSamplers(rp, 0, &tptsb, 1);
            SDL_DrawGPUPrimitives(rp,
                (Uint32)r->texParticleRanges[ri].count,
                1,
                (Uint32)r->texParticleRanges[ri].start,
                0);
        }
    }

    /* Sign rendering, last of all: non-MSAA uses a depth-copy pass split so signs
     * behind canyon walls are correctly hidden without z-fighting their own host
     * wall; MSAA uses the bias-based pipeline. The split must stay after every
     * other kind (issue #258, cars rendering through narrow walls, single-player
     * only): resuming a render pass on the same depth-stencil texture across an
     * End/Copy/Begin boundary does not reliably preserve real depth values for
     * whatever draws after it. With signs last, every other kind (including cars)
     * stays entirely within the one continuous Pass A render pass, and only the
     * sign draws, which don't write depth and only read the snapshot, are
     * downstream of the boundary. The snapshot also includes cars/trees/blend, so
     * signs occlude correctly against them too, not just walls/buildings. */
    if (!useMSAA && r->signDepthPipeline && r->signBkDepthPipeline && r->signDepthCopyTex) {
        /* End Pass A, snapshot depth, begin Pass B. */
        SDL_EndGPURenderPass(rp);
        rp = NULL;

        SDL_GPUCopyPass *dcp = SDL_BeginGPUCopyPass(r->cmdBuf);
        if (!dcp) {
            note_gpu_frame_failure(r, "sign depth copy pass", "frame dropped");
            scene_render_gpu_cancel_frame(r);
            return false;
        }
        SDL_GPUTextureLocation dcSrc = { .texture = r->depthTex };
        SDL_GPUTextureLocation dcDst = { .texture = r->signDepthCopyTex };
        SDL_CopyGPUTextureToTexture(dcp, &dcSrc, &dcDst, (Uint32)renderW, (Uint32)renderH, 1, false);
        SDL_EndGPUCopyPass(dcp);

        SDL_GPUColorTargetInfo colorInfoB = colorInfo;
        colorInfoB.load_op  = SDL_GPU_LOADOP_LOAD;
        colorInfoB.store_op = SDL_GPU_STOREOP_STORE;
        SDL_GPUDepthStencilTargetInfo depthInfoB = {
            .texture     = r->depthTex,
            .load_op     = SDL_GPU_LOADOP_LOAD,
            .store_op    = SDL_GPU_STOREOP_DONT_CARE,
            .clear_depth = 1.0f
        };
        rp = SDL_BeginGPURenderPass(r->cmdBuf, &colorInfoB, 1, &depthInfoB);
        if (!rp) {
            note_gpu_frame_failure(r, "sign render pass", "frame dropped");
            scene_render_gpu_cancel_frame(r);
            return false;
        }
        SDL_SetGPUViewport(rp, &vp);
        SDL_BindGPUVertexBuffers(rp, 0, &vbb, 1);
        SDL_PushGPUFragmentUniformData(r->cmdBuf, 0, &pfu, sizeof(pfu));
        SDL_PushGPUVertexUniformData(r->cmdBuf, 0, viewVP, sizeof(viewVP));

        /* Each sign draw binds slot 0 (scene tex, varies per command) + slot 1
         * (depth copy, constant for the whole pass). Slot 1 is set once here;
         * draw_cmd_kind takes care of slot 0 (including skipping redundant
         * rebinds), in the same sorted draw order as every other kind. */
        SDL_GPUTextureSamplerBinding signTsbSlot0 = {0};
        SDL_GPUTextureSamplerBinding signTsbSlot1 = {
            .texture = r->signDepthCopyTex,
            .sampler = r->samplerNearest
        };

        SDL_BindGPUGraphicsPipeline(rp, r->signDepthPipeline);
        draw_cmd_kind(r, rp, &signTsbSlot0, &signTsbSlot1, drawOrder, SCENE_GPU_DRAW_SIGN);
        SDL_BindGPUGraphicsPipeline(rp, r->signBkDepthPipeline);
        draw_cmd_kind(r, rp, &signTsbSlot0, &signTsbSlot1, drawOrder, SCENE_GPU_DRAW_SIGN_BK);
    } else {
        if (r->signPipeline) {
            SDL_BindGPUGraphicsPipeline(rp, r->signPipeline);
            draw_cmd_kind(r, rp, &tsb, NULL, drawOrder, SCENE_GPU_DRAW_SIGN);
        }
        if (r->signBkPipeline) {
            SDL_BindGPUGraphicsPipeline(rp, r->signBkPipeline);
            draw_cmd_kind(r, rp, &tsb, NULL, drawOrder, SCENE_GPU_DRAW_SIGN_BK);
        }
    }

    SDL_EndGPURenderPass(rp);

    Uint64 tDraw = SDL_GetTicksNS();
    r->drawNs = tDraw - tUpload;

    /* ====================================================================
     * Pass 2: HUD overlay → offscreen (no depth)
     * ==================================================================== */
    if (drawHUD) {
        SDL_GPUColorTargetInfo hudColor = {
            .texture  = resolveTarget,
            .load_op  = SDL_GPU_LOADOP_LOAD,
            .store_op = SDL_GPU_STOREOP_STORE
        };
        SDL_GPURenderPass *hrp = SDL_BeginGPURenderPass(r->cmdBuf, &hudColor, 1, NULL);
        if (!hrp) {
            note_gpu_frame_failure(r, "HUD render pass", "frame dropped");
            scene_render_gpu_cancel_frame(r);
            return false;
        }
        /* hudVertBuf is a static full -1..1 NDC quad (no per-frame geometry
         * update), so it always maps 1:1 onto whatever viewport it's drawn
         * with -- if the render target is WIDER than the HUD source's own
         * aspect ratio (hudSrcW:hudSrcH, e.g. when "Cinema Native" widens
         * the 3D camera's FOV without touching the SW/HUD reference frame),
         * drawing it into the full {0,0,renderW,renderH} viewport stretches
         * the HUD horizontally. Give the HUD pass its own narrower,
         * centered viewport matching its true aspect ratio instead -- pixels
         * outside it are simply never touched by this pass, so the wide 3D
         * scene from Pass 1 shows through unstretched on both sides, with
         * an undistorted HUD in the middle (same look normal single-player
         * mode already has, just not spanning the full wide window). */
        SDL_GPUViewport hudVp = vp;
        if (r->hudSrcW > 0 && r->hudSrcH > 0 && renderH > 0) {
            float hudAspect    = (float)r->hudSrcW / (float)r->hudSrcH;
            float targetAspect = (float)renderW / (float)renderH;
            if (targetAspect > hudAspect) {
                hudVp.w = (float)renderH * hudAspect;
                hudVp.x = ((float)renderW - hudVp.w) * 0.5f;
            }
        }
        /* With a layer drawn the HUD starts on a whole pixel, so the layer's
         * bands and the main HUD sample the same texels
         * (scene_gpu_hud_panel_draw). */
        if (drawHudPanel || drawHudMinimap)
            hudVp.x = floorf(hudVp.x);
        SDL_SetGPUViewport(hrp, &hudVp);
        if (r->splitScreen) {
            SDL_Rect scissor = { .x = 0, .y = 0, .w = renderW / 2, .h = renderH };
            SDL_SetGPUScissor(hrp, &scissor);
        }
        SDL_BindGPUGraphicsPipeline(hrp, r->hudPipeline);
        /* The race panel's own layer and the minimap's ("HUD to screen
         * edges") first, so the main HUD below stays on top of them as with
         * one HUD buffer. */
        if (drawHudPanel || drawHudMinimap)
            scene_gpu_hud_panel_draw(r, hrp, &hudVp, renderW, renderH,
                                     drawHudPanel, drawHudMinimap);
        struct { float vigStrength; float _pad[3]; } hpu = { r->vigStrength, {0} };
        SDL_PushGPUFragmentUniformData(r->cmdBuf, 0, &hpu, sizeof(hpu));
        SDL_GPUBufferBinding hvbb = {.buffer = r->hudVertBuf};
        SDL_BindGPUVertexBuffers(hrp, 0, &hvbb, 1);
        /* The HUD is the game's palette-indexed pixel art, drawn over the
         * whole render target: sample it with nearest filtering, not the
         * user's world filter (r->sampler, which can be bilinear or
         * anisotropic and would smooth the HUD whenever the target is larger
         * than the HUD source, for example at render scale above 1). */
        tsb.texture = r->hudOverlayTex;
        tsb.sampler = r->samplerNearest;
        SDL_BindGPUFragmentSamplers(hrp, 0, &tsb, 1);
        SDL_DrawGPUPrimitives(hrp, 6, 1, 0, 0);
        SDL_EndGPURenderPass(hrp);
    }

    /* Download the resolved scene itself, before presentation can add
     * scaling, letterboxing, CRT processing, or swapchain colour conversion. */
    if (bReadback) {
        SDL_GPUCopyPass *pReadbackPass = SDL_BeginGPUCopyPass(r->cmdBuf);
        if (!pReadbackPass) {
            note_gpu_frame_failure(r, "readback copy pass", "frame dropped");
            scene_render_gpu_cancel_frame(r);
            return false;
        }
        SDL_GPUTextureRegion src = {
            .texture = resolveTarget,
            .w = (Uint32)renderW,
            .h = (Uint32)renderH,
            .d = 1
        };
        SDL_GPUTextureTransferInfo dst = {
            .transfer_buffer = r->readbackXfer,
            .pixels_per_row = (Uint32)renderW,
            .rows_per_layer = (Uint32)renderH
        };
        SDL_DownloadFromGPUTexture(pReadbackPass, &src, &dst);
        SDL_EndGPUCopyPass(pReadbackPass);
    }

    /* Swapchain acquisition belongs strictly to the presentation path.  The
     * complete scene and HUD have already been recorded into offscreenTex, so
     * editor readback never needs a window and game presentation cannot shape
     * the scene pass itself. */
    if (!bReadback && r->window) {
        if (!ROLLERTryAcquireGPUSwapchainTexture(r->cmdBuf, r->window,
                &r->swapchainTex, NULL, NULL) || !r->swapchainTex) {
            scene_render_gpu_cancel_frame(r);
            return false;
        }
    }

    /* ====================================================================
     * Blit/CRT offscreen → swapchain with letterbox/pillarbox
     * ==================================================================== */
    if (!bReadback && r->window && r->swapchainTex && r->offscreenTex) {
        int winW, winH;
        SDL_GetWindowSizeInPixels(r->window, &winW, &winH);

        float scaleX = (float)winW / (float)nativeW;
        float scaleY = (float)winH / (float)nativeH;
        float scale  = scaleX < scaleY ? scaleX : scaleY;
        int dstW = (int)((float)nativeW * scale);
        int dstH = (int)((float)nativeH * scale);
        if (dstW < 1) dstW = 1;
        if (dstH < 1) dstH = 1;
        int dstX = (winW - dstW) / 2;
        int dstY = (winH - dstH) / 2;

        if (r->crtFilter && r->swapchainTex) {
            crt_filter_apply(r->crtFilter, r->cmdBuf,
                             resolveTarget, (Uint32)renderW, (Uint32)renderH,
                             r->swapchainTex,
                             (Uint32)dstX, (Uint32)dstY,
                             (Uint32)dstW, (Uint32)dstH);
        } else {
            SDL_GPUBlitInfo blitInfo = {
                .source      = { .texture = resolveTarget,
                                 .w = (Uint32)renderW, .h = (Uint32)renderH },
                .destination = { .texture = r->swapchainTex,
                                 .x = (Uint32)dstX, .y = (Uint32)dstY,
                                 .w = (Uint32)dstW, .h = (Uint32)dstH },
                .load_op     = SDL_GPU_LOADOP_CLEAR,
                .clear_color = { 0.0f, 0.0f, 0.0f, 1.0f },
                .filter      = (rs > 1.0f) ? SDL_GPU_FILTER_LINEAR : SDL_GPU_FILTER_NEAREST
            };
            SDL_BlitGPUTexture(r->cmdBuf, &blitInfo);
        }
    }

    if (!bReadback && r->debugOverlay && r->swapchainTex) {
        int winW, winH;
        SDL_GetWindowSizeInPixels(r->window, &winW, &winH);
        debug_overlay_render(r->debugOverlay, r->cmdBuf, r->swapchainTex,
                             (Uint32)winW, (Uint32)winH);
    }

    Uint64 tHudPost = SDL_GetTicksNS();
    r->hudPostNs = tHudPost - tDraw;

    bool bFrameOk = true;
    SDL_GPUFence *pFence = NULL;
    if (bReadback) {
        pFence = SDL_SubmitGPUCommandBufferAndAcquireFence(r->cmdBuf);
        bFrameOk = pFence != NULL;
        if (!pFence) {
            SDL_Log("scene_render_gpu: readback command submission failed: %s",
                    SDL_GetError());
        }
    } else {
        bFrameOk = SDL_SubmitGPUCommandBuffer(r->cmdBuf);
    }
    r->cmdBuf = NULL;

    if (pFence) {
        SDL_GPUFence *apFences[1] = { pFence };
        if (!SDL_WaitForGPUFences(r->device, true, apFences, 1)) {
            SDL_Log("scene_render_gpu: readback fence wait failed: %s",
                    SDL_GetError());
            bFrameOk = false;
        } else {
            const uint8 *pbyMapped = SDL_MapGPUTransferBuffer(r->device,
                                                               r->readbackXfer,
                                                               false);
            if (!pbyMapped) {
                SDL_Log("scene_render_gpu: readback transfer map failed: %s",
                        SDL_GetError());
                bFrameOk = false;
            } else {
                copy_readback_to_rgba(pbyPixels, uiRowPitch, pbyMapped,
                                      renderW, renderH, r->colorTargetFormat);
                SDL_UnmapGPUTransferBuffer(r->device, r->readbackXfer);
            }
        }
        SDL_ReleaseGPUFence(r->device, pFence);
    }
    /* A frame without GPU failures ends a run of failing frames, so the next
     * failure is logged again. */
    if (bFrameOk && !r->gpuFrameFailedThisFrame)
        r->gpuFrameFailureLogged = false;
    r->submitNs = SDL_GetTicksNS() - tHudPost;

    scene_gpu_debug_render_stats(r);
    return bFrameOk;
}

bool scene_render_gpu_end_frame(SceneRendererGPU *r)
{
    return scene_render_gpu_end_frame_internal(r, NULL, 0, 0, 0, 0);
}

bool scene_render_gpu_end_frame_readback(SceneRendererGPU *r,
                                         uint8 *pbyPixels,
                                         Uint32 uiBufferSize,
                                         Uint32 uiRowPitch,
                                         Uint32 uiWidth,
                                         Uint32 uiHeight)
{
    if (!pbyPixels) return false;
    return scene_render_gpu_end_frame_internal(r, pbyPixels,
                                                uiBufferSize, uiRowPitch,
                                                uiWidth, uiHeight);
}

void scene_render_gpu_cancel_frame(SceneRendererGPU *r)
{
    if (!r || !r->cmdBuf) return;
    SDL_CancelGPUCommandBuffer(r->cmdBuf);
    r->cmdBuf       = NULL;
    r->swapchainTex = NULL;
}
