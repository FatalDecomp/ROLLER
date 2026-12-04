/* Debug tools of the GPU scene renderer: the right-click surface pick (PICK,
 * PICK-UV and PICK-PNG log lines, pick outline), the surface labels, the
 * surface/UV log with its texture UV map, the PAIR-MISS log and the Render
 * Stats log. Nothing in this file changes what is drawn. */

#include "scene_render_gpu_internal.h"
#include "roller.h"               /* debug switches: g_bSurfaceLog, g_pendingClickQuery, ... */
#include "png_writer.h"           /* RollerWriteRgbaPng -- "Pick Textures as PNG" debug export */
#include <SDL3/SDL.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdbool.h>

/* --------------------------------------------------------------------------
 * Texture UV map
 *
 * A global key→list map for comparing quad UV/XYZ data between GPU mode and
 * split-screen mode.  Key = SceneTextureHandle (int).  Enable by setting
 * Populated whenever g_bSurfaceLog is true. Call texture_uv_map_dump() to
 * print all collected entries, texture_uv_map_reset() to clear.
 * Only scene_gpu_debug_surface_uv_log records into the map (it carries the most data).
 * -------------------------------------------------------------------------- */
typedef struct {
    char     type[8];
    int      texId;
    int      surfIdx;
    uint32   surfaceFlags;
    bool     flipV, efV, efH;
    bool     pair03Left, row01Bot;
    float    cu0, cv0, cv2, bcross;
    float    v0[3], v2[3];
    float    sY[4];
} TexUVEntry;

#define TEX_UV_MAX_KEYS    64
#define TEX_UV_MAX_ENTRIES 256

typedef struct {
    int        texId;
    int        count;
    TexUVEntry entries[TEX_UV_MAX_ENTRIES];
} TexUVBucket;

static TexUVBucket s_texUVMap[TEX_UV_MAX_KEYS];
static int         s_texUVMapKeys = 0;

void texture_uv_map_reset(void)
{
    SDL_memset(s_texUVMap, 0, sizeof(s_texUVMap));
    s_texUVMapKeys = 0;
}

void texture_uv_map_dump(int texId, bool splitScreen)
{
    if (texId < 0)
        SDL_Log("=== texture_uv_map: %d distinct texIds (filter=all) [%s] ===",
                s_texUVMapKeys, splitScreen ? "split-screen" : "hardware");
    else
        SDL_Log("=== texture_uv_map: %d distinct texIds (filter tex=%d) [%s] ===",
                s_texUVMapKeys, texId, splitScreen ? "split-screen" : "hardware");
    for (int b = 0; b < TEX_UV_MAX_KEYS; b++) {
        const TexUVBucket *bkt = &s_texUVMap[b];
        if (bkt->count == 0) continue;
        if (texId >= 0 && bkt->texId != texId) continue;
        for (int i = 0; i < bkt->count; i++) {
            const TexUVEntry *e = &bkt->entries[i];
            SDL_Log("%s tex=%d idx=%d sf=0x%X flipV=%d efV=%d efH=%d"
                    " p03L=%d row01Bot=%d cu0=%.3f cv0=%.3f cv2=%.3f bcross=%.3f"
                    " | v0=(%.1f,%.1f,%.1f) v2=(%.1f,%.1f,%.1f)"
                    " sY=(%.4f,%.4f,%.4f,%.4f)",
                    e->type, e->texId, e->surfIdx, e->surfaceFlags,
                    (int)e->flipV, (int)e->efV, (int)e->efH,
                    (int)e->pair03Left, (int)e->row01Bot,
                    (double)e->cu0, (double)e->cv0, (double)e->cv2,
                    (double)e->bcross,
                    (double)e->v0[0], (double)e->v0[1], (double)e->v0[2],
                    (double)e->v2[0], (double)e->v2[1], (double)e->v2[2],
                    (double)e->sY[0], (double)e->sY[1],
                    (double)e->sY[2], (double)e->sY[3]);
        }
    }
    SDL_Log("=== end texture_uv_map ===");
}

static void texture_uv_log(const char *type, int surfIdx, int surfaceFlags,
                            bool flipV, bool efV, bool efH, const char *extra)
{
    if (!g_bSurfaceLog) return;
    if (g_iSurfaceLogId < -1) return;
    if (g_iSurfaceLogId >= 0 && surfIdx != g_iSurfaceLogId) return;
    /* Only throttle when logging every surface (id == -1) -- that can be
     * thousands of calls/frame. Once narrowed to one specific id, the
     * throttle actively hides the exact instance being investigated: it's a
     * fixed periodic sample, so a tile that's consistently queued in the
     * same relative order every frame can permanently miss every boundary
     * and never get logged at all. */
    if (g_iSurfaceLogId < 0) {
        static uint32 s_n = 0;
        if ((s_n++ & 0xFF) != 0) return;
    }
    SDL_Log("%s idx=%d sf=0x%X flipV=%d efV=%d efH=%d%s",
            type, surfIdx, surfaceFlags, (int)flipV, (int)efV, (int)efH, extra);
}

void scene_gpu_debug_surface_uv_log(SceneGPUUVDiag *diag,
                                    const char *type, int texId, int surfIdx, int surfaceFlags,
                                  bool flipV, bool efV, bool efH,
                                  bool pair03Left, bool row01Bot,
                                  float cu0, float cv0, float cv2, float bcross,
                                  float v0x, float v0y, float v0z,
                                  float v2x, float v2y, float v2z,
                                  float sY0, float sY1, float sY2, float sY3)
{
    if (diag) {
        diag->valid    = true;
        SDL_strlcpy(diag->type, type, sizeof(diag->type));
        diag->texId    = texId;
        diag->flipV    = flipV;
        diag->efV      = efV;
        diag->efH      = efH;
        diag->p03L     = pair03Left;
        diag->row01Bot = row01Bot;
        diag->cu0      = cu0;
        diag->cv0      = cv0;
        diag->cv2      = cv2;
        diag->bcross   = bcross;
    }

    char extra[192];
    SDL_snprintf(extra, sizeof(extra),
                 " tex=%d p03L=%d row01Bot=%d cu0=%.3f cv0=%.3f cv2=%.3f bcross=%.3f"
                 " | v0xyz=(%.1f,%.1f,%.1f) v2xyz=(%.1f,%.1f,%.1f)"
                 " sY01=(%.4f,%.4f) sY23=(%.4f,%.4f)",
                 texId, (int)pair03Left, (int)row01Bot,
                 (double)cu0, (double)cv0, (double)cv2, (double)bcross,
                 (double)v0x, (double)v0y, (double)v0z,
                 (double)v2x, (double)v2y, (double)v2z,
                 (double)sY0, (double)sY1, (double)sY2, (double)sY3);
    texture_uv_log(type, surfIdx, surfaceFlags, flipV, efV, efH, extra);

    if (!g_bSurfaceLog) return;
    /* Find or create a bucket for this texId. */
    TexUVBucket *bkt = NULL;
    for (int b = 0; b < s_texUVMapKeys; b++) {
        if (s_texUVMap[b].texId == texId) { bkt = &s_texUVMap[b]; break; }
    }
    if (!bkt && s_texUVMapKeys < TEX_UV_MAX_KEYS) {
        bkt = &s_texUVMap[s_texUVMapKeys++];
        bkt->texId = texId;
        bkt->count = 0;
    }
    if (!bkt) return;
    /* Dedup: skip if a quad with the same world position is already recorded.
     * Each tile has a unique v0 position, so this catches same-tile repeats
     * across multiple frames without discarding tiles that differ in UV. */
    for (int i = 0; i < bkt->count; i++) {
        const TexUVEntry *x = &bkt->entries[i];
        if (x->v0[0] == v0x && x->v0[1] == v0y && x->v0[2] == v0z) return;
    }
    if (bkt->count < TEX_UV_MAX_ENTRIES) {
        TexUVEntry *e = &bkt->entries[bkt->count++];
        SDL_strlcpy(e->type, type, sizeof(e->type));
        e->texId        = texId;
        e->surfIdx      = surfIdx;
        e->surfaceFlags = surfaceFlags;
        e->flipV        = flipV;   e->efV = efV;   e->efH = efH;
        e->pair03Left   = pair03Left; e->row01Bot = row01Bot;
        e->cu0 = cu0; e->cv0 = cv0; e->cv2 = cv2; e->bcross = bcross;
        e->v0[0] = v0x; e->v0[1] = v0y; e->v0[2] = v0z;
        e->v2[0] = v2x; e->v2[1] = v2y; e->v2[2] = v2z;
        e->sY[0] = sY0; e->sY[1] = sY1; e->sY[2] = sY2; e->sY[3] = sY3;
    }
}

/* --------------------------------------------------------------------------
 * Mouse surface-pick state
 * -------------------------------------------------------------------------- */
static bool s_pt_in_tri(float qx, float qy,
                         float ax, float ay, float bx, float by,
                         float cx, float cy)
{
    float d1 = (qx-bx)*(ay-by) - (ax-bx)*(qy-by);
    float d2 = (qx-cx)*(by-cy) - (bx-cx)*(qy-cy);
    float d3 = (qx-ax)*(cy-ay) - (cx-ax)*(qy-ay);
    return !((d1<0||d2<0||d3<0) && (d1>0||d2>0||d3>0));
}
static struct { bool active; int surfIdx; int surfaceFlags; char path[8]; float vZ;
                float v0x, v0y, v0z, v1x, v1y, v1z, v2x, v2y, v2z, v3x, v3y, v3z;
                bool uvValid; char uvType[16]; int uvTexId; bool flipV, efV, efH, p03L, row01Bot;
                float cu0, cv0, cv2, bcross; bool isFloorLike; bool wzRowBot, wzSpans; bool useRowDetect;
                int backwardsVal; float adjSum01, adjSum23; bool spansCC;
                float camX, camY, camZ;
                bool backTexApplied; float backDot; int backOrigIdx, backNewIdx;
                bool uWindingFlip; float uWindingArea;
                bool vSwap; float vNrmY;
                bool splitAValid; float splitArea012, splitArea023;
                float cv1, cv3;
                float onx[4], ony[4]; bool ovalid[4]; } s_clickHit;
static bool s_clickWasPending;

void scene_gpu_debug_begin_frame(void)
{
    debug_overlay_surface_labels_reset();
    s_clickHit.active = false;
    s_clickWasPending = g_pendingClickQuery;
}

SceneGPUUVDiag *scene_gpu_debug_uv_diag_begin(SceneGPUUVDiag *diag)
{
    if (!s_clickWasPending) return NULL;
    *diag = (SceneGPUUVDiag){0};
    diag->backOrigIdx = -1;
    diag->backNewIdx  = -1;
    diag->splitAValid = true;
    return diag;
}

void scene_gpu_debug_quad(SceneRendererGPU *r, const SceneRenderVertex verts[4],
                          int surfaceFlags, int surfIdx, const SceneGPUTextureSlot *slot,
                          bool isFlatColor, bool isWall, bool isCloud, bool isBuilding,
                          bool isSign, const SceneGPUUVDiag *diag)
{
    {
        const bool *_kb = SDL_GetKeyboardState(NULL);
        bool _showLabels = g_bSurfaceDebugViz
                        || (g_bShiftTextureIds
                            && (_kb[SDL_SCANCODE_LSHIFT] || _kb[SDL_SCANCODE_RSHIFT]));
        if ((_showLabels && !isCloud) || s_clickWasPending) {
            bool bIsPair = !isFlatColor && isWall && slot
                         && slot->pairTextures[surfIdx];
            const char *pPath = isFlatColor ? "flat"
                              : bIsPair     ? "pair"
                              : isCloud     ? "cloud"
                              : isBuilding  ? "bldg"
                              : isSign      ? "sign"
                              : isWall      ? "wall"
                              :               "gen";
            const float (*M)[3] = r->proj.view;
            int vpW = r->viewportW > 0 ? r->viewportW : 640;
            int vpH = r->viewportH > 0 ? r->viewportH : 400;
            float ss   = effective_screen_scale(r, vpH);
            float fovX = 2.0f * r->camera.fovScale * r->fovMultiplier * ss / (float)vpW;
            float fovY = 2.0f * r->camera.fovScale * r->fovMultiplier * ss / (float)vpH;
            /* Vertical center correction, matching build_mvp's shift_y exactly:
             * SW's horizon sits at ss*(199-centerY) screen rows from the top, not
             * necessarily at vpH/2. The simplified (1 - fovY*vY/vZ)*0.5 formula
             * below implicitly assumes the horizon IS at vpH/2, so without this
             * offset labels and pick outlines land consistently above the true
             * geometry. */
            float horizon_y = ss * (199.0f - (float)r->proj.centerY);
            float shiftY     = ((float)vpH * 0.5f - horizon_y) / ((float)vpH * 0.5f);

            if (_showLabels && !isCloud) {
                /* Project quad centre to normalised viewport [0,1]. */
                float wx = (verts[0].x+verts[1].x+verts[2].x+verts[3].x)*0.25f;
                float wy = (verts[0].y+verts[1].y+verts[2].y+verts[3].y)*0.25f;
                float wz = (verts[0].z+verts[1].z+verts[2].z+verts[3].z)*0.25f;
                float ddx = wx-r->camera.viewX, ddy = wy-r->camera.viewY, ddz = wz-r->camera.viewZ;
                float vX = ddx*M[0][0]+ddy*M[1][0]+ddz*M[2][0];
                float vY = ddx*M[0][1]+ddy*M[1][1]+ddz*M[2][1];
                float vZ = ddx*M[0][2]+ddy*M[1][2]+ddz*M[2][2];
                if (vZ > 0.5f && vZ < 10000.0f) {
                    float iz = 1.0f / vZ;
                    float nx = (1.0f + fovX * vX * iz) * 0.5f;
                    float ny = (1.0f - fovY * vY * iz) * 0.5f - shiftY * 0.5f;
                    if (nx >= -0.1f && nx <= 1.1f && ny >= -0.1f && ny <= 1.1f) {
                        char szLabel[128];
                        int n = snprintf(szLabel, sizeof(szLabel), "%s t:%d", pPath, surfIdx);
                        if (surfaceFlags & SURFACE_FLAG_FLIP_VERT)     n += snprintf(szLabel+n, sizeof(szLabel)-n, " FV");
                        if (surfaceFlags & SURFACE_FLAG_FLIP_HORIZ)    n += snprintf(szLabel+n, sizeof(szLabel)-n, " FH");
                        if (surfaceFlags & SURFACE_FLAG_BACK)          n += snprintf(szLabel+n, sizeof(szLabel)-n, " BK");
                        if (surfaceFlags & SURFACE_FLAG_FLIP_BACKFACE) n += snprintf(szLabel+n, sizeof(szLabel)-n, " BF");
                        if (surfaceFlags & SURFACE_FLAG_PARTIAL_TRANS) n += snprintf(szLabel+n, sizeof(szLabel)-n, " PT");
                        (void)n;
                        debug_overlay_surface_label_push(nx, ny, szLabel);
                    }
                }
            }

            if (s_clickWasPending) {
                /* Project each vertex individually and test the quad's two
                 * triangles (0,1,2) and (0,2,3) independently, rather than
                 * rejecting the whole quad if any one of the 4 vertices dips
                 * behind the near plane. A large quad viewed at an oblique
                 * angle (common during free-look testing) can easily have one
                 * corner behind the camera while the rest -- and the point
                 * actually being clicked -- are comfortably in front; the old
                 * all-or-nothing reject silently excluded the whole quad from
                 * ever being pickable in that case, even though its debug
                 * label (which only projects the quad's center) kept showing. */
                float pnx[4], pny[4], pvZ[4];
                bool front[4];
                for (int vi = 0; vi < 4; vi++) {
                    float ddxi = verts[vi].x - r->camera.viewX;
                    float ddyi = verts[vi].y - r->camera.viewY;
                    float ddzi = verts[vi].z - r->camera.viewZ;
                    float vZi  = ddxi*M[0][2] + ddyi*M[1][2] + ddzi*M[2][2];
                    pvZ[vi]   = vZi;
                    front[vi] = (vZi >= 0.5f);
                    if (front[vi]) {
                        float vXi  = ddxi*M[0][0] + ddyi*M[1][0] + ddzi*M[2][0];
                        float vYi  = ddxi*M[0][1] + ddyi*M[1][1] + ddzi*M[2][1];
                        /* Clamp to a minimum of 80 before the divide (mirrors the
                         * same fix applied to s_bcross in compute_uv_pair_z) --
                         * a vertex close to the camera but not technically behind
                         * it can still blow up 1/vZi, distorting just that one
                         * corner's screen position (visible as a collapsed edge in
                         * the pick outline for a wall near the camera). */
                        float vZic = (vZi < 80.0f) ? 80.0f : vZi;
                        float izi  = 1.0f / vZic;
                        pnx[vi] = (1.0f + fovX * vXi * izi) * 0.5f;
                        pny[vi] = (1.0f - fovY * vYi * izi) * 0.5f - shiftY * 0.5f;
                    }
                }
                bool tri1Ok = front[0] && front[1] && front[2];
                bool tri2Ok = front[0] && front[2] && front[3];
                if (tri1Ok || tri2Ok) {
                    float qx = g_clickQueryNX, qy = g_clickQueryNY;
                    bool hit =
                        (tri1Ok && s_pt_in_tri(qx, qy, pnx[0], pny[0], pnx[1], pny[1], pnx[2], pny[2])) ||
                        (tri2Ok && s_pt_in_tri(qx, qy, pnx[0], pny[0], pnx[2], pny[2], pnx[3], pny[3]));
                    float vZsum = 0.0f;
                    int   vZn   = 0;
                    for (int vi = 0; vi < 4; vi++) {
                        if (front[vi]) { vZsum += pvZ[vi]; vZn++; }
                    }
                    float vZavg = (vZn > 0) ? (vZsum / (float)vZn) : 0.0f;
                    if (hit && (!s_clickHit.active || vZavg < s_clickHit.vZ)) {
                        s_clickHit.active      = true;
                        s_clickHit.surfIdx     = surfIdx;
                        s_clickHit.surfaceFlags = surfaceFlags;
                        SDL_snprintf(s_clickHit.path, sizeof(s_clickHit.path), "%s", pPath);
                        s_clickHit.vZ          = vZavg;
                        s_clickHit.v0x = verts[0].x; s_clickHit.v0y = verts[0].y; s_clickHit.v0z = verts[0].z;
                        s_clickHit.v1x = verts[1].x; s_clickHit.v1y = verts[1].y; s_clickHit.v1z = verts[1].z;
                        s_clickHit.v2x = verts[2].x; s_clickHit.v2y = verts[2].y; s_clickHit.v2z = verts[2].z;
                        s_clickHit.v3x = verts[3].x; s_clickHit.v3y = verts[3].y; s_clickHit.v3z = verts[3].z;
                        for (int vi = 0; vi < 4; vi++) {
                            s_clickHit.onx[vi]    = pnx[vi];
                            s_clickHit.ony[vi]    = pny[vi];
                            s_clickHit.ovalid[vi] = front[vi];
                        }
                        s_clickHit.uvValid = diag && diag->valid;
                        if (s_clickHit.uvValid) {
                            SDL_strlcpy(s_clickHit.uvType, diag->type, sizeof(s_clickHit.uvType));
                            s_clickHit.uvTexId  = diag->texId;
                            s_clickHit.flipV    = diag->flipV;
                            s_clickHit.efV      = diag->efV;
                            s_clickHit.efH      = diag->efH;
                            s_clickHit.p03L     = diag->p03L;
                            s_clickHit.row01Bot = diag->row01Bot;
                            s_clickHit.cu0      = diag->cu0;
                            s_clickHit.cv0      = diag->cv0;
                            s_clickHit.cv2      = diag->cv2;
                            s_clickHit.bcross   = diag->bcross;
                            s_clickHit.isFloorLike = diag->isFloorLike;
                            s_clickHit.wzRowBot = diag->wzRowBot;
                            s_clickHit.wzSpans  = diag->wzSpans;
                            s_clickHit.useRowDetect = diag->useRowDetect;
                            s_clickHit.backwardsVal = diag->backwardsVal;
                            s_clickHit.adjSum01 = diag->adjSum01;
                            s_clickHit.adjSum23 = diag->adjSum23;
                            s_clickHit.spansCC  = diag->spansCC;
                            s_clickHit.camX = diag->camX;
                            s_clickHit.camY = diag->camY;
                            s_clickHit.camZ = diag->camZ;
                            s_clickHit.backTexApplied = diag->backTexApplied;
                            s_clickHit.backDot = diag->backDot;
                            s_clickHit.backOrigIdx = diag->backOrigIdx;
                            s_clickHit.backNewIdx = diag->backNewIdx;
                            s_clickHit.uWindingFlip = diag->uWindingFlip;
                            s_clickHit.uWindingArea = diag->uWindingArea;
                            s_clickHit.vSwap = diag->vSwap;
                            s_clickHit.vNrmY = diag->vNrmY;
                            s_clickHit.splitAValid  = diag->splitAValid;
                            s_clickHit.splitArea012 = diag->splitArea012;
                            s_clickHit.splitArea023 = diag->splitArea023;
                            s_clickHit.cv1 = diag->cv1;
                            s_clickHit.cv3 = diag->cv3;
                        }
                    }
                }
            }
        }
    }
}

/* --------------------------------------------------------------------------
 * "Pick Textures as PNG" debug export
 *
 * Writes the atlas region for a picked surface's tile (or tile pair) out as a
 * PNG next to the exe, in a TEXTURES/ subfolder, prefixed "debug_" -- lets a
 * picked surface's actual texture content be inspected directly instead of
 * inferred from UV/behavior alone. Mirrors the exact pair-tile layout used
 * when building pairTextures[] in scene_render_gpu_load_texture (tile N+1
 * read at its natural row-major position, wrapping to the next row's first
 * column when N is the last column in its row -- matches SW's real flat-
 * memory read exactly).
 * -------------------------------------------------------------------------- */
static void save_picked_texture_png(const SceneGPUTextureSlot *slot, int surfIdx, bool isPair)
{
    if (!slot || !slot->atlasRgbaCopy) return;
    if (surfIdx < 0 || surfIdx >= slot->numTiles) return;

    int tileSize    = slot->tileSize;
    int tilesPerRow = slot->tilesPerRow;
    int atlasW      = slot->atlasWidth;
    int col_n       = surfIdx % tilesPerRow;
    int row_n       = surfIdx / tilesPerRow;
    int outW        = isPair ? 2 * tileSize : tileSize;

    uint8 *buf = malloc((size_t)outW * tileSize * 4);
    if (!buf) return;

    /* Matches SW's real flat-memory read exactly (see the comment above the
     * pairTextures[] build in scene_render_gpu_load_texture): non-last-column
     * tiles map cleanly onto tile N+1's own block, but a last-column tile's
     * "right" read is actually tile (row_n, col=0) shifted down one row,
     * with only the bottom row spilling into tile (row_n+1, col=0). */
    int col_r = (surfIdx + 1) % tilesPerRow;
    int row_r = (surfIdx + 1) / tilesPerRow;
    bool lastCol = (col_n == tilesPerRow - 1);
    for (int y = 0; y < tileSize; y++) {
        int srcRowL = row_n * tileSize + y;
        int srcRowR, srcColR;
        if (lastCol) {
            if (y < tileSize - 1) { srcRowR = row_n * tileSize + (y + 1); srcColR = 0; }
            else                  { srcRowR = (row_n + 1) * tileSize;    srcColR = 0; }
        } else {
            srcRowR = row_r * tileSize + y;
            srcColR = col_r * tileSize;
        }
        for (int x = 0; x < tileSize; x++) {
            size_t srcOff = ((size_t)srcRowL * atlasW + col_n * tileSize + x) * 4;
            size_t dstOff = ((size_t)y * outW + x) * 4;
            memcpy(&buf[dstOff], &slot->atlasRgbaCopy[srcOff], 4);
        }
        if (isPair) {
            for (int x = 0; x < tileSize; x++) {
                size_t srcOff = ((size_t)srcRowR * atlasW + srcColR + x) * 4;
                size_t dstOff = ((size_t)y * outW + tileSize + x) * 4;
                memcpy(&buf[dstOff], &slot->atlasRgbaCopy[srcOff], 4);
            }
        }
    }

    const char *base = SDL_GetBasePath();
    char dir[512];
    SDL_snprintf(dir, sizeof(dir), "%sTEXTURES", base ? base : "");
    SDL_CreateDirectory(dir);

    char path[560];
    SDL_snprintf(path, sizeof(path), "%s/debug_tile_%d%s.png", dir, surfIdx, isPair ? "_pair" : "");
    int rc = RollerWriteRgbaPng(path, buf, outW, tileSize);
    bool lastColLog = isPair && (col_n == tilesPerRow - 1);
    if (rc == 0)
        SDL_Log("PICK-PNG: wrote %s (%dx%d) col=%d row=%d tilesPerRow=%d lastCol=%d",
                path, outW, tileSize, col_n, row_n, tilesPerRow, (int)lastColLog);
    else
        SDL_Log("PICK-PNG: FAILED to write %s (rc=%d)", path, rc);

    free(buf);
}

void scene_gpu_debug_pick_report(SceneRendererGPU *r)
{
    if (s_clickWasPending) {
        if (s_clickHit.active) {
            SDL_Log("PICK: %s idx=%d sf=0x%X vZ=%.1f v0xyz=(%.1f,%.1f,%.1f) v1xyz=(%.1f,%.1f,%.1f) v2xyz=(%.1f,%.1f,%.1f) v3xyz=(%.1f,%.1f,%.1f)",
                    s_clickHit.path, s_clickHit.surfIdx,
                    (unsigned)s_clickHit.surfaceFlags, (double)s_clickHit.vZ,
                    (double)s_clickHit.v0x, (double)s_clickHit.v0y, (double)s_clickHit.v0z,
                    (double)s_clickHit.v1x, (double)s_clickHit.v1y, (double)s_clickHit.v1z,
                    (double)s_clickHit.v2x, (double)s_clickHit.v2y, (double)s_clickHit.v2z,
                    (double)s_clickHit.v3x, (double)s_clickHit.v3y, (double)s_clickHit.v3z);
            if (s_clickHit.uvValid)
                SDL_Log("PICK-UV: %s tex=%d flipV=%d efV=%d efH=%d p03L=%d row01Bot=%d cu0=%.3f cv0=%.3f cv1=%.3f cv2=%.3f cv3=%.3f bcross=%.3f isFloorLike=%d wzRowBot=%d wzSpans=%d useRowDetect=%d backwards=%d adjSum01=%.4f adjSum23=%.4f spansCC=%d cam=(%.1f,%.1f,%.1f) backTexApplied=%d backDot=%.2f backOrigIdx=%d backNewIdx=%d uWindingFlip=%d uWindingArea=%.2f vSwap=%d vNrmY=%.2f splitAValid=%d splitArea012=%.2f splitArea023=%.2f",
                        s_clickHit.uvType, s_clickHit.uvTexId,
                        (int)s_clickHit.flipV, (int)s_clickHit.efV, (int)s_clickHit.efH,
                        (int)s_clickHit.p03L, (int)s_clickHit.row01Bot,
                        (double)s_clickHit.cu0, (double)s_clickHit.cv0, (double)s_clickHit.cv1,
                        (double)s_clickHit.cv2, (double)s_clickHit.cv3,
                        (double)s_clickHit.bcross, (int)s_clickHit.isFloorLike,
                        (int)s_clickHit.wzRowBot, (int)s_clickHit.wzSpans,
                        (int)s_clickHit.useRowDetect, s_clickHit.backwardsVal,
                        (double)s_clickHit.adjSum01, (double)s_clickHit.adjSum23,
                        (int)s_clickHit.spansCC,
                        (double)s_clickHit.camX, (double)s_clickHit.camY, (double)s_clickHit.camZ,
                        (int)s_clickHit.backTexApplied, (double)s_clickHit.backDot,
                        s_clickHit.backOrigIdx, s_clickHit.backNewIdx,
                        (int)s_clickHit.uWindingFlip, (double)s_clickHit.uWindingArea,
                        (int)s_clickHit.vSwap, (double)s_clickHit.vNrmY,
                        (int)s_clickHit.splitAValid, (double)s_clickHit.splitArea012, (double)s_clickHit.splitArea023);
            if (g_bPickTexturesPNG && s_clickHit.uvValid
                    && s_clickHit.uvTexId > 0 && s_clickHit.uvTexId < SCENE_GPU_MAX_TEXTURE_SLOTS) {
                const SceneGPUTextureSlot *pickSlot = &r->texSlots[s_clickHit.uvTexId];
                if (pickSlot->in_use) {
                    bool isPair = s_clickHit.surfIdx >= 0 && s_clickHit.surfIdx < pickSlot->numTiles
                               && pickSlot->pairTextures[s_clickHit.surfIdx] != NULL;
                    save_picked_texture_png(pickSlot, s_clickHit.surfIdx, isPair);
                }
            }
        } else
            SDL_Log("PICK: no surface hit");
        debug_overlay_pick_outline_set(s_clickHit.active, s_clickHit.onx, s_clickHit.ony, s_clickHit.ovalid);
        g_pendingClickQuery = false;
    }
}

void scene_gpu_debug_log_pair_miss(const SceneGPUTextureSlot *slot, int surfaceFlags,
                                   int surfIdx, const SceneRenderVertex verts[4])
{
    /* PAIR-MISS: fires when a wall surface expects a pair texture but the
     * atlas had no adjacent tile to pair with for this surfIdx.  Useful for
     * spotting tiles where the pair upload was skipped (out-of-bounds, odd
     * tile at end of row, etc.) so the wall falls back to the single tile. */
    static uint32 s_pairMissLogged = 0;
    if (!(s_pairMissLogged & (1u << (surfIdx & 31)))) {
        s_pairMissLogged |= 1u << (surfIdx & 31);
        SDL_Log("PAIR-MISS: sf=0x%X surfIdx=%d tileSize=%d numTiles=%d "
                "v0=(%.0f,%.0f,%.0f)",
                surfaceFlags, surfIdx, slot->tileSize, slot->numTiles,
                (double)verts[0].x, (double)verts[0].y, (double)verts[0].z);
    }
}

void scene_gpu_debug_stats_add_capacity_drops(SceneRendererGPU *r)
{
    const SceneGPUCapacityDrops *d = &r->capacityDrops;
    if (g_bRenderStatsLog) {
        SceneGPUCapacityDrops *w = &r->capacityDropsStatsWindow;
        w->worldQuadsVertexLimit       += d->worldQuadsVertexLimit;
        w->worldQuadsDrawCmdLimit      += d->worldQuadsDrawCmdLimit;
        w->carDraws                    += d->carDraws;
        w->carShadowDraws              += d->carShadowDraws;
        w->flatParticleQuads           += d->flatParticleQuads;
        w->texParticleQuadsVertexLimit += d->texParticleQuadsVertexLimit;
        w->texParticleQuadsRangeLimit  += d->texParticleQuadsRangeLimit;
        r->capacityDropFramesStatsWindow++;
    }
}

void scene_gpu_debug_render_stats(SceneRendererGPU *r)
{
    /* Perf-investigation instrumentation (see g_bRenderStatsLog): draw-
     * command/vertex counts per frame, running peaks since the renderer was
     * created, and the ACTUAL GPU draw-call/bind counts after merging
     * vertex-contiguous same-texture commands in draw_cmd_kind (drawcmds is
     * just the queued metadata count, not the real GPU call count). Logged
     * roughly once a second (not every frame) to stay readable while driving. */
    if (r->drawCmdCount > r->peakDrawCmdCount) r->peakDrawCmdCount = r->drawCmdCount;
    if (r->vertexCount  > r->peakVertexCount)  r->peakVertexCount  = r->vertexCount;
    if (g_bRenderStatsLog) {
        static int s_logCounter = 0;
        if (++s_logCounter >= 60) {
            s_logCounter = 0;
            SDL_Log("RENDER STATS: drawcmds=%d verts=%d (peak dc=%d v=%d) "
                     "gpu-draws=%d gpu-binds=%d",
                     r->drawCmdCount, r->vertexCount,
                     r->peakDrawCmdCount, r->peakVertexCount,
                     r->gpuDrawCallsThisFrame, r->gpuBindsThisFrame);
            SDL_Log("RENDER CPU TIME (ms): queue=%.3f sort/repack=%.3f "
                     "upload=%.3f [vtx=%.3f(map-wait=%.3f) "
                     "hud=%.3f(px=%d map-wait=%.3f convert=%.3f) sky=%.3f "
                     "particle=%.3f texParticle=%.3f] draw=%.3f hud/post=%.3f "
                     "submit=%.3f total=%.3f",
                     r->queueNs             / 1000000.0,
                     r->sortRepackNs        / 1000000.0,
                     r->uploadNs            / 1000000.0,
                     r->vertexUploadNs      / 1000000.0,
                     r->vertexMapWaitNs     / 1000000.0,
                     r->hudUploadNs         / 1000000.0,
                     r->hudPixelCount,
                     r->hudMapWaitNs        / 1000000.0,
                     r->hudConvertNs        / 1000000.0,
                     r->skyUploadNs         / 1000000.0,
                     r->particleUploadNs    / 1000000.0,
                     r->texParticleUploadNs / 1000000.0,
                     r->drawNs              / 1000000.0,
                     r->hudPostNs           / 1000000.0,
                     r->submitNs            / 1000000.0,
                     (r->queueNs + r->sortRepackNs + r->uploadNs
                      + r->drawNs + r->hudPostNs + r->submitNs) / 1000000.0);
            /* Capacity drops summed since the previous RENDER DROPS line
             * (frames = frames with any drop; counts are rejected queue
             * calls, see SceneGPUCapacityDrops). */
            const SceneGPUCapacityDrops *pDropWin = &r->capacityDropsStatsWindow;
            SDL_Log("RENDER DROPS: frames=%d worldQuads/vertices=%d "
                     "worldQuads/drawcmds=%d carDraws=%d carShadowDraws=%d "
                     "flatParticleQuads=%d texParticleQuads/vertices=%d "
                     "texParticleQuads/ranges=%d",
                     r->capacityDropFramesStatsWindow,
                     pDropWin->worldQuadsVertexLimit, pDropWin->worldQuadsDrawCmdLimit,
                     pDropWin->carDraws, pDropWin->carShadowDraws,
                     pDropWin->flatParticleQuads,
                     pDropWin->texParticleQuadsVertexLimit,
                     pDropWin->texParticleQuadsRangeLimit);
            r->capacityDropsStatsWindow      = (SceneGPUCapacityDrops){0};
            r->capacityDropFramesStatsWindow = 0;
        }
    }
}
