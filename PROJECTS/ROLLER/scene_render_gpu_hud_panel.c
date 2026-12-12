/* "HUD to screen edges" (g_bHudEdges): the race panel (func2.c test_panel)
 * and the minimap (function.c showmap, the last call of test_panel) in HUD
 * layers of their own. game_render.c hands each layer's indexed buffer over
 * on frames that drew into it; this file uploads them as extra HUD textures
 * and draws them in the HUD pass (scene_render_gpu_passes.c, Pass 2): the
 * panel layer, then the minimap layer, then the main HUD texture, so the main
 * HUD (announcer text, pause menu, prompts) stays on top as with one buffer
 * and the minimap stays on top of the panel as in showmap's draw order. */

#include "scene_render_gpu_internal.h"
#include <SDL3/SDL.h>
#include <stdbool.h>
#include <math.h>

/* Filled by setpal() (see the same declaration in scene_render_gpu_textures.c). */
extern tColor palette[256];

/* Distance of the left and right groups from the window edges, in HUD
 * source pixels (the panel is flush with the edges of its 4:3 layout). */
#define SCENE_GPU_HUD_EDGE_MARGIN 0

typedef enum {
    HUD_BAND_LEFT,    /* moved to the left window edge */
    HUD_BAND_MIDDLE,  /* stays centred with the main HUD */
    HUD_BAND_RIGHT    /* moved to the right window edge */
} HudBandGroup;

/* Rectangles of the panel layer in 320 x 200 HUD units (the units of the
 * panel code; SVGA draws them at 2x). x0/y0 inclusive, x1/y1 exclusive.
 * Together they cover the layer once. From func2.c test_panel (full panel)
 * and the decoded panel files, CONFIRMED from the code:
 * - left: POS panel (block 21, 80 x 42 at 0,8: x 0-79.5), position digits,
 *   names (to x 74), lives (x 8-54), cheat ammo bars, time-trial lap list.
 *   The minimap is not in this layer: its extent per track is not known, so
 *   it has a layer of its own (below);
 * - middle: TIME/BEST/INFRONT/BEHIND block (labels right-aligned at x 155,
 *   times from 157 to 217; about x 93-217 for the English labels);
 * - right: everything placed from winw (lap box at 268, lap label at 253,
 *   damage car at 240, speed, unit, gear), and the kills row at y 178
 *   (icons 19 high), which grows left from x 220 to x 66 with 8 kills. */
typedef struct {
    short x0, x1, y0, y1;
    HudBandGroup group;
} HudBandRect;

#define HUD_KILLS_X0 66
#define HUD_KILLS_Y0 178
#define HUD_KILLS_Y1 197

static const HudBandRect s_aHudBands[] = {
    {   0,  80,            0, HUD_KILLS_Y0, HUD_BAND_LEFT },
    {   0, HUD_KILLS_X0, HUD_KILLS_Y0, HUD_KILLS_Y1, HUD_BAND_LEFT },
    {   0,  80, HUD_KILLS_Y1,          200, HUD_BAND_LEFT },
    {  80, 240,            0, HUD_KILLS_Y0, HUD_BAND_MIDDLE },
    {  80, 240, HUD_KILLS_Y1,          200, HUD_BAND_MIDDLE },
    { HUD_KILLS_X0, 240, HUD_KILLS_Y0, HUD_KILLS_Y1, HUD_BAND_RIGHT },
    { 240, 320,            0,          200, HUD_BAND_RIGHT },
};

/* The minimap layer is one rectangle, the whole layer, placed with the left
 * group: showmap (function.c) draws a rotated track outline centred at x 38,
 * y 160 units, unbounded in x and y up to the clip to winw x winh (compout),
 * so no band split can be assumed for it. */
static const HudBandRect s_hudMinimapBand = { 0, 320, 0, 200, HUD_BAND_LEFT };

/* First pixel whose centre lies at or after edge position fEdge: with
 * nearest sampling, pixel p shows source column floor((p + 0.5 - x) / s)
 * for a layer placed at x with scale s, so the pixels showing columns
 * c0..c1-1 are [first(x + c0*s), first(x + c1*s)). */
static int hud_first_pixel(float fEdge)
{
    return (int)ceilf(fEdge - 0.5f);
}

static int hud_clamp(int v, int lo, int hi)
{
    return v < lo ? lo : (v > hi ? hi : v);
}

void scene_render_gpu_set_hud_panel_buffer(SceneRendererGPU *r, const uint8 *buf)
{
    if (r) r->hudPanel.srcBuf = buf;
}

void scene_render_gpu_set_hud_minimap_buffer(SceneRendererGPU *r, const uint8 *buf)
{
    if (r) r->hudMinimap.srcBuf = buf;
}

static void hud_layer_release(SceneRendererGPU *r, SceneGPUHudLayer *pLayer)
{
    if (pLayer->tex)  SDL_ReleaseGPUTexture(r->device, pLayer->tex);
    if (pLayer->xfer) SDL_ReleaseGPUTransferBuffer(r->device, pLayer->xfer);
    pLayer->tex  = NULL;
    pLayer->xfer = NULL;
    pLayer->texW = 0;
    pLayer->texH = 0;
}

/* Uploads one layer. *pDraw is set true when the layer is to be drawn.
 * Returns false only when the copy pass could not be begun. */
static bool hud_layer_upload(SceneRendererGPU *r, SceneGPUHudLayer *pLayer, bool *pDraw)
{
    *pDraw = false;
    if (!pLayer->srcBuf || r->hudSrcW <= 0 || r->hudSrcH <= 0)
        return true;
    int hw = r->hudSrcW, hh = r->hudSrcH;

    if (!pLayer->tex || pLayer->texW != hw || pLayer->texH != hh) {
        hud_layer_release(r, pLayer);
        SDL_GPUTextureCreateInfo ti = {
            .type = SDL_GPU_TEXTURETYPE_2D,
            .format = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM,
            .width = (Uint32)hw, .height = (Uint32)hh,
            .layer_count_or_depth = 1, .num_levels = 1,
            .usage = SDL_GPU_TEXTUREUSAGE_SAMPLER
        };
        pLayer->tex = SDL_CreateGPUTexture(r->device, &ti);
        SDL_GPUTransferBufferCreateInfo tbi = {
            .usage = SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD, .size = (Uint32)(hw * hh * 4)
        };
        pLayer->xfer = SDL_CreateGPUTransferBuffer(r->device, &tbi);
        pLayer->texW = hw;
        pLayer->texH = hh;
    }
    if (!pLayer->tex || !pLayer->xfer)
        return true;   /* the layer is not drawn this frame; the frame is kept */

    uint8 *mapped = SDL_MapGPUTransferBuffer(r->device, pLayer->xfer, true);
    if (!mapped)
        return true;
    scene_gpu_indexed_to_rgba(pLayer->srcBuf, palette, mapped, hw * hh);
    SDL_UnmapGPUTransferBuffer(r->device, pLayer->xfer);

    SDL_GPUCopyPass *cp = SDL_BeginGPUCopyPass(r->cmdBuf);
    if (!cp)
        return false;
    SDL_GPUTextureTransferInfo srcl = {.transfer_buffer = pLayer->xfer};
    SDL_GPUTextureRegion dstr = {
        .texture = pLayer->tex,
        .w = (Uint32)hw, .h = (Uint32)hh, .d = 1
    };
    SDL_UploadToGPUTexture(cp, &srcl, &dstr, false);
    SDL_EndGPUCopyPass(cp);
    *pDraw = true;
    return true;
}

bool scene_gpu_hud_panel_upload(SceneRendererGPU *r, bool *pDrawPanel, bool *pDrawMinimap)
{
    *pDrawPanel = false;
    *pDrawMinimap = false;
    if (!r)
        return true;
    return hud_layer_upload(r, &r->hudPanel, pDrawPanel)
        && hud_layer_upload(r, &r->hudMinimap, pDrawMinimap);
}

/* Draws the bound layer once per rectangle: the viewport is moved to the
 * rectangle's group x and the scissor cuts the rectangle out. */
static void hud_draw_rects(SDL_GPURenderPass *hrp, const SDL_GPUViewport *pHudVp,
                           int renderW, int renderH,
                           float fUnitX, float fUnitY, float fScaleX, float fScaleY,
                           const float afGroupX[3],
                           const HudBandRect *pRects, size_t count)
{
    for (size_t i = 0; i < count; i++) {
        const HudBandRect *pBand = &pRects[i];
        float fX = afGroupX[pBand->group];
        int iX0 = hud_clamp(hud_first_pixel(fX + (float)pBand->x0 * fUnitX * fScaleX), 0, renderW);
        int iX1 = hud_clamp(hud_first_pixel(fX + (float)pBand->x1 * fUnitX * fScaleX), 0, renderW);
        int iY0 = hud_clamp(hud_first_pixel(pHudVp->y + (float)pBand->y0 * fUnitY * fScaleY), 0, renderH);
        int iY1 = hud_clamp(hud_first_pixel(pHudVp->y + (float)pBand->y1 * fUnitY * fScaleY), 0, renderH);
        if (iX1 <= iX0 || iY1 <= iY0)
            continue;
        SDL_GPUViewport vp = *pHudVp;
        vp.x = fX;
        SDL_SetGPUViewport(hrp, &vp);
        SDL_Rect scissor = { .x = iX0, .y = iY0, .w = iX1 - iX0, .h = iY1 - iY0 };
        SDL_SetGPUScissor(hrp, &scissor);
        SDL_DrawGPUPrimitives(hrp, 6, 1, 0, 0);
    }
}

void scene_gpu_hud_panel_draw(SceneRendererGPU *r, SDL_GPURenderPass *hrp,
                              const SDL_GPUViewport *pHudVp,
                              int renderW, int renderH,
                              bool drawPanel, bool drawMinimap)
{
    if (r->hudSrcW <= 0 || r->hudSrcH <= 0 || renderW <= 0 || renderH <= 0)
        return;
    /* No vignette term for the layers: transparent texels are discarded and
     * opaque ones keep their colour. The main HUD draw that follows adds the
     * vignette over the centred area as before. */
    const float hpu[4] = { 0.0f, 0.0f, 0.0f, 0.0f };   /* vigStrength, padding */
    SDL_PushGPUFragmentUniformData(r->cmdBuf, 0, hpu, sizeof(hpu));
    SDL_GPUBufferBinding hvbb = {.buffer = r->hudVertBuf};
    SDL_BindGPUVertexBuffers(hrp, 0, &hvbb, 1);

    /* Source pixels per HUD unit and render pixels per source pixel. */
    float fUnitX = (float)r->hudSrcW / 320.0f, fUnitY = (float)r->hudSrcH / 200.0f;
    float fScaleX = pHudVp->w / (float)r->hudSrcW, fScaleY = pHudVp->h / (float)r->hudSrcH;
    /* Layer x per group. The HUD pass places the main HUD at pHudVp->x
     * (whole pixels while these layers are drawn, scene_render_gpu_passes.c).
     * The left group goes to the left edge and the right group to the right
     * edge, each SCENE_GPU_HUD_EDGE_MARGIN source pixels in, at whole pixels;
     * when the frame has no room beside the HUD area they stay in place. */
    float fMargin = (float)SCENE_GPU_HUD_EDGE_MARGIN * fScaleX;
    float afGroupX[3];
    afGroupX[HUD_BAND_MIDDLE] = pHudVp->x;
    afGroupX[HUD_BAND_LEFT]   = floorf(fMargin);
    afGroupX[HUD_BAND_RIGHT]  = floorf((float)renderW - pHudVp->w - fMargin);
    if (afGroupX[HUD_BAND_LEFT] > pHudVp->x)  afGroupX[HUD_BAND_LEFT]  = pHudVp->x;
    if (afGroupX[HUD_BAND_RIGHT] < pHudVp->x) afGroupX[HUD_BAND_RIGHT] = pHudVp->x;

    if (drawPanel) {
        SDL_GPUTextureSamplerBinding tsb = {
            .texture = r->hudPanel.tex,
            .sampler = r->samplerNearest
        };
        SDL_BindGPUFragmentSamplers(hrp, 0, &tsb, 1);
        hud_draw_rects(hrp, pHudVp, renderW, renderH, fUnitX, fUnitY, fScaleX, fScaleY,
                       afGroupX, s_aHudBands, sizeof(s_aHudBands) / sizeof(s_aHudBands[0]));
    }
    /* After the panel layer: showmap runs last in test_panel and overdraws it. */
    if (drawMinimap) {
        SDL_GPUTextureSamplerBinding tsb = {
            .texture = r->hudMinimap.tex,
            .sampler = r->samplerNearest
        };
        SDL_BindGPUFragmentSamplers(hrp, 0, &tsb, 1);
        hud_draw_rects(hrp, pHudVp, renderW, renderH, fUnitX, fUnitY, fScaleX, fScaleY,
                       afGroupX, &s_hudMinimapBand, 1);
    }
    SDL_SetGPUViewport(hrp, pHudVp);
    SDL_Rect full = { .x = 0, .y = 0, .w = renderW, .h = renderH };
    SDL_SetGPUScissor(hrp, &full);
}

void scene_gpu_hud_panel_release(SceneRendererGPU *r)
{
    if (!r) return;
    hud_layer_release(r, &r->hudPanel);
    hud_layer_release(r, &r->hudMinimap);
}
