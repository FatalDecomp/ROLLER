/* Texture management of the GPU scene renderer: palette to RGBA conversion,
 * the one-off upload helpers, the flat-colour cache with its palette-change
 * invalidation, the darken and shade level textures, the texture samplers and
 * their settings, and the texture banks (tile and pair textures per slot, slot
 * accounting). */

#include "scene_render_gpu_internal.h"
#include <SDL3/SDL.h>
#include <stdlib.h>
#include <string.h>
#include <stdbool.h>

/* Filled by setpal() (see the same declaration in scene_render_gpu.c). */
extern tColor palette[256];

static const float g_sceneGpuShadeFactor[SCENE_GPU_SHADE_LEVELS] = {
    0.8f, 0.6f, 0.4f, 0.2f, 0.3f
};

void indexed_to_rgba(const uint8 *src, const tColor *pal,
                             uint8 *dst, int count)
{
    /* dst is typically SDL_MapGPUTransferBuffer-mapped memory (upload-heap,
     * often write-combined/uncached on the CPU side) -- four separate 1-byte
     * stores per pixel there is dramatically slower than one combined 4-byte
     * store, since WC write-combining buffers need a full aligned burst to
     * combine efficiently. Confirmed via CPU frame-time instrumentation: a
     * first attempt at this fix (precomputed LUT, but still 4 byte stores
     * per pixel) barely moved the ~4.8-5.4ms/frame HUD-convert cost, which
     * only dropping the (byR*255)/63 divisions should NOT have left
     * unchanged if division were the real bottleneck -- the byte-store
     * pattern is. Fixed by packing dst as uint32_t and writing one store per
     * pixel; the LUT is also now a pure uint32 pack (R,G,B,A memory order,
     * matching SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM, native byte order on
     * this little-endian target), so per-pixel work is one table read + one
     * store, no division either way. */
    uint32_t lut[256];
    if (!pal) {
        for (int i = 0; i < 256; i++) lut[i] = 0xFFFF00FFu; /* magenta, opaque: R=FF G=00 B=FF A=FF (memory order R,G,B,A) */
    } else {
        for (int i = 0; i < 256; i++) {
            const tColor *c = &pal[i];
            uint32_t r = (uint32_t)((c->byR * 255) / 63);
            uint32_t g = (uint32_t)((c->byG * 255) / 63);
            uint32_t b = (uint32_t)((c->byB * 255) / 63);
            uint32_t a = (i == 0) ? 0u : 255u;
            lut[i] = r | (g << 8) | (b << 16) | (a << 24);
        }
    }
    uint32_t *dst32 = (uint32_t *)dst;
    for (int i = 0; i < count; i++) {
        dst32[i] = lut[src[i]];
    }
}

/* Mip levels for a w x h texture, counted down the SHORTER side, so the
 * smallest level of a non-square texture is, for example, 2x1 for 128x64
 * rather than 1x1. SDL 3.2.22's Vulkan SDL_GenerateMipmapsForGPUTexture sizes
 * each blit as (width >> level) x (height >> level) without clamping to 1, so
 * a level where the shorter side would reach 0 is never written and holds
 * stale GPU memory (confirmed in the SDL source; the D3D12 path clamps). Equal
 * to the full chain for square textures. */
static Uint32 mip_level_count(int w, int h)
{
    Uint32 n = 1;
    Uint32 d = (Uint32)(w < h ? w : h);
    while (d > 1) { d >>= 1; n++; }
    return n;
}

/* Uploads a fully-populated RGBA8 buffer as a new 2D texture, acquiring and
 * submitting its own dedicated command buffer synchronously (safe to call
 * any time -- unlike the batched per-tile uploads in
 * scene_render_gpu_load_texture, this does NOT touch r->cmdBuf, so it's for
 * one-off/small textures created once at init or on demand: flat-color
 * cache entries, car/menu atlases, HUD fallback textures. Not for per-frame
 * streaming data, which needs a cycled transfer buffer instead -- see the
 * cycle=true comments elsewhere in this file).
 *
 * generateMipmaps: true for textures sampled at a range of distances (track
 * tiles, flat-color fills that can appear far away); false for textures
 * always shown at native/fixed size (menu UI, car body atlases), where mip
 * levels would be wasted generation work for no visual benefit.
 *
 * Consolidated 2026-07-06 from three near-identical copies (this function,
 * game_render_hardware.c's hw_upload_rgba, menu_render_gpu.c's UploadRGBA)
 * that had silently drifted apart: the menu copy had grown extra input/cp
 * validation the other two lacked (adopted here for all callers), and only
 * this copy generated mipmaps (now a parameter instead of hidden behavior). */
SDL_GPUTexture *scene_render_gpu_upload_rgba(SDL_GPUDevice *dev, const uint8 *rgba,
                                              int w, int h, bool generateMipmaps)
{
    if (!dev || !rgba || w <= 0 || h <= 0) return NULL;

    Uint32 levels = generateMipmaps ? mip_level_count(w, h) : 1;
    SDL_GPUTextureCreateInfo ti = {0};
    ti.type        = SDL_GPU_TEXTURETYPE_2D;
    ti.format      = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM;
    ti.width       = (Uint32)w;
    ti.height      = (Uint32)h;
    ti.layer_count_or_depth = 1;
    ti.num_levels  = levels;
    ti.usage       = SDL_GPU_TEXTUREUSAGE_SAMPLER
                    | (generateMipmaps ? SDL_GPU_TEXTUREUSAGE_COLOR_TARGET : 0);
    SDL_GPUTexture *tex = SDL_CreateGPUTexture(dev, &ti);
    if (!tex) return NULL;

    Uint32 sz = (Uint32)(w * h * 4);
    SDL_GPUTransferBufferCreateInfo tbi = {0};
    tbi.usage = SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD;
    tbi.size  = sz;
    SDL_GPUTransferBuffer *tb = SDL_CreateGPUTransferBuffer(dev, &tbi);
    if (!tb) { SDL_ReleaseGPUTexture(dev, tex); return NULL; }
    void *m = SDL_MapGPUTransferBuffer(dev, tb, false);
    if (!m) { SDL_ReleaseGPUTransferBuffer(dev, tb); SDL_ReleaseGPUTexture(dev, tex); return NULL; }
    memcpy(m, rgba, sz);
    SDL_UnmapGPUTransferBuffer(dev, tb);

    SDL_GPUCommandBuffer *cmd = SDL_AcquireGPUCommandBuffer(dev);
    if (!cmd) { SDL_ReleaseGPUTransferBuffer(dev, tb); SDL_ReleaseGPUTexture(dev, tex); return NULL; }
    SDL_GPUCopyPass *cp = SDL_BeginGPUCopyPass(cmd);
    if (!cp) { SDL_CancelGPUCommandBuffer(cmd); SDL_ReleaseGPUTransferBuffer(dev, tb); SDL_ReleaseGPUTexture(dev, tex); return NULL; }
    SDL_GPUTextureTransferInfo src = {.transfer_buffer = tb};
    SDL_GPUTextureRegion dst = {.texture = tex, .w = (Uint32)w, .h = (Uint32)h, .d = 1};
    SDL_UploadToGPUTexture(cp, &src, &dst, false);
    SDL_EndGPUCopyPass(cp);
    if (generateMipmaps && levels > 1)
        SDL_GenerateMipmapsForGPUTexture(cmd, tex);
    if (!SDL_SubmitGPUCommandBuffer(cmd)) {
        SDL_ReleaseGPUTransferBuffer(dev, tb);
        SDL_ReleaseGPUTexture(dev, tex);
        return NULL;
    }
    SDL_ReleaseGPUTransferBuffer(dev, tb);
    return tex;
}

/* Uploads a data buffer as a new GPU buffer (vertex/index/etc.), acquiring
 * and submitting its own dedicated command buffer synchronously -- see
 * scene_render_gpu_upload_rgba for why (one-off buffers, not per-frame
 * streaming data). Consolidated 2026-07-06 from three near-identical copies
 * (this function, game_render_hardware.c's hw_upload_gpu_buffer,
 * menu_render_gpu.c's UploadGPUBuffer). */
SDL_GPUBuffer *scene_render_gpu_upload_buffer(SDL_GPUDevice *dev, SDL_GPUBufferUsageFlags usage,
                                               const void *data, Uint32 size)
{
    if (!dev || !data || size == 0) return NULL;

    SDL_GPUBufferCreateInfo bi = {.usage = usage, .size = size};
    SDL_GPUBuffer *buf = SDL_CreateGPUBuffer(dev, &bi);
    if (!buf) return NULL;

    SDL_GPUTransferBufferCreateInfo tbi = {.usage = SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD, .size = size};
    SDL_GPUTransferBuffer *tb = SDL_CreateGPUTransferBuffer(dev, &tbi);
    if (!tb) { SDL_ReleaseGPUBuffer(dev, buf); return NULL; }

    void *m = SDL_MapGPUTransferBuffer(dev, tb, false);
    if (!m) { SDL_ReleaseGPUTransferBuffer(dev, tb); SDL_ReleaseGPUBuffer(dev, buf); return NULL; }
    memcpy(m, data, size);
    SDL_UnmapGPUTransferBuffer(dev, tb);

    SDL_GPUCommandBuffer *cmd = SDL_AcquireGPUCommandBuffer(dev);
    if (!cmd) { SDL_ReleaseGPUTransferBuffer(dev, tb); SDL_ReleaseGPUBuffer(dev, buf); return NULL; }
    SDL_GPUCopyPass *cp = SDL_BeginGPUCopyPass(cmd);
    if (!cp) { SDL_CancelGPUCommandBuffer(cmd); SDL_ReleaseGPUTransferBuffer(dev, tb); SDL_ReleaseGPUBuffer(dev, buf); return NULL; }
    SDL_GPUTransferBufferLocation srcloc = {.transfer_buffer = tb};
    SDL_GPUBufferRegion dstreg = {.buffer = buf, .size = size};
    SDL_UploadToGPUBuffer(cp, &srcloc, &dstreg, false);
    SDL_EndGPUCopyPass(cp);
    if (!SDL_SubmitGPUCommandBuffer(cmd)) {
        SDL_ReleaseGPUTransferBuffer(dev, tb);
        SDL_ReleaseGPUBuffer(dev, buf);
        return NULL;
    }
    SDL_ReleaseGPUTransferBuffer(dev, tb);
    return buf;
}

SDL_GPUTexture *get_flat_color_texture(SceneRendererGPU *r, int colorIdx)
{
    if (colorIdx < 0 || colorIdx >= 256) return NULL;
    if (r->flatColorCache[colorIdx]) return r->flatColorCache[colorIdx];
    uint8 rgba[4 * 4 * 4];
    const tColor *c = &palette[colorIdx];
    uint8 R = (uint8)((c->byR * 255) / 63);
    uint8 G = (uint8)((c->byG * 255) / 63);
    uint8 B = (uint8)((c->byB * 255) / 63);
    for (int i = 0; i < 16; i++) {
        rgba[i*4+0] = R; rgba[i*4+1] = G; rgba[i*4+2] = B; rgba[i*4+3] = 255;
    }
    r->flatColorCache[colorIdx] = scene_render_gpu_upload_rgba(r->device, rgba, 4, 4, true);
    return r->flatColorCache[colorIdx];
}

SDL_GPUTexture *scene_render_gpu_get_flat_color_texture(SceneRendererGPU *r, int colorIdx)
{
    return r ? get_flat_color_texture(r, colorIdx) : NULL;
}

/* Texture part of scene_render_gpu_create. */
void scene_gpu_textures_create(SceneRendererGPU *r, SDL_GPUDevice *device)
{
    for (int i = 0; i < 32; i++)
        r->texIdxToHandle[i] = SCENE_TEXTURE_HANDLE_INVALID;

    SDL_GPUSamplerCreateInfo si = {
        .min_filter     = SDL_GPU_FILTER_NEAREST,
        .mag_filter     = SDL_GPU_FILTER_NEAREST,
        .address_mode_u = SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE,
        .address_mode_v = SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE,
        .max_lod        = 1000.0f,
    };
    r->sampler = SDL_CreateGPUSampler(device, &si);

    SDL_GPUSamplerCreateInfo siNearest = {
        .min_filter     = SDL_GPU_FILTER_NEAREST,
        .mag_filter     = SDL_GPU_FILTER_NEAREST,
        .mipmap_mode    = SDL_GPU_SAMPLERMIPMAPMODE_NEAREST,
        .address_mode_u = SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE,
        .address_mode_v = SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE,
        .max_lod        = 0.0f,
    };
    r->samplerNearest = SDL_CreateGPUSampler(device, &siNearest);

    {
        /* Fully opaque so the tint alpha
         * passed to scene_render_gpu_screen_quad_darken() is the actual
         * final alpha, not multiplied against a second baked-in value. */
        uint8 darkenRgba[4 * 4 * 4];
        for (int i = 0; i < 16; i++) {
            darkenRgba[i*4+0] = 0; darkenRgba[i*4+1] = 0;
            darkenRgba[i*4+2] = 0; darkenRgba[i*4+3] = 255;
        }
        r->darkenTex = scene_render_gpu_upload_rgba(device, darkenRgba, 4, 4, true);
    }

    /* Solid gray textures approximating each shade_palette darkening level
     * (see g_sceneGpuShadeFactor / trackDarkenPipeline comments). Sampled as
     * the multiply-blend pass's source colour for TRANSPARENT non-textured
     * track quads. */
    for (int i = 0; i < SCENE_GPU_SHADE_LEVELS; i++) {
        uint8 shadeRgba[4 * 4 * 4];
        uint8 v = (uint8)(g_sceneGpuShadeFactor[i] * 255.0f);
        for (int p = 0; p < 16; p++) {
            shadeRgba[p*4+0] = v; shadeRgba[p*4+1] = v;
            shadeRgba[p*4+2] = v; shadeRgba[p*4+3] = 255;
        }
        r->shadeLevelTex[i] = scene_render_gpu_upload_rgba(device, shadeRgba, 4, 4, true);
    }
}

/* Texture part of scene_render_gpu_destroy (the samplers are released there). */
void scene_gpu_textures_release_all(SceneRendererGPU *r)
{
    for (int i = 1; i < SCENE_GPU_MAX_TEXTURE_SLOTS; i++) {
        if (!r->texSlots[i].in_use) continue;
        for (int t = 0; t < r->texSlots[i].numTiles; t++) {
            if (r->texSlots[i].tileTextures[t])
                SDL_ReleaseGPUTexture(r->device, r->texSlots[i].tileTextures[t]);
            if (r->texSlots[i].pairTextures[t])
                SDL_ReleaseGPUTexture(r->device, r->texSlots[i].pairTextures[t]);
        }
        free(r->texSlots[i].atlasRgbaCopy);
        r->texSlots[i].atlasRgbaCopy = NULL;
    }
    for (int i = 0; i < 256; i++) {
        if (r->flatColorCache[i])
            SDL_ReleaseGPUTexture(r->device, r->flatColorCache[i]);
    }
    if (r->darkenTex)     SDL_ReleaseGPUTexture(r->device, r->darkenTex);
    for (int i = 0; i < SCENE_GPU_SHADE_LEVELS; i++) {
        if (r->shadeLevelTex[i]) SDL_ReleaseGPUTexture(r->device, r->shadeLevelTex[i]);
    }
}

/* Returns the GPU texture for tile tile_idx within game tex_idx's slot, or NULL. */
SDL_GPUTexture *scene_render_gpu_get_tile_texture(SceneRendererGPU *r, int tex_idx, int tile_idx)
{
    if (!r || tex_idx < 0 || tex_idx >= 32) return NULL;
    SceneTextureHandle slotHandle = r->texIdxToHandle[tex_idx];
    if (slotHandle == SCENE_TEXTURE_HANDLE_INVALID) return NULL;
    const SceneGPUTextureSlot *s = &r->texSlots[slotHandle];
    if (!s->in_use || tile_idx < 0 || tile_idx >= s->numTiles) return NULL;
    return s->tileTextures[tile_idx];
}

/* Returns the tile texture used by the screen-space particle path. There is no
 * separate particle variant: this is the same texture as
 * scene_render_gpu_get_tile_texture (same texels, palette index 0 included). */
SDL_GPUTexture *scene_render_gpu_get_particle_tile_texture(SceneRendererGPU *r, int tex_idx, int tile_idx)
{
    return scene_render_gpu_get_tile_texture(r, tex_idx, tile_idx);
}

/* Texture part of scene_render_gpu_begin_frame. */
void scene_gpu_textures_begin_frame(SceneRendererGPU *r)
{
    /* Detect palette changes (setpal() writes palette[] directly; no GPU callback).
     * If the fingerprint changed since last frame, wait for GPU idle then purge
     * all cached flat-colour textures so they're recreated with the new palette. */
    {
        uint32_t h = 0;
        for (int i = 0; i < 256; i++)
            h = h * 2654435761u ^ ((uint32_t)palette[i].byR << 16
                                 | (uint32_t)palette[i].byG <<  8
                                 | (uint32_t)palette[i].byB);
        if (h != r->paletteCacheHash) {
            r->paletteCacheHash = h;
            /* Only stall for idle if there are textures the GPU may still be
             * using; skip the wait (and swapchain disruption) when the cache
             * is empty (e.g. always on the very first frame). */
            bool hasCached = false;
            for (int i = 0; i < 256; i++)
                if (r->flatColorCache[i]) { hasCached = true; break; }
            if (hasCached) {
                SDL_WaitForGPUIdle(r->device);
                for (int i = 0; i < 256; i++) {
                    if (r->flatColorCache[i]) {
                        SDL_ReleaseGPUTexture(r->device, r->flatColorCache[i]);
                        r->flatColorCache[i] = NULL;
                    }
                }
            }
        }
    }
}

static void rebuild_sampler(SceneRendererGPU *r)
{
    static const float k_aniso[] = {2.0f, 4.0f, 8.0f, 16.0f};
    int filter = r->textureFilter;
    int al = (r->anisotropyLevel >= 0 && r->anisotropyLevel <= 3) ? r->anisotropyLevel : 3;
    SDL_GPUSamplerCreateInfo si = {
        .min_filter        = (filter > 0) ? SDL_GPU_FILTER_LINEAR : SDL_GPU_FILTER_NEAREST,
        .mag_filter        = (filter > 0) ? SDL_GPU_FILTER_LINEAR : SDL_GPU_FILTER_NEAREST,
        .address_mode_u    = SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE,
        .address_mode_v    = SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE,
        .enable_anisotropy = (filter == 2),
        .max_anisotropy    = (filter == 2) ? k_aniso[al] : 1.0f,
        .mipmap_mode       = r->trilinear ? SDL_GPU_SAMPLERMIPMAPMODE_LINEAR
                                          : SDL_GPU_SAMPLERMIPMAPMODE_NEAREST,
        .mip_lod_bias      = r->lodBias,
        .max_lod           = r->disableMipmaps ? 0.0f : 1000.0f,
    };
    /* Create first: if creation fails the previous sampler stays in use
     * (with the previous filter settings) instead of r->sampler being NULL. */
    SDL_GPUSampler *pNew = SDL_CreateGPUSampler(r->device, &si);
    if (!pNew) {
        if (!r->samplerRebuildFailed)
            SDL_Log("scene_render_gpu: SDL_CreateGPUSampler failed (%s); "
                    "keeping the previous texture sampler", SDL_GetError());
        r->samplerRebuildFailed = true;
        return;
    }
    r->samplerRebuildFailed = false;
    if (r->sampler) SDL_ReleaseGPUSampler(r->device, r->sampler);
    r->sampler = pNew;
}

void scene_render_gpu_set_texture_filter(SceneRendererGPU *r, int filter)
{
    if (!r) return;
    r->textureFilter = filter;
    rebuild_sampler(r);
}

void scene_render_gpu_set_trilinear(SceneRendererGPU *r, bool enabled)
{
    if (!r) return;
    r->trilinear = enabled;
    rebuild_sampler(r);
}

void scene_render_gpu_set_disable_mipmaps(SceneRendererGPU *r, bool disabled)
{
    if (!r) return;
    r->disableMipmaps = disabled;
    rebuild_sampler(r);
}

void scene_render_gpu_set_anisotropy_level(SceneRendererGPU *r, int level)
{
    if (!r) return;
    r->anisotropyLevel = level;
    rebuild_sampler(r);
}

void scene_render_gpu_set_lod_bias(SceneRendererGPU *r, float bias)
{
    if (!r) return;
    r->lodBias = bias;
    rebuild_sampler(r);
}

/* --------------------------------------------------------------------------
 * Texture management
 * -------------------------------------------------------------------------- */

/* Like upload_rgba but records the upload into an EXISTING copy pass without
 * submitting the command buffer. The caller owns cmd/cp and must submit after
 * all tiles are staged. Returns the transfer buffer (caller releases it after
 * the submit); sets *out_tex on success, NULL on failure. */
static SDL_GPUTransferBuffer *stage_rgba_upload(SDL_GPUDevice *dev,
                                                 SDL_GPUCopyPass *cp,
                                                 const uint8 *rgba, int w, int h,
                                                 SDL_GPUTexture **out_tex)
{
    *out_tex = NULL;
    Uint32 levels = mip_level_count(w, h);
    SDL_GPUTextureCreateInfo ti = {0};
    ti.type                 = SDL_GPU_TEXTURETYPE_2D;
    ti.format               = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM;
    ti.width                = (Uint32)w;
    ti.height               = (Uint32)h;
    ti.layer_count_or_depth = 1;
    ti.num_levels           = levels;
    ti.usage                = SDL_GPU_TEXTUREUSAGE_SAMPLER | SDL_GPU_TEXTUREUSAGE_COLOR_TARGET;
    SDL_GPUTexture *tex = SDL_CreateGPUTexture(dev, &ti);
    if (!tex) return NULL;

    Uint32 sz = (Uint32)(w * h * 4);
    SDL_GPUTransferBufferCreateInfo tbi = {0};
    tbi.usage = SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD;
    tbi.size  = sz;
    SDL_GPUTransferBuffer *tb = SDL_CreateGPUTransferBuffer(dev, &tbi);
    if (!tb) { SDL_ReleaseGPUTexture(dev, tex); return NULL; }

    void *m = SDL_MapGPUTransferBuffer(dev, tb, false);
    if (!m) { SDL_ReleaseGPUTransferBuffer(dev, tb); SDL_ReleaseGPUTexture(dev, tex); return NULL; }
    memcpy(m, rgba, sz);
    SDL_UnmapGPUTransferBuffer(dev, tb);

    SDL_GPUTextureTransferInfo src = {.transfer_buffer = tb};
    SDL_GPUTextureRegion      dst  = {.texture = tex, .w = (Uint32)w, .h = (Uint32)h, .d = 1};
    SDL_UploadToGPUTexture(cp, &src, &dst, false);

    *out_tex = tex;
    return tb;
}

SceneTextureHandle scene_render_gpu_load_texture(SceneRendererGPU *r,
                                                  const uint8 *pixelData,
                                                  int width, int height,
                                                  int tex_idx, int texHalfRes)
{
    if (!r || !pixelData || width <= 0 || height <= 0)
        return SCENE_TEXTURE_HANDLE_INVALID;

    if (tex_idx >= 0 && tex_idx < 32) {
        SceneTextureHandle old = r->texIdxToHandle[tex_idx];
        if (old != SCENE_TEXTURE_HANDLE_INVALID)
            scene_render_gpu_free_texture(r, old);
    }

    int slotIdx = -1;
    for (int i = 1; i < SCENE_GPU_MAX_TEXTURE_SLOTS; i++) {
        if (!r->texSlots[i].in_use) { slotIdx = i; break; }
    }
    if (slotIdx < 0) return SCENE_TEXTURE_HANDLE_INVALID;

    int tileSize    = texHalfRes ? 32 : 64;
    int tilesPerRow = width  / tileSize;
    int numRows     = height / tileSize;
    int numTiles    = tilesPerRow * numRows;
    if (numTiles <= 0 || numTiles > SCENE_GPU_MAX_TILES_PER_SLOT)
        return SCENE_TEXTURE_HANDLE_INVALID;

    /* Convert full atlas to RGBA once, then extract each tile. */
    uint8 *atlasRgba = malloc((size_t)(width * height * 4));
    if (!atlasRgba) return SCENE_TEXTURE_HANDLE_INVALID;
    indexed_to_rgba(pixelData, palette, atlasRgba, width * height);

    uint8 *tileRgba = malloc((size_t)(tileSize * tileSize * 4));
    if (!tileRgba) { free(atlasRgba); return SCENE_TEXTURE_HANDLE_INVALID; }

    SceneGPUTextureSlot *s = &r->texSlots[slotIdx];
    memset(s, 0, sizeof(*s));
    s->numTiles    = numTiles;
    s->tileSize    = tileSize;
    s->tilesPerRow = tilesPerRow;
    s->tex_idx     = tex_idx;
    s->texHalfRes  = texHalfRes;
    s->in_use      = 1;
    /* Ownership of atlasRgba transfers here (see the final `free(atlasRgba)`
     * below being removed for the success path) -- kept alive for on-demand
     * PNG export of a picked tile/pair. */
    s->atlasRgbaCopy = atlasRgba;
    s->atlasWidth    = width;
    s->atlasHeight   = height;

    /* One command buffer for all tile + pair uploads for this slot.
     * Transfer buffers are collected and released after the single submit. */
    SDL_GPUCommandBuffer *uploadCmd = SDL_AcquireGPUCommandBuffer(r->device);
    if (!uploadCmd) {
        s->in_use = 0; free(tileRgba); free(atlasRgba); s->atlasRgbaCopy = NULL;
        return SCENE_TEXTURE_HANDLE_INVALID;
    }
    /* Max TBs: numTiles (tiles) + (numTiles-1) (pairs) < 2*numTiles */
    SDL_GPUTransferBuffer *tbs[SCENE_GPU_MAX_TILES_PER_SLOT * 2];
    int nTbs = 0;
    bool uploadOk = true;

    SDL_GPUCopyPass *cp = SDL_BeginGPUCopyPass(uploadCmd);
    if (!cp) {
        SDL_Log("scene_render_gpu: texture upload copy pass failed for tex_idx=%d (%s)",
                tex_idx, SDL_GetError());
        SDL_CancelGPUCommandBuffer(uploadCmd);
        s->in_use = 0; free(tileRgba); free(atlasRgba); s->atlasRgbaCopy = NULL;
        return SCENE_TEXTURE_HANDLE_INVALID;
    }

    /* --- Per-tile textures --- */
    for (int t = 0; t < numTiles && uploadOk; t++) {
        int col = t % tilesPerRow;
        int row = t / tilesPerRow;
        for (int y = 0; y < tileSize; y++) {
            int srcRow = row * tileSize + y;
            for (int x = 0; x < tileSize; x++) {
                int srcOff = (srcRow * width + col * tileSize + x) * 4;
                int dstOff = (y * tileSize + x) * 4;
                tileRgba[dstOff+0] = atlasRgba[srcOff+0];
                tileRgba[dstOff+1] = atlasRgba[srcOff+1];
                tileRgba[dstOff+2] = atlasRgba[srcOff+2];
                tileRgba[dstOff+3] = atlasRgba[srcOff+3];
            }
        }
        SDL_GPUTexture *tex = NULL;
        SDL_GPUTransferBuffer *tb = stage_rgba_upload(r->device, cp, tileRgba, tileSize, tileSize, &tex);
        if (!tb) { uploadOk = false; break; }
        tbs[nTbs++] = tb;
        s->tileTextures[t] = tex;
    }

    free(tileRgba);

    /* --- Pair textures: tile N (left) + tile N+1 (right), used for walls ---
     * SW's polyt reads both tiles through a SINGLE base pointer (tile N's own
     * address) with a 128-wide flat read (pTex[y*width+x], width fixed at
     * 256 regardless of tile size) and no per-tile bounds checking -- it
     * never actually looks up a second tile's address at all. For a
     * non-last-column tile this flat read still lines up perfectly with
     * tile N+1's own block (column offset col_n*tileSize+tileSize equals
     * (col_n+1)*tileSize, i.e. tile N+1's left edge, unshifted). For a
     * LAST-column tile, though, col_n*tileSize+tileSize lands exactly on
     * width (256) -- one full atlas row-stride -- so every row of the
     * "right" read actually comes from ONE ROW DOWN in tile (row_n, col=0)
     * (the first tile of tile N's own row), not from tile N+1 at all, except
     * for the tile's very last row, which spills past the row-stride
     * boundary into tile (row_n+1, col=0)'s first row. Reproduced exactly
     * below rather than approximated as a whole-tile substitution, since
     * whichever whole tile is picked (tile N mirrored, or tile N+1 whole)
     * only matches by coincidence when neighbouring tiles happen to look
     * alike -- it visibly fails when they don't (e.g. a pit-lane floor tile
     * whose row starts with an unrelated grass tile at column 0). */
    int pairW = 2 * tileSize;
    uint8 *pairRgba = uploadOk ? malloc((size_t)(pairW * tileSize * 4)) : NULL;
    if (pairRgba) {
        for (int n = 0; n + 1 < numTiles && uploadOk; n++) {
            int col_n  = n % tilesPerRow;
            int row_n  = n / tilesPerRow;
            int col_r  = (n + 1) % tilesPerRow;
            int row_r  = (n + 1) / tilesPerRow;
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
                    int srcOff = (srcRowL * width + col_n * tileSize + x) * 4;
                    int dstOff = (y * pairW + x) * 4;
                    pairRgba[dstOff+0] = atlasRgba[srcOff+0];
                    pairRgba[dstOff+1] = atlasRgba[srcOff+1];
                    pairRgba[dstOff+2] = atlasRgba[srcOff+2];
                    pairRgba[dstOff+3] = atlasRgba[srcOff+3];
                    srcOff = (srcRowR * width + srcColR + x) * 4;
                    dstOff = (y * pairW + tileSize + x) * 4;
                    pairRgba[dstOff+0] = atlasRgba[srcOff+0];
                    pairRgba[dstOff+1] = atlasRgba[srcOff+1];
                    pairRgba[dstOff+2] = atlasRgba[srcOff+2];
                    pairRgba[dstOff+3] = atlasRgba[srcOff+3];
                }
            }

            SDL_GPUTexture *tex = NULL;
            SDL_GPUTransferBuffer *tb = stage_rgba_upload(r->device, cp, pairRgba, pairW, tileSize, &tex);
            if (!tb) { uploadOk = false; break; }
            tbs[nTbs++] = tb;
            s->pairTextures[n] = tex;
        }
        free(pairRgba);
    }

    SDL_EndGPUCopyPass(cp);
    if (!SDL_SubmitGPUCommandBuffer(uploadCmd))
        uploadOk = false;

    for (int i = 0; i < nTbs; i++)
        SDL_ReleaseGPUTransferBuffer(r->device, tbs[i]);

    /* Generate mipmaps in small batches, each its own command buffer submit,
     * instead of every texture in the slot crammed into one submit. A single
     * slot can have up to ~2*256 textures (tiles + pairs)
     * needing mipmaps -- too many separate command buffer submits overloads
     * some Android GPU drivers, but cramming hundreds of
     * SDL_GenerateMipmapsForGPUTexture calls into a SINGLE submit risks the
     * same kind of overload from the other direction, so this batches into
     * fixed-size chunks instead of picking either extreme. Safe to submit
     * these after uploadCmd above: GPU submits on one device queue execute
     * in submission order, so the base-level pixel data is already resident
     * by the time these run. */
    if (uploadOk && mip_level_count(tileSize, tileSize) > 1) {
        SDL_GPUTexture *mipTexs[SCENE_GPU_MAX_TILES_PER_SLOT * 2];
        int nMipTexs = 0;
        for (int t = 0; t < numTiles; t++)
            if (s->tileTextures[t]) mipTexs[nMipTexs++] = s->tileTextures[t];
        for (int n = 0; n + 1 < numTiles; n++)
            if (s->pairTextures[n]) mipTexs[nMipTexs++] = s->pairTextures[n];

        for (int i = 0; i < nMipTexs; i += SCENE_GPU_MIPMAP_BATCH_SIZE) {
            SDL_GPUCommandBuffer *mipCmd = SDL_AcquireGPUCommandBuffer(r->device);
            if (!mipCmd) break;
            int batchEnd = i + SCENE_GPU_MIPMAP_BATCH_SIZE;
            if (batchEnd > nMipTexs) batchEnd = nMipTexs;
            for (int j = i; j < batchEnd; j++)
                SDL_GenerateMipmapsForGPUTexture(mipCmd, mipTexs[j]);
            if (!SDL_SubmitGPUCommandBuffer(mipCmd)) {
                uploadOk = false;
                break;
            }
        }
    }

    /* Loading a bank can enqueue dozens of command buffers.  In particular,
     * the Vulkan backend associates a fence with every submit and only
     * recycles those fences after completed work is retired.  Texture banks
     * are loaded back-to-back, so without a reclamation point the pending
     * fences can exhaust the backend's host allocations before the next bank
     * is staged.  Loading is already synchronous from the game's point of
     * view, making the end of a bank a safe and infrequent place to drain the
     * queue.  This also guarantees that deferred transfer-buffer releases
     * have completed before another bank allocates its staging resources. */
    if (!SDL_WaitForGPUIdle(r->device))
        uploadOk = false;

    SDL_Log("tex_idx=%d tiles=%d uploadOk=%d err=%s",
        tex_idx, numTiles, uploadOk, uploadOk ? "ok" : SDL_GetError());

    if (!uploadOk) {
        for (int t = 0; t < numTiles; t++) {
            if (s->tileTextures[t])         { SDL_ReleaseGPUTexture(r->device, s->tileTextures[t]);         s->tileTextures[t]         = NULL; }
            if (s->pairTextures[t])         { SDL_ReleaseGPUTexture(r->device, s->pairTextures[t]);         s->pairTextures[t]         = NULL; }
        }
        s->in_use = 0;
        free(s->atlasRgbaCopy);
        s->atlasRgbaCopy = NULL;
        return SCENE_TEXTURE_HANDLE_INVALID;
    }
    /* atlasRgba's ownership now belongs to s->atlasRgbaCopy on the success
     * path -- not freed here. */

    if (tex_idx >= 0 && tex_idx < 32)
        r->texIdxToHandle[tex_idx] = (SceneTextureHandle)slotIdx;

    return (SceneTextureHandle)slotIdx;
}

void scene_render_gpu_free_texture(SceneRendererGPU *r, SceneTextureHandle handle)
{
    if (!r || handle <= 0 || handle >= SCENE_GPU_MAX_TEXTURE_SLOTS) return;
    SceneGPUTextureSlot *s = &r->texSlots[handle];
    if (!s->in_use) return;
    for (int t = 0; t < s->numTiles; t++) {
        if (s->tileTextures[t]) {
            SDL_ReleaseGPUTexture(r->device, s->tileTextures[t]);
            s->tileTextures[t] = NULL;
        }
        if (s->pairTextures[t]) {
            SDL_ReleaseGPUTexture(r->device, s->pairTextures[t]);
            s->pairTextures[t] = NULL;
        }
    }
    if (s->tex_idx >= 0 && s->tex_idx < 32 && r->texIdxToHandle[s->tex_idx] == handle)
        r->texIdxToHandle[s->tex_idx] = SCENE_TEXTURE_HANDLE_INVALID;
    free(s->atlasRgbaCopy);
    memset(s, 0, sizeof(*s));
}

int scene_render_gpu_texture_slots_in_use(const SceneRendererGPU *r)
{
    int count = 0;

    if (!r) return 0;
    for (int i = 1; i < SCENE_GPU_MAX_TEXTURE_SLOTS; i++) {
        if (r->texSlots[i].in_use) count++;
    }
    return count;
}

int scene_render_gpu_textures_resident(const SceneRendererGPU *r)
{
    int count = 0;

    if (!r) return 0;
    for (int i = 1; i < SCENE_GPU_MAX_TEXTURE_SLOTS; i++) {
        const SceneGPUTextureSlot *s = &r->texSlots[i];
        if (!s->in_use) continue;
        for (int t = 0; t < s->numTiles; t++) {
            if (s->tileTextures[t]) count++;
            if (s->pairTextures[t]) count++;
        }
    }
    return count;
}

SceneTextureHandle scene_render_gpu_get_texture_handle(const SceneRendererGPU *r, int tex_idx)
{
    if (!r || tex_idx < 0 || tex_idx >= 32) return SCENE_TEXTURE_HANDLE_INVALID;
    return r->texIdxToHandle[tex_idx];
}
