#include "game_render_hardware.h"
#include "game_render.h"
#include "roller.h"
#include "scene_render_gpu.h"
#include "carplans.h"    /* CarDesigns[], tPolygon, tCarDesign, car_flat_remap[] */
#include "car.h"         /* car_texmap[], CarBox, CarPol, team_col, driver_names, CarBox */
#include "graphics.h"    /* num_textures[] */
#include "3d.h"          /* cartex_vga[], Car[], localdata[], CarBox, g_pGameRenderer, names_on, winw/winh, viewx/y/z, xbase/ybase, scr_size, VIEWDIST, tcos/tsin, mirror, intro */
#include "transfrm.h"    /* vk1-vk9 */
#include "drawtrk3.h"    /* NamesLeft */
#include "func2.h"       /* mini_prt_string, language_buffer, screen_pointer, ascii_conv3 */
#include "func3.h"       /* tBlockHeader */
#include "frontend.h"    /* human_control, racers */
#include "moving.h"      /* replaytype */
#include "control.h"     /* getgroundz(), getroadz(), calculateseparatedcoordinatesystem() — real terrain queries, chunk-local coords */
#include "function.h"    /* getbankz() */
#include "loadtrak.h"    /* TrackInfo[], tTrackInfo — shoulder widths, surface types, roof height */

#include <SDL3/SDL.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <stdio.h>
#include <stdbool.h>
#include <limits.h>

extern tColor palette[256];

static inline int hw_d2i(double d) {
    if (d >= (double)2147483647) return 2147483647;
    if (d <= (double)(-2147483647-1)) return (-2147483647-1);
    return (int)d;
}

#define GAME_RENDER_HW_NUM_CARS      16
#define GAME_RENDER_HW_MAX_CAR_DRAWS 32  /* 16 cars × up to 2 draws each */
#define GRHW_ANIM_FRAMES             5   /* wheel animation frames: 0-3 rolling, 4 = high-speed
                                            * (control.c sets byWheelAnimationFrame=4 at >=300 speed) */
#define GRHW_SHADOW_QUAD_INDICES     6

/* --------------------------------------------------------------------------
 * Vertex layout matching SceneGPUMeshVertex in menu_render_gpu.c (same
 * shaders used for car pipeline in scene_render_gpu.c).
 * -------------------------------------------------------------------------- */
typedef struct {
    float position[3];
    float uv[2];
    float color[4];
} GRHWMeshVertex;

/* --------------------------------------------------------------------------
 * Per-car mesh cache entry
 * -------------------------------------------------------------------------- */
typedef struct {
    SDL_GPUBuffer  *vertexBufs[GRHW_ANIM_FRAMES]; /* one per wheel animation frame */
    SDL_GPUBuffer  *indexBuf;                      /* shared across all frames */
    SDL_GPUTexture *atlas;
    int             indexCount;
    int             bodyIndexCount;
    bool            built;
    bool            advancedCars; /* TEX_OFF_ADVANCED_CARS state when built */
    /* Car[carIdx].byCarDesignIdx when built. A race never changes a slot's
     * design, so this cache used to be correct by circumstance; the editor's
     * test car (E3A-S6) reuses one slot for every design the user picks, and
     * without this the mesh stayed whichever design was chosen first. */
    int             designIdx;
} GRHWCarMesh;

/* View-depth span of one car's drawn body in the view being queued. Recorded
 * by game_render_hw_draw_car, used once by game_render_hw_draw_car_smoke for
 * the same car right after it (game_render_draw_car calls them in that order
 * for each car and view). */
typedef struct {
    bool  valid;
    float minZ, maxZ;     /* view depth of the nearest and farthest hitbox corner */
    float pullFraction;   /* the body's sink pull (apply_sink_pull), 0 when none */
} GRHWSmokeSpan;

/* Drawn ground triangles near one car, in that car's chunk frame (see
 * drawn_ground_build). Window: the car's chunk and GRHW_DRAWN_WINDOW chunks
 * on either side; 8 surface classes per chunk; 2 triangles per quad. */
#define GRHW_DRAWN_WINDOW   2
#define GRHW_DRAWN_CLASSES  8
#define GRHW_DRAWN_MAX_TRIS ((2 * GRHW_DRAWN_WINDOW + 1) * GRHW_DRAWN_CLASSES * 2)

typedef struct {
    float p[3][3];                 /* corners, car chunk frame */
    float n[3];                    /* unit normal, n[2] > 0 */
    float minX, maxX, minY, maxY;  /* XY bounds */
} GRHWDrawnTri;

typedef struct {
    int          count;
    GRHWDrawnTri tri[GRHW_DRAWN_MAX_TRIS];
} GRHWDrawnGround;

struct GameRendererHardware {
    SDL_GPUDevice *device;
    GRHWCarMesh    meshes[GAME_RENDER_HW_NUM_CARS];
    GRHWSmokeSpan  smokeSpan[GAME_RENDER_HW_NUM_CARS];
    /* Scratch for the car being queued; rebuilt for every car draw. */
    GRHWDrawnGround drawnGround;
};

/* Smoothed scrX/scrY for each car's name tag (EMA filter, -1 = uninitialised).
 * Keyed by [viewSlot][carIdx]: in 2-player mode the same car's tag is drawn
 * once per player's view (from that player's own camera), so a single
 * carIdx-only array would blend two unrelated camera-relative computations
 * together via the EMA -- see [[project_car_name_tags]]. */
#define GAME_RENDER_HW_MAX_VIEW_SLOTS 2
static int s_tagScrX[GAME_RENDER_HW_MAX_VIEW_SLOTS][GAME_RENDER_HW_NUM_CARS] = {
    { -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1 },
    { -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1 }
};
static int s_tagScrY[GAME_RENDER_HW_MAX_VIEW_SLOTS][GAME_RENDER_HW_NUM_CARS] = {
    { -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1 },
    { -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1 }
};

void game_render_hw_reset_name_tags(void)
{
    for (int slot = 0; slot < GAME_RENDER_HW_MAX_VIEW_SLOTS; slot++) {
        for (int car = 0; car < GAME_RENDER_HW_NUM_CARS; car++) {
            s_tagScrX[slot][car] = -1;
            s_tagScrY[slot][car] = -1;
        }
    }
}

/* Cached per-car name-tag label texture, so real GPU billboards (depth-tested
 * against the actual scene, unlike the old flat scrbuf-HUD text draw) don't
 * need to rasterise glyphs every frame -- only when the label string itself
 * changes (name/position rarely change frame to frame). Composed from the
 * exact same glyph data mini_prt_string used (ascii_conv3 + rev_vga[0]), so
 * it looks pixel-identical to the old SW-drawn text. */
#define GAME_RENDER_HW_TAG_LABEL_MAX 32
typedef struct {
    char            label[GAME_RENDER_HW_TAG_LABEL_MAX];
    SDL_GPUTexture *tex;
    int             texW, texH;
} GRHWTagLabelCache;
static GRHWTagLabelCache s_tagLabelCache[GAME_RENDER_HW_NUM_CARS];

/* Composes `label` into cache->tex if it differs from what's already cached
 * for this car. Returns false (cache left as-is) if the label is empty or
 * the atlas glyph data can't produce a non-empty bitmap -- caller should
 * skip drawing the tag text in that case. */
static bool ensure_tag_label_texture(SDL_GPUDevice *device, const char *label,
                                     GRHWTagLabelCache *cache)
{
    if (cache->tex && strncmp(cache->label, label, GAME_RENDER_HW_TAG_LABEL_MAX) == 0)
        return true;

    int totalW = 0, maxH = 0;
    for (const char *s = label; *s; s++) {
        uint8 ci = (uint8)ascii_conv3[(uint8)*s];
        if (ci == 255) { totalW += 4; continue; }
        const tBlockHeader *g = &rev_vga[0][ci];
        totalW += g->iWidth;
        if (g->iHeight > maxH) maxH = g->iHeight;
    }
    if (totalW <= 0 || maxH <= 0) return false;

    uint8 *rgba = calloc((size_t)totalW * (size_t)maxH, 4);
    if (!rgba) return false;

    int penX = 0;
    for (const char *s = label; *s; s++) {
        uint8 ci = (uint8)ascii_conv3[(uint8)*s];
        if (ci == 255) { penX += 4; continue; }
        const tBlockHeader *g = &rev_vga[0][ci];
        const uint8 *bitmap = (const uint8 *)rev_vga[0] + g->iDataOffset;
        for (int row = 0; row < g->iHeight; row++) {
            for (int col = 0; col < g->iWidth; col++) {
                uint8 idx = bitmap[row * g->iWidth + col];
                if (!idx) continue; /* transparent, matches SW's "0 = don't draw" */
                const tColor *c = &palette[idx];
                uint8 *px = &rgba[((size_t)row * totalW + (penX + col)) * 4];
                px[0] = (uint8)(c->byR * 255 / 63);
                px[1] = (uint8)(c->byG * 255 / 63);
                px[2] = (uint8)(c->byB * 255 / 63);
                px[3] = 255;
            }
        }
        penX += g->iWidth;
    }

    SDL_GPUTexture *newTex = scene_render_gpu_upload_rgba(device, rgba, totalW, maxH, false);
    free(rgba);
    if (!newTex) return false;

    if (cache->tex) SDL_ReleaseGPUTexture(device, cache->tex);
    cache->tex  = newTex;
    cache->texW = totalW;
    cache->texH = maxH;
    strncpy(cache->label, label, GAME_RENDER_HW_TAG_LABEL_MAX - 1);
    cache->label[GAME_RENDER_HW_TAG_LABEL_MAX - 1] = 0;
    return true;
}

/* ==========================================================================
 * Car texture atlas
 * ========================================================================== */
static SDL_GPUTexture *build_car_atlas(SDL_GPUDevice *dev, int carIdx,
                                        const tColor *pal,
                                        int *outNumTiles, int *outAtlasH)
{
    int texSlot = car_texmap[carIdx];
    if (texSlot <= 0) return NULL;
    uint8 *texData = cartex_vga[texSlot - 1];
    if (!texData) return NULL;
    int nTiles = num_textures[texSlot - 1];
    if (nTiles <= 0) return NULL;

    int numRows = (nTiles + 3) / 4;
    int atlasW  = 256;
    int atlasH  = numRows * 64 + 1;   /* +1 row for white pixel */

    uint8 *rgba = calloc((size_t)atlasW * atlasH * 4, 1);
    if (!rgba) return NULL;

    for (int t = 0; t < nTiles; t++) {
        int col = t % 4, row = t / 4;
        for (int y = 0; y < 64; y++) {
            for (int x = 0; x < 64; x++) {
                int srcOff = (row * 64 + y) * 256 + col * 64 + x;
                uint8 palIdx = texData[srcOff];
                int dstOff = ((row * 64 + y) * atlasW + col * 64 + x) * 4;
                const tColor *c = &pal[palIdx];
                rgba[dstOff + 0] = (uint8)(c->byR * 255 / 63);
                rgba[dstOff + 1] = (uint8)(c->byG * 255 / 63);
                rgba[dstOff + 2] = (uint8)(c->byB * 255 / 63);
                rgba[dstOff + 3] = palIdx ? 255 : 0;
            }
        }
    }
    for (int x = 0; x < atlasW; x++) {
        int off = ((atlasH - 1) * atlasW + x) * 4;
        rgba[off] = rgba[off+1] = rgba[off+2] = rgba[off+3] = 255;
    }

    SDL_GPUTexture *tex = scene_render_gpu_upload_rgba(dev, rgba, atlasW, atlasH, false);
    free(rgba);
    if (outNumTiles) *outNumTiles = nTiles;
    if (outAtlasH)   *outAtlasH  = atlasH;
    return tex;
}

/* Resolve animated polygon texture for a given animation frame.
 * Wheel-animation entries have animIdx 0-3 and advance with anim_frame.
 * Body-variant entries (animIdx >= 4) use bodyVariant = carIdx & 1, matching
 * SW's iAnimationOffset / 4 = carIdx & 1 scheme (car.c:1881). */
static uint32 resolve_car_tex(uint32 rawTex, tAnimation *pAnms, int animFrame, int bodyVariant)
{
    if ((rawTex & CAR_FLAG_ANMS_LOOKUP) && pAnms) {
        uint8 animIdx = (uint8)rawTex;
        tAnimation *anim = &pAnms[animIdx];
        int f = (animIdx < 4) ? animFrame : bodyVariant;
        if (anim->uiCount > 0 && f >= (int)anim->uiCount) f = 0;
        return anim->framesAy[f];
    }
    return rawTex;
}

/* Shadow footprint in car space: same X extents as the hitbox but narrower in
 * Y to match the SW renderer, which uses carpoint corners narrowed by 50 units
 * on each side (car.c:1149-1152, design index <= 7 only).
 * Uses hitbox values directly -- CarBaseX/Y are design-0-only globals and may
 * be 0 at first-draw time.  Hitbox is always valid (CalcCarSizes). */
static void car_shadow_footprint(int designIdx, float x[4], float y[4])
{
    const tVec3 *hb = CarBox.hitboxAy[designIdx];
    /* hb[0]=(front,right), hb[1]=(rear,right), hb[2]=(rear,left), hb[3]=(front,left) */
    float fYAdj = (designIdx <= 7) ? 50.0f : 0.0f;
    float fYLS  = hb[0].fY + fYAdj;   /* right edge, pull inward (+) */
    float fYHS  = hb[3].fY - fYAdj;   /* left edge, pull inward (−) */
    for (int k = 0; k < 4; k++)
        x[k] = hb[k].fX;
    y[0] = y[1] = fYLS;
    y[2] = y[3] = fYHS;
}

/* Build vertex/index buffers for one car design. */
static bool build_car_mesh(SDL_GPUDevice *dev, int carIdx,
                            const tColor *pal, GRHWCarMesh *out)
{
    int numTiles = 0, atlasH = 0;
    out->atlas = build_car_atlas(dev, carIdx, pal, &numTiles, &atlasH);
    bool hasAtlas = (out->atlas != NULL && numTiles > 0);
    float fAtlasH = hasAtlas ? (float)atlasH : 1.0f;

    int designIdx = (carIdx >= 0 && carIdx < 16) ? (int)Car[carIdx].byCarDesignIdx : 0;
    if (designIdx < 0 || designIdx > CAR_DESIGN_DEATH) designIdx = 0;

    if (!out->atlas) {
        uint8 white[4] = {255, 255, 255, 255};
        out->atlas = scene_render_gpu_upload_rgba(dev, white, 1, 1, false);
    }
    float whiteU = hasAtlas ? 0.5f / 256.0f : 0.5f;
    float whiteV = hasAtlas ? (atlasH - 0.5f) / fAtlasH : 0.5f;

    tCarDesign     *design   = &CarDesigns[designIdx];
    int             numPols  = design->byNumPols;
    int             numCoords = design->byNumCoords;
    tVec3          *coords   = design->pCoords;
    tPolygon       *pols     = design->pPols;
    tAnimation     *pAnms    = design->pAnms;
    tCarColorRemap *remap    = &car_flat_remap[designIdx];

    if (!coords || !pols || numPols == 0) return false;

    /* *2 for front + back faces per polygon (pBacks[]), plus two shadow quads */
    GRHWMeshVertex *vertices = calloc((size_t)(numPols * 8 + 8), sizeof(GRHWMeshVertex));
    uint32         *indices  = calloc((size_t)(numPols * 12 + 12), sizeof(uint32));
    if (!vertices || !indices) {
        free(vertices); free(indices);
        if (out->atlas) { SDL_ReleaseGPUTexture(dev, out->atlas); out->atlas = NULL; }
        return false;
    }

    /* Build one vertex buffer per animation frame; share one index buffer (geometry is
     * identical across frames — only UV coordinates change for animated wheel polys). */
    for (int animFrame = 0; animFrame < GRHW_ANIM_FRAMES; animFrame++) {
    int vertCount = 0, idxCount = 0;

    for (int p = 0; p < numPols; p++) {
        uint32 tex = pols[p].uiTex;
        if (tex & SURFACE_FLAG_SKIP_RENDER) continue;
        tex = resolve_car_tex(tex, pAnms, animFrame, carIdx & 1);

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
            if ((textures_off & TEX_OFF_ADVANCED_CARS) != 0 &&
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
            GRHWMeshVertex *mv = &vertices[vertCount++];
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
       - BACK only or neither: front only — no reversed polygon needed (pBacks unused in SW) */
    for (int p = 0; p < numPols; p++) {
        uint32 rawFront = pols[p].uiTex;
        if (rawFront & SURFACE_FLAG_SKIP_RENDER) continue;
        if (!(rawFront & SURFACE_FLAG_FLIP_BACKFACE)) continue;

        uint32 tex;
        if (rawFront & SURFACE_FLAG_BACK) {
            if (!design->pBacks) continue;
            tex = design->pBacks[p];
        } else {
            tex = resolve_car_tex(rawFront, pAnms, animFrame, carIdx & 1);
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
            if ((textures_off & TEX_OFF_ADVANCED_CARS) != 0 &&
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
            GRHWMeshVertex *mv = &vertices[vertCount++];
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

    if (animFrame == 0) out->bodyIndexCount = idxCount;

    /* Two shadow quads follow the body, GRHW_SHADOW_QUAD_INDICES each:
     *  1. airborne: the car-space footprint at the hitbox bottom.
     *  2. grounded: corners at the origin and the three unit axes, which
     *     shadow_corner_matrix() maps onto four points on the ground. */
    {
        float footX[4], footY[4];
        car_shadow_footprint(designIdx, footX, footY);
        float fShadowZ = CarBox.hitboxAy[designIdx][0].fZ;
        const float shadowQuads[2][4][3] = {
            { { footX[0], footY[0], fShadowZ }, { footX[1], footY[1], fShadowZ },
              { footX[2], footY[2], fShadowZ }, { footX[3], footY[3], fShadowZ } },
            { { 0.0f, 0.0f, 0.0f }, { 1.0f, 0.0f, 0.0f },
              { 0.0f, 1.0f, 0.0f }, { 0.0f, 0.0f, 1.0f } },
        };
        for (int q = 0; q < 2; q++) {
            int shadowBase = vertCount;
            for (int k = 0; k < 4; k++) {
                GRHWMeshVertex *mv = &vertices[vertCount++];
                mv->position[0] = shadowQuads[q][k][0];
                mv->position[1] = shadowQuads[q][k][1];
                mv->position[2] = shadowQuads[q][k][2];
                mv->uv[0] = whiteU; mv->uv[1] = whiteV;
                mv->color[0] = 0.0f; mv->color[1] = 0.0f;
                mv->color[2] = 0.0f; mv->color[3] = 0.5f;
            }
            indices[idxCount++] = (uint32)(shadowBase + 0);
            indices[idxCount++] = (uint32)(shadowBase + 1);
            indices[idxCount++] = (uint32)(shadowBase + 2);
            indices[idxCount++] = (uint32)(shadowBase + 0);
            indices[idxCount++] = (uint32)(shadowBase + 2);
            indices[idxCount++] = (uint32)(shadowBase + 3);
        }
    }

    out->vertexBufs[animFrame] = scene_render_gpu_upload_buffer(dev, SDL_GPU_BUFFERUSAGE_VERTEX,
                                            vertices,
                                            (Uint32)(vertCount * (int)sizeof(GRHWMeshVertex)));
    if (animFrame == 0) {
        out->indexBuf   = scene_render_gpu_upload_buffer(dev, SDL_GPU_BUFFERUSAGE_INDEX,
                                            indices,
                                            (Uint32)(idxCount * (int)sizeof(uint32)));
        out->indexCount = idxCount;
    }
    } /* end animFrame loop */
    free(vertices);
    free(indices);

    if (!out->vertexBufs[0] || !out->indexBuf) {
        for (int f = 0; f < GRHW_ANIM_FRAMES; f++) {
            if (out->vertexBufs[f]) { SDL_ReleaseGPUBuffer(dev, out->vertexBufs[f]); out->vertexBufs[f] = NULL; }
        }
        if (out->indexBuf)  { SDL_ReleaseGPUBuffer(dev, out->indexBuf);  out->indexBuf  = NULL; }
        if (out->atlas)     { SDL_ReleaseGPUTexture(dev, out->atlas);    out->atlas      = NULL; }
        return false;
    }
    return true;
}

/* ==========================================================================
 * Matrix helpers
 * ========================================================================== */

/* 4×4 column-major matrix multiply: out = A * B */
static void mat4_mul(float out[16], const float A[16], const float B[16])
{
    for (int col = 0; col < 4; col++)
    for (int row = 0; row < 4; row++) {
        float sum = 0.0f;
        for (int k = 0; k < 4; k++)
            sum += A[k*4 + row] * B[col*4 + k];
        out[col*4 + row] = sum;
    }
}

/* Column-major model matrix with yaw, pitch, roll — matches the SW vertex transform
 * in car.c (worldX = carX*CY*CP + carY*(CY*SP*SR-SY*CR) + carZ*(-CY*SP*CR-SY*SR), etc.).
 * All angles in FATAL 14-bit units (16384 = 360°). */
static void car_model_matrix(float M[16], const GameRenderCarPose *pose)
{
    static const float kToRad = (float)(2.0 * 3.14159265358979) / 16384.0f;
    float CY = cosf((float)pose->yaw   * kToRad), SY = sinf((float)pose->yaw   * kToRad);
    float CP = cosf((float)pose->pitch * kToRad), SP = sinf((float)pose->pitch * kToRad);
    float CR = cosf((float)pose->roll  * kToRad), SR = sinf((float)pose->roll  * kToRad);

    M[ 0] =  CY*CP;             M[ 1] =  SY*CP;             M[ 2] =  SP;      M[ 3] = 0.0f;
    M[ 4] =  CY*SP*SR - SY*CR;  M[ 5] =  SY*SP*SR + CY*CR;  M[ 6] = -SR*CP;  M[ 7] = 0.0f;
    M[ 8] = -CY*SP*CR - SY*SR;  M[ 9] = -SY*SP*CR + CY*SR;  M[10] =  CP*CR;  M[11] = 0.0f;
    M[12] = pose->position.fX;
    M[13] = pose->position.fY;
    M[14] = pose->position.fZ;
    M[15] = 1.0f;
}

/* Column-major chunk transform from localdata[chunk].pointAy. */
static void chunk_model_matrix(float M[16], const tData *d)
{
    M[ 0]=d->pointAy[0].fX; M[ 1]=d->pointAy[1].fX; M[ 2]=d->pointAy[2].fX; M[ 3]=0.0f;
    M[ 4]=d->pointAy[0].fY; M[ 5]=d->pointAy[1].fY; M[ 6]=d->pointAy[2].fY; M[ 7]=0.0f;
    M[ 8]=d->pointAy[0].fZ; M[ 9]=d->pointAy[1].fZ; M[10]=d->pointAy[2].fZ; M[11]=0.0f;
    M[12]=-d->pointAy[3].fX;
    M[13]=-d->pointAy[3].fY;
    M[14]=-d->pointAy[3].fZ;
    M[15]=1.0f;
}

/* ==========================================================================
 * Grounded car shadow
 * ========================================================================== */

/* True when the car sits under a roofed section (surface type 5/6/9), below its
 * roof height, on whichever side of the centerline it is (car.c:1317-1329). */
static bool shadow_in_tunnel(int chunk, float localY, float localZ)
{
    const tData *d = &localdata[chunk];
    const tTrackInfo *ti = &TrackInfo[chunk];
    int iSurface;
    if (localY <= 0.0f) {
        if (localY <= -d->fTrackHalfWidth) return false;
        iSurface = ti->iRightSurfaceType;
    } else {
        if (localY >= d->fTrackHalfWidth) return false;
        iSurface = ti->iLeftSurfaceType;
    }
    return (iSurface == 5 || iSurface == 6 || iSurface == 9) && localZ < ti->fRoofHeight;
}

/* ==========================================================================
 * Ground under a car across chunk joints
 *
 * Each chunk's road is flat in its own frame (localdata[]), and neighbouring
 * frames meet at an angle at the chunk joint (TrakPt[], transfrm.c
 * initlocalsection). putflat() rests the car on its current chunk only, and
 * getgroundz()/getroadz()/getbankz() only know the chunk they are given, so
 * near a joint where the road bends upwards, parts of the car and of its
 * shadow lie under the neighbouring chunk's road (CONFIRMED from code; where
 * it bends downwards they lie above it). SW paints the car after the road and
 * shows it whole; HW depth-tests it against the road. The helpers below
 * measure the ground in the chunk a point actually lies in.
 * ========================================================================== */

/* Chunk-local point (isPoint) or direction to world space. Same convention as
 * chunk_model_matrix(): world = rows(pointAy[0..2]) * local - pointAy[3]. */
static void chunk_to_world(int chunk, const float in[3], bool isPoint, float out[3])
{
    const tData *d = &localdata[chunk];
    out[0] = d->pointAy[0].fX * in[0] + d->pointAy[0].fY * in[1] + d->pointAy[0].fZ * in[2];
    out[1] = d->pointAy[1].fX * in[0] + d->pointAy[1].fY * in[1] + d->pointAy[1].fZ * in[2];
    out[2] = d->pointAy[2].fX * in[0] + d->pointAy[2].fY * in[1] + d->pointAy[2].fZ * in[2];
    if (isPoint) {
        out[0] -= d->pointAy[3].fX;
        out[1] -= d->pointAy[3].fY;
        out[2] -= d->pointAy[3].fZ;
    }
}

/* Inverse of chunk_to_world(). pointAy[0..2] is a rotation built in
 * initlocalsection(), so its inverse is the transpose (the same world-to-local
 * formula the airborne shadow uses below). */
static void world_to_chunk(int chunk, const float in[3], bool isPoint, float out[3])
{
    const tData *d = &localdata[chunk];
    float rx = in[0], ry = in[1], rz = in[2];
    if (isPoint) {
        rx += d->pointAy[3].fX;
        ry += d->pointAy[3].fY;
        rz += d->pointAy[3].fZ;
    }
    out[0] = d->pointAy[0].fX * rx + d->pointAy[1].fX * ry + d->pointAy[2].fX * rz;
    out[1] = d->pointAy[0].fY * rx + d->pointAy[1].fY * ry + d->pointAy[2].fY * rz;
    out[2] = d->pointAy[0].fZ * rx + d->pointAy[1].fZ * ry + d->pointAy[2].fZ * rz;
}

static void chunk_to_chunk(int from, int to, const float in[3], bool isPoint, float out[3])
{
    if (from == to) {
        out[0] = in[0]; out[1] = in[1]; out[2] = in[2];
        return;
    }
    float w[3];
    chunk_to_world(from, in, isPoint, w);
    world_to_chunk(to, w, isPoint, out);
}

/* A chunk joint seen from the car's chunk: the line through the joint's road
 * edge points in that chunk's XY plane, as a signed distance that is > 0 on
 * the far side. */
typedef struct {
    int   chunk;      /* chunk on the far side; -1 = no usable joint */
    float nx, ny, c;  /* distance = nx * x + ny * y + c */
} GRHWJoint;

static float joint_distance(const GRHWJoint *j, float x, float y)
{
    return j->nx * x + j->ny * y + j->c;
}

static void chunk_joint(int chunk, bool forward, GRHWJoint *j)
{
    j->chunk = -1;
    j->nx = j->ny = j->c = 0.0f;
    if (TRAK_LEN < 3 || chunk < 0 || chunk >= TRAK_LEN) return;
    int next = (chunk + 1 == TRAK_LEN) ? 0 : chunk + 1;
    int prev = (chunk == 0) ? TRAK_LEN - 1 : chunk - 1;
    /* TrakPt[k] is the start boundary of chunk k; its points 2 and 3 are the
     * left and right edges of the road centre strip (initlocalsection). */
    const tGroundPt *b = &TrakPt[forward ? next : chunk];
    float wl[3] = { b->pointAy[2].fX, b->pointAy[2].fY, b->pointAy[2].fZ };
    float wr[3] = { b->pointAy[3].fX, b->pointAy[3].fY, b->pointAy[3].fZ };
    float l[3], r[3];
    world_to_chunk(chunk, wl, true, l);
    world_to_chunk(chunk, wr, true, r);
    float ex = r[0] - l[0], ey = r[1] - l[1];
    float len = sqrtf(ex * ex + ey * ey);
    if (!(len > 1.0f)) return;
    float nx = ey / len, ny = -ex / len;
    /* The chunk runs along its own X axis: forward joints face +X. */
    if ((nx < 0.0f) == forward) { nx = -nx; ny = -ny; }
    j->nx = nx;
    j->ny = ny;
    j->c = -(nx * l[0] + ny * l[1]);
    j->chunk = forward ? next : prev;
}

/* Height source of one chunk, chosen as in car.c:1339-1407 (see
 * ground_rule_build). */
enum { GRHW_GROUND_FLOOR, GRHW_GROUND_ROAD, GRHW_GROUND_BANK };

typedef struct {
    int   chunk;
    int   kind;     /* GRHW_GROUND_* */
    bool  tunnel;
    float fLeftEdge, fRightEdge;
} GRHWGroundRule;

static float ground_rule_height(const GRHWGroundRule *g, float x, float y)
{
    if (g->tunnel)
        return (float)getroadz(x, y, g->chunk);
    if (g->kind == GRHW_GROUND_BANK)
        return (float)getbankz(y, g->chunk, NULL);
    if (g->kind == GRHW_GROUND_FLOOR && (y > g->fLeftEdge || y < g->fRightEdge))
        return (float)getbankz(y, g->chunk, NULL);
    return (float)getgroundz(x, y, g->chunk);
}

/* The branch choice of car.c:1339-1407 for one chunk, from the car centre and
 * the posed footprint corners given in that chunk's frame:
 *  - GroundColour[][2] == -2: per point, road (tunnel), bank (outside the
 *    shoulders) or ground.
 *  - on track (GroundColour[][2] == -1, or any corner within the shoulders on
 *    a solid lane and no more than 400 under the ground): road or ground.
 *  - otherwise: road (tunnel) or bank.
 * SW's de-banked fallback (car.c:1409-1431) is not mirrored: it reads
 * carworld[], which the grounded path has not filled for this car by then. */
static void ground_rule_build(GRHWGroundRule *g, int carIdx, int chunk,
                              const float centre[3], float posed[4][3])
{
    const tData *d = &localdata[chunk];
    const tTrackInfo *ti = &TrackInfo[chunk];
    g->chunk = chunk;
    g->fLeftEdge  =  d->fTrackHalfWidth + ti->fLShoulderWidth;
    g->fRightEdge = -d->fTrackHalfWidth - ti->fRShoulderWidth;
    g->tunnel = shadow_in_tunnel(chunk, centre[1], centre[2]);

    int iGroundColorType = GroundColour[chunk][2];
    if (iGroundColorType == -2) {
        g->kind = GRHW_GROUND_FLOOR;
        return;
    }
    bool onTrack = (iGroundColorType == -1);
    bool solidLane = (TrakColour[chunk][Car[carIdx].iLaneType] & SURFACE_FLAG_SKIP_RENDER) == 0;
    for (int k = 0; k < 4 && !onTrack; k++) {
        float x = posed[k][0], y = posed[k][1];
        float z = g->tunnel ? (float)getroadz(x, y, chunk) : (float)getgroundz(x, y, chunk);
        if (solidLane && y <= g->fLeftEdge && y >= g->fRightEdge && z - 400.0f <= posed[k][2])
            onTrack = true;
    }
    g->kind = onTrack ? GRHW_GROUND_ROAD : GRHW_GROUND_BANK;
}

/* Slots: the car's chunk, the chunk past its forward joint, the chunk past
 * its backward joint. */
#define GRHW_SLOT_CAR      0
#define GRHW_SLOT_FORWARD  1
#define GRHW_SLOT_BACKWARD 2
#define GRHW_SLOTS         3

typedef struct {
    int            carIdx;
    float          centre[3];        /* car position, car chunk frame */
    float          posed[4][3];      /* footprint corners: yaw-only x and y, fully posed z */
    GRHWJoint      joint[GRHW_SLOTS];  /* [0] = the car's own chunk, nx = ny = c = 0 */
    GRHWGroundRule rule[GRHW_SLOTS];
    bool           ruleReady[GRHW_SLOTS];
    GRHWDrawnGround *drawn;          /* drawn ground near the car, built on first use */
    bool           drawnReady;
    const float   *eyeVp;            /* view-projection the eye below belongs to */
    bool           eyeValid;
    float          eye[3];           /* eye of eyeVp, car chunk frame */
} GRHWGround;

static void ground_init(GRHWGround *g, int carIdx, int chunk, int designIdx,
                        const GameRenderCarPose *pose, GRHWDrawnGround *drawn)
{
    g->drawn = drawn;
    g->drawnReady = false;
    g->eyeVp = NULL;
    g->eyeValid = false;
    static const float kToRad = (float)(2.0 * 3.14159265358979) / 16384.0f;
    float CY = cosf((float)pose->yaw * kToRad), SY = sinf((float)pose->yaw * kToRad);
    float footX[4], footY[4];
    car_shadow_footprint(designIdx, footX, footY);

    g->carIdx = carIdx;
    g->centre[0] = pose->position.fX;
    g->centre[1] = pose->position.fY;
    g->centre[2] = pose->position.fZ;

    /* Yaw alone places the footprint, so it neither mirrors when the car rolls
     * over nor collapses when pitch reaches 90 deg. The fully rotated corner
     * height is only used by the on-track test. */
    float Mpose[16];
    car_model_matrix(Mpose, pose);
    for (int k = 0; k < 4; k++) {
        g->posed[k][0] = pose->position.fX + CY * footX[k] - SY * footY[k];
        g->posed[k][1] = pose->position.fY + SY * footX[k] + CY * footY[k];
        g->posed[k][2] = Mpose[2] * footX[k] + Mpose[6] * footY[k] + pose->position.fZ;
    }

    g->joint[GRHW_SLOT_CAR].chunk = chunk;
    g->joint[GRHW_SLOT_CAR].nx = g->joint[GRHW_SLOT_CAR].ny = g->joint[GRHW_SLOT_CAR].c = 0.0f;
    chunk_joint(chunk, true,  &g->joint[GRHW_SLOT_FORWARD]);
    chunk_joint(chunk, false, &g->joint[GRHW_SLOT_BACKWARD]);
    for (int s = 0; s < GRHW_SLOTS; s++) g->ruleReady[s] = false;
}

static const GRHWGroundRule *ground_rule(GRHWGround *g, int slot)
{
    if (!g->ruleReady[slot]) {
        int carChunk = g->joint[GRHW_SLOT_CAR].chunk;
        int chunk = g->joint[slot].chunk;
        float centre[3], posed[4][3];
        chunk_to_chunk(carChunk, chunk, g->centre, true, centre);
        for (int k = 0; k < 4; k++)
            chunk_to_chunk(carChunk, chunk, g->posed[k], true, posed[k]);
        ground_rule_build(&g->rule[slot], g->carIdx, chunk, centre, posed);
        g->ruleReady[slot] = true;
    }
    return &g->rule[slot];
}

/* Slot of the chunk a car-chunk point (x, y) lies in. With very short chunks a
 * point can be past both joints; the farther one wins. */
static int ground_slot_at(const GRHWGround *g, float x, float y)
{
    float dF = g->joint[GRHW_SLOT_FORWARD].chunk >= 0
             ? joint_distance(&g->joint[GRHW_SLOT_FORWARD], x, y) : -1.0f;
    float dB = g->joint[GRHW_SLOT_BACKWARD].chunk >= 0
             ? joint_distance(&g->joint[GRHW_SLOT_BACKWARD], x, y) : -1.0f;
    if (dF > 0.0f && dF >= dB) return GRHW_SLOT_FORWARD;
    if (dB > 0.0f) return GRHW_SLOT_BACKWARD;
    return GRHW_SLOT_CAR;
}

/* Car-chunk Z of the slot's ground straight above or below (x, y) along the
 * car chunk's Z axis. For a neighbour chunk the point is moved along that
 * axis until it lies on the neighbour's ground (two steps; the neighbour's
 * ground is flat except for bank twist and shoulders, so the second step only
 * corrects for those). */
static float ground_height_below(GRHWGround *g, int slot, float x, float y)
{
    float zCar = ground_rule_height(ground_rule(g, GRHW_SLOT_CAR), x, y);
    if (slot == GRHW_SLOT_CAR) return zCar;

    const GRHWGroundRule *rule = ground_rule(g, slot);
    int carChunk = g->joint[GRHW_SLOT_CAR].chunk;
    float p[3] = { x, y, zCar }, q[3];
    static const float up[3] = { 0.0f, 0.0f, 1.0f };
    float upN[3];
    chunk_to_chunk(carChunk, rule->chunk, p, true, q);
    chunk_to_chunk(carChunk, rule->chunk, up, false, upN);
    if (upN[2] < 0.1f) return zCar;  /* frames more than about 84 deg apart: no sensible answer */
    float z = zCar;
    for (int step = 0; step < 2; step++) {
        float t = (ground_rule_height(rule, q[0], q[1]) - q[2]) / upN[2];
        z += t;
        q[0] += t * upN[0];
        q[1] += t * upN[1];
        q[2] += t * upN[2];
    }
    return z;
}

/* How far a car-chunk point lies under the slot's ground, measured along that
 * chunk's Z axis; <= 0 when it is on or above it. */
static float ground_penetration(GRHWGround *g, int slot, const float p[3])
{
    const GRHWGroundRule *rule = ground_rule(g, slot);
    float q[3];
    chunk_to_chunk(g->joint[GRHW_SLOT_CAR].chunk, rule->chunk, p, true, q);
    return ground_rule_height(rule, q[0], q[1]) - q[2];
}

/* ==========================================================================
 * Grounded car shadow pieces
 * ========================================================================== */

/* One vertex of a shadow piece in the car chunk's XY plane. */
#define GRHW_SIDE_NEAR   0  /* car's chunk */
#define GRHW_SIDE_BEYOND 1  /* chunk past the joint */
#define GRHW_SIDE_JOINT  2  /* on the joint line */
typedef struct {
    float x, y;
    int   side;
} GRHWShadowVert;

static GRHWShadowVert shadow_vert(float x, float y, int side)
{
    GRHWShadowVert v = { x, y, side };
    return v;
}

/* Splits the footprint (cyclic corners q[0..3]) along a joint line, given each
 * corner's signed distance d[k] to it (> 0 = beyond). Writes one or two quads
 * whose triangles are 0-1-2 and 0-2-3 (shadow_corner_matrix()) and returns the
 * count. Every corner of a two-piece split lies on the joint line or on one
 * side of it:
 *  - two corners beyond: two quads, both starting with the two joint points,
 *    so their shared edge is built from the same values in both draws;
 *  - one corner alone on its side: piece 0 holds the lone corner's triangle
 *    and, across the joint, the neighbouring triangle (I, J, k+1); piece 1 is
 *    the rest. They share edge I to k+1 at the same corner slots (0 and 3).
 * Pure function of its arguments. */
static int split_shadow_footprint(const float qx[4], const float qy[4], const float d[4],
                                  GRHWShadowVert out[2][4])
{
    int side[4], nBeyond = 0;
    for (int k = 0; k < 4; k++) {
        side[k] = d[k] > 0.0f ? GRHW_SIDE_BEYOND : GRHW_SIDE_NEAR;
        if (side[k] == GRHW_SIDE_BEYOND) nBeyond++;
    }

    int pair = -1;
    if (nBeyond == 2) {
        for (int k = 0; k < 4; k++)
            if (side[k] == GRHW_SIDE_BEYOND && side[(k + 1) & 3] == GRHW_SIDE_BEYOND) { pair = k; break; }
    }
    if (nBeyond == 0 || nBeyond == 4 || (nBeyond == 2 && pair < 0)) {
        /* Not split. Two opposite corners beyond cannot happen for a line and
         * a convex quad; it is handled as unsplit for safety. */
        for (int k = 0; k < 4; k++) out[0][k] = shadow_vert(qx[k], qy[k], side[k]);
        return 1;
    }

#define GRHW_EDGE_CROSS(p, q) \
    shadow_vert(qx[p] + d[p] / (d[p] - d[q]) * (qx[q] - qx[p]), \
                qy[p] + d[p] / (d[p] - d[q]) * (qy[q] - qy[p]), GRHW_SIDE_JOINT)

    /* ka: first corner of the beyond pair, or the corner alone on its side;
     * kb, kc, kd follow it cyclically. */
    int ka = pair;
    if (nBeyond != 2) {
        ka = 0;
        for (int i = 0; i < 4; i++)
            if ((side[i] == GRHW_SIDE_BEYOND) == (nBeyond == 1)) { ka = i; break; }
    }
    int kb = (ka + 1) & 3, kc = (ka + 2) & 3, kd = (ka + 3) & 3;

    if (nBeyond == 2) {
        GRHWShadowVert pairI = GRHW_EDGE_CROSS(kb, kc);
        GRHWShadowVert pairJ = GRHW_EDGE_CROSS(kd, ka);
        out[0][0] = pairI; out[0][1] = pairJ;
        out[0][2] = shadow_vert(qx[ka], qy[ka], side[ka]);
        out[0][3] = shadow_vert(qx[kb], qy[kb], side[kb]);
        out[1][0] = pairI; out[1][1] = pairJ;
        out[1][2] = shadow_vert(qx[kd], qy[kd], side[kd]);
        out[1][3] = shadow_vert(qx[kc], qy[kc], side[kc]);
        return 2;
    }

    GRHWShadowVert loneI = GRHW_EDGE_CROSS(kd, ka);
    GRHWShadowVert loneJ = GRHW_EDGE_CROSS(ka, kb);
    out[0][0] = loneI;
    out[0][1] = shadow_vert(qx[ka], qy[ka], side[ka]);
    out[0][2] = loneJ;
    out[0][3] = shadow_vert(qx[kb], qy[kb], side[kb]);
    out[1][0] = loneI;
    out[1][1] = shadow_vert(qx[kd], qy[kd], side[kd]);
    out[1][2] = shadow_vert(qx[kc], qy[kc], side[kc]);
    out[1][3] = shadow_vert(qx[kb], qy[kb], side[kb]);
#undef GRHW_EDGE_CROSS
    return 2;
}

/* Car-chunk shadow pieces of a car on the track (at most two). Each vertex
 * takes the height of the ground beneath it in the chunk it lies in, so the
 * shadow follows banked shoulders at any heading and lies on each chunk's
 * physics ground on both sides of a chunk joint (the drawn triangles can lie
 * above it inside a chunk; shadow_piece_pull handles that). Differences from
 * car.c:1339-1407:
 *  - SW only ever lowers a corner to that height, and only in the car's own
 *    chunk. Here it is set outright, in the chunk the point lies in, because
 *    a point left under the drawn road would fail the depth test.
 *  - Only the joint the footprint reaches farthest past is split; with chunks
 *    shorter than the footprint, corners past the other joint keep their own
 *    chunk's extended ground.
 *  - Joint points take the higher of the two chunks' heights, so neither
 *    piece starts under its road. */
static int grounded_shadow_pieces(GRHWGround *g, float pieces[2][4][3])
{
    float qx[4], qy[4];
    for (int k = 0; k < 4; k++) { qx[k] = g->posed[k][0]; qy[k] = g->posed[k][1]; }

    int farSlot = GRHW_SLOT_CAR;
    float farD[4] = { 0.0f, 0.0f, 0.0f, 0.0f }, bestReach = 0.0f;
    for (int slot = GRHW_SLOT_FORWARD; slot <= GRHW_SLOT_BACKWARD; slot++) {
        if (g->joint[slot].chunk < 0) continue;
        float d[4], reach = 0.0f;
        for (int k = 0; k < 4; k++) {
            d[k] = joint_distance(&g->joint[slot], qx[k], qy[k]);
            if (d[k] > reach) reach = d[k];
        }
        if (reach > bestReach) {
            bestReach = reach;
            farSlot = slot;
            for (int k = 0; k < 4; k++) farD[k] = d[k];
        }
    }

    GRHWShadowVert verts[2][4];
    int count;
    if (farSlot == GRHW_SLOT_CAR) {
        for (int k = 0; k < 4; k++) verts[0][k] = shadow_vert(qx[k], qy[k], GRHW_SIDE_NEAR);
        count = 1;
    } else {
        count = split_shadow_footprint(qx, qy, farD, verts);
    }

    for (int p = 0; p < count; p++) {
        for (int k = 0; k < 4; k++) {
            const GRHWShadowVert *v = &verts[p][k];
            float z;
            if (v->side == GRHW_SIDE_NEAR) {
                z = ground_height_below(g, GRHW_SLOT_CAR, v->x, v->y);
            } else if (v->side == GRHW_SIDE_BEYOND) {
                z = ground_height_below(g, farSlot, v->x, v->y);
            } else {
                float zNear = ground_height_below(g, GRHW_SLOT_CAR, v->x, v->y);
                float zFar  = ground_height_below(g, farSlot, v->x, v->y);
                z = zNear > zFar ? zNear : zFar;
            }
            pieces[p][k][0] = v->x;
            pieces[p][k][1] = v->y;
            pieces[p][k][2] = z;
        }
    }
    return count;
}

/* Column-major model matrix taking the grounded shadow quad's vertices (origin,
 * +X, +Y, +Z) to corners[0..3]. The corners need not be coplanar, and the two
 * triangles share their diagonal exactly. */
static void shadow_corner_matrix(float M[16], float corners[4][3])
{
    for (int row = 0; row < 3; row++) {
        M[ 0 + row] = corners[1][row] - corners[0][row];
        M[ 4 + row] = corners[2][row] - corners[0][row];
        M[ 8 + row] = corners[3][row] - corners[0][row];
        M[12 + row] = corners[0][row];
    }
    M[3] = M[7] = M[11] = 0.0f;
    M[15] = 1.0f;
}

/* ==========================================================================
 * Car body depth pull where the car dips under the drawn road
 *
 * SW draws the whole car over the road (painter's order, no depth test).
 * HW keeps the LESS depth test, so the car's own faces stay in order and it
 * stays behind nearer walls, and instead draws this car as if scaled toward
 * the eye by a factor s < 1: the same pixels, each one (1 - s) * depth nearer.
 * Only clip Z changes; X, Y and W (and so fog, which reads W) do not.
 * ========================================================================== */

#define GRHW_SINK_MIN_DEPTH    0.5f    /* world units under the road that count as touching */
#define GRHW_SINK_MIN_SIN      0.2f    /* floor for the view ray's angle to the road */
#define GRHW_SINK_MAX_PULL     150.0f  /* most any point of the car is pulled, world units */
#define GRHW_SINK_MAX_FRACTION 0.5f    /* keeps s >= 0.5, so the near plane moves to 2x at most */

/* Eye position of a view-projection matrix built by build_mvp() in
 * scene_render_gpu.c: clip X, Y and W are all zero at the eye. Pure function. */
static bool eye_from_vp(const float vp[16], float eye[3])
{
    static const int rows[3] = { 0, 1, 3 };
    double a[3][3], b[3];
    for (int i = 0; i < 3; i++) {
        int r = rows[i];
        a[i][0] = vp[0 + r];
        a[i][1] = vp[4 + r];
        a[i][2] = vp[8 + r];
        b[i] = -(double)vp[12 + r];
    }
    double det = a[0][0] * (a[1][1] * a[2][2] - a[1][2] * a[2][1])
               - a[0][1] * (a[1][0] * a[2][2] - a[1][2] * a[2][0])
               + a[0][2] * (a[1][0] * a[2][1] - a[1][1] * a[2][0]);
    if (fabs(det) < 1e-12) return false;
    for (int c = 0; c < 3; c++) {
        double m[3][3];
        for (int i = 0; i < 3; i++)
            for (int j = 0; j < 3; j++)
                m[i][j] = (j == c) ? b[i] : a[i][j];
        double detC = m[0][0] * (m[1][1] * m[2][2] - m[1][2] * m[2][1])
                    - m[0][1] * (m[1][0] * m[2][2] - m[1][2] * m[2][0])
                    + m[0][2] * (m[1][0] * m[2][1] - m[1][1] * m[2][0]);
        eye[c] = (float)(detC / det);
    }
    return true;
}

/* View depth (clip W) of a world point. */
static float view_depth(const float vp[16], const float w[3])
{
    return vp[3] * w[0] + vp[7] * w[1] + vp[11] * w[2] + vp[15];
}

/* ==========================================================================
 * Drawn ground under a car
 *
 * The physics ground is not the surface this renderer draws (CONFIRMED from
 * code and the retail track files):
 *  - every track quad is drawn as the triangles (0,1,2) and (0,2,3)
 *    (scene_render_gpu_quads.c); on a chunk whose bank changes the physics
 *    road (getroadz, putflat) is twisted, and the road strip's 0-2 diagonal
 *    joins the two corners a bank increase raises, so the drawn road lies up
 *    to W * tan(bank change / 2) above the physics road in the middle of the
 *    chunk (up to about 260 world units on retail tracks);
 *  - getgroundz uses one chunk's shoulder height and width, while the drawn
 *    shoulder runs to the next chunk's;
 *  - getbankz extrudes the chunk's start ground profile along the chunk.
 * A car or shadow resting on the physics ground is then partly under the
 * drawn triangles and fails the depth test; SW paints it over the road. The
 * helpers below rebuild the drawn ground triangles near the car from the
 * quads the track emitter draws (drawtrk3_track_surface_quad) and measure how
 * far a car point must come toward the eye to be in front of them.
 * ========================================================================== */

#define GRHW_DRAWN_MIN_NZ    0.5f    /* triangles steeper than 60 deg are walls, not ground */
#define GRHW_DRAWN_MAX_DEPTH 400.0f  /* drawn ground higher above a point is not its ground */
#define GRHW_DRAWN_MIN_COS   0.001f  /* guards the division only; the caps bound grazing rays */
#define GRHW_DRAWN_MARGIN    2.0f    /* world units added to every measured pull */
#define GRHW_DRAWN_MAX_PULL  600.0f  /* most any point is pulled for the drawn ground, world units */

/* Ground-like surface classes. Walls and the roof are left out: a car is
 * correctly hidden behind them. */
static const uint16_t kDrawnGroundClasses[GRHW_DRAWN_CLASSES] = {
    ROLLER_ED_SURFACE_CLASS_CENTER,
    ROLLER_ED_SURFACE_CLASS_LEFT_SHOULDER,
    ROLLER_ED_SURFACE_CLASS_RIGHT_SHOULDER,
    ROLLER_ED_SURFACE_CLASS_OUTER_WALL_FLOOR,
    ROLLER_ED_SURFACE_CLASS_LEFT_LOWER_OUTER_WALL,
    ROLLER_ED_SURFACE_CLASS_RIGHT_LOWER_OUTER_WALL,
    ROLLER_ED_SURFACE_CLASS_LEFT_UPPER_OUTER_WALL,
    ROLLER_ED_SURFACE_CLASS_RIGHT_UPPER_OUTER_WALL,
};

/* Adds one drawn triangle if it is ground-like (normal within 60 deg of the
 * car chunk's Z axis). */
static void drawn_tri_add(GRHWDrawnGround *d, const float a[3], const float b[3], const float c[3])
{
    if (d->count >= GRHW_DRAWN_MAX_TRIS) return;
    float ux = b[0] - a[0], uy = b[1] - a[1], uz = b[2] - a[2];
    float vx = c[0] - a[0], vy = c[1] - a[1], vz = c[2] - a[2];
    float n[3] = { uy * vz - uz * vy, uz * vx - ux * vz, ux * vy - uy * vx };
    float len = sqrtf(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]);
    if (!(len > 1e-6f)) return;
    if (n[2] < 0.0f) len = -len;
    n[0] /= len; n[1] /= len; n[2] /= len;
    if (n[2] < GRHW_DRAWN_MIN_NZ) return;
    GRHWDrawnTri *t = &d->tri[d->count++];
    const float *src[3] = { a, b, c };
    for (int k = 0; k < 3; k++)
        for (int row = 0; row < 3; row++)
            t->p[k][row] = src[k][row];
    t->n[0] = n[0]; t->n[1] = n[1]; t->n[2] = n[2];
    t->minX = fminf(a[0], fminf(b[0], c[0]));
    t->maxX = fmaxf(a[0], fmaxf(b[0], c[0]));
    t->minY = fminf(a[1], fminf(b[1], c[1]));
    t->maxY = fmaxf(a[1], fmaxf(b[1], c[1]));
}

/* True when the renderer draws this world quad as (1,2,3) and (1,3,0) rather
 * than (0,1,2) and (0,2,3). Mirrors scene_render_gpu_quads.c and
 * scene_gpu_compute_uv_pair_x: only a textured TEXTURE_PAIR quad with wide_on
 * whose world Z changes less along v0-v3 than along v0-v1 ("layout B"), that is
 * CONCAVE and floor-like, and whose screen projection (view depth clamped to
 * 80) gives the triangles 0-1-2 and 0-2-3 signed areas of opposite sign. The
 * projection here comes from the view-projection, which differs from the
 * renderer's by a scale per axis and an offset; neither changes the signs.
 * Whether the bank has a pair texture for the tile is not known here; it is
 * assumed. */
static bool drawn_quad_other_split(float quad[4][3], uint32_t flags, const float vp[16])
{
    if (!(flags & SURFACE_FLAG_TEXTURE_PAIR) || !(flags & SURFACE_FLAG_CONCAVE)
            || !(flags & SURFACE_FLAG_APPLY_TEXTURE) || !wide_on)
        return false;
    if (!(fabsf(quad[0][2] - quad[3][2]) < fabsf(quad[0][2] - quad[1][2])))
        return false;
    float e1x = quad[1][0] - quad[0][0], e1y = quad[1][1] - quad[0][1], e1z = quad[1][2] - quad[0][2];
    float e2x = quad[3][0] - quad[0][0], e2y = quad[3][1] - quad[0][1], e2z = quad[3][2] - quad[0][2];
    float nx = e1y * e2z - e1z * e2y, ny = e1z * e2x - e1x * e2z, nz = e1x * e2y - e1y * e2x;
    if (!(fabsf(nz) > sqrtf(nx * nx + ny * ny)))
        return false;
    float sx[4], sy[4];
    for (int k = 0; k < 4; k++) {
        const float *p = quad[k];
        float cx = vp[0] * p[0] + vp[4] * p[1] + vp[8] * p[2] + vp[12];
        float cy = vp[1] * p[0] + vp[5] * p[1] + vp[9] * p[2] + vp[13];
        float cw = vp[3] * p[0] + vp[7] * p[1] + vp[11] * p[2] + vp[15];
        if (cw < 80.0f) cw = 80.0f;
        sx[k] = cx / cw;
        sy[k] = cy / cw;
    }
    float area012 = (sx[1] - sx[0]) * (sy[2] - sy[0]) - (sy[1] - sy[0]) * (sx[2] - sx[0]);
    float area023 = (sx[2] - sx[0]) * (sy[3] - sy[0]) - (sy[2] - sy[0]) * (sx[3] - sx[0]);
    return (area012 >= 0.0f) != (area023 >= 0.0f);
}

/* Drawn ground triangles of the car's chunk and GRHW_DRAWN_WINDOW chunks on
 * either side (all chunks of a shorter track), in the car chunk's frame, split
 * as the renderer splits each quad for this view (drawn_quad_other_split).
 * Quads flagged SKIP_RENDER are not drawn (ed_emit_surface) and are left out. */
static void drawn_ground_build(GRHWGround *g, const float vp[16])
{
    GRHWDrawnGround *d = g->drawn;
    d->count = 0;
    int carChunk = g->joint[GRHW_SLOT_CAR].chunk;
    if (TRAK_LEN <= 0 || carChunk < 0 || carChunk >= TRAK_LEN) return;
    int first = carChunk - GRHW_DRAWN_WINDOW, span = 2 * GRHW_DRAWN_WINDOW + 1;
    if (span > TRAK_LEN) { first = 0; span = TRAK_LEN; }
    for (int i = 0; i < span; i++) {
        int chunk = ((first + i) % TRAK_LEN + TRAK_LEN) % TRAK_LEN;
        for (int cls = 0; cls < GRHW_DRAWN_CLASSES; cls++) {
            float quad[4][3], q[4][3];
            uint32_t flags = 0;
            if (!drawtrk3_track_surface_quad((uint32_t)chunk, kDrawnGroundClasses[cls], quad, &flags))
                continue;
            if (flags & SURFACE_FLAG_SKIP_RENDER) continue;
            for (int k = 0; k < 4; k++)
                world_to_chunk(carChunk, quad[k], true, q[k]);
            if (drawn_quad_other_split(quad, flags, vp)) {
                drawn_tri_add(d, q[1], q[2], q[3]);
                drawn_tri_add(d, q[1], q[3], q[0]);
            } else {
                drawn_tri_add(d, q[0], q[1], q[2]);
                drawn_tri_add(d, q[0], q[2], q[3]);
            }
        }
    }
}

/* Drawn ground near the car for the view being queued (one per car draw; the
 * split of some quads depends on the view, see drawn_quad_other_split). */
static const GRHWDrawnGround *ground_drawn(GRHWGround *g, const float vp[16])
{
    if (!g->drawnReady) {
        drawn_ground_build(g, vp);
        g->drawnReady = true;
    }
    return g->drawn;
}

/* Eye of a view-projection in the car chunk's frame; false if it cannot be
 * solved. */
static bool ground_eye(GRHWGround *g, const float vp[16])
{
    if (g->eyeVp != vp) {
        float eyeWorld[3];
        g->eyeVp = vp;
        g->eyeValid = eye_from_vp(vp, eyeWorld);
        if (g->eyeValid)
            world_to_chunk(g->joint[GRHW_SLOT_CAR].chunk, eyeWorld, true, g->eye);
    }
    return g->eyeValid;
}

static float drawn_tri_height(const GRHWDrawnTri *t, float x, float y)
{
    return t->p[0][2] - (t->n[0] * (x - t->p[0][0]) + t->n[1] * (y - t->p[0][1])) / t->n[2];
}

/* Barycentric weights of (x, y) in the XY projection of triangle a, b, c;
 * false when the projection is degenerate. */
static bool tri_weights(const float a[3], const float b[3], const float c[3],
                        float x, float y, float w[3])
{
    float det = (b[1] - c[1]) * (a[0] - c[0]) + (c[0] - b[0]) * (a[1] - c[1]);
    if (!(fabsf(det) > 1e-3f)) return false;
    w[0] = ((b[1] - c[1]) * (x - c[0]) + (c[0] - b[0]) * (y - c[1])) / det;
    w[1] = ((c[1] - a[1]) * (x - c[0]) + (a[0] - c[0]) * (y - c[1])) / det;
    w[2] = 1.0f - w[0] - w[1];
    return true;
}

static bool tri_contains(const float a[3], const float b[3], const float c[3], float x, float y)
{
    float w[3];
    return tri_weights(a, b, c, x, y, w) && w[0] >= -1e-4f && w[1] >= -1e-4f && w[2] >= -1e-4f;
}

/* Pull fraction (1 - s of apply_sink_pull) a car chunk point (x, y, z) needs
 * so drawn triangle t, h above it along the car chunk's Z axis, does not hide
 * it. The view ray from the point to the eye meets t's plane at
 * d = h * nz / (n . u) from the point (u: unit vector toward the eye), and the
 * pull moves the point (1 - s) * |eye - point| along that ray. 0 when the point
 * is not more than minDepth under t, t is more than GRHW_DRAWN_MAX_DEPTH above
 * it, or the eye is not on t's upper side (then t does not lie between them). */
static float drawn_point_need(const GRHWDrawnTri *t, float x, float y, float z,
                              const float eye[3], float minDepth)
{
    float h = drawn_tri_height(t, x, y) - z;
    if (!(h > minDepth) || h > GRHW_DRAWN_MAX_DEPTH) return 0.0f;
    float eyeSide = t->n[0] * (eye[0] - t->p[0][0]) + t->n[1] * (eye[1] - t->p[0][1])
                  + t->n[2] * (eye[2] - t->p[0][2]);
    if (!(eyeSide > 0.0f)) return 0.0f;
    float ex = eye[0] - x, ey = eye[1] - y, ez = eye[2] - z;
    float len = sqrtf(ex * ex + ey * ey + ez * ez);
    if (!(len > 0.0f)) return 0.0f;
    float cosRay = (t->n[0] * ex + t->n[1] * ey + t->n[2] * ez) / len;
    if (cosRay < GRHW_DRAWN_MIN_COS) cosRay = GRHW_DRAWN_MIN_COS;
    return (h * t->n[2] / cosRay + GRHW_DRAWN_MARGIN) / len;
}

/* Largest drawn_point_need of one point against every drawn triangle over it. */
static float drawn_need_point(const GRHWDrawnGround *d, const float p[3],
                              const float eye[3], float minDepth)
{
    float need = 0.0f;
    for (int i = 0; i < d->count; i++) {
        const GRHWDrawnTri *t = &d->tri[i];
        if (p[0] < t->minX || p[0] > t->maxX || p[1] < t->minY || p[1] > t->maxY) continue;
        if (!tri_contains(t->p[0], t->p[1], t->p[2], p[0], p[1])) continue;
        float f = drawn_point_need(t, p[0], p[1], p[2], eye, minDepth);
        if (f > need) need = f;
    }
    return need;
}

/* Largest drawn_point_need over a flat triangle s (car chunk frame) against
 * the drawn ground. Both s and each drawn triangle are planar, so their height
 * difference is linear on every cell of their overlap in XY and largest at a
 * cell corner: a corner of s inside the drawn triangle, a corner of the drawn
 * triangle inside s, or a crossing of their edges. The need is evaluated at
 * those points. The need without its margin, h * nz / (n . (eye - point)), is
 * a ratio of two linear functions along any segment of a cell, so it also
 * peaks at a cell corner. */
static float drawn_need_triangle(const GRHWDrawnGround *d, const float *s0v, const float *s1v,
                                 const float *s2v, const float eye[3], float minDepth)
{
    const float *s[3] = { s0v, s1v, s2v };
    float need = 0.0f;
    float sMinX = fminf(s[0][0], fminf(s[1][0], s[2][0])), sMaxX = fmaxf(s[0][0], fmaxf(s[1][0], s[2][0]));
    float sMinY = fminf(s[0][1], fminf(s[1][1], s[2][1])), sMaxY = fmaxf(s[0][1], fmaxf(s[1][1], s[2][1]));
    float wTest[3];
    bool sFlat = tri_weights(s[0], s[1], s[2], s[0][0], s[0][1], wTest);  /* s has an XY area */
    for (int i = 0; i < d->count; i++) {
        const GRHWDrawnTri *t = &d->tri[i];
        if (sMaxX < t->minX || sMinX > t->maxX || sMaxY < t->minY || sMinY > t->maxY) continue;
        float f;
        for (int k = 0; k < 3; k++) {
            if (!tri_contains(t->p[0], t->p[1], t->p[2], s[k][0], s[k][1])) continue;
            f = drawn_point_need(t, s[k][0], s[k][1], s[k][2], eye, minDepth);
            if (f > need) need = f;
        }
        if (!sFlat) continue;
        for (int k = 0; k < 3; k++) {
            float w[3];
            if (!tri_weights(s[0], s[1], s[2], t->p[k][0], t->p[k][1], w)) continue;
            if (w[0] < -1e-4f || w[1] < -1e-4f || w[2] < -1e-4f) continue;
            float z = w[0] * s[0][2] + w[1] * s[1][2] + w[2] * s[2][2];
            f = drawn_point_need(t, t->p[k][0], t->p[k][1], z, eye, minDepth);
            if (f > need) need = f;
        }
        for (int a = 0; a < 3; a++) {
            const float *s0 = s[a], *s1 = s[(a + 1) % 3];
            for (int b = 0; b < 3; b++) {
                const float *t0 = t->p[b], *t1 = t->p[(b + 1) % 3];
                float rx = s1[0] - s0[0], ry = s1[1] - s0[1];
                float qx = t1[0] - t0[0], qy = t1[1] - t0[1];
                float den = rx * qy - ry * qx;
                if (!(fabsf(den) > 1e-6f)) continue;
                float ox = t0[0] - s0[0], oy = t0[1] - s0[1];
                float u = (ox * qy - oy * qx) / den;   /* along s0 -> s1 */
                float v = (ox * ry - oy * rx) / den;   /* along t0 -> t1 */
                if (u < 0.0f || u > 1.0f || v < 0.0f || v > 1.0f) continue;
                f = drawn_point_need(t, s0[0] + u * rx, s0[1] + u * ry,
                                     s0[2] + u * (s1[2] - s0[2]), eye, minDepth);
                if (f > need) need = f;
            }
        }
    }
    return need;
}

typedef struct {
    const float *vp;
    float        eye[3];
    float        pullFraction;   /* largest (1 - s) needed so far */
} GRHWSinkPull;

/* Pull needed for one car-chunk point measured against one slot's ground:
 * a point h under a road seen at angle a to it is hidden by road that is
 * h / sin(a) nearer along the view ray, so the point must come that much
 * nearer: (1 - s) * depth >= h / sin(a). */
static void sink_pull_point(GRHWGround *g, int slot, const float p[3], GRHWSinkPull *pull)
{
    float h = ground_penetration(g, slot, p);
    if (!(h > GRHW_SINK_MIN_DEPTH)) return;

    static const float up[3] = { 0.0f, 0.0f, 1.0f };
    float w[3], n[3];
    chunk_to_world(g->joint[GRHW_SLOT_CAR].chunk, p, true, w);
    chunk_to_world(g->joint[slot].chunk, up, false, n);
    float depth = view_depth(pull->vp, w);
    if (!(depth > SCENE_GPU_NEAR)) return;

    float rx = w[0] - pull->eye[0], ry = w[1] - pull->eye[1], rz = w[2] - pull->eye[2];
    float len = sqrtf(rx * rx + ry * ry + rz * rz);
    if (!(len > 0.0f)) return;
    float sinA = fabsf(rx * n[0] + ry * n[1] + rz * n[2]) / len;
    if (sinA < GRHW_SINK_MIN_SIN) sinA = GRHW_SINK_MIN_SIN;
    float pointFraction = (h / sinA) / depth;
    if (pointFraction > pull->pullFraction) pull->pullFraction = pointFraction;
}

/* Fraction (1 - s) by which this car's draw is pulled toward the eye, 0 when
 * no hitbox point dips under the drawn ground. Mbody maps car space to the
 * car chunk's frame (the drawn body: visual offsets and lift included).
 * Measured points: the 8 hitbox corners, each in the chunk it lies in, and
 * every point where a hitbox edge crosses a joint, against both chunks (the
 * ridge at a crest). The hitbox contains every vertex of the car, and the
 * physics road of one chunk is a plane apart from bank twist and shoulders,
 * so on the road these points bound the dip under the physics ground. The dip
 * under the drawn ground triangles is measured separately below. */
static float car_sink_pull(GRHWGround *g, int designIdx, const float Mbody[16], const float vp[16])
{
    GRHWSinkPull pull;
    pull.vp = vp;
    pull.pullFraction = 0.0f;
    if (!eye_from_vp(vp, pull.eye)) return 0.0f;

    const tVec3 *hb = CarBox.hitboxAy[designIdx];
    float hitbox[8][3], maxDepth = 0.0f;
    for (int k = 0; k < 8; k++) {
        for (int row = 0; row < 3; row++)
            hitbox[k][row] = Mbody[0 + row] * hb[k].fX + Mbody[4 + row] * hb[k].fY
                           + Mbody[8 + row] * hb[k].fZ + Mbody[12 + row];
        float w[3];
        chunk_to_world(g->joint[GRHW_SLOT_CAR].chunk, hitbox[k], true, w);
        float depth = view_depth(vp, w);
        if (depth > maxDepth) maxDepth = depth;
    }
    if (!(maxDepth > SCENE_GPU_NEAR)) return 0.0f;

    for (int k = 0; k < 8; k++)
        sink_pull_point(g, ground_slot_at(g, hitbox[k][0], hitbox[k][1]), hitbox[k], &pull);

    /* Hitbox corners 0-3 are the bottom face and 4-7 the top face, in the same
     * order (car.c CalcCarSizes). */
    static const int edges[12][2] = {
        { 0, 1 }, { 1, 2 }, { 2, 3 }, { 3, 0 },
        { 4, 5 }, { 5, 6 }, { 6, 7 }, { 7, 4 },
        { 0, 4 }, { 1, 5 }, { 2, 6 }, { 3, 7 },
    };
    for (int slot = GRHW_SLOT_FORWARD; slot <= GRHW_SLOT_BACKWARD; slot++) {
        if (g->joint[slot].chunk < 0) continue;
        for (int e = 0; e < 12; e++) {
            const float *a = hitbox[edges[e][0]], *b = hitbox[edges[e][1]];
            float da = joint_distance(&g->joint[slot], a[0], a[1]);
            float db = joint_distance(&g->joint[slot], b[0], b[1]);
            if ((da > 0.0f) == (db > 0.0f)) continue;
            float t = da / (da - db);
            float x[3] = { a[0] + t * (b[0] - a[0]),
                           a[1] + t * (b[1] - a[1]),
                           a[2] + t * (b[2] - a[2]) };
            sink_pull_point(g, GRHW_SLOT_CAR, x, &pull);
            sink_pull_point(g, slot, x, &pull);
        }
    }

    float limit = GRHW_SINK_MAX_PULL / maxDepth;
    if (limit > GRHW_SINK_MAX_FRACTION) limit = GRHW_SINK_MAX_FRACTION;
    float physicsPull = pull.pullFraction < limit ? pull.pullFraction : limit;

    /* The same car against the drawn ground triangles, which can lie above
     * the physics ground inside a chunk (see drawn_ground_build): the bottom
     * face of the hitbox as two triangles, and the four top corners (a car on
     * its roof). Dips up to GRHW_SINK_MIN_DEPTH are left to the depth test, as
     * above. Capped at GRHW_DRAWN_MAX_PULL like the shadow pieces; the larger
     * of the two pulls is used. */
    float drawnPull = 0.0f;
    if (ground_eye(g, vp)) {
        const GRHWDrawnGround *d = ground_drawn(g, vp);
        drawnPull = drawn_need_triangle(d, hitbox[0], hitbox[1], hitbox[2], g->eye, GRHW_SINK_MIN_DEPTH);
        float f = drawn_need_triangle(d, hitbox[0], hitbox[2], hitbox[3], g->eye, GRHW_SINK_MIN_DEPTH);
        if (f > drawnPull) drawnPull = f;
        for (int k = 4; k < 8; k++) {
            f = drawn_need_point(d, hitbox[k], g->eye, GRHW_SINK_MIN_DEPTH);
            if (f > drawnPull) drawnPull = f;
        }
        float drawnLimit = GRHW_DRAWN_MAX_PULL / maxDepth;
        if (drawnLimit > GRHW_SINK_MAX_FRACTION) drawnLimit = GRHW_SINK_MAX_FRACTION;
        if (drawnPull > drawnLimit) drawnPull = drawnLimit;
    }
    return physicsPull > drawnPull ? physicsPull : drawnPull;
}

/* Applies a pull to a finished car or shadow MVP. Scaling the object about
 * the eye by s leaves clip X, Y, W proportional and turns clip Z = zF * w + zB
 * into zF * s * w + zB; dividing the whole clip vector by s (same pixel, same
 * depth) gives clip Z + zB * (1 / s - 1) with X, Y, W unchanged. With s = 1 -
 * pullFraction that is a constant added to clip Z: NDC depth becomes that of
 * a point at s times the view depth. Pure function. */
static void apply_sink_pull(float mvp[16], float pullFraction)
{
    if (!(pullFraction > 0.0f)) return;
    const float zB = -(SCENE_GPU_FAR * SCENE_GPU_NEAR) / (SCENE_GPU_FAR - SCENE_GPU_NEAR);
    mvp[14] += zB * pullFraction / (1.0f - pullFraction);
}

/* Pull fraction for one grounded shadow piece (corners in the car chunk's
 * frame, drawn as the triangles 0-1-2 and 0-2-3, see shadow_corner_matrix):
 * the largest need over the piece against the drawn ground, so every part of
 * it ends up in front of the drawn triangles it lies under, and 0 when no part
 * is under them. The vertices stay on the physics ground, where SW draws the
 * shadow; only the depth changes. Capped so no corner moves more than
 * GRHW_DRAWN_MAX_PULL, and at GRHW_SINK_MAX_FRACTION. Any dip counts
 * (minimum depth 0): a shadow is flat, so even a fraction of a unit under the
 * road hides it where the pipeline's depth bias is smaller (close to the
 * eye). */
static float shadow_piece_pull(GRHWGround *g, float piece[4][3], const float vp[16])
{
    if (!ground_eye(g, vp)) return 0.0f;
    const GRHWDrawnGround *d = ground_drawn(g, vp);
    float need = drawn_need_triangle(d, piece[0], piece[1], piece[2], g->eye, 0.0f);
    float need2 = drawn_need_triangle(d, piece[0], piece[2], piece[3], g->eye, 0.0f);
    if (need2 > need) need = need2;
    if (!(need > 0.0f)) return 0.0f;
    float farDepth = 0.0f;
    for (int k = 0; k < 4; k++) {
        float w[3];
        chunk_to_world(g->joint[GRHW_SLOT_CAR].chunk, piece[k], true, w);
        float depth = view_depth(vp, w);
        if (depth > farDepth) farDepth = depth;
    }
    if (!(farDepth > SCENE_GPU_NEAR)) return 0.0f;
    float limit = GRHW_DRAWN_MAX_PULL / farDepth;
    if (limit > GRHW_SINK_MAX_FRACTION) limit = GRHW_SINK_MAX_FRACTION;
    return need < limit ? need : limit;
}

/* The airborne shadow lies on a plane fitted to the physics ground of the
 * car's last valid chunk, which can be several chunks behind the car on a
 * long jump, so the drawn ground under it is not known here. It keeps a fixed
 * pull toward the eye of this many world units at its centre (empirical: 30
 * and 150 left parts of grounded shadows hidden at some spots on a real GPU,
 * 250 did not). A constant depth bias cannot do this, because its world size
 * grows with the square of the view depth (the shadow pipeline's -200 / -5 is
 * about 1 world unit at depth 1000). The shadow can show through anything
 * less than about this far in front of it. */
#define GRHW_AIRBORNE_SHADOW_PULL 250.0f

/* Pull fraction for the airborne shadow, whose centre is at a world point:
 * sized so the world pull is GRHW_AIRBORNE_SHADOW_PULL at that centre
 * (s = 1 - D / depth). Capped at GRHW_SINK_MAX_FRACTION; 0 for a centre at or
 * behind the near plane. */
static float airborne_shadow_pull_fraction(const float vp[16], const float centreWorld[3])
{
    float depth = view_depth(vp, centreWorld);
    if (!(depth > SCENE_GPU_NEAR)) return 0.0f;
    float pullFraction = GRHW_AIRBORNE_SHADOW_PULL / depth;
    return pullFraction < GRHW_SINK_MAX_FRACTION ? pullFraction : GRHW_SINK_MAX_FRACTION;
}

/* Records the view-depth span of the drawn body for this car's smoke: the
 * 8 hitbox corners (which contain every vertex of the car) through Mworld,
 * the body's car-to-world matrix as drawn, and the pull applied to the body. */
static void record_smoke_span(GRHWSmokeSpan *span, int designIdx, const float Mworld[16],
                              const float vp[16], float pullFraction)
{
    const tVec3 *hb = CarBox.hitboxAy[designIdx];
    float minZ = 0.0f, maxZ = 0.0f;
    for (int k = 0; k < 8; k++) {
        float w[3];
        for (int row = 0; row < 3; row++)
            w[row] = Mworld[0 + row] * hb[k].fX + Mworld[4 + row] * hb[k].fY
                   + Mworld[8 + row] * hb[k].fZ + Mworld[12 + row];
        float depth = view_depth(vp, w);
        if (k == 0 || depth < minZ) minZ = depth;
        if (k == 0 || depth > maxZ) maxZ = depth;
    }
    span->minZ = minZ;
    span->maxZ = maxZ;
    span->pullFraction = pullFraction;
    span->valid = true;
}

/* ==========================================================================
 * Lifecycle
 * ========================================================================== */

GameRendererHardware *game_render_hw_create(SDL_GPUDevice *device)
{
    GameRendererHardware *r = calloc(1, sizeof(*r));
    if (!r) return NULL;
    r->device = device;
    return r;
}

void game_render_hw_destroy(GameRendererHardware *r)
{
    if (!r) return;
    for (int i = 0; i < GAME_RENDER_HW_NUM_CARS; i++) {
        GRHWCarMesh *m = &r->meshes[i];
        if (!m->built) continue;
        for (int f = 0; f < GRHW_ANIM_FRAMES; f++)
            if (m->vertexBufs[f]) SDL_ReleaseGPUBuffer(r->device, m->vertexBufs[f]);
        if (m->indexBuf)  SDL_ReleaseGPUBuffer(r->device, m->indexBuf);
        if (m->atlas)     SDL_ReleaseGPUTexture(r->device, m->atlas);
    }
    for (int i = 0; i < GAME_RENDER_HW_NUM_CARS; i++) {
        if (s_tagLabelCache[i].tex) SDL_ReleaseGPUTexture(r->device, s_tagLabelCache[i].tex);
        s_tagLabelCache[i] = (GRHWTagLabelCache){0};
    }
    free(r);
}

/* ==========================================================================
 * Public: draw one car this frame
 * ========================================================================== */

void game_render_hw_draw_car(GameRendererHardware       *r,
                              SceneRendererGPU           *scene,
                              int                         carIdx,
                              const GameRenderCarPose    *pose,
                              const GameRenderCarOptions *options)
{
    if (!r || !scene || !pose) return;
    if (carIdx < 0 || carIdx >= GAME_RENDER_HW_NUM_CARS) return;
    /* Set again below once the body is queued; a car that is not drawn
     * leaves its smoke without a span. */
    r->smokeSpan[carIdx].valid = false;

    GRHWCarMesh *mesh = &r->meshes[carIdx];
    bool wantAdvanced = (textures_off & TEX_OFF_ADVANCED_CARS) != 0;
    int wantDesign = (int)Car[carIdx].byCarDesignIdx;
    if (mesh->built
        && (mesh->advancedCars != wantAdvanced || mesh->designIdx != wantDesign)) {
        for (int f = 0; f < GRHW_ANIM_FRAMES; f++) {
            if (mesh->vertexBufs[f]) { SDL_ReleaseGPUBuffer(r->device, mesh->vertexBufs[f]); mesh->vertexBufs[f] = NULL; }
        }
        if (mesh->indexBuf)  { SDL_ReleaseGPUBuffer(r->device, mesh->indexBuf);  mesh->indexBuf  = NULL; }
        if (mesh->atlas)     { SDL_ReleaseGPUTexture(r->device, mesh->atlas);    mesh->atlas      = NULL; }
        mesh->built = false;
    }
    if (!mesh->built) {
        if (build_car_mesh(r->device, carIdx, palette, mesh))
            mesh->built = true;
        else
            return;
        mesh->advancedCars = wantAdvanced;
        mesh->designIdx = wantDesign;
    }
    if (mesh->indexCount <= 0) return;

    int animFrame = (options && options->anim_frame >= 0 && options->anim_frame < GRHW_ANIM_FRAMES)
                    ? options->anim_frame : 0;
    SDL_GPUBuffer *vertBuf = mesh->vertexBufs[animFrame];

    float vp[16], M[16], mvp[16];
    scene_render_gpu_build_vp(scene, vp);

    /* Apply the same visual offsets the SW renderer adds (car.c lines 1111-1113):
     * yaw += iYawMotion; pitch += CameraOffset + Motion + DynamicOffset; same for roll. */
    GameRenderCarPose adjPose = *pose;
    adjPose.yaw   = (pose->yaw
                     + (int)(int16)Car[carIdx].iYawMotion) & 0x3FFF;
    adjPose.pitch = (pose->pitch
                     + Car[carIdx].iPitchCameraOffset
                     + Car[carIdx].iPitchMotion
                     + Car[carIdx].iPitchDynamicOffset) & 0x3FFF;
    adjPose.roll  = (pose->roll
                     + Car[carIdx].iRollCameraOffset
                     + Car[carIdx].iRollMotion
                     + Car[carIdx].iRollDynamicOffset) & 0x3FFF;
    car_model_matrix(M, &adjPose);

    int chunk = Car[carIdx].nCurrChunk;
    bool airborne = (chunk < 0 || chunk >= MAX_TRACK_CHUNKS);

    int designIdx = (int)Car[carIdx].byCarDesignIdx;
    if (designIdx < 0 || designIdx > CAR_DESIGN_DEATH) designIdx = 0;
    float fZLow = CarBox.hitboxAy[designIdx][0].fZ;
    M[14] -= fZLow;  /* lift body so bottom vertex lands at physics pos */

    if (!airborne) {
        float Mc[16], Mcar_chunk[16];
        chunk_model_matrix(Mc, &localdata[chunk]);
        mat4_mul(Mcar_chunk, Mc, M);
        mat4_mul(mvp, vp, Mcar_chunk);

        /* Ground under the car, per chunk. Built from the physical pose (no
         * camera lean offsets), like the shadow always was. */
        GRHWGround ground;
        ground_init(&ground, carIdx, chunk, designIdx, pose, &r->drawnGround);

        /* Body: pulled toward this view's eye by as much as it dips under the
         * drawn road (0 when it does not), so it is drawn whole as in SW. vp is
         * the camera of the view being queued (main, mirror, 2P or cinema). */
        float bodyPull = car_sink_pull(&ground, designIdx, M, vp);
        apply_sink_pull(mvp, bodyPull);
        scene_render_gpu_queue_car_draw(scene,
            vertBuf, mesh->indexBuf, mesh->atlas,
            0, mesh->bodyIndexCount, mvp);
        record_smoke_span(&r->smokeSpan[carIdx], designIdx, Mcar_chunk, vp, bodyPull);

        /* Shadow: one piece, or two when the footprint crosses a chunk joint,
         * each vertex on the physics ground of the chunk it lies in (where SW
         * puts it; the drawn ground can differ, see shadow_piece_pull). 16
         * cars need at most 32 shadow draws, which is SCENE_GPU_MAX_CAR_DRAWS. */
        float pieces[2][4][3];
        int pieceCount = grounded_shadow_pieces(&ground, pieces);

        /* Each piece is pulled by what it needs to clear the drawn ground. A
         * pull changes only clip Z (apply_sink_pull), so the shared edge of
         * two pieces keeps identical clip X, Y and W and rasterises without a
         * gap or overlap even when the pieces get different pulls. */
        for (int p = 0; p < pieceCount; p++) {
            float Mshadow[16], Mshadow_chunk[16], shadowMvp[16];
            shadow_corner_matrix(Mshadow, pieces[p]);
            mat4_mul(Mshadow_chunk, Mc, Mshadow);
            mat4_mul(shadowMvp, vp, Mshadow_chunk);
            apply_sink_pull(shadowMvp, shadow_piece_pull(&ground, pieces[p], vp));
            scene_render_gpu_queue_car_shadow_draw(scene,
                vertBuf, mesh->indexBuf, mesh->atlas,
                mesh->bodyIndexCount + GRHW_SHADOW_QUAD_INDICES,
                GRHW_SHADOW_QUAD_INDICES, shadowMvp);
        }

    } else {
        /* Body: no chunk transform (Car.pos is world-space when airborne) */
        mat4_mul(mvp, vp, M);
        scene_render_gpu_queue_car_draw(scene,
            vertBuf, mesh->indexBuf, mesh->atlas,
            0, mesh->bodyIndexCount, mvp);
        record_smoke_span(&r->smokeSpan[carIdx], designIdx, M, vp, 0.0f);

        /* Shadow: replicate car.c:1339-1431's full branch choice for this
         * car's own airborne shadow (3 cases, matching SW exactly):
         *  1. GroundColour[][2] == -2: "underground check" -- direct height
         *     lookup (getbankz/getgroundz/getroadz), no plane fit.
         *  2. Otherwise, if the car is laterally within track+shoulder bounds
         *     and close to the road surface (or GroundColour[][2] == -1):
         *     direct road/ground height again -- this is what makes the
         *     shadow reappear right at touchdown instead of relying on a
         *     plane fit from the chunk the car launched from.
         *  3. Otherwise, the plane-equation fallback: separated (de-banked)
         *     frame if GroundColour[][2] >= 2 AND the car isn't AI-controlled
         *     (iControlType == 3), else the plain frame. The separated
         *     frame's chunk-pair-derived tangent is less smooth chunk-to-
         *     chunk than the regular frame's own orientation, so it must
         *     stay gated to this case only or ordinary jumps get visible
         *     wobble. */
        int shadowChunk = Car[carIdx].iLastValidChunk;
        if (shadowChunk >= 0 && shadowChunk < MAX_TRACK_CHUNKS) {
            float wx = M[12], wy = M[13], wz = M[14];
            const tData *sd0 = &localdata[shadowChunk];
            const tTrackInfo *ti0 = &TrackInfo[shadowChunk];
            float p3x0 = sd0->pointAy[3].fX, p3y0 = sd0->pointAy[3].fY, p3z0 = sd0->pointAy[3].fZ;
            float relX0 = wx + p3x0, relY0 = wy + p3y0, relZ0 = wz + p3z0;
            /* Full 3-term world->local transform (matches car.c's carlocal[]
             * exactly, unlike the abbreviated 2-term version the plain branch
             * below uses) -- needed for the bounds/tunnel tests that pick
             * which of SW's 3 branches applies. */
            float localX0 = sd0->pointAy[0].fX*relX0 + sd0->pointAy[1].fX*relY0 + sd0->pointAy[2].fX*relZ0;
            float localY0 = sd0->pointAy[0].fY*relX0 + sd0->pointAy[1].fY*relY0 + sd0->pointAy[2].fY*relZ0;
            float localZ0 = sd0->pointAy[0].fZ*relX0 + sd0->pointAy[1].fZ*relY0 + sd0->pointAy[2].fZ*relZ0;

            /* Tunnel check (car.c:1317-1329): true only under a roofed
             * section (surface type 5/6/9) below its roof height, on
             * whichever side of centerline the car sits. */
            bool tunnel = false;
            if (localY0 <= 0.0f) {
                if (-sd0->fTrackHalfWidth < localY0 &&
                    (ti0->iRightSurfaceType == 5 || ti0->iRightSurfaceType == 6 || ti0->iRightSurfaceType == 9) &&
                    localZ0 < ti0->fRoofHeight)
                    tunnel = true;
            } else if (localY0 < sd0->fTrackHalfWidth) {
                if ((ti0->iLeftSurfaceType == 5 || ti0->iLeftSurfaceType == 6 || ti0->iLeftSurfaceType == 9) &&
                    localZ0 < ti0->fRoofHeight)
                    tunnel = true;
            }

            int iGroundColorType = GroundColour[shadowChunk][2];
            bool havePointHeight = false;
            float pointHeight = 0.0f;

            if (iGroundColorType == -2) {
                /* Underground check (car.c:1339-1363): SW clamps each shadow
                 * corner independently against whichever height source
                 * applies at that corner, with no plane fit at all. This
                 * single-point stand-in evaluates the same branch choice
                 * once, at the car's own position, consistent with how the
                 * plain/separated branches below already treat the shadow as
                 * one flat plane rather than 4 independently-clamped corners. */
                bool outsideShoulder = (localY0 > sd0->fTrackHalfWidth + ti0->fLShoulderWidth) ||
                                       (localY0 < -sd0->fTrackHalfWidth - ti0->fRShoulderWidth);
                if (tunnel)
                    pointHeight = (float)getroadz(localX0, localY0, shadowChunk);
                else if (outsideShoulder)
                    pointHeight = (float)getbankz(localY0, shadowChunk, NULL);
                else
                    pointHeight = (float)getgroundz(localX0, localY0, shadowChunk);
                havePointHeight = true;
            } else {
                /* On-track check (car.c:1364-1385): true once GroundColour[][2]
                 * == -1, or once the car sits laterally within track+shoulder
                 * bounds AND close enough to the road surface (roadheight -
                 * 400 <= carZ) -- i.e. right around touchdown. Using the
                 * direct road/ground height here (no plane) is what actually
                 * restores the shadow just before landing: the plain/
                 * separated branches below fit a plane from the chunk the car
                 * launched from, which can be far off the true height by the
                 * time a long jump lands several chunks later. */
                bool withinBounds = (localY0 <= sd0->fTrackHalfWidth + ti0->fLShoulderWidth) &&
                                     (localY0 >= -sd0->fTrackHalfWidth - ti0->fRShoulderWidth);
                float roadHeight = tunnel ? (float)getroadz(localX0, localY0, shadowChunk)
                                          : (float)getgroundz(localX0, localY0, shadowChunk);
                bool onTrack = (iGroundColorType == -1);
                if (!onTrack && withinBounds &&
                    (TrakColour[shadowChunk][Car[carIdx].iLaneType] & SURFACE_FLAG_SKIP_RENDER) == 0 &&
                    roadHeight - 400.0f <= localZ0)
                    onTrack = true;
                if (onTrack) {
                    pointHeight = roadHeight;
                    havePointHeight = true;
                }
            }

            bool useSeparated = !havePointHeight && !(GroundColour[shadowChunk][2] < 2 || Car[carIdx].iControlType == 3);
            float groundZ = 0.0f, sxA = 0.0f, syA = 0.0f;

            if (havePointHeight) {
                /* The point (localX0, localY0, pointHeight) is used in the
                 * chunk frame below. */
            } else if (useSeparated) {
                tData tempData;
                calculateseparatedcoordinatesystem(shadowChunk, &tempData);
                const tData *sd = &tempData;
                float p3x = sd->pointAy[3].fX, p3y = sd->pointAy[3].fY, p3z = sd->pointAy[3].fZ;
                float lx = sd->pointAy[0].fX*(wx+p3x) + sd->pointAy[1].fX*(wy+p3y) + sd->pointAy[2].fX*(wz+p3z);
                float ly = sd->pointAy[0].fY*(wx+p3x) + sd->pointAy[1].fY*(wy+p3y) + sd->pointAy[2].fY*(wz+p3z);
                float lz = (float)getbankz(ly, shadowChunk, &tempData);
                groundZ = sd->pointAy[2].fX*lx + sd->pointAy[2].fY*ly + sd->pointAy[2].fZ*lz - p3z;
                /* pointAy[2] is forced to (0,0,1) by calculateseparatedcoordinatesystem,
                 * so this plane has no XY tilt and the skew below is always zero. */
                sxA = 0.0f; syA = 0.0f;
            } else {
                /* Plain plane equation against the chunk's own regular frame --
                 * the formula that already worked for every normal jump before
                 * this session's changes. */
                const tData *sd = &localdata[shadowChunk];
                float p3x = sd->pointAy[3].fX, p3y = sd->pointAy[3].fY, p3z = sd->pointAy[3].fZ;
                float lx = sd->pointAy[0].fX*(wx+p3x) + sd->pointAy[1].fX*(wy+p3y);
                float ly = sd->pointAy[0].fY*(wx+p3x) + sd->pointAy[1].fY*(wy+p3y);
                groundZ = sd->pointAy[2].fX*lx + sd->pointAy[2].fY*ly - p3z;
                sxA = sd->pointAy[2].fX * sd->pointAy[0].fX + sd->pointAy[2].fY * sd->pointAy[0].fY;
                syA = sd->pointAy[2].fX * sd->pointAy[1].fX + sd->pointAy[2].fY * sd->pointAy[1].fY;
            }

            /* Direction from pose->yaw directly, NOT M[0]/M[1]: those equal
             * (cos(yaw)*cos(pitch), sin(yaw)*cos(pitch)), so their combined
             * length is |cos(pitch)| -- exactly zero when the car points
             * straight up/down. On a shallow ramp pitch never gets that
             * steep, but an extreme near-vertical launch collapses fx/fy to
             * ~0, degenerating the shadow quad's rotation basis to near-zero
             * size for as long as pitch stays near +-90 deg. Yaw alone is
             * always well-defined regardless of pitch. */
            static const float kToRad = (float)(2.0 * 3.14159265358979) / 16384.0f;
            float fx = cosf((float)pose->yaw * kToRad);
            float fy = sinf((float)pose->yaw * kToRad);
            float shadowMvp[16];
            if (havePointHeight) {
                /* SW lowers each shadow corner along the chunk's own Z axis
                 * onto the ground and draws it there (car.c 1386-1394, then
                 * 1436-1450), so its shadow lies in the chunk's XY plane
                 * around the car's projection (localX0, localY0) onto the
                 * ground. A world-horizontal quad at the car's own world X
                 * and Y is the same only when the chunk's Z axis is vertical.
                 * In a rolled chunk (a corkscrew) it sits beside or at the car
                 * instead: at a roll of 90 deg at the car's own height, so it
                 * falls with a car that drops off the road. The quad is built
                 * in the chunk frame instead: the yaw-only footprint around
                 * the projection, at the one measured height (SW measures each
                 * corner), mapped to world space by the chunk transform. */
                float fwdWorld[3] = { fx, fy, 0.0f }, fwdLocal[3];
                world_to_chunk(shadowChunk, fwdWorld, false, fwdLocal);
                float fwdLen = sqrtf(fwdLocal[0] * fwdLocal[0] + fwdLocal[1] * fwdLocal[1]);
                float lfx = 1.0f, lfy = 0.0f;  /* heading along the chunk's Z axis: use the chunk's X */
                if (fwdLen > 1e-3f) { lfx = fwdLocal[0] / fwdLen; lfy = fwdLocal[1] / fwdLen; }
                float footX[4], footY[4], corners[4][3];
                car_shadow_footprint(designIdx, footX, footY);
                for (int k = 0; k < 4; k++) {
                    corners[k][0] = localX0 + lfx * footX[k] - lfy * footY[k];
                    corners[k][1] = localY0 + lfy * footX[k] + lfx * footY[k];
                    corners[k][2] = pointHeight;
                }
                float Mlocal[16], Mchunk[16], Mworld[16];
                shadow_corner_matrix(Mlocal, corners);
                chunk_model_matrix(Mchunk, sd0);
                mat4_mul(Mworld, Mchunk, Mlocal);
                mat4_mul(shadowMvp, vp, Mworld);
                float centreLocal[3] = { localX0, localY0, pointHeight }, airCentre[3];
                chunk_to_world(shadowChunk, centreLocal, true, airCentre);
                apply_sink_pull(shadowMvp, airborne_shadow_pull_fraction(vp, airCentre));
                scene_render_gpu_queue_car_shadow_draw(scene,
                    vertBuf, mesh->indexBuf, mesh->atlas,
                    mesh->bodyIndexCount + GRHW_SHADOW_QUAD_INDICES,
                    GRHW_SHADOW_QUAD_INDICES, shadowMvp);
            } else {
                float Mshadow[16] = {0};
                Mshadow[ 0]= fx;            Mshadow[ 1]= fy;
                Mshadow[ 2]= sxA*fx + syA*fy;
                Mshadow[ 4]=-fy;            Mshadow[ 5]= fx;
                Mshadow[ 6]= sxA*(-fy) + syA*fx;
                Mshadow[10]=1.0f;
                Mshadow[12]=wx;             Mshadow[13]=wy;
                Mshadow[14]=groundZ - fZLow;
                Mshadow[15]=1.0f;

                mat4_mul(shadowMvp, vp, Mshadow);
                /* Fixed world pull at the shadow's ground point under the car
                 * (the quad's model Z is fZLow); see GRHW_AIRBORNE_SHADOW_PULL. */
                float airCentre[3] = { wx, wy, groundZ };
                apply_sink_pull(shadowMvp, airborne_shadow_pull_fraction(vp, airCentre));
                scene_render_gpu_queue_car_shadow_draw(scene,
                    vertBuf, mesh->indexBuf, mesh->atlas,
                    mesh->bodyIndexCount, GRHW_SHADOW_QUAD_INDICES, shadowMvp);
            }
        }
    }
}

/* ==========================================================================
 * Car name tag overlay (GPU mode)
 *
 * Mirrors the name-tag block from car.c's DisplayCarWithPose, using the same
 * globals and projection formula. Must be called AFTER game_render_hw_draw_car
 * and BEFORE NamesLeft is decremented for this car.
 * ========================================================================== */
void game_render_hw_draw_car_name_tag(int carIdx, const GameRenderCarPose *pose, int viewSlot)
{
    if (!names_on) return;
    if (NamesLeft >= 16 || NamesLeft < -2) return;
    if (replaytype == 2) return;
    if (winner_mode) return;
    if (intro) return;
    if (viewSlot < 0 || viewSlot >= GAME_RENDER_HW_MAX_VIEW_SLOTS) viewSlot = 0;

    tCar *pCar = &Car[carIdx];
    if (pCar->byStatusFlags & 2) { s_tagScrX[viewSlot][carIdx] = -1; s_tagScrY[viewSlot][carIdx] = -1; return; }
    if (!(names_on == 1 || (names_on == 2 && human_control[pCar->iDriverIdx])  || (names_on == 3 && !human_control[pCar->iDriverIdx]) )) return; // scf32
    
    int carDesignIndex = pCar->byCarDesignIdx;
    float fHitboxZ = CarBox.hitboxAy[carDesignIndex][4].fZ;

    int iCurrChunk = pCar->nCurrChunk;
    const float *p = (iCurrChunk >= 0 && iCurrChunk < MAX_TRACK_CHUNKS)
                     ? (const float *)localdata[iCurrChunk].pointAy : NULL;

    /* scrX: project bounding-box centre-top so the label stays centred over
     * the car regardless of yaw (no wobble as the car rotates).
     *
     * Matches car.c:2068-2072 (SW's own name-tag placement): offset from the
     * car's actual position by fHitboxZ along the car's own LOCAL Z axis,
     * rotated into the same frame by the car's full orientation matrix --
     * NOT a flat "add hitbox height" like the old `fHitboxZ - fZLowTag +
     * pose->position.fZ` formula used, which double-counted when the car
     * rests on its roof: pose->position.fZ is already referenced from
     * whichever hitbox point is touching down (see [[project_car_shadow]]),
     * so adding the full hitbox height again on top sent the tag way above
     * the car. Rotating by the car's own matrix instead means an inverted
     * car's local +Z point naturally maps close to world-down, landing the
     * tag right back near the visible (now-flipped) car -- exactly like SW. */
    /* Same camera-lean/motion offsets game_render_hw_draw_car applies to the
     * car body mesh (car.c:1111-1113) -- omitting them barely matters for a
     * car far away, but the resulting rotation error scales with proximity,
     * so a nearby car's tag visibly drifts from its actual position without
     * this (confirmed: only noticeable for cars close to the camera, in
     * either player's view in 2-player mode -- AI-only single-player rarely
     * puts another car's tag this close in frame). */
    GameRenderCarPose adjPose = *pose;
    adjPose.yaw   = (pose->yaw
                     + (int)(int16)Car[carIdx].iYawMotion) & 0x3FFF;
    adjPose.pitch = (pose->pitch
                     + Car[carIdx].iPitchCameraOffset
                     + Car[carIdx].iPitchMotion
                     + Car[carIdx].iPitchDynamicOffset) & 0x3FFF;
    adjPose.roll  = (pose->roll
                     + Car[carIdx].iRollCameraOffset
                     + Car[carIdx].iRollMotion
                     + Car[carIdx].iRollDynamicOffset) & 0x3FFF;

    float Mrot[16];
    car_model_matrix(Mrot, &adjPose);
    float fCX = pose->position.fX + fHitboxZ * Mrot[8];
    float fCY = pose->position.fY + fHitboxZ * Mrot[9];
    float fCZ_tag = pose->position.fZ + fHitboxZ * Mrot[10];
    float wX0, wY0, wZ0;
    if (!p) { wX0 = fCX; wY0 = fCY; wZ0 = fCZ_tag; }
    else {
        wX0 = p[0]*fCX + p[1]*fCY + p[2]*fCZ_tag - p[9];
        wY0 = p[3]*fCX + p[4]*fCY + p[5]*fCZ_tag - p[10];
        wZ0 = p[6]*fCX + p[7]*fCY + p[8]*fCZ_tag - p[11];
    }
    double dX0 = wX0-viewx, dY0 = wY0-viewy, dZ0 = wZ0-viewz;
    double fVX0 = dX0*vk1 + dY0*vk4 + dZ0*vk7;
    double fVY0 = dX0*vk2 + dY0*vk5 + dZ0*vk8;
    double fCamZ0 = dX0*vk3 + dY0*vk6 + dZ0*vk9;
    if (fCamZ0 <= 0.0) {
        /* Car behind camera -- not visible this frame. Reset the smoothing
         * state instead of leaving it frozen at its last value: otherwise,
         * when the car comes back into view, the EMA blends from that stale
         * position toward the real one over several frames instead of
         * popping in fresh, which reads as the tag "sliding in" from the
         * edge of the screen. */
        s_tagScrX[viewSlot][carIdx] = -1;
        s_tagScrY[viewSlot][carIdx] = -1;
        return;
    }
    double fClZ0 = fCamZ0 < 80.0 ? 80.0 : fCamZ0;
    int scrX = hw_d2i((double)VIEWDIST * fVX0 / fClZ0 + xbase) * scr_size >> 6;

    /* Smooth scrX with an EMA (K=4), same treatment as scrY below -- raw 1/z
     * projection noise shows up on X too (most visibly for distant cars, where
     * a small world-space wobble maps to a disproportionate screen-space swing),
     * and unlike scrY this had no smoothing at all before, so it jumped frame to
     * frame. Reset instantly on large deltas (car first appearing, large jump). */
    {
        int prev = s_tagScrX[viewSlot][carIdx];
        int delta = (prev < 0) ? (winw + 1) : (scrX - prev);
        if (delta < 0) delta = -delta;
        if (prev < 0 || delta > winw / 4)
            s_tagScrX[viewSlot][carIdx] = scrX;
        else
            s_tagScrX[viewSlot][carIdx] = (3 * prev + scrX + 2) / 4;
        scrX = s_tagScrX[viewSlot][carIdx];
    }

    /* scrY from same centre-top point as scrX.  The old approach scanned four
     * hitbox corners and took the highest-projecting one; as the car rotates
     * different corners win, producing visible Y jitter.  The centre point is
     * yaw-independent, but residual 1/z noise still needs the EMA below. */
    double sY0 = (double)VIEWDIST * fVY0 / fClZ0 + ybase;
    int scrY = (scr_size * (199 - hw_d2i(sY0))) >> 6;

    /* Smooth scrY with an EMA (K=4) to suppress residual 1/z noise.  Reset
     * instantly on large deltas (car first appearing, large jump). */
    {
        int prev = s_tagScrY[viewSlot][carIdx];
        int delta = (prev < 0) ? (winh + 1) : (scrY - prev);
        if (delta < 0) delta = -delta;
        if (prev < 0 || delta > winh / 4)
            s_tagScrY[viewSlot][carIdx] = scrY;
        else
            s_tagScrY[viewSlot][carIdx] = (3 * prev + scrY + 2) / 4;
        scrY = s_tagScrY[viewSlot][carIdx];
    }

    /* Real GPU billboard from here on: a screen-space, depth-tested quad (the
     * same mechanism smoke/particle quads already use -- scene_render_gpu_
     * screen_quad_textured/flat + set_particle_ndcz), NOT the old flat
     * scrbuf-HUD text draw. SW's own name tags have no depth/occlusion
     * concept at all (matches DisplayCarWithPose, car.c ~2061-2147), so real
     * occlusion behind walls is a GPU-only enhancement, not a SW-parity fix
     * -- but unlike an earlier CPU depth-readback attempt at the same thing,
     * this gets real hardware depth testing with no staleness/sync risk,
     * since it's just another queued draw in the same per-view pass cars/
     * signs/trees already use (so 2P/mirror "for free" too). */
    SceneRendererGPU *gpu = game_render_get_gpu(g_pGameRenderer);
    SDL_GPUDevice *device = game_render_get_device(g_pGameRenderer);
    if (!gpu || !device) return;

    /* Build label string: "NAME (POS)". */
    char tagLabel[32];
    if (pCar->byRacePosition < racers - 1 || racers == 1)
        sprintf(tagLabel, "%s (%s)", driver_names[carIdx],
                &language_buffer[64 * pCar->byRacePosition + 384]);
    else
        sprintf(tagLabel, "%s (%s)", driver_names[carIdx], &language_buffer[1344]);

    if (!ensure_tag_label_texture(device, tagLabel, &s_tagLabelCache[carIdx]))
        return;
    int texW = s_tagLabelCache[carIdx].texW;
    int texH = s_tagLabelCache[carIdx].texH;

    /* Text's TOP edge sits at a fixed scrY-16 offset (matches the old
     * iDisplayY = scrY - 16 convention exactly -- that -16 is a fixed margin
     * above the anchor, not "the text is 16px tall"), extending down by the
     * label's own real height; the triangle marker below occupies scrY-7 to
     * scrY-1, so this leaves the same gap between text and triangle the old
     * SW-drawn text had. Centred horizontally on scrX -- no mirror-direction
     * handling needed here (unlike the old mini_prt_string_rev asymmetric
     * left/right-edge anchor) since a centred quad doesn't care which way
     * text used to be drawn; mirror is instead handled below as a genuine
     * horizontal flip of the quad itself, so the text still reads correctly
     * in the rearview mirror's flipped camera. */
    float leftOff = -(float)(texW / 2), rightOff = leftOff + (float)texW;
    float topOff  = -16.0f,             bottomOff = topOff + (float)texH;
    if (scrX + rightOff <= 0 || scrX + leftOff >= winw
        || scrY + bottomOff <= 0 || scrY + topOff >= winh)
        return;

    float zF = SCENE_GPU_FAR / (SCENE_GPU_FAR - SCENE_GPU_NEAR);
    float zB = -(SCENE_GPU_FAR * SCENE_GPU_NEAR) / (SCENE_GPU_FAR - SCENE_GPU_NEAR);
    float tagDepth = zF + zB / (float)fCamZ0;

    /* Project each corner from an offset in the SAME camera-space coordinates
     * (fVX0/fVY0/fClZ0) the anchor itself was derived from, inverting exactly
     * the SW scrX/scrY pixel formulas above, then through scene_render_gpu_
     * project_to_ndc -- NOT a scrX/winw-based NDC conversion (see that
     * function's comment for why that breaks in "Render Scale (native)"
     * mode: the pixel-space intermediate bakes in the SW-implied FOV, which
     * only matches the GPU's actual FOV when the GPU viewport isn't
     * independently widened). pixToFv converts a FINAL screen-pixel offset
     * (texW/texH and the fixed triangle offsets below, all in real output-
     * pixel units) into a camera-space X/Y offset at this point's depth; Y is
     * negated since screen-down is -fV.y. The scrX/scrY formulas above have
     * an extra "* scr_size >> 6" beyond the raw VIEWDIST*fV/fClZ0 term this
     * inverts, so a FINAL-pixel delta needs an extra 64/scr_size factor to
     * convert to the same "raw" units first (that factor happens to cancel
     * back out against fovX/fovY's own scr_size dependence inside
     * project_to_ndc, so the net result is correct at every scr_size). */
    double pixToFv = (64.0 / (double)scr_size) * (fClZ0 / (double)VIEWDIST);
    float ndcX[4], ndcY[4], tNdcX[4], tNdcY[4];
    /* v0=top-right, v1=top-left, v2=bottom-left, v3=bottom-right normally;
     * mirror swaps v0<->v1 and v2<->v3, same flip trick used elsewhere in
     * this file's GPU code (game_render.c's picture-quad flipH). */
    float dx4[4], dy4[4];
    if (mirror) {
        dx4[0]=leftOff;  dy4[0]=topOff;    dx4[1]=rightOff; dy4[1]=topOff;
        dx4[2]=rightOff; dy4[2]=bottomOff; dx4[3]=leftOff;  dy4[3]=bottomOff;
    } else {
        dx4[0]=rightOff; dy4[0]=topOff;    dx4[1]=leftOff;  dy4[1]=topOff;
        dx4[2]=leftOff;  dy4[2]=bottomOff; dx4[3]=rightOff; dy4[3]=bottomOff;
    }
    for (int i = 0; i < 4; i++) {
        double cFVX = fVX0 + (double)dx4[i] * pixToFv;
        double cFVY = fVY0 - (double)dy4[i] * pixToFv;
        scene_render_gpu_project_to_ndc(gpu, cFVX, cFVY, fClZ0, &ndcX[i], &ndcY[i]);
    }
    scene_render_gpu_set_particle_ndcz(gpu, tagDepth);
    scene_render_gpu_screen_quad_textured(gpu, ndcX, ndcY, s_tagLabelCache[carIdx].tex,
                                          1.0f, 1.0f, 1.0f, 1.0f);

    /* Coloured downward-pointing triangle above car, same depth as the text. */
    float ttx4[4] = { 6.0f, -5.0f, 0.0f, 6.0f };
    float tty4[4] = { -7.0f, -7.0f, -1.0f, -7.0f };
    for (int i = 0; i < 4; i++) {
        double cFVX = fVX0 + (double)ttx4[i] * pixToFv;
        double cFVY = fVY0 - (double)tty4[i] * pixToFv;
        scene_render_gpu_project_to_ndc(gpu, cFVX, cFVY, fClZ0, &tNdcX[i], &tNdcY[i]);
    }
    /* Textured (not flat) so this survives 2-player mode -- see
     * scene_render_gpu_get_flat_color_texture's comment: flat-particle quads
     * draw as a whole batch before textured ones regardless of queue order,
     * and each player's composited view is itself an opaque textured quad
     * that would otherwise paint right over a flat triangle queued earlier. */
    SDL_GPUTexture *teamTex = scene_render_gpu_get_flat_color_texture(gpu, (uint8)team_col[carDesignIndex]);
    if (teamTex) {
        scene_render_gpu_set_particle_ndcz(gpu, tagDepth);
        scene_render_gpu_screen_quad_textured(gpu, tNdcX, tNdcY, teamTex, 1.0f, 1.0f, 1.0f, 1.0f);
    }
}

/* ==========================================================================
 * Car smoke, fire and explosion particles (GPU mode)
 * ========================================================================== */

/* Extra GPU depth bias for MAYTE's nitro flame specifically (on top of the
 * general 0.000002f rounding bias below) -- tuned live via debug-overlay
 * slider against the car body it sits closest to. */
#define MAYTE_FLAME_DEPTH_BIAS 0.0001f

/* Queues one particle quad on the GPU the way game_render_quad_screen's GPU
 * branch does for a quad without a palette remap: colour from the palette
 * entry in the low byte, alpha 0.5 with SURFACE_FLAG_TRANSPARENT, the
 * particle tile of texture slot 18 with SURFACE_FLAG_APPLY_TEXTURE, and flat
 * colour when that flag is clear or the tile is missing. Uses the particle
 * depth set right before it. */
static void queue_smoke_quad(SceneRendererGPU *gpu, int surf,
                             const float ndcX[4], const float ndcY[4])
{
    const tColor *c = &palette[surf & 0xFF];
    float cr = (float)c->byR / 63.0f;
    float cg = (float)c->byG / 63.0f;
    float cb = (float)c->byB / 63.0f;
    float ca = (surf & SURFACE_FLAG_TRANSPARENT) ? 0.5f : 1.0f;
    if ((surf & SURFACE_FLAG_APPLY_TEXTURE) != 0
        && game_render_get_texture_handle(g_pGameRenderer, 18) != TEXTURE_HANDLE_INVALID) {
        SDL_GPUTexture *tex = scene_render_gpu_get_particle_tile_texture(
            gpu, 18, surf & SURFACE_MASK_TEXTURE_INDEX);
        if (tex && scene_render_gpu_screen_quad_textured(gpu, ndcX, ndcY, tex, cr, cg, cb, ca))
            return;
    }
    scene_render_gpu_screen_quad_flat(gpu, ndcX, ndcY, cr, cg, cb, ca);
}

/* View depth at which a particle is depth-tested. SW draws a car and its
 * particles as one object in the track's painter order, so world geometry
 * covers a particle exactly when it covers the car; the particle's own depth
 * only orders it against the car's own polygons (car.c DisplayCarWithPose,
 * CarZOrder). Clamping the depth to the drawn body's view-depth span comes
 * close to that rule against walls (SW decides per wall piece, the depth test
 * per pixel, so wall pixels inside the span still compare with the particle's
 * own depth) and keeps the order against the body. Explosions
 * (type 2) are tested at the body's nearest corner: SW sorts them in front of
 * every polygon of their car (CarZOrder key minus 32768). The body's sink pull
 * scales the result like it scales the body. Without a span (body not drawn)
 * the particle's own depth is used. */
static float smoke_test_depth(const GRHWSmokeSpan *span, float camZ, bool explosion)
{
    if (!span->valid) return camZ;
    float nearZ = span->minZ > SCENE_GPU_NEAR ? span->minZ : SCENE_GPU_NEAR;
    float farZ  = span->maxZ > nearZ ? span->maxZ : nearZ;
    float z = camZ;
    if (explosion || z < nearZ) z = nearZ;
    else if (z > farZ)          z = farZ;
    return z * (1.0f - span->pullFraction);
}

/* GPU depth for a view depth, matching the perspective formula in build_mvp.
 * Tiny forward bias covers CPU vs GPU float rounding (a few ULPs).
 * Keep it minimal so crash-smoke at wall depth doesn't bleed through.
 * MAYTE's nitro flame sits low and close to the car body -- the tiny bias
 * above isn't quite enough to keep it from being clipped by the car's own
 * mesh on the GPU path (SW's own depth-sort doesn't have this issue). */
static float smoke_ndc_depth(float z, bool mayte)
{
    float ndcZ = (z - SCENE_GPU_NEAR) * (SCENE_GPU_FAR / (SCENE_GPU_FAR - SCENE_GPU_NEAR)) / z;
    ndcZ -= 0.000002f;
    if (mayte)
        ndcZ -= MAYTE_FLAME_DEPTH_BIAS;
    if (ndcZ < 0.0f) ndcZ = 0.0f;
    return ndcZ;
}

/* One live particle of a car in front of the near plane: its CarSpray slot,
 * camera-space centre and SW draw-order key. */
typedef struct {
    int   slot;
    float vx, vy, camZ;
    float key;
} GRHWSmokeItem;

/* Draw smoke/spray particles for a car using proper 3D perspective projection.
 * In the SW path this is handled inside DisplayCarWithPose (car.c ~1762).
 * In GPU mode DisplayCarWithPose does not run, so we call this separately. */
void game_render_hw_draw_car_smoke(GameRendererHardware *r, int carIdx,
                                   const GameRenderCarPose *pose)
{
    tCar *pCar = &Car[carIdx];
    bool mayte = pCar->byCarDesignIdx == CAR_DESIGN_MAYTE;

    /* The span game_render_hw_draw_car just recorded for this car's body in
     * this view; used once. */
    GRHWSmokeSpan span = { 0 };
    if (r && carIdx >= 0 && carIdx < GAME_RENDER_HW_NUM_CARS) {
        span = r->smokeSpan[carIdx];
        r->smokeSpan[carIdx].valid = false;
    }

    int iMotionX = 0, iMotionY = 0, iMotionZ = 0;
    if (pCar->nCurrChunk != -1 && !paused) {
        iMotionX = pCar->iRollMotion;
        iMotionY = pCar->iPitchMotion;
        iMotionZ = pCar->iYawMotion;
    }
    int iRoll     = (pCar->iRollCameraOffset + iMotionX + pose->roll  + pCar->iRollDynamicOffset) & 0x3FFF;
    int iYawAngle = ((int16)iMotionZ + pose->yaw)   & 0x3FFF;
    int iPitch    = ((uint16)pCar->iPitchCameraOffset + (uint16)(int16)iMotionY
                   + (uint16)pCar->iPitchDynamicOffset + (uint16)pose->pitch) & 0x3FFF;

    float fRotMat00 = tcos[iYawAngle] * tcos[iPitch];
    float fRotMat01 = tsin[iYawAngle] * tcos[iPitch];
    float fRotMat02 = tsin[iPitch];
    float fRotMat10 = (float)tcos[iYawAngle] * fRotMat02 * tsin[iRoll] - tsin[iYawAngle] * tcos[iRoll];
    float fRotMat11 = -tsin[iYawAngle] * fRotMat02 * tcos[iRoll] + tcos[iYawAngle] * tsin[iRoll];
    float fRotMat12 = tsin[iYawAngle] * fRotMat02 * tsin[iRoll] + tcos[iYawAngle] * tcos[iRoll];
    float fRotMat20 = -(float)tcos[iYawAngle] * fRotMat02 * tcos[iRoll] - tsin[iYawAngle] * tsin[iRoll];
    float fRotMat21 = -tsin[iRoll] * tcos[iPitch];
    float fRotMat22 = (float)(tcos[iPitch] * tcos[iRoll]);

    float fCarPosX = pose->position.fX;
    float fCarPosY = pose->position.fY;
    float fCarPosZ = pose->position.fZ;

    int iCurrChunk = pCar->nCurrChunk;
    float *pChunk = (iCurrChunk >= 0 && iCurrChunk < TRAK_LEN) ? (float *)&localdata[iCurrChunk] : NULL;

    tCarSpray *pSprayArray = CarSpray[carIdx];

    /* In split view game_render_quad_screen sends particles to the SW overlay,
     * which needs SW pixel positions. Otherwise the corners are projected
     * from camera space with the scene's own projection (as the name tags
     * are), so particles stay on their car in "(native)" render scale, in the
     * mirrors and with the FOV setting, where the SW pixel projection
     * (winw/winh) differs from the GPU viewport. */
    SceneRendererGPU *gpu = game_render_is_split_screen(g_pGameRenderer)
                            ? NULL : game_render_get_gpu(g_pGameRenderer);
    /* Camera units per final screen pixel at view depth 1: the SW pixel
     * formula (VIEWDIST * x / z * scr_size / 64) inverted, as in the name tags.
     * Multiplied by a view depth it turns a SW pixel size into a camera-space
     * size at that depth. */
    double pixToFv = (64.0 / (double)scr_size) / (double)VIEWDIST;

    /* Camera-space centre of every live particle in front of the near plane,
     * kept in draw order: back to front by SW's CarZOrder key (view depth,
     * minus 32768 for explosions so they come last), as DisplayCarWithPose
     * sorts them (carZcmp). Equal keys keep slot order. Particles write no
     * depth on the GPU, so this order decides how one car's tiles overlap. */
    GRHWSmokeItem items[32];
    int itemCount = 0;
    for (int i = 0; i < 32; i++) {
        tCarSpray *p = &pSprayArray[i];
        if (p->iLifeTime <= 0) continue;

        float px = p->position.fX, py = p->position.fY, pz = p->position.fZ;

        float wx = px * fRotMat00 + py * fRotMat10 + pz * fRotMat20 + fCarPosX;
        float wy = px * fRotMat01 + py * fRotMat12 + pz * fRotMat11 + fCarPosY;
        float wz = px * fRotMat02 + py * fRotMat21 + pz * fRotMat22 + fCarPosZ;

        if (pChunk) {
            float iwx = wx, iwy = wy, iwz = wz;
            wx = (float)(pChunk[1] * iwy + pChunk[0] * iwx + pChunk[2] * iwz - pChunk[9]);
            wy = pChunk[3] * iwx + pChunk[4] * iwy + pChunk[5] * iwz - pChunk[10];
            wz = (float)(pChunk[6] * iwx + pChunk[7] * iwy + pChunk[8] * iwz - pChunk[11]);
        }

        float dx = wx - viewx, dy = wy - viewy, dz = wz - viewz;
        float vx = (float)(dx * vk1 + dy * vk4 + dz * vk7);
        float vy = (float)(dx * vk2 + dy * vk5 + dz * vk8);
        float camZ = (float)(dx * vk3 + dy * vk6 + dz * vk9);
        if (camZ <= SCENE_GPU_NEAR) continue;

        GRHWSmokeItem item = { i, vx, vy, camZ,
                               (uint8)p->iType == 2 ? camZ + -32768.0f : camZ };
        int at = itemCount++;
        while (at > 0 && items[at - 1].key < item.key) {
            items[at] = items[at - 1];
            at--;
        }
        items[at] = item;
    }

    for (int n = 0; n < itemCount; n++) {
        tCarSpray *p = &pSprayArray[items[n].slot];
        float px = p->position.fX, py = p->position.fY, pz = p->position.fZ;
        float vx = items[n].vx, vy = items[n].vy, camZ = items[n].camZ;

        float invZ = 1.0f / camZ;
        int sx = hw_d2i((double)VIEWDIST * vx * invZ + xbase) * scr_size >> 6;
        int sy = (scr_size * (199 - hw_d2i((double)VIEWDIST * vy * invZ + ybase))) >> 6;

        float gndcZ = smoke_ndc_depth(smoke_test_depth(&span, camZ, (uint8)p->iType == 2), mayte);

        float ndcX[4], ndcY[4];
        if ((uint8)p->iType == 1) {
            float vx2 = px + p->velocity.fX, vy2 = py + p->velocity.fY, vz2 = pz + p->velocity.fZ;
            float wx2 = vx2 * fRotMat00 + vy2 * fRotMat10 + vz2 * fRotMat20 + fCarPosX;
            float wy2 = vx2 * fRotMat01 + vy2 * fRotMat12 + vz2 * fRotMat11 + fCarPosY;
            float wz2 = vx2 * fRotMat02 + vy2 * fRotMat21 + vz2 * fRotMat22 + fCarPosZ;
            if (pChunk) {
                float iwx = wx2, iwy = wy2, iwz = wz2;
                wx2 = (float)(pChunk[1] * iwy + pChunk[0] * iwx + pChunk[2] * iwz - pChunk[9]);
                wy2 = pChunk[3] * iwx + pChunk[4] * iwy + pChunk[5] * iwz - pChunk[10];
                wz2 = (float)(pChunk[6] * iwx + pChunk[7] * iwy + pChunk[8] * iwz - pChunk[11]);
            }
            float dx2 = wx2 - viewx, dy2 = wy2 - viewy, dz2 = wz2 - viewz;
            float svx = (float)(dx2 * vk1 + dy2 * vk4 + dz2 * vk7);
            float svy = (float)(dx2 * vk2 + dy2 * vk5 + dz2 * vk8);
            float camZ2 = (float)(dx2 * vk3 + dy2 * vk6 + dz2 * vk9);
            float clamp2 = camZ2 < SCENE_GPU_NEAR ? SCENE_GPU_NEAR : camZ2;
            float invZ2 = 1.0f / clamp2;

            int iTemp = (scr_size * hw_d2i((double)VIEWDIST * p->fSize * invZ)) >> 6;
            uint32 surf = p->iColor | SURFACE_FLAG_FLIP_BACKFACE;
            if (!gpu) {
                int sx2 = hw_d2i((double)VIEWDIST * svx * invZ2 + xbase) * scr_size >> 6;
                int sy2 = (scr_size * (199 - hw_d2i((double)VIEWDIST * svy * invZ2 + ybase))) >> 6;
                CarPol.iSurfaceType  = surf;
                CarPol.uiNumVerts    = 4;
                CarPol.vertices[0].x = sx2 + iTemp; CarPol.vertices[0].y = sy2;
                CarPol.vertices[1].x = sx2 - iTemp; CarPol.vertices[1].y = sy2;
                CarPol.vertices[2].x = sx  - iTemp; CarPol.vertices[2].y = sy;
                CarPol.vertices[3].x = sx  + iTemp; CarPol.vertices[3].y = sy;
                if ((surf & SURFACE_FLAG_APPLY_TEXTURE) == 0)
                    game_render_quad_screen(g_pGameRenderer, &CarPol, TEXTURE_HANDLE_INVALID, NULL);
                else
                    game_render_quad_screen(g_pGameRenderer, &CarPol, game_render_get_texture_handle(g_pGameRenderer, 18), NULL);
                continue;
            }

            /* Tail corners at clamp2, head corners at camZ. The half width is
             * iTemp screen pixels at both ends, as in SW. */
            double wTail = (double)iTemp * pixToFv * (double)clamp2;
            double wHead = (double)iTemp * pixToFv * (double)camZ;
            scene_render_gpu_project_to_ndc(gpu, (double)svx + wTail, svy, clamp2, &ndcX[0], &ndcY[0]);
            scene_render_gpu_project_to_ndc(gpu, (double)svx - wTail, svy, clamp2, &ndcX[1], &ndcY[1]);
            scene_render_gpu_project_to_ndc(gpu, (double)vx  - wHead, vy,  camZ,   &ndcX[2], &ndcY[2]);
            scene_render_gpu_project_to_ndc(gpu, (double)vx  + wHead, vy,  camZ,   &ndcX[3], &ndcY[3]);

            scene_render_gpu_set_particle_ndcz(gpu, gndcZ);
            /* v0,v1 are at the tail (camZ2); v2,v3 are at the head (camZ).
             * Supply per-vertex depth so the GPU interpolates Z across the quad
             * instead of using the head's flat depth for the whole trail. */
            if (camZ2 > SCENE_GPU_NEAR) {
                float tailNdcZ = smoke_ndc_depth(smoke_test_depth(&span, camZ2, false), mayte);
                const float ndcZv[4] = {tailNdcZ, tailNdcZ, gndcZ, gndcZ};
                scene_render_gpu_set_particle_ndcz_pervertex(gpu, ndcZv);
            }
            queue_smoke_quad(gpu, (int)surf, ndcX, ndcY);
        } else {
            float proj = (double)VIEWDIST * p->fSize * invZ;
            int iSize = hw_d2i(proj);
            if (iSize <= 0 || iSize >= 100) continue;
            int scSize = (scr_size * iSize) >> 6;
            if (!gpu) {
                CarPol.iSurfaceType  = p->iColor;
                CarPol.uiNumVerts    = 4;
                CarPol.vertices[0].x = sx + scSize; CarPol.vertices[0].y = sy - scSize;
                CarPol.vertices[1].x = sx - scSize; CarPol.vertices[1].y = sy - scSize;
                CarPol.vertices[2].x = sx - scSize; CarPol.vertices[2].y = sy + scSize;
                CarPol.vertices[3].x = sx + scSize; CarPol.vertices[3].y = sy + scSize;
                if ((CarPol.iSurfaceType & SURFACE_FLAG_APPLY_TEXTURE) == 0)
                    game_render_quad_screen(g_pGameRenderer, &CarPol, TEXTURE_HANDLE_INVALID, NULL);
                else
                    game_render_quad_screen(g_pGameRenderer, &CarPol, game_render_get_texture_handle(g_pGameRenderer, 18), NULL);
                continue;
            }

            /* Half size of scSize screen pixels, as in SW; screen up is +vy. */
            double half = (double)scSize * pixToFv * (double)camZ;
            scene_render_gpu_project_to_ndc(gpu, (double)vx + half, (double)vy + half, camZ, &ndcX[0], &ndcY[0]);
            scene_render_gpu_project_to_ndc(gpu, (double)vx - half, (double)vy + half, camZ, &ndcX[1], &ndcY[1]);
            scene_render_gpu_project_to_ndc(gpu, (double)vx - half, (double)vy - half, camZ, &ndcX[2], &ndcY[2]);
            scene_render_gpu_project_to_ndc(gpu, (double)vx + half, (double)vy - half, camZ, &ndcX[3], &ndcY[3]);
            scene_render_gpu_set_particle_ndcz(gpu, gndcZ);
            queue_smoke_quad(gpu, p->iColor, ndcX, ndcY);
        }
    }
}


void game_render_hw_draw_fps_overlay(void)
{
    if (g_iFpsDisplay == 0 || !scrbuf) return;

    static Uint64 s_lastTick = 0;
    static float  s_avgMs    = 0.0f;

    Uint64 now  = SDL_GetPerformanceCounter();
    Uint64 freq = SDL_GetPerformanceFrequency();
    if (s_lastTick > 0 && freq > 0) {
        float ms = (float)((double)(now - s_lastTick) * 1000.0 / (double)freq);
        if (ms > 0.1f && ms < 2000.0f)
            s_avgMs = (s_avgMs > 0.0f) ? (0.9f * s_avgMs + 0.1f * ms) : ms;
    }
    s_lastTick = now;

    if (s_avgMs <= 0.0f) return;

    char buf[16];
    sprintf(buf, "%.0f FPS", 1000.0f / s_avgMs);

    int textW = 0;
    for (int i = 0; buf[i]; i++) textW += 5;
    const int textH = 7;
    const int margin = 4;

    int x, y;
    switch (g_iFpsDisplay) {
        default:
        case 1: x = margin;               y = margin;                    break;
        case 2: x = winw - textW - margin; y = margin;                    break;
        case 3: x = margin;               y = winh - textH - margin;     break;
        case 4: x = winw - textW - margin; y = winh - textH - margin;    break;
    }

    /* In 2-player split screen this runs after winw/winh are restored to the
     * FULL window size, so all four corners land inside one player's own
     * half at exactly the corner their own per-half HUD (lap list/current
     * lap top corners, minimap/speed-gear bottom corners) already occupies.
     * Every corner collides with something, so keep the requested top/bottom
     * choice but force horizontal centering, which every per-half HUD
     * element leaves clear. */
    if (player_type == 2)
        x = (winw - textW) / 2;

    if (x < 0 || y < 0 || x + textW > winw || y + textH > winh) return;

    uint8 *prevScreenPointer = screen_pointer;
    int    prevScrSize       = scr_size;
    screen_pointer = scrbuf;
    scr_size       = 64;
    mini_prt_string(rev_vga[0], buf, x, y);
    scr_size       = prevScrSize;
    screen_pointer = prevScreenPointer;
}
