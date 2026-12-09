#include "car_mesh_gpu.h"
#include "carplans.h"  /* CarDesigns[], car_flat_remap[], tPolygon, tCarDesign */

CarMeshGpuAtlas car_mesh_gpu_atlas(bool atlasExists, int numTiles, int atlasH)
{
    CarMeshGpuAtlas a;
    a.hasAtlas = atlasExists && numTiles > 0;
    a.numTiles = numTiles;
    a.atlasH   = a.hasAtlas ? (float)atlasH : 1.0f;
    a.whiteU   = a.hasAtlas ? 0.5f / 256.0f : 0.5f;
    a.whiteV   = a.hasAtlas ? (atlasH - 0.5f) / a.atlasH : 0.5f;
    return a;
}

/* Wheel-animation entries have animIdx 0-3 and advance with animFrame.
 * Body-variant entries (animIdx >= 4) use bodyVariant: the race passes
 * carIdx & 1 (SW: iAnimationOffset / 4 = carIdx & 1, car.c), the frontend
 * DrawCar passes byAnimFrame & 1 (func3.c). */
uint32 car_mesh_gpu_resolve_tex(uint32 rawTex, const tAnimation *pAnms,
                                int animFrame, int bodyVariant)
{
    if ((rawTex & CAR_FLAG_ANMS_LOOKUP) && pAnms) {
        uint8 animIdx = (uint8)rawTex;
        const tAnimation *anim = &pAnms[animIdx];
        int f = (animIdx < 4) ? animFrame : bodyVariant;
        if (anim->uiCount > 0 && f >= (int)anim->uiCount) f = 0;
        return anim->framesAy[f];
    }
    return rawTex;
}

bool car_mesh_gpu_build_body(int designIdx, int animFrame, int bodyVariant,
                             const tColor *pal, bool advancedCars,
                             const CarMeshGpuAtlas *atlas,
                             CarMeshGpuVertex *vertices, uint32 *indices,
                             int *outVertCount, int *outIdxCount)
{
    *outVertCount = 0;
    *outIdxCount  = 0;

    tCarDesign     *design    = &CarDesigns[designIdx];
    int             numPols   = design->byNumPols;
    int             numCoords = design->byNumCoords;
    tVec3          *coords    = design->pCoords;
    tPolygon       *pols      = design->pPols;
    tAnimation     *pAnms     = design->pAnms;
    tCarColorRemap *remap     = &car_flat_remap[designIdx];

    if (!coords || !pols || numPols == 0) return false;

    bool  hasAtlas = atlas->hasAtlas;
    int   numTiles = atlas->numTiles;
    float fAtlasH  = atlas->atlasH;
    float whiteU   = atlas->whiteU;
    float whiteV   = atlas->whiteV;

    int vertCount = 0, idxCount = 0;

    for (int p = 0; p < numPols; p++) {
        uint32 tex = pols[p].uiTex;
        if (tex & SURFACE_FLAG_SKIP_RENDER) continue;
        tex = car_mesh_gpu_resolve_tex(tex, pAnms, animFrame, bodyVariant);

        bool isTextured = hasAtlas && (tex & SURFACE_FLAG_APPLY_TEXTURE) &&
                          (uint8)tex < (uint8)numTiles;

        float u0, u1, v0, v1, cr, cg, cb, ca;

        if (isTextured) {
            uint8 tileIdx = (uint8)tex;
            int col = tileIdx % 4, row = tileIdx / 4;
            u0 = (col * 64.0f) / 256.0f;
            u1 = ((col + 1) * 64.0f) / 256.0f;
            v0 = (row * 64.0f) / fAtlasH;
            v1 = ((row + 1) * 64.0f) / fAtlasH;
            if (tex & SURFACE_FLAG_FLIP_HORIZ) { float t = u0; u0 = u1; u1 = t; }
            if (tex & SURFACE_FLAG_FLIP_VERT)  { float t = v0; v0 = v1; v1 = t; }
            cr = cg = cb = ca = 1.0f;
        } else {
            uint8 colorIdx = (uint8)tex;
            if (advancedCars &&
                !(tex & SURFACE_FLAG_APPLY_TEXTURE) &&
                remap->uiColorFrom != 0xFFFFFFFF &&
                colorIdx == (uint8)remap->uiColorFrom)
                colorIdx = (uint8)remap->uiColorTo;
            const tColor *c = &pal[colorIdx];
            cr = (c->byR * 255.0f / 63.0f) / 255.0f;
            cg = (c->byG * 255.0f / 63.0f) / 255.0f;
            cb = (c->byB * 255.0f / 63.0f) / 255.0f;
            ca = 1.0f;
            u0 = u1 = whiteU;
            v0 = v1 = whiteV;
        }

        int baseVert = vertCount;

        /* Swap u0/u1 to compensate for the scene renderer's horizontal mirror.
         * SURFACE_FLAG_FLIP_HORIZ pre-swaps, so together this produces the
         * intended horizontal flip. */
        float uvs[4][2] = {
            { u1, v0 }, { u0, v0 }, { u0, v1 }, { u1, v1 }
        };

        for (int v = 0; v < 4; v++) {
            uint8 vi = pols[p].verts[v];
            if (vi >= (uint8)numCoords) vi = 0;
            CarMeshGpuVertex *mv = &vertices[vertCount++];
            mv->position[0] = coords[vi].fX;
            mv->position[1] = coords[vi].fY;
            mv->position[2] = coords[vi].fZ;
            mv->uv[0]       = uvs[v][0];
            mv->uv[1]       = uvs[v][1];
            mv->color[0]    = cr;
            mv->color[1]    = cg;
            mv->color[2]    = cb;
            mv->color[3]    = ca;
        }

        indices[idxCount++] = (uint32)(baseVert + 0);
        indices[idxCount++] = (uint32)(baseVert + 1);
        indices[idxCount++] = (uint32)(baseVert + 2);
        indices[idxCount++] = (uint32)(baseVert + 0);
        indices[idxCount++] = (uint32)(baseVert + 2);
        indices[idxCount++] = (uint32)(baseVert + 3);
    }

    /* Back-face polygons (reversed winding), following SW renderer logic (car.c:1647):
       - FLIP_BACKFACE + BACK: front=uiTex, back=pBacks[p]  (explicit back texture)
       - FLIP_BACKFACE only:   both sides use the same resolved texture (double-sided)
       - BACK only or neither: front only, no reversed polygon. SW never draws that
         side: car.c (DisplayCarWithPose) and func3.c (DrawCar) draw a polygon
         facing away only when it has FLIP_BACKFACE. */
    for (int p = 0; p < numPols; p++) {
        uint32 rawFront = pols[p].uiTex;
        if (rawFront & SURFACE_FLAG_SKIP_RENDER) continue;
        if (!(rawFront & SURFACE_FLAG_FLIP_BACKFACE)) continue;

        uint32 tex;
        if (rawFront & SURFACE_FLAG_BACK) {
            if (!design->pBacks) continue;
            tex = design->pBacks[p];
        } else {
            tex = car_mesh_gpu_resolve_tex(rawFront, pAnms, animFrame, bodyVariant);
        }
        if (tex & SURFACE_FLAG_SKIP_RENDER) continue;

        bool isTexturedBack = hasAtlas && (tex & SURFACE_FLAG_APPLY_TEXTURE) &&
                              (uint8)tex < (uint8)numTiles;

        float u0b, u1b, v0b, v1b, crb, cgb, cbb, cab;

        if (isTexturedBack) {
            uint8 tileIdx = (uint8)tex;
            int col = tileIdx % 4, row = tileIdx / 4;
            u0b = (col * 64.0f) / 256.0f;
            u1b = ((col + 1) * 64.0f) / 256.0f;
            v0b = (row * 64.0f) / fAtlasH;
            v1b = ((row + 1) * 64.0f) / fAtlasH;
            if (tex & SURFACE_FLAG_FLIP_HORIZ) { float t = u0b; u0b = u1b; u1b = t; }
            if (tex & SURFACE_FLAG_FLIP_VERT)  { float t = v0b; v0b = v1b; v1b = t; }
            crb = cgb = cbb = cab = 1.0f;
        } else {
            uint8 colorIdx = (uint8)tex;
            if (advancedCars &&
                !(tex & SURFACE_FLAG_APPLY_TEXTURE) &&
                remap->uiColorFrom != 0xFFFFFFFF &&
                colorIdx == (uint8)remap->uiColorFrom)
                colorIdx = (uint8)remap->uiColorTo;
            const tColor *c = &pal[colorIdx];
            crb = (c->byR * 255.0f / 63.0f) / 255.0f;
            cgb = (c->byG * 255.0f / 63.0f) / 255.0f;
            cbb = (c->byB * 255.0f / 63.0f) / 255.0f;
            cab = 1.0f;
            u0b = u1b = whiteU;
            v0b = v1b = whiteV;
        }

        /* Each vertex keeps the texture corner it has on the front face
         * ({u1,v0}, {u0,v0}, {u0,v1}, {u1,v1} for vertices 0-3), so slot v,
         * which holds vertex 3 - v, takes corner 3 - v. SW draws the back side
         * with the polygon's own vertex order and corners; for a polygon facing
         * away on screen POLYTEX swaps vertices 0/1 and 2/3 together with their
         * u, so every vertex keeps its corner there too (polytex.c 534-592,
         * ed_surface_compute_render_uvs). Corner v for slot v would turn the
         * back texture upside down; on the inside of the wheel panels (tile 1:
         * solid black top, rounded bottom with transparent corners) that shows
         * as black wedges below the car. */
        int baseVert = vertCount;
        float uvsBack[4][2] = {
            { u1b, v1b }, { u0b, v1b }, { u0b, v0b }, { u1b, v0b }
        };
        for (int v = 0; v < 4; v++) {
            uint8 vi = pols[p].verts[3 - v];  /* reversed vertex order */
            if (vi >= (uint8)numCoords) vi = 0;
            CarMeshGpuVertex *mv = &vertices[vertCount++];
            mv->position[0] = coords[vi].fX;
            mv->position[1] = coords[vi].fY;
            mv->position[2] = coords[vi].fZ;
            mv->uv[0]       = uvsBack[v][0];
            mv->uv[1]       = uvsBack[v][1];
            mv->color[0]    = crb;
            mv->color[1]    = cgb;
            mv->color[2]    = cbb;
            mv->color[3]    = cab;
        }
        indices[idxCount++] = (uint32)(baseVert + 0);
        indices[idxCount++] = (uint32)(baseVert + 1);
        indices[idxCount++] = (uint32)(baseVert + 2);
        indices[idxCount++] = (uint32)(baseVert + 0);
        indices[idxCount++] = (uint32)(baseVert + 2);
        indices[idxCount++] = (uint32)(baseVert + 3);
    }

    *outVertCount = vertCount;
    *outIdxCount  = idxCount;
    return true;
}
