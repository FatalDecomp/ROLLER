/* UV rules of the GPU scene renderer: one function per UV case of a world
 * quad (PAIR-X, PAIR-Z, cloud, building, sign, wall fallback, general). Each
 * fills cu[4]/cv[4] from its arguments; PAIR-X and PAIR-Z also read the
 * camera and view matrix in r, and PAIR-Z the global backwards. UV
 * diagnostics go only into the optional SceneGPUUVDiag (NULL when no surface
 * pick is pending). scene_render_gpu_quad_world_legacy picks the case and
 * calls them. */

#include "scene_render_gpu_internal.h"
#include <math.h>
#include <stdbool.h>

extern int backwards;          /* drawtrk3.c: -1 = camera looks backward along track */

/* --------------------------------------------------------------------------
 * Per-case UV computation, one function per branch of
 * scene_render_gpu_quad_world_legacy's UV dispatch. Each function is a
 * verbatim move of that branch's original code -- same statements, same
 * order, no logic changes -- extracted purely for readability. See that
 * function's dispatcher for which case calls which.
 * -------------------------------------------------------------------------- */

/* Returns true when the quad is drawn as triangles (0,1,2) and (0,2,3), false
 * for (1,2,3) and (1,3,0). Only a floor-like CONCAVE quad can return false
 * (see the diagonal test below). */
bool compute_uv_pair_x(SceneRendererGPU *r, const SceneRenderVertex verts[4],
                               int surfaceFlags, SceneTextureHandle texture, int surfIdx,
                               bool isBuilding, bool flipH, float uMaxN, float vMaxN,
                               float cu[4], float cv[4], SceneGPUUVDiag *diag)
{
    bool splitAValid = true;
    /* Both wall families use the same Standard winding: v0=TL, v1=TR, v2=BR, v3=BL.
     * The world-Z discriminant distinguishes them:
     *   Z-facing (Standard branch, layoutB=false): wall runs along world-X; all four
     *     vertices share the same Z → |v0.z-v3.z|=0, |v0.z-v1.z|=0 → 0<0 = false.
     *   X-facing (Layout B branch, layoutB=true): wall runs along world-Z; the left
     *     column {v0=TL,v3=BL} shares one Z and the right column {v1=TR,v2=BR} shares
     *     another → |v0.z-v3.z|=0, |v0.z-v1.z|>0 → 0<dz = true. */
    const float (*M)[3] = r->proj.view;
    float vX[4], vY[4], vZ[4];
    for (int vi = 0; vi < 4; vi++) {
        float ddx = verts[vi].x - r->camera.viewX;
        float ddy = verts[vi].y - r->camera.viewY;
        float ddz = verts[vi].z - r->camera.viewZ;
        vX[vi] = ddx*M[0][0] + ddy*M[1][0] + ddz*M[2][0];
        vY[vi] = ddx*M[0][1] + ddy*M[1][1] + ddz*M[2][1];
        vZ[vi] = ddx*M[0][2] + ddy*M[1][2] + ddz*M[2][2];
    }
    float sX[4], sY[4];
    for (int vi = 0; vi < 4; vi++) {
        float iz = fabsf(vZ[vi]) > 1e-6f ? 1.0f / vZ[vi] : 1.0f;
        sX[vi] = vX[vi] * iz;
        sY[vi] = vY[vi] * iz;
    }

    bool effectiveFlipH = flipH;
    bool flipV = !isBuilding && (surfaceFlags & SURFACE_FLAG_FLIP_VERT) != 0;

    /* X-facing wall: {v0=TL,v3=BL}=left col, {v1=TR,v2=BR}=right col (co-Z per column).
     *                {v0=TL,v1=TR}=top row, {v2=BR,v3=BL}=bottom row.
     * U (assigned per column) runs horizontally; V (assigned per row) runs vertically.
     * col01Left compares (sX[TL]+sX[TR]) vs (sX[BR]+sX[BL]); since TL/BL and TR/BR
     * share screen-X on X-facing walls, this sum is always equal → col01Left=false, so
     * without correction V defaults to vMaxN at the top row (upside-down).
     * FLIP_HORIZ fixes both: U controls which tile (n vs n+1) lands on the left column,
     * and the V swap puts V=0 at the top row. FLIP_VERT adds an extra V inversion.
     * Two-sided sign walls (FLIP_BACKFACE) come in pairs: one FV and one non-FV surface.
     * Sign content is at GPU V=0 (top of tile).  The formula gives top=0 when
     * effectiveFlipV=true.  FV BF already gives top=0 (flipV=true → effectiveFlipV=true).
     * Non-FV BF however gives top=vMaxN (gray) because flipV=false → effectiveFlipV=false.
     * Both surfaces are depth-sorted; from the backward direction the non-FV surface is
     * drawn last, overwriting the FV sign pixels with gray.
     * effectiveFlipV forces V-flip for non-CONCAVE BF pair surfaces (sign walls) so
     * sign content is sampled from both sides.  Ceiling lights (CONCAVE|BF, e.g.
     * t:118/120/124) must NOT get the BF override - they use flipV alone. */
    bool effectiveFlipV = flipV || ((surfaceFlags & SURFACE_FLAG_FLIP_BACKFACE) != 0
                                   && (surfaceFlags & SURFACE_FLAG_CONCAVE) == 0);
    bool col01Left = (sX[0]+sX[1]) < (sX[2]+sX[3]);
    /* For non-FLIP_BACKFACE quads, U used to be 100% static (effectiveFlipH alone).
     * A screen-space signed-area/winding test (mirroring polyt()'s own winding calc)
     * fixed one reported case driving forward but was fragile turning around -- the
     * same quad's computed area collapsed to ~0 instead of flipping sign, meaning the
     * test carries no reliable signal from that angle. Same camera-orientation
     * fragility class as everywhere else in this file; fixed the same way -- compare
     * pure world-space coordinates between the two vertex columns ({v0,v3} vs
     * {v1,v2}) instead, with no camera involvement at all, matching the principle
     * behind pair03Left ("the camera can look from either end of the polygon... the
     * world tile assignment must remain stable").
     *
     * Gated to non-FLIP_BACKFACE (keeps this scoped away from the BF sign-wall logic),
     * isFloorLike (some twisted/rotated CONCAVE quads have a face normal that reads
     * "floor-like" (nrmZ-dominant) despite looking like a wall), AND CONCAVE (see the
     * gate comment right below for why plain non-CONCAVE floor quads, e.g. roads,
     * must NOT go through this at all). Quads failing any of the three keep the
     * original static effectiveFlipH-only U assignment. */
    float uex1x = verts[1].x-verts[0].x, uex1y = verts[1].y-verts[0].y, uex1z = verts[1].z-verts[0].z;
    float uex2x = verts[3].x-verts[0].x, uex2y = verts[3].y-verts[0].y, uex2z = verts[3].z-verts[0].z;
    float unrmX = uex1y*uex2z - uex1z*uex2y;
    float unrmY = uex1z*uex2x - uex1x*uex2z;
    float unrmZ = uex1x*uex2y - uex1y*uex2x;
    bool uIsFloorLike = fabsf(unrmZ) > sqrtf(unrmX*unrmX + unrmY*unrmY);
    bool uWindingFlip = false;
    float uWindingArea = 0.0f;
    if (uIsFloorLike && (surfaceFlags & SURFACE_FLAG_FLIP_BACKFACE) == 0
                     && (surfaceFlags & SURFACE_FLAG_CONCAVE) != 0) {
        /* This dynamic U test only matters for CONCAVE quads (e.g. arrow-sign
         * panels), which can be authored with either winding direction, so a
         * fixed effectiveFlipH-only assignment isn't reliable for them.
         * Plain (non-CONCAVE) floor-like quads, like ordinary road surfaces,
         * are always authored with consistent winding, so effectiveFlipH
         * alone is already correct for them -- running this test on them too
         * would "fix" quads that weren't broken, flipping some of them the
         * wrong way depending on which way the track curves at that point. */
        uWindingArea = (verts[0].x + verts[3].x) - (verts[1].x + verts[2].x);
        if (uWindingArea < 0.0f) uWindingFlip = true;
    }
    if (diag) {
        diag->uWindingArea = uWindingArea;
        diag->uWindingFlip = uWindingFlip;
    }
    float uT = (effectiveFlipH != uWindingFlip) ? 0.0f  : uMaxN;
    float uB = (effectiveFlipH != uWindingFlip) ? uMaxN : 0.0f;
    cu[0] = uT; cu[3] = uT;
    cu[1] = uB; cu[2] = uB;
    if ((surfaceFlags & SURFACE_FLAG_CONCAVE) != 0 || uIsFloorLike) {
        /* col01Left is unstable for horizontal surfaces - bypass it like
         * Z-face bypasses row01Bot. The instability is about being floor-like
         * (near-horizontal) -- for those quads, small camera-angle changes can
         * flip which screen-X pair looks "left" without the quad's actual
         * top/bottom having changed at all, so col01Left can't be trusted
         * regardless of whether the quad happens to also be CONCAVE. Any
         * near-horizontal quad instead gets the stable fixed-index+flipV
         * assignment. flipH only affects U (startsx) in SW, never startsy. */
        if ((surfaceFlags & SURFACE_FLAG_CONCAVE) != 0) {
            /* Vertex winding (vnrmY sign) genuinely differs between two physical
             * placements of the same tile (idx=8), but swapping vL/vR based on its sign
             * was tried and did NOT fix a confirmed-wrong instance -- the winding
             * difference is real but not the cause of that bug (a separate
             * texture-selection issue, since fixed -- see wallFrontFacing in the main
             * function). Kept as a diagnostic only. */
            if (diag) {
                float vex1x = verts[1].x-verts[0].x, vex1z = verts[1].z-verts[0].z;
                float vex2x = verts[3].x-verts[0].x, vex2z = verts[3].z-verts[0].z;
                float vnrmY = vex1z*vex2x - vex1x*vex2z;
                diag->vSwap = false;
                diag->vNrmY = vnrmY;
            }
        }

        /* V assigned by fixed vertex index (v0,v1=top; v2,v3=bottom) with
         * flipV as the only swap, matching SW's startsy[] default -- this is
         * SW's real, unconditional convention (set_starts() is a pure
         * fixed-index assignment, never adapted to world geometry or camera
         * position), so this is correct by SW-parity regardless of the
         * quad's actual world-space shape or which side the camera is on.
         *
         * A "nearer edge wins" camera-relative test (the kind compute_uv_pair_z
         * uses for its FLIP_BACKFACE branch) would be wrong here: these quads
         * don't have two coincident FV/non-FV surfaces offset by wall
         * thickness, so there's no "nearer edge" that maps to a stable
         * top/bottom the way it does there -- it would just make the V
         * assignment depend on camera position instead of the fixed,
         * position-independent convention SW actually uses. If a specific
         * tile still looks flipped despite this, check whether the raw atlas
         * tile itself is authored flipped before changing this formula --
         * that's a texture-content problem, not something a UV formula can
         * fix. */
        float vL = flipV ? vMaxN : 0.0f;
        float vR = flipV ? 0.0f  : vMaxN;
        cv[0] = vL; cv[1] = vL;
        cv[2] = vR; cv[3] = vR;

        /* A twisted CONCAVE quad's 4 vertices aren't guaranteed coplanar, so
         * whichever diagonal (0-2 or 1-3) splits it into triangles can matter:
         * the wrong diagonal can produce a self-intersecting "bowtie" split
         * for some camera angles even though the world vertices themselves
         * haven't moved. This picks whichever diagonal gives two triangles
         * with matching signed-area sign, i.e. a simple non-self-intersecting
         * split -- the standard convex-quad-diagonal test. This only changes
         * which triangles get formed, never UV values; it's deliberately not
         * a full port of SW's twpolym (which also re-derives UVs per
         * triangle) since that would duplicate and risk destabilizing the
         * UV logic above. Scoped to actual CONCAVE quads only (not just
         * uIsFloorLike) -- genuinely convex quads (plain roads) don't have a
         * twisted-triangulation problem to begin with; either diagonal tiles
         * them correctly. */
        if ((surfaceFlags & SURFACE_FLAG_CONCAVE) != 0 && uIsFloorLike) {
            const float (*SM)[3] = r->proj.view;
            float sgsx[4], sgsy[4];
            for (int vi = 0; vi < 4; vi++) {
                float ddx = verts[vi].x - r->camera.viewX;
                float ddy = verts[vi].y - r->camera.viewY;
                float ddz = verts[vi].z - r->camera.viewZ;
                float vvx = ddx*SM[0][0] + ddy*SM[1][0] + ddz*SM[2][0];
                float vvy = ddx*SM[0][1] + ddy*SM[1][1] + ddz*SM[2][1];
                float vvz = ddx*SM[0][2] + ddy*SM[1][2] + ddz*SM[2][2];
                float vvzc = (vvz < 80.0f) ? 80.0f : vvz;
                sgsx[vi] = vvx / vvzc;
                sgsy[vi] = -(vvy / vvzc);
            }
            #define GPU_CROSS2(ax,ay,bx,by,cx2,cy2) (((bx)-(ax))*((cy2)-(ay)) - ((by)-(ay))*((cx2)-(ax)))
            float sArea012 = GPU_CROSS2(sgsx[0],sgsy[0], sgsx[1],sgsy[1], sgsx[2],sgsy[2]);
            float sArea023 = GPU_CROSS2(sgsx[0],sgsy[0], sgsx[2],sgsy[2], sgsx[3],sgsy[3]);
            #undef GPU_CROSS2
            splitAValid = (sArea012 >= 0.0f) == (sArea023 >= 0.0f);
            if (diag) {
                diag->splitAValid  = splitAValid;
                diag->splitArea012 = sArea012;
                diag->splitArea023 = sArea023;
            }
        }
    } else {
        float vL = (col01Left != effectiveFlipV) ? 0.0f  : vMaxN;
        float vR = (col01Left != effectiveFlipV) ? vMaxN : 0.0f;
        if (flipH) { float tmp = vL; vL = vR; vR = tmp; }
        cv[0] = vL; cv[1] = vL;
        cv[2] = vR; cv[3] = vR;
    }
    if (diag) {
        diag->cv1 = cv[1];
        diag->cv3 = cv[3];
    }
    scene_gpu_debug_surface_uv_log(diag, "PAIR-X", texture, surfIdx, surfaceFlags,
                   flipV, effectiveFlipV, effectiveFlipH,
                   col01Left, false,
                   cu[0], cv[0], cv[2], 0.0f,
                         verts[0].x, verts[0].y, verts[0].z,
                         verts[2].x, verts[2].y, verts[2].z,
                         sY[0], sY[1], sY[2], sY[3]);
    return splitAValid;
}

void compute_uv_pair_z(SceneRendererGPU *r, const SceneRenderVertex verts[4],
                               int surfaceFlags, SceneTextureHandle texture, int surfIdx,
                               bool isBuilding, bool flipH, float uMaxN, float vMaxN,
                               float cu[4], float cv[4], SceneGPUUVDiag *diag)
{
    const float (*M)[3] = r->proj.view;
    float vX[4], vY[4], vZ[4];
    for (int vi = 0; vi < 4; vi++) {
        float ddx = verts[vi].x - r->camera.viewX;
        float ddy = verts[vi].y - r->camera.viewY;
        float ddz = verts[vi].z - r->camera.viewZ;
        vX[vi] = ddx*M[0][0] + ddy*M[1][0] + ddz*M[2][0];
        vY[vi] = ddx*M[0][1] + ddy*M[1][1] + ddz*M[2][1];
        vZ[vi] = ddx*M[0][2] + ddy*M[1][2] + ddz*M[2][2];
    }
    /* Only sY is needed here (for the log call below); sX is unused in this branch. */
    float sY[4];
    for (int vi = 0; vi < 4; vi++) {
        float iz = fabsf(vZ[vi]) > 1e-6f ? 1.0f / vZ[vi] : 1.0f;
        sY[vi] = vY[vi] * iz;
    }

    bool effectiveFlipH = flipH;
    bool flipV = !isBuilding && (surfaceFlags & SURFACE_FLAG_FLIP_VERT) != 0;

    /* Z-facing wall: {v0=TL,v3=BL}=left col, {v1=TR,v2=BR}=right col.
     * pair03Left determines which world-space column is the "left" tile (N).
     * Must use world-space X, not screen-space sX: for BF surfaces (e.g. ceiling),
     * the camera can look from either end of the polygon, flipping sX left/right
     * while the world tile assignment must remain stable.  SW assigns startsx[] in
     * world space; this mirrors that.  U runs horizontally, V runs vertically.
     * FLIP_HORIZ swaps U, FLIP_VERT inverts V.
     * Sign content sits at V=vMaxN (bottom of pair tile).
     * FLIP_BACKFACE pair walls come in FV+non-FV pairs; both must give top=vMaxN
     * so the sign is visible regardless of which surface wins the depth sort.
     * effectiveFlipV forces V-flip for non-CONCAVE BF pair surfaces (sign walls) so
     * sign content is sampled from both sides.  Ceiling lights (CONCAVE|BF, e.g.
     * t:118/120/124) must NOT get the BF override - they use flipV alone. */
    bool effectiveFlipV = flipV || ((surfaceFlags & SURFACE_FLAG_FLIP_BACKFACE) != 0
                                   && (surfaceFlags & SURFACE_FLAG_CONCAVE) == 0);
    bool pair03Left = (verts[0].x + verts[3].x) < (verts[1].x + verts[2].x);
    /* Diagnostic only (not yet used to change behavior): same face-normal
     * floor/wall classification already proven in GEN-BFHF (isFloorLike), to check
     * whether idx=14's row01IsBottom failures correlate with geometrically flat
     * (floor/ceiling-like) instances of this tile rather than true sloped walls. */
    if (diag) {
        float dex1x = verts[1].x - verts[0].x, dex1y = verts[1].y - verts[0].y, dex1z = verts[1].z - verts[0].z;
        float dex2x = verts[3].x - verts[0].x, dex2y = verts[3].y - verts[0].y, dex2z = verts[3].z - verts[0].z;
        float dnrmX = dex1y*dex2z - dex1z*dex2y;
        float dnrmY = dex1z*dex2x - dex1x*dex2z;
        float dnrmZ = dex1x*dex2y - dex1y*dex2x;
        diag->isFloorLike = fabsf(dnrmZ) > sqrtf(dnrmX*dnrmX + dnrmY*dnrmY);
    }
    /* Diagnostic only (not yet used to change behavior): candidate world-space,
     * camera-orientation-invariant replacement for row01IsBottom/spansCameraCenter.
     * adjSY (below) is built from vY/vZ, i.e. the camera's CURRENT basis -- it rotates
     * with yaw/pitch, which is exactly why idx=14 flips from pure camera rotation with
     * no position change. World Z is a fixed axis regardless of camera orientation, so
     * wzRowBot should stay stable under rotation where row01IsBottom does not. Logged
     * alongside row01Bot to compare across every already-confirmed-working pair surface
     * before considering a switch. */
    if (diag) {
        float rowZ01 = (verts[0].z + verts[1].z) * 0.5f;
        float rowZ23 = (verts[2].z + verts[3].z) * 0.5f;
        diag->wzRowBot = rowZ01 < rowZ23;
        bool camBelow01 = (r->camera.viewZ - rowZ01) < 0.0f;
        bool camBelow23 = (r->camera.viewZ - rowZ23) < 0.0f;
        diag->wzSpans = camBelow01 != camBelow23;
    }
    /* Clamp vZ to a minimum of 80 before the perspective divide here
     * (mirrors GEN-BFHF and SW's fProjectedZ clamp) -- the plain sX/sY
     * computed earlier only guards exact division-by-zero, so as a
     * vertex's vZ approaches a small value, gsx/gsy (and s_bcross's
     * sign) blow up and flip with no genuine backface change happening. */
    float s_bcross = 0.0f;
    if ((surfaceFlags & SURFACE_FLAG_FLIP_BACKFACE) != 0) {
        float gsx[4], gsy[4];
        for (int vi = 0; vi < 4; vi++) {
            float vZc = (vZ[vi] < 80.0f) ? 80.0f : vZ[vi];
            float giz = 1.0f / vZc;
            gsx[vi] = vX[vi] * giz;
            gsy[vi] = vY[vi] * giz;
        }
        s_bcross = (gsx[1]-gsx[0])*(gsy[3]-gsy[0])
                 - (gsy[1]-gsy[0])*(gsx[3]-gsx[0]);
    }
    /* SW set_starts(1): startsx[0]=startsx[3]=max, startsx[1]=startsx[2]=0.
     * polyt assigns U=max to the v0/v3 edge and U=0 to the v1/v2 edge
     * regardless of which world-side they're on; screen-space tile placement
     * then follows from polyt's winding-adaptive edge traversal.
     * pair03Left is used only by the BF screen-check above, not for U. */
    float u03 = uMaxN;
    float u12 = 0.0f;
    /* Real per-frame backface state (mirrors SW's POLYTEX cross-product
     * test and this file's own GEN-BFHF branch): start from the static
     * FLIP_HORIZ flip, then toggle it once if the polygon is currently
     * back-facing on screen. This replaces two earlier, flag-only
     * approximations (a plain FLIP_HORIZ swap, and an unconditional
     * "always swap for FLIP_BACKFACE" constant) that each worked for some
     * FLIP_BACKFACE surfaces and broke others (idx=180 needed the swap,
     * idx=158's exit wall did not), because neither was actually checking
     * the surface's real orientation -- only its flags. */
    bool bfBack = (s_bcross < 0.0f);
    if (effectiveFlipH != bfBack) {
        float tmp = u03; u03 = u12; u12 = tmp;
    }
    cu[0] = u03; cu[1] = u12; cu[2] = u12; cu[3] = u03;
    /* Screen-projected Y per vertex, used below for spansCameraCenter (both surface
     * types) and as the row01IsBottom formula itself for non-FLIP_BACKFACE pair
     * walls. Guard with vZ: when NEXT section (v0,v1) is behind the camera (vZ<0) in
     * reverse drive, sY = vY/vZ flips sign (floor verts below camera go positive).
     * Snapping behind-camera sY to -1e9 keeps spansCameraCenter consistent with the
     * forward-drive assignment. Recompute (not reuse sY[]) with the same 80-unit
     * near-camera clamp used for s_bcross's gsx/gsy above: sY[] only guards exact
     * division-by-zero (1e-6), so for a long wall segment with one vertex close to
     * the camera, vY/vZ still blows up and can flip sign well before vZ reaches
     * zero. */
    float adjSY[4];
    for (int vi = 0; vi < 4; vi++) {
        if (vZ[vi] <= 0.0f) { adjSY[vi] = -1e9f; continue; }
        float vZc = (vZ[vi] < 80.0f) ? 80.0f : vZ[vi];
        adjSY[vi] = vY[vi] / vZc;
    }
    /* row01IsBottom needs two different formulas depending on surface type:
     *
     * FLIP_BACKFACE pair walls (idx=14, tunnel lights, idx=180, idx=158): v0v1/v2v3
     * are a coincident FV/non-FV pair offset only by the wall's thickness, not a
     * true top/bottom pair -- both must give top=vMaxN so sign content stays visible
     * regardless of which surface wins the depth sort. The deciding question is
     * which edge faces the camera, i.e. which is nearer -- squared world-space
     * distance from camera to each edge's midpoint. The sign and the `backwards`
     * flip below were both fit to live test data, not derived analytically.
     *
     * Plain TEXTURE_PAIR walls without FLIP_BACKFACE (e.g. background buildings,
     * idx=96/72) only reach row-detection via spansCameraCenter, and ARE a genuine
     * top/bottom pair -- "nearer to camera" has no meaningful connection to world
     * top/bottom there (it just means "nearer to ground"), so these keep the
     * original screen-space `adjSY` formula. The `backwards` flip applied to it,
     * however, was itself the bug: every reverse-direction sample had
     * adjSum01>0/adjSum23<0 (the raw, unflipped test already gives the correct
     * answer), with `backwards=-1` forcing a flip to the wrong value -- i.e. this
     * flip was never a valid direction correction for this branch, it was copied
     * over from the FLIP_BACKFACE case without independent verification. Dropping it
     * (below) is correct in both directions. A pure world-Z comparison (no
     * `backwards` correction) was tried first and falsified -- kept the raw `adjSY`
     * formula instead, just without the flip. */
    float mx01 = (verts[0].x + verts[1].x) * 0.5f;
    float my01 = (verts[0].y + verts[1].y) * 0.5f;
    float mz01 = (verts[0].z + verts[1].z) * 0.5f;
    float mx23 = (verts[2].x + verts[3].x) * 0.5f;
    float my23 = (verts[2].y + verts[3].y) * 0.5f;
    float mz23 = (verts[2].z + verts[3].z) * 0.5f;
    float dx01 = r->camera.viewX - mx01, dy01 = r->camera.viewY - my01, dz01 = r->camera.viewZ - mz01;
    float dx23 = r->camera.viewX - mx23, dy23 = r->camera.viewY - my23, dz23 = r->camera.viewZ - mz23;
    float d01sq = dx01*dx01 + dy01*dy01 + dz01*dz01;
    float d23sq = dx23*dx23 + dy23*dy23 + dz23*dz23;
    bool row01IsBottom;
    if ((surfaceFlags & SURFACE_FLAG_FLIP_BACKFACE) != 0) {
        row01IsBottom = (d01sq > d23sq);
        if (backwards != 0) row01IsBottom = !row01IsBottom;
    } else {
        /* No `backwards` flip here -- see comment above. */
        row01IsBottom = (adjSY[0]+adjSY[1]) < (adjSY[2]+adjSY[3]);
    }
    if (diag) {
        diag->backwardsVal = backwards;
        diag->adjSum01 = adjSY[0]+adjSY[1];
        diag->adjSum23 = adjSY[2]+adjSY[3];
        diag->camX = r->camera.viewX;
        diag->camY = r->camera.viewY;
        diag->camZ = r->camera.viewZ;
    }
    /* Use row01IsBottom when BF non-CONCAVE (effectiveFlipV): the BF vertex
     * swap changes which screen-row v0 occupies without changing SW's startsy[0],
     * so screen-row detection is required to keep sign content visible.
     * Also use it when the camera lies between the two vertex rows (sum01 and
     * sum23 have opposite signs): at those extreme perspective angles the fixed
     * SW vertex-index assignment maps the wrong tile region to the visible area.
     * For all other efV=0 cases (small sY spread, same-sign rows), SW's fixed
     * vertex-index assignment is correct and row01IsBottom is spurious. */
    bool spansCameraCenter = ((adjSY[0]+adjSY[1]) < 0.0f) != ((adjSY[2]+adjSY[3]) < 0.0f);
    bool useRowDetect = (effectiveFlipV || spansCameraCenter)
                        && !flipV
                        && (surfaceFlags & SURFACE_FLAG_CONCAVE) == 0;
    if (diag) {
        diag->useRowDetect = useRowDetect;
        diag->spansCC = spansCameraCenter;
    }
    for (int k = 0; k < 4; k++) {
        bool isBottom = useRowDetect
                            ? (row01IsBottom ? (k==0||k==1) : (k==2||k==3))
                            : (k==2||k==3);
        cv[k] = (isBottom != effectiveFlipV) ? vMaxN : 0.0f;
    }
    if (diag) {
        diag->cv1 = cv[1];
        diag->cv3 = cv[3];
    }
    scene_gpu_debug_surface_uv_log(diag, "PAIR-Z", texture, surfIdx, surfaceFlags,
                   flipV, effectiveFlipV, effectiveFlipH,
                   pair03Left, row01IsBottom,
                   cu[0], cv[0], cv[2], s_bcross,
                         verts[0].x, verts[0].y, verts[0].z,
                         verts[2].x, verts[2].y, verts[2].z,
                         sY[0], sY[1], sY[2], sY[3]);
}

void compute_uv_cloud(int surfaceFlags, bool flipH, float uMaxN, float vMaxN,
                              float cu[4], float cv[4])
{
    /* Cloud quads: fixed vertex-index UV matching SW's set_starts(0):
     *   v0,v3 → U=uMaxN; v1,v2 → U=0   (swapped if flipH)
     *   v0,v1 → V per flipV; v2,v3 → complement
     * The earlier screen-space pair03IsLeft U detection caused an abrupt
     * H-mirror at ~90°/270° camera roll: as the quad rolled, the pair sum
     * threshold crossed and cu flipped (uMax,0,0,uMax)↔(0,uMax,uMax,0).
     * SW (set_starts) never adapts UV to camera roll - it is always fixed
     * by vertex index - so this detection was wrong. */
    bool flipV = (surfaceFlags & SURFACE_FLAG_FLIP_VERT) != 0;
    cu[0] = flipH ? 0.0f : uMaxN;
    cu[1] = flipH ? uMaxN : 0.0f;
    cu[2] = flipH ? uMaxN : 0.0f;
    cu[3] = flipH ? 0.0f : uMaxN;
    for (int k = 0; k < 4; k++) {
        bool isBottom = (k == 2 || k == 3);
        cv[k] = (isBottom != flipV) ? vMaxN : 0.0f;
    }
}

void compute_uv_building(const SceneRenderVertex verts[4], int surfaceFlags,
                                 SceneTextureHandle texture, int surfIdx,
                                 bool flipH, float uMaxN, float vMaxN,
                                 float cu[4], float cv[4], SceneGPUUVDiag *diag)
{
    /* Buildings (SURFACE_FLAG_BUILDING / SUBDIVIDE_TYPE_BUILDING):
     * atlas tiles are stored right-way-up; FLIP_VERT must not be applied
     * even when set - it would invert V and flip the texture. */
    for (int k = 0; k < 4; k++) {
        int sk = k;
        if (flipH) { static const int hm[4] = {1,0,3,2}; sk = hm[sk]; }
        cu[k] = (sk == 0 || sk == 3) ? uMaxN : 0.0f;
        bool isBottom = (k == 2 || k == 3);
        cv[k] = isBottom ? vMaxN : 0.0f;
    }
    scene_gpu_debug_surface_uv_log(diag, "BLDG", texture, surfIdx, surfaceFlags,
                   false, false, flipH, false, false,
                   cu[0], cv[0], cv[2], 0.0f,
                   verts[0].x, verts[0].y, verts[0].z,
                   verts[2].x, verts[2].y, verts[2].z,
                   0.0f, 0.0f, 0.0f, 0.0f);
}

void compute_uv_sign(const SceneRenderVertex verts[4], int surfaceFlags,
                             SceneTextureHandle texture, int surfIdx,
                             bool flipH, float uMaxN, float vMaxN,
                             float cu[4], float cv[4], SceneGPUUVDiag *diag)
{
    /* Roadside signs / adverts (SUBDIVIDE_TYPE_SIGN = 667):
     * same winding convention as general track surfaces; honour FLIP_VERT. */
    bool flipV = (surfaceFlags & SURFACE_FLAG_FLIP_VERT) != 0;
    for (int k = 0; k < 4; k++) {
        int sk = k;
        if (flipH) { static const int hm[4] = {1,0,3,2}; sk = hm[sk]; }
        cu[k] = (sk == 0 || sk == 3) ? uMaxN : 0.0f;
        bool isBottom = (k == 2 || k == 3);
        cv[k] = (isBottom != flipV) ? vMaxN : 0.0f;
    }
    scene_gpu_debug_surface_uv_log(diag, "SIGN", texture, surfIdx, surfaceFlags,
                   flipV, flipV, flipH, false, false,
                   cu[0], cv[0], cv[2], 0.0f,
                   verts[0].x, verts[0].y, verts[0].z,
                   verts[2].x, verts[2].y, verts[2].z,
                   0.0f, 0.0f, 0.0f, 0.0f);
}

void compute_uv_wall_fallback(const SceneRenderVertex verts[4], int surfaceFlags,
                                      SceneTextureHandle texture, int surfIdx,
                                      bool flipH, float uMaxN, float vMaxN,
                                      float cu[4], float cv[4], SceneGPUUVDiag *diag)
{
    /* Non-pair walls: isWall=true but usePair=false (pair texture not
     * loaded for this tile index).  Single-tile fallback; honour FLIP_VERT. */
    bool flipV = (surfaceFlags & SURFACE_FLAG_FLIP_VERT) != 0;
    for (int k = 0; k < 4; k++) {
        int sk = k;
        if (flipH) { static const int hm[4] = {1,0,3,2}; sk = hm[sk]; }
        cu[k] = (sk == 0 || sk == 3) ? uMaxN : 0.0f;
        bool isBottom = (k == 2 || k == 3);
        cv[k] = (isBottom != flipV) ? vMaxN : 0.0f;
    }
    scene_gpu_debug_surface_uv_log(diag, "WALL", texture, surfIdx, surfaceFlags,
                   flipV, flipV, flipH, false, false,
                   cu[0], cv[0], cv[2], 0.0f,
                   verts[0].x, verts[0].y, verts[0].z,
                   verts[2].x, verts[2].y, verts[2].z,
                   0.0f, 0.0f, 0.0f, 0.0f);
}

void compute_uv_gen(SceneRendererGPU *r, const SceneRenderVertex verts[4],
                           int surfaceFlags, SceneTextureHandle texture, int surfIdx,
                           bool flipH, float uMaxN, float vMaxN,
                           float cu[4], float cv[4], SceneGPUUVDiag *diag)
{
    /* General track surfaces: road, ground, mountain sides, concrete
     * barrier walls (non-pair, non-TEXTURE_PAIR), fences, and everything
     * else.  FLIP_VERT honoured for V.
     *
     * For FLIP_BACKFACE (BF) gen surfaces: SW polytex assigns U based on
     * sorted screen-X of the vertices, so the texture direction is the same
     * regardless of which face the camera sees.  GPU's fixed vertex-index
     * UV causes h-flip when camera is on the back side of FH surfaces.
     * See FH+BF subcase below for the fix. */
    bool flipV = (surfaceFlags & SURFACE_FLAG_FLIP_VERT) != 0;
    float bfCross = 0.0f;
    if ((surfaceFlags & SURFACE_FLAG_FLIP_BACKFACE) && flipH) {
        /* FH+BF gen surfaces (e.g. corkscrew outer guardrail panels): a
         * screen-space test mirroring SW's POLYTEX backface-swap-driven U
         * toggle would decide which face the camera is on from the current
         * projected geometry -- but on a twisted/rolled structure like this,
         * that projection isn't a reliable proxy for "which face" the way it
         * is for a flat wall, so it can flip between drive directions even
         * when the underlying quad hasn't changed sides at all (the same
         * fragility class as wallFrontFacing elsewhere in this file). Nor is
         * the CONCAVE flag a reliable stand-in for "needs the camera-relative
         * test": adjacent panels of the same physical guardrail can carry
         * different CONCAVE flags despite being geometrically the same kind
         * of surface, since track authoring doesn't guarantee the flag is
         * set consistently along a continuous twisted structure. And no
         * single world-space coordinate axis works either -- which axis
         * reads as "left/right" rotates with the structure's twist, so a
         * fixed axis is only ever valid at one point along it.
         *
         * Bypass the whole camera-relative test instead, the same way the
         * PAIR-X branch already bypasses col01Left for horizontal/CONCAVE
         * surfaces: assign U purely from vertex index + the static flipH
         * flag, identical to the plain non-FH/non-BF case below. This is
         * fully position- and orientation-independent (no vertex coordinate
         * is read at all), so it can't be "wrong from one direction" the way
         * any camera-relative or world-space-axis test can be for a twisted
         * surface. Note: a genuinely flat, single-sided sign-wall (as opposed
         * to a twisted structure) can still need the real camera-relative
         * test to show its content from both sides -- if one is ever found
         * broken under this fixed assignment, that's a real case for
         * re-introducing a camera-relative test, gated to flat walls only. */
        for (int k = 0; k < 4; k++) {
            int sk = k;
            static const int hm[4] = {1,0,3,2};
            sk = hm[sk];  /* flipH is always true to reach this branch */
            cu[k] = (sk == 0 || sk == 3) ? uMaxN : 0.0f;
        }
    } else {
        /* Non-FH (or non-BF) gen surfaces: SW polytex's backface swap +
         * flipH toggle cancel out in UV space for non-FH surfaces - the
         * net screen-space UV is unchanged regardless of which face the
         * camera sees.  Assign U by vertex index, honouring flipH only. */
        for (int k = 0; k < 4; k++) {
            int sk = k;
            if (flipH) { static const int hm[4] = {1,0,3,2}; sk = hm[sk]; }
            cu[k] = (sk == 0 || sk == 3) ? uMaxN : 0.0f;
        }
    }
    for (int k = 0; k < 4; k++) {
        bool isBottom = (k == 2 || k == 3);
        cv[k] = (isBottom != flipV) ? vMaxN : 0.0f;
    }
    scene_gpu_debug_surface_uv_log(diag, "GEN", texture, surfIdx, surfaceFlags,
                   flipV, flipV, flipH, false, false,
                   cu[0], cv[0], cv[2], bfCross,
                   verts[0].x, verts[0].y, verts[0].z,
                   verts[2].x, verts[2].y, verts[2].z,
                   0.0f, 0.0f, 0.0f, 0.0f);
}
