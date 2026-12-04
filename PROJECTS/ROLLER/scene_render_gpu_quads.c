/* World quad router of the GPU scene renderer: scene_render_gpu_quad_world_legacy
 * and its helpers. Per quad: capacity checks, frustum cull, back-texture
 * decision, texture choice with its sort key, draw kind, UV case (the rules
 * are in scene_render_gpu_uv.c), near-plane push, then the six vertices and
 * a new draw command or an extension of the previous one. */

#include "scene_render_gpu_internal.h"
#include "polytex.h"              /* texture_back */
#include "3d.h"                   /* wide_on */
#include "roller.h"               /* g_bSignsOnTop */
#include <SDL3/SDL.h>
#include <math.h>
#include <stdbool.h>

static uint32_t scene_gpu_texture_sort_key(SceneGPUTextureKeySource source, int owner, int index)
{
    return ((uint32_t)source << 16) | ((uint32_t)(owner & 0xFF) << 8) | (uint32_t)(index & 0xFF);
}

/* Owner number of a texture bank in the sort key: the game's texture number
 * (tex_idx, for example 0 track, 1-16 car textures, 17 buildings, 18 cargen)
 * when it is in the 0-31 range, where scene_render_gpu_load_texture keeps at
 * most one loaded bank per number (it frees the old bank first). Any other
 * tex_idx falls back to 32 plus the slot index, which is unique but depends
 * on the load order. */
static int scene_gpu_texture_bank_sort_owner(const SceneGPUTextureSlot *slot, int slotIdx)
{
    if (slot->tex_idx >= 0 && slot->tex_idx < 32) return slot->tex_idx;
    return 32 + slotIdx;
}

/* Cheap frustum cull: true if all 4 vertices are behind the camera, or all 4
 * fall outside the same side of the horizontal/vertical view cone.
 *
 * DrawTrack3 (drawtrk3.c, shared SW/GPU code) decides which track chunks to
 * queue based on a CPU-side chunk-count window -- with "Draw distance"
 * (g_fDrawDistanceFraction, a 0.0-1.0 slider; 1.0 = old "Infinite draw
 * distance" checkbox) turned up, that window grows toward the ENTIRE track
 * (TrackSize approaching TRAK_LEN-1) instead of the normal ~24-48 local
 * chunks. Every polygon DrawTrack3 decides to queue reaches this function
 * and, until now, got the full GPU treatment (texture resolution, UV setup,
 * vertex generation, draw-command creation) regardless of whether it was actually
 * on screen. On a curving/looping track most of those extra chunks are
 * geometrically behind the camera or off to the side, not visible -- so
 * culling them here, before any of that downstream work, recovers most of
 * the lost performance from turning on unlimited draw distance (SW never
 * needed this: its scanline rasterizer implicitly discards off-screen spans
 * as part of drawing).
 *
 * Uses a generous NDC margin (actual clip range is +-1) so nothing visible,
 * or close to the screen edge, is ever culled -- under-culling is safe,
 * over-culling causes visible pop-in. Mixed quads (straddling the camera
 * plane) skip the side/FOV test entirely and are let through: they're close
 * to the camera and cheap regardless, and dividing by a near-zero/negative
 * depth for a behind-camera vertex would give a meaningless projection. */
static bool scene_render_gpu_quad_frustum_culled(const SceneRendererGPU *r,
                                                  const SceneRenderVertex verts[4])
{
    float fwd_x = r->proj.view[0][2], fwd_y = r->proj.view[1][2], fwd_z = r->proj.view[2][2];
    float cx = r->camera.viewX, cy = r->camera.viewY, cz = r->camera.viewZ;

    float depth[4];
    bool anyInFront = false;
    for (int k = 0; k < 4; k++) {
        depth[k] = fwd_x*(verts[k].x-cx) + fwd_y*(verts[k].y-cy) + fwd_z*(verts[k].z-cz);
        if (depth[k] > 0.0f) anyInFront = true;
    }
    if (!anyInFront) return true;  /* entirely behind camera */
    for (int k = 0; k < 4; k++)
        if (depth[k] <= 0.0f) return false;  /* straddles camera plane -- let through */

    float right_x = r->proj.view[0][0], right_y = r->proj.view[1][0], right_z = r->proj.view[2][0];
    float up_x    = r->proj.view[0][1], up_y    = r->proj.view[1][1], up_z    = r->proj.view[2][1];
    int   vpW = r->viewportW > 0 ? r->viewportW : 640;
    int   vpH = r->viewportH > 0 ? r->viewportH : 400;
    float ss   = effective_screen_scale(r, vpH);
    float fovX = (2.0f * r->camera.fovScale * r->fovMultiplier * ss) / (float)vpW;
    float fovY = (2.0f * r->camera.fovScale * r->fovMultiplier * ss) / (float)vpH;

    const float kNdcMargin = 3.0f;
    bool allLeft = true, allRight = true, allAbove = true, allBelow = true;
    for (int k = 0; k < 4; k++) {
        float dx = verts[k].x-cx, dy = verts[k].y-cy, dz = verts[k].z-cz;
        float viewX = right_x*dx + right_y*dy + right_z*dz;
        float viewY = up_x*dx    + up_y*dy    + up_z*dz;
        float ndcX = fovX * viewX / depth[k];
        float ndcY = fovY * viewY / depth[k];
        if (ndcX > -kNdcMargin) allLeft  = false;
        if (ndcX <  kNdcMargin) allRight = false;
        if (ndcY > -kNdcMargin) allAbove = false;
        if (ndcY <  kNdcMargin) allBelow = false;
    }
    return allLeft || allRight || allAbove || allBelow;
}

/* --------------------------------------------------------------------------
 * World quad drawing
 *
 * Callers always set verts[i].u = verts[i].v = 0 (confirmed in drawtrk3.c).
 * UVs come from startsx[4] / startsy[4] globals (16.16 fixed-point).
 * -------------------------------------------------------------------------- */

/* Smallest screen cross product, in square software-renderer pixels, that the
 * floor-like back-texture test counts as back-facing. SW (POLYTEX) computes the
 * same cross product on integer SW framebuffer coordinates and substitutes when
 * it is positive, so its smallest back-facing value is 1. The GPU computes it on
 * unrounded coordinates; requiring 1 square SW pixel keeps quads that are seen
 * almost edge-on (near-zero area on screen) from switching tiles on float noise.
 * The value is a chosen deadzone of SW size, not a measured one. */
#define SCENE_GPU_BACK_TEX_MIN_CROSS_SW_PX2 1.0f

void scene_render_gpu_quad_world_legacy(SceneRendererGPU *r,
                                         const SceneRenderVertex verts[4],
                                         SceneTextureHandle texture,
                                         int surfaceFlags,
                                         SceneRenderLegacyQuadOptions options)
{
    if (!r || !r->cmdBuf) return;
    if (surfaceFlags & SURFACE_FLAG_SKIP_RENDER) return;
    /* Counted before the frustum cull and the texture checks below, so a
     * dropped quad may be one that would have been skipped anyway. */
    if (r->vertexCount + 6 > SCENE_GPU_MAX_VERTICES) {
        r->capacityDrops.worldQuadsVertexLimit++;
        return;
    }
    if (r->drawCmdCount >= SCENE_GPU_MAX_DRAW_CMDS) {
        r->capacityDrops.worldQuadsDrawCmdLimit++;
        return;
    }
    if (scene_render_gpu_quad_frustum_culled(r, verts)) return;
    /* Per-quad UV diagnostics for the surface pick; NULL when no pick is
     * pending. Never read by anything that decides what is drawn. */
    SceneGPUUVDiag uvDiag;
    SceneGPUUVDiag *diag = scene_gpu_debug_uv_diag_begin(&uvDiag);

    /* building.c always passes SCENE_RENDER_SUBDIVIDE_TYPE_SIGN for both real advert
     * signs and untextured background-city buildings.  It sets SURFACE_FLAG_GPU_IS_SIGN
     * (bit 20, BOUNCE_20 in physics - never meaningful for building polygons) on real
     * signs only, so the GPU can route them to the sign depth pipeline while background
     * buildings fall through to the building pipeline with correct depth testing. */
    bool isRealSign    = (options.subdivideType == SCENE_RENDER_SUBDIVIDE_TYPE_SIGN)
                       && (surfaceFlags & SURFACE_FLAG_GPU_IS_SIGN);
    bool isBuilding    = (options.subdivideType == SCENE_RENDER_SUBDIVIDE_TYPE_BUILDING)
                       || (options.subdivideType == SCENE_RENDER_SUBDIVIDE_TYPE_SIGN && !isRealSign);
    bool isSign        = isRealSign;
    bool isCloud       = (options.subdivideType == SCENE_RENDER_SUBDIVIDE_TYPE_CLOUD);

    SceneGPUTextureSlot *slot = NULL;
    SDL_GPUTexture *gpuTex    = NULL;
    uint32_t gpuTexSortKey    = 0; /* set together with every gpuTex choice below */
    if (texture > 0 && texture < SCENE_GPU_MAX_TEXTURE_SLOTS &&
        r->texSlots[texture].in_use) {
        slot = &r->texSlots[texture];
    }

    bool isFlatColor = false;
    bool isTrackDarken = false;
    int  surfIdx     = surfaceFlags & SURFACE_MASK_TEXTURE_INDEX;

    /* SW applies texture_back[] substitution when SURFACE_FLAG_BACK (0x800) is set and the
     * quad is back-facing, swapping in a completely different tile (e.g. the advertisement
     * face of a sign board).
     *
     * SW's real trigger (polytex.c:536-554) is a 2D screen-space cross-product winding test on
     * the projected vertices ((v0-v1) x (v0-v2), falling back to v3 if v1==v2 is degenerate) --
     * not a 3D world-space face-normal dot product. A fixed-vertex-order world-space normal
     * doesn't track the current screen-space winding, so it misfires on twisted/rotated
     * geometry whose face normal doesn't point "the expected way" for its winding. Ported
     * from the decompiled source with the 80-unit near-camera clamp SW also applies. gsy is
     * negated so that gsx/gsy have the orientation of SW's framebuffer (x right, y down);
     * the cross product below then has the same sign as SW's
     * (x0-x1)*(y0-y2) - (y0-y1)*(x0-x2), and SW substitutes when that is positive
     * (polytex.c, confirmed by reading). */
    bool isBackTexSign = false;
    if ((surfaceFlags & SURFACE_FLAG_BACK) && slot) {
        /* Gated to isFloorLike: applying the screen-space test unconditionally regressed
         * genuinely-vertical walls. Some twisted/rotated CONCAVE quads have a face normal
         * that's "floor-like" (nrmZ-dominant) despite looking like a vertical wall, and flags
         * alone can't distinguish the two cases. Non-floor-like quads keep the original
         * world-space face-normal dot product, which has never been reported broken for
         * actual walls. */
        float ex1x = verts[1].x - verts[0].x, ex1y = verts[1].y - verts[0].y, ex1z = verts[1].z - verts[0].z;
        float ex2x = verts[3].x - verts[0].x, ex2y = verts[3].y - verts[0].y, ex2z = verts[3].z - verts[0].z;
        float bnrmX = ex1y*ex2z - ex1z*ex2y;
        float bnrmY = ex1z*ex2x - ex1x*ex2z;
        float bnrmZ = ex1x*ex2y - ex1y*ex2x;
        bool backIsFloorLike = fabsf(bnrmZ) > sqrtf(bnrmX*bnrmX + bnrmY*bnrmY);

        float cross;
        bool isBackFacing;
        if (backIsFloorLike) {
            const float (*M)[3] = r->proj.view;
            float gsx[4], gsy[4];
            for (int vi = 0; vi < 4; vi++) {
                float ddx = verts[vi].x - r->camera.viewX;
                float ddy = verts[vi].y - r->camera.viewY;
                float ddz = verts[vi].z - r->camera.viewZ;
                float vx = ddx*M[0][0] + ddy*M[1][0] + ddz*M[2][0];
                float vy = ddx*M[0][1] + ddy*M[1][1] + ddz*M[2][1];
                float vz = ddx*M[0][2] + ddy*M[1][2] + ddz*M[2][2];
                float vzc = (vz < 80.0f) ? 80.0f : vz;
                gsx[vi] = vx / vzc;
                gsy[vi] = -(vy / vzc);
            }
            bool v1eqv2 = (gsx[1] == gsx[2] && gsy[1] == gsy[2]);
            int refIdx = v1eqv2 ? 3 : 2;
            cross = (gsx[0]-gsx[1])*(gsy[0]-gsy[refIdx]) - (gsy[0]-gsy[1])*(gsx[0]-gsx[refIdx]);
            /* gsx/gsy are view x/z and y/z (tangent units). SW framebuffer coordinates are
             * fovScale * screenScale / 64 pixels per tangent unit on both axes (drawtrk3.c and
             * scene_render_software.c: (screenScale * (fovScale * v / z + centre)) >> 6), so the
             * cross product converts with the square of that factor. SW pixels rather than
             * render pixels keep the decision independent of render scale and window size. */
            float swPxPerTan = r->camera.fovScale * (float)r->proj.screenScale / 64.0f;
            isBackFacing = swPxPerTan > 0.0f
                        && cross * (swPxPerTan * swPxPerTan) > SCENE_GPU_BACK_TEX_MIN_CROSS_SW_PX2;
        } else {
            /* World-space face-normal dot product for non-floor-like quads; no deadzone. */
            cross = bnrmX*(r->camera.viewX - verts[0].x)
                  + bnrmY*(r->camera.viewY - verts[0].y)
                  + bnrmZ*(r->camera.viewZ - verts[0].z);
            isBackFacing = cross < 0.0f;
        }
        if (diag) {
            diag->backDot = cross;
            diag->backOrigIdx = surfIdx;
        }
        if (isBackFacing) {
            int newType = texture_back[256 * slot->tex_idx + surfIdx];
            int newIdx  = newType & SURFACE_MASK_TEXTURE_INDEX;
            if (newIdx >= 0 && newIdx < slot->numTiles) {
                surfIdx = newIdx;
                /* Route through the extreme-bias/COMPARE_ALWAYS sign pipeline only for
                 * real advert signs (SURFACE_FLAG_GPU_IS_SIGN) -- that treatment exists
                 * so a sign panel reliably wins against the coplanar wall it sits on, but
                 * applied to an ordinary two-sided wall that merely uses texture_back[]
                 * for a plain reverse-side texture (no coplanar partner to win against),
                 * it instead makes the wall win against everything indiscriminately,
                 * including the car and the pause-menu darken overlay. Non-sign back-tex
                 * surfaces keep the texture substitution but fall through to their normal
                 * (properly depth-tested) pipeline via the FLIP_BACKFACE/TEXTURE_PAIR/etc.
                 * classification below. */
                if (surfaceFlags & SURFACE_FLAG_GPU_IS_SIGN)
                    isBackTexSign = true;
            }
        }
        if (diag) {
            diag->backTexApplied = isBackTexSign;
            diag->backNewIdx = surfIdx;
        }
    }

    /* Wall pair textures only apply to non-building track surfaces. */
    bool isWall = !isBuilding && (surfaceFlags & SURFACE_FLAG_TEXTURE_PAIR) && wide_on;

    /* No CPU backface cull for track surfaces. SW's scan-line renderer implicitly
     * culls back-facing polygons (reversed winding -> empty scanline spans); a GPU
     * screen-space cross-product equivalent was tried but was unreliable near the
     * near-plane (clamping artefacts flipped the sign on valley/slope surfaces) and
     * incorrectly hid roads seen from below. Track surfaces are thin single-face
     * quads, so rendering both sides is harmless -- the depth buffer handles
     * ordering. Buildings/signs are still culled earlier by building.c. SW itself
     * also bypasses its own facing_ok check for CONCAVE outer-wall sections
     * (LLOWALL/LUOWALL/RLOWALL/RUOWALL in drawtrk3.c), rendering them regardless of
     * winding, consistent with not culling them here either. (This is not the source
     * of the black divider lines seen in the looping road in SW -- a click-to-pick
     * diagnostic found no separate quad at those positions in either renderer;
     * concluded to be a SW rasterizer artifact.) */

    /* wallFrontFacing (front/back suppression of the pair texture) was removed.
     * It used to check which side of a face normal -- built from just 3 of the
     * quad's 4 vertices (v0,v1,v2) -- the camera was on, falling back to a single
     * plain tile when it read as "behind" the wall plane. That 3-vertex normal is
     * unreliable for any twisted/rolled track structure: gating it off for
     * isFloorLike quads fixed one corkscrew instance (idx=8), gating it off for all
     * CONCAVE quads fixed a residual instance of the same tile, but a THIRD instance
     * on a different track (idx=24, not CONCAVE, also not isFloorLike by this test)
     * proved neither exemption was enough. Removed the suppression entirely instead
     * of adding a fourth exemption -- same reasoning as the CPU backface-cull
     * removal above (thin single-face quads render fine from both sides) -- unless
     * a real single-sided sign-wall is ever found to depend on the plain-color
     * fallback, which hasn't been confirmed to exist in this codebase. */

    if (slot) {
        int bankOwner = scene_gpu_texture_bank_sort_owner(slot, (int)texture);
        /* Wall surfaces use the pair texture (tile N + tile N+1 side by side).
         * Fall back to the single tile if no pair was created (last-column tile). */
        if (isWall && surfIdx >= 0 && surfIdx < slot->numTiles
                   && slot->pairTextures[surfIdx]) {
            gpuTex = slot->pairTextures[surfIdx];
            gpuTexSortKey = scene_gpu_texture_sort_key(SCENE_GPU_TEX_KEY_PAIR, bankOwner, surfIdx);
        } else {
            if (isWall && surfIdx >= 0 && surfIdx < slot->numTiles
                       && !slot->pairTextures[surfIdx]) {
                scene_gpu_debug_log_pair_miss(slot, surfaceFlags, surfIdx, verts);
            }
            if (surfIdx >= 0 && surfIdx < slot->numTiles) {
                gpuTex = slot->tileTextures[surfIdx];
                gpuTexSortKey = scene_gpu_texture_sort_key(SCENE_GPU_TEX_KEY_TILE, bankOwner, surfIdx);
            }
        }
    }

    if (!gpuTex) {
        if (surfaceFlags & SURFACE_FLAG_APPLY_TEXTURE) {
            /* We only reach here because the real atlas texture lookup above
             * failed (gpuTex is still NULL) -- this is NOT how SW normally
             * renders PARTIAL_TRANS+APPLY_TEXTURE surfaces (that's polyt() in
             * polytex.c, a real textured/colorkey-transparent render). This is
             * just a graceful degradation for the "texture not loaded" case:
             * fall through to the flat-color path below instead of skipping
             * the surface entirely, which is a reasonable approximation but
             * won't exactly match polyt()'s appearance. */
            if (surfaceFlags & SURFACE_FLAG_PARTIAL_TRANS) {
                /* fall through - use flat-color path below */
            } else {
                if (isBuilding || isSign) {
                    static bool s_bldSkipLogged = false;
                    if (!s_bldSkipLogged) {
                        s_bldSkipLogged = true;
                        SDL_Log("GPU SKIP building tex: sf=0x%X surfIdx=%d numTiles=%d slot=%s",
                                surfaceFlags, surfIdx,
                                slot ? slot->numTiles : -1,
                                slot ? "yes" : "no");
                    }
                }
                return;  /* textured surface but texture not loaded - skip */
            }
        }
        if (surfaceFlags & SURFACE_FLAG_TRANSPARENT) {
            /* NOT a car shadow -- real car shadows never reach this function
             * (they use carShadowDraws[]/carShadowPipeline, a separate mesh-
             * based system, or the legacy 2D screen-quad path via
             * game_render_quad_screen). A TRANSPARENT world quad with no
             * texture reaching here is drawtrk3.c/building.c track geometry
             * (glass walls, loop-section divider walls) that SW renders via
             * shadow_poly() (polyf.c) -- a per-pixel palette-darken remap of
             * whatever's already on screen, NOT a blend toward a fixed colour.
             * Approximate it with a multiply-blend pass. */
            int shadeLevel = surfIdx;
            if (shadeLevel < 0) shadeLevel = 0;
            if (shadeLevel >= SCENE_GPU_SHADE_LEVELS) shadeLevel = SCENE_GPU_SHADE_LEVELS - 1;
            gpuTex = r->shadeLevelTex[shadeLevel];
            gpuTexSortKey = scene_gpu_texture_sort_key(SCENE_GPU_TEX_KEY_SHADE, 0, shadeLevel);
            isTrackDarken = true;
            if (!gpuTex) return;
        } else {
            int colorIdx = surfaceFlags & SURFACE_MASK_TEXTURE_INDEX;
            gpuTex = get_flat_color_texture(r, colorIdx);
            gpuTexSortKey = scene_gpu_texture_sort_key(SCENE_GPU_TEX_KEY_FLAT, 0, colorIdx);
            if (!gpuTex) return;
        }
        isFlatColor = true;
    }

    /* Glass walls carry SURFACE_FLAG_TRANSPARENT; include them in the blend pass
     * so their alpha=0 (palette-index-0) pixels are correctly discarded.
     * Building/sign quads go through the building pipeline (opaque but with
     * LESS_OR_EQUAL depth compare + bias) so signs sitting on wall surfaces
     * aren't hidden by the wall's already-written depth value.
     * PARTIAL_TRANS polygons (e.g. looping ceiling) must NOT use sfBl: their
     * textures can be entirely palette-index-0 (solid dark colour), and sfBl
     * would discard every pixel → invisible. Route them through the building
     * pipeline (sfOp, no alpha discard, LESS_OR_EQUAL) so the colour renders. */
    bool isTree = (surfaceFlags & SURFACE_FLAG_GPU_IS_TREE) != 0
              && (options.subdivideType == SCENE_RENDER_SUBDIVIDE_TYPE_BUILDING
                  || options.subdivideType == SCENE_RENDER_SUBDIVIDE_TYPE_SIGN);
    SceneGPUDrawKind kind;
    if (isTree)
        kind = SCENE_GPU_DRAW_TREE;
    else if (isSign)
        kind = g_bSignsOnTop ? SCENE_GPU_DRAW_SIGN : SCENE_GPU_DRAW_BUILDING;
    else if (isBackTexSign)
        kind = SCENE_GPU_DRAW_SIGN_BK;
    else if (isTrackDarken)
        kind = SCENE_GPU_DRAW_TRACK_DARKEN;
    else if (surfaceFlags & SURFACE_FLAG_TRANSPARENT)
        kind = SCENE_GPU_DRAW_BLEND;
    else if ((surfaceFlags & SURFACE_FLAG_PARTIAL_TRANS) && (surfaceFlags & SURFACE_FLAG_FLIP_BACKFACE))
        kind = SCENE_GPU_DRAW_BF_BUILDING;
    else if (surfaceFlags & SURFACE_FLAG_PARTIAL_TRANS)
        kind = SCENE_GPU_DRAW_BUILDING;
    else if (surfaceFlags & SURFACE_FLAG_FLIP_BACKFACE)
        kind = SCENE_GPU_DRAW_BF_WALL;
    else if (surfaceFlags & SURFACE_FLAG_TEXTURE_PAIR)
        kind = SCENE_GPU_DRAW_WALL;
    else if (isBuilding)
        kind = SCENE_GPU_DRAW_BUILDING;
    else
        kind = SCENE_GPU_DRAW_OPAQUE;

    float cu[4], cv[4];
    bool splitAValid = true; /* triangulation diagonal, see compute_uv_pair_x */
    if (isTrackDarken && r->emulateSoftwareTrackDarkenBorder) {
        cu[0] = 0.0f; cv[0] = 0.0f;
        cu[1] = 1.0f; cv[1] = 0.0f;
        cu[2] = 1.0f; cv[2] = 1.0f;
        cu[3] = 0.0f; cv[3] = 1.0f;
    } else if (isFlatColor) {
        for (int k = 0; k < 4; k++) { cu[k] = 0.5f; cv[k] = 0.5f; }
    } else {
        int texSize = slot ? slot->tileSize : 32;

        /* UV range matching set_starts() values (Q16.16 corner coordinates).
         * Walls use a pair texture (2*tileSize wide), so the effective width is
         * 2*texSize and uMaxN stays near 1.  Non-walls use a single tile texture.
         * CLAMP_TO_EDGE sampler prevents anisotropic bleed at tile edges.
         * Formula: (effectiveSize - 0.0625) / effectiveSize */
        bool usePair = isWall && slot && slot->pairTextures[surfIdx];
        int  effectiveW = usePair ? 2 * texSize : texSize;
        float uMaxN  = ((float)effectiveW - 0.0625f) / (float)effectiveW;
        float vMaxN  = ((float)texSize - 0.0625f) / (float)texSize;

        bool flipH = (surfaceFlags & SURFACE_FLAG_FLIP_HORIZ) != 0;

        /* Dispatch to the per-case UV function -- see each compute_uv_* in
         * scene_render_gpu_uv.c for that case's own logic and comments. */
        if (usePair) {
            /* Both wall families use the same Standard winding: v0=TL, v1=TR, v2=BR, v3=BL.
             * The world-Z discriminant distinguishes them:
             *   Z-facing (Standard branch, layoutB=false): wall runs along world-X; all four
             *     vertices share the same Z → |v0.z-v3.z|=0, |v0.z-v1.z|=0 → 0<0 = false.
             *   X-facing (Layout B branch, layoutB=true): wall runs along world-Z; the left
             *     column {v0=TL,v3=BL} shares one Z and the right column {v1=TR,v2=BR} shares
             *     another → |v0.z-v3.z|=0, |v0.z-v1.z|>0 → 0<dz = true. */
            bool layoutB = fabsf(verts[0].z - verts[3].z) < fabsf(verts[0].z - verts[1].z);
            if (layoutB)
                splitAValid = compute_uv_pair_x(r, verts, surfaceFlags, texture, surfIdx,
                                   isBuilding, flipH, uMaxN, vMaxN, cu, cv, diag);
            else
                compute_uv_pair_z(r, verts, surfaceFlags, texture, surfIdx,
                                   isBuilding, flipH, uMaxN, vMaxN, cu, cv, diag);
        } else if (isCloud) {
            compute_uv_cloud(surfaceFlags, flipH, uMaxN, vMaxN, cu, cv);
        } else if (isBuilding) {
            compute_uv_building(verts, surfaceFlags, texture, surfIdx, flipH, uMaxN, vMaxN, cu, cv, diag);
        } else if (isSign) {
            compute_uv_sign(verts, surfaceFlags, texture, surfIdx, flipH, uMaxN, vMaxN, cu, cv, diag);
        } else if (isWall) {
            compute_uv_wall_fallback(verts, surfaceFlags, texture, surfIdx, flipH, uMaxN, vMaxN, cu, cv, diag);
        } else {
            compute_uv_gen(r, verts, surfaceFlags, texture, surfIdx, flipH, uMaxN, vMaxN, cu, cv, diag);
        }
    }

    scene_gpu_debug_quad(r, verts, surfaceFlags, surfIdx, slot, isFlatColor, isWall,
                         isCloud, isBuilding, isSign, diag);

    if (r->vertexCount + 6 > SCENE_GPU_MAX_VERTICES) {
        r->capacityDrops.worldQuadsVertexLimit++;
        return;
    }

    /* Near-plane fix (part 2 of 2): push each vertex forward along the camera
     * forward direction until fVz >= SCENE_GPU_NEAR.  Part 1 (backface check
     * above) stops near-camera quads from being incorrectly culled; this part
     * stops the GPU from hardware-clipping the surviving near-camera vertices.
     * The SW renderer does fWorldZ = max(fWorldZ, NEAR) per vertex, keeping
     * camera-space X and Y unchanged - pushing along the camera forward axis
     * in world space is mathematically identical.  Only applied when fVz > 0
     * to avoid pushing behind-camera geometry (which the GPU discards safely). */
    float fwd_x = r->proj.view[0][2];   /* vk3 - camera forward in world X */
    float fwd_y = r->proj.view[1][2];   /* vk6 - camera forward in world Y */
    float fwd_z = r->proj.view[2][2];   /* vk9 - camera forward in world Z */
    float cx = r->camera.viewX, cy = r->camera.viewY, cz = r->camera.viewZ;
    float px[4], py[4], pz[4];
    for (int k = 0; k < 4; k++) {
        px[k] = verts[k].x; py[k] = verts[k].y; pz[k] = verts[k].z;
        float fVz = fwd_x*(px[k]-cx) + fwd_y*(py[k]-cy) + fwd_z*(pz[k]-cz);
        if (fVz > 0.0f && fVz < SCENE_GPU_NEAR) {
            float delta = SCENE_GPU_NEAR - fVz;
            px[k] += delta * fwd_x;
            py[k] += delta * fwd_y;
            pz[k] += delta * fwd_z;
        }
    }

    int base = r->vertexCount;
    static const int orderA[6] = {0,1,2, 0,2,3};
    static const int orderB[6] = {1,2,3, 1,3,0};
    /* Diagonal decision from compute_uv_pair_x (its floor-like CONCAVE block);
     * splitAValid stays true for every other quad, so this only changes the
     * triangles of floor-like CONCAVE pair quads. */
    const int *order = splitAValid ? orderA : orderB;
    for (int i = 0; i < 6; i++) {
        int k = order[i];
        r->vertices[base+i] = (SceneGPUVertex){
            px[k], py[k], pz[k],
            cu[k], cv[k]
        };
    }

    /* No per-quad MVP here: world-space quads use view+projection only (no
     * per-object model matrix, vertices are already absolute world-space),
     * which is identical for every quad in one view/frame -- it's pushed
     * once per view instead (see scene_render_gpu_end_frame/
     * scene_render_gpu_flush_secondary_view). This used to rebuild the full
     * matrix and memcmp it against the last draw command on every single
     * quad; both were redundant CPU work at typical (let alone unlimited)
     * draw distances. */
    SceneGPUDrawCmd *last = r->drawCmdCount > 0 ? &r->drawCmds[r->drawCmdCount-1] : NULL;
    bool batch = last && last->texture == gpuTex && last->kind == kind
              && last->forceNearest == isCloud;
    if (batch) {
        last->vertexCount += 6;
    } else {
        SceneGPUDrawCmd *cmd = &r->drawCmds[r->drawCmdCount++];
        *cmd = (SceneGPUDrawCmd){
            .texture        = gpuTex,
            .textureSortKey = gpuTexSortKey,
            .vertexStart    = base,
            .vertexCount    = 6,
            .kind           = kind,
            .forceNearest   = isCloud,
        };
    }
    r->vertexCount += 6;
}
