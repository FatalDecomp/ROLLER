#include "menu_render.h"
#include "roller.h"
#include "menu_render_gpu.h"
#include "menu_render_software.h"
#include "3d.h"
#include "sound.h"
#include "phone_ui.h"
#include "touch_ui.h"

#include <stdlib.h>
#include <string.h>

#define MENU_RENDER_MAX_SLOTS 16
#define MENU_RENDER_WIDTH 640
#define MENU_RENDER_HEIGHT 400

struct MenuRenderer {
    MenuRenderMode mode;
    MenuRenderMode pendingMode;
    MenuRendererGPU *gpu;
    MenuRendererSoftware *sw;
    SDL_GPUDevice *device;
    SDL_Window *window;
    tBlockHeader *cachedBlocks[MENU_RENDER_MAX_SLOTS];
    uint32 cachedBlocksBytes[MENU_RENDER_MAX_SLOTS];
    void *cachedBlocksCopy[MENU_RENDER_MAX_SLOTS]; /* malloc'd snapshot, immune to fre() */
    const tColor *cachedPalettes[MENU_RENDER_MAX_SLOTS];
    int gpuBlockLoaded[MENU_RENDER_MAX_SLOTS];
    int gpuBlockDirty[MENU_RENDER_MAX_SLOTS];
};

#if !defined(IS_WASM)
static int menu_render_wants_gpu_assets(MenuRenderer *renderer) {
    return renderer && renderer->gpu &&
           (renderer->mode == MENU_RENDER_GPU ||
            renderer->pendingMode == MENU_RENDER_GPU);
}

static MenuRenderMode menu_render_effective_mode(MenuRenderer *renderer) {
    if (!renderer)
        return MENU_RENDER_SOFTWARE;
    /* Fades must target whichever renderer is actually drawing THIS frame, i.e.
     * "mode" -- not "pendingMode", which only takes effect at the next
     * begin_frame. Routing on pendingMode let a fade begun on the same frame
     * as a mode-switch request land on the renderer that wasn't drawing yet,
     * permanently orphaning its fade state (e.g. stuck fully opaque black)
     * since the switch's own end of the fade pair would then dispatch to the
     * OTHER renderer once mode had caught up. */
    if (renderer->mode == MENU_RENDER_GPU && !renderer->gpu)
        return MENU_RENDER_SOFTWARE;
    return renderer->mode;
}

static int menu_render_upload_gpu_slot(MenuRenderer *renderer, int slot) {
    if (!renderer || !renderer->gpu || slot < 0 || slot >= MENU_RENDER_MAX_SLOTS)
        return 0;
    if (!renderer->cachedBlocks[slot] || !renderer->cachedPalettes[slot])
        return 0;
    /* Use the private copy when available — it stays valid after the game
     * calls fre() on the original front_vga pointer. */
    tBlockHeader *uploadBlocks = renderer->cachedBlocksCopy[slot]
                                 ? (tBlockHeader *)renderer->cachedBlocksCopy[slot]
                                 : renderer->cachedBlocks[slot];
    int uploaded = menu_render_gpu_load_blocks(renderer->gpu, slot,
        uploadBlocks, renderer->cachedPalettes[slot],
        renderer->cachedBlocksBytes[slot]);
    renderer->gpuBlockLoaded[slot] = uploaded != 0;
    renderer->gpuBlockDirty[slot] = 0;
    return uploaded;
}

static void menu_render_upload_dirty_gpu_blocks(MenuRenderer *renderer) {
    if (!renderer || !renderer->gpu)
        return;
    for (int i = 0; i < MENU_RENDER_MAX_SLOTS; i++) {
        if (renderer->gpuBlockDirty[i])
            menu_render_upload_gpu_slot(renderer, i);
    }
}
#endif

MenuRenderer *menu_render_create(SDL_GPUDevice *device, SDL_Window *window) {
    MenuRenderer *r = calloc(1, sizeof(MenuRenderer));
    r->device = device;
    r->window = window;
    r->sw = menu_render_sw_create(device, window);
#if !defined(IS_WASM)
    if (device && window) {
        r->gpu = menu_render_gpu_create(device, window);
    }
#endif
    r->mode = MENU_RENDER_SOFTWARE;
    r->pendingMode = MENU_RENDER_SOFTWARE;
    return r;
}

void menu_render_set_window(MenuRenderer *pRenderer, SDL_Window *pWindow) {
    if (!pRenderer || pRenderer->gpu)
        return;
    pRenderer->window = pWindow;
    menu_render_sw_set_window(pRenderer->sw, pWindow);
}

void menu_render_destroy(MenuRenderer *renderer) {
    if (!renderer) return;
#if !defined(IS_WASM)
    if (renderer->gpu)
        menu_render_gpu_destroy(renderer->gpu);
#endif
    menu_render_sw_destroy(renderer->sw);
    for (int i = 0; i < MENU_RENDER_MAX_SLOTS; i++)
        free(renderer->cachedBlocksCopy[i]);
    free(renderer);
}

void menu_render_set_mode(MenuRenderer *renderer, MenuRenderMode mode) {
    if (!renderer) return;
#if defined(IS_WASM)
    if (mode == MENU_RENDER_GPU)
        SDL_Log("menu_render: GPU mode is unavailable on wasm; keeping software mode");
    renderer->mode = MENU_RENDER_SOFTWARE;
    renderer->pendingMode = MENU_RENDER_SOFTWARE;
    return;
#else
    if (mode == MENU_RENDER_GPU && renderer->pendingMode != MENU_RENDER_GPU) {
        for (int i = 0; i < MENU_RENDER_MAX_SLOTS; i++) {
            if (renderer->cachedBlocks[i])
                renderer->gpuBlockDirty[i] = 1;
        }
    }
    renderer->pendingMode = mode;
#endif
}

MenuRenderMode menu_render_get_mode(MenuRenderer *renderer) {
    if (!renderer) return MENU_RENDER_SOFTWARE;
    return renderer->mode;
}

MenuRenderMode menu_render_get_pending_mode(MenuRenderer *renderer) {
    if (!renderer) return MENU_RENDER_SOFTWARE;
    return renderer->pendingMode;
}

int menu_render_load_blocks(MenuRenderer *renderer, int slot,
                            tBlockHeader *blocks, const tColor *palette) {
    if (!renderer) return 1;
    if (slot >= 0 && slot < MENU_RENDER_MAX_SLOTS) {
        renderer->cachedBlocks[slot] = blocks;
        renderer->cachedBlocksBytes[slot] = getbuffer_size(blocks);
        renderer->cachedPalettes[slot] = palette;
        renderer->gpuBlockDirty[slot] = 1;
        /* Take a private copy so the GPU upload is safe even after fre(). */
        free(renderer->cachedBlocksCopy[slot]);
        renderer->cachedBlocksCopy[slot] = NULL;
        if (renderer->cachedBlocksBytes[slot] > 0) {
            renderer->cachedBlocksCopy[slot] = malloc(renderer->cachedBlocksBytes[slot]);
            if (renderer->cachedBlocksCopy[slot])
                memcpy(renderer->cachedBlocksCopy[slot], blocks, renderer->cachedBlocksBytes[slot]);
        }
    }
    menu_render_sw_load_blocks(renderer->sw, slot, blocks, palette);
#if !defined(IS_WASM)
    if (menu_render_wants_gpu_assets(renderer) &&
        slot >= 0 && slot < MENU_RENDER_MAX_SLOTS)
        return menu_render_upload_gpu_slot(renderer, slot);
#endif
    return 0;
}

#if !defined(IS_WASM)
/* Creates the GPU menu renderer when GPU mode is pending and it does not exist
 * yet; falls back to software mode when that fails. */
static void menu_render_ensure_pending_gpu(MenuRenderer *renderer) {
    if (renderer->pendingMode == MENU_RENDER_GPU && !renderer->gpu) {
#if !defined(ROLLER_EDITOR_CORE)
        if (ROLLEREnsureGPUDevice()) {
            renderer->device = ROLLERGetGPUDevice();
            renderer->gpu = menu_render_gpu_create(renderer->device, renderer->window);
        }
#endif
        if (!renderer->gpu)
            renderer->pendingMode = MENU_RENDER_SOFTWARE;
    }
}
#endif

int menu_render_uses_gpu(MenuRenderer *renderer) {
    if (!renderer) return 0;
#if defined(IS_WASM)
    return 0;
#else
    menu_render_ensure_pending_gpu(renderer);
    return renderer->pendingMode == MENU_RENDER_GPU && renderer->gpu != NULL;
#endif
}

void menu_render_begin_frame(MenuRenderer *renderer) {
    if (!renderer) return;
#if defined(IS_WASM)
    renderer->mode = MENU_RENDER_SOFTWARE;
    renderer->pendingMode = MENU_RENDER_SOFTWARE;
    menu_render_sw_begin_frame(renderer->sw);
#else
    menu_render_ensure_pending_gpu(renderer);

    if (renderer->pendingMode == MENU_RENDER_GPU)
        menu_render_upload_dirty_gpu_blocks(renderer);

    if (renderer->pendingMode != renderer->mode) {
        if (renderer->pendingMode == MENU_RENDER_SOFTWARE) {
            // GPU fade doesn't update pal_addr; restore from base palette
            for (int i = 0; i < 256; i++)
                pal_addr[i] = palette[i];
        }
        renderer->mode = renderer->pendingMode;
    }

    if (renderer->mode == MENU_RENDER_GPU && renderer->gpu)
        menu_render_gpu_begin_frame(renderer->gpu);
    else
        menu_render_sw_begin_frame(renderer->sw);
#endif
}

void menu_render_end_frame(MenuRenderer *renderer) {
    if (!renderer) return;
    if (ROLLERPhoneUIActive()) {
        touch_ui_register_buttons(MENU_RENDER_WIDTH, MENU_RENDER_HEIGHT);
        touch_ui_handle_buttons();
    }
    menu_render_set_layer(renderer, MENU_LAYER_FOREGROUND);
    if (ROLLERPhoneUIActive())
        touch_ui_render_menu(renderer, MENU_RENDER_WIDTH, MENU_RENDER_HEIGHT);
#if !defined(IS_WASM)
    if (renderer->mode == MENU_RENDER_GPU && renderer->gpu)
        menu_render_gpu_end_frame(renderer->gpu);
    else
#endif
    menu_render_sw_end_frame(renderer->sw);
}

void menu_render_set_layer(MenuRenderer *renderer, MenuDrawLayer layer) {
    if (!renderer) return;
#if !defined(IS_WASM)
    if (renderer->mode == MENU_RENDER_GPU && renderer->gpu)
        menu_render_gpu_set_layer(renderer->gpu, layer);
#else
    (void)layer;
#endif
}

void menu_render_background(MenuRenderer *renderer, int slot) {
    if (!renderer) return;
#if !defined(IS_WASM)
    if (renderer->mode == MENU_RENDER_GPU && renderer->gpu)
        menu_render_gpu_background(renderer->gpu, slot);
    else
#endif
        menu_render_sw_background(renderer->sw, slot);
}

void menu_render_sprite(MenuRenderer *renderer, int slot, int blockIdx,
                        int x, int y, int transparentColorIndex,
                        const tColor *palette) {
    if (!renderer) return;
#if !defined(IS_WASM)
    if (renderer->mode == MENU_RENDER_GPU && renderer->gpu)
        menu_render_gpu_sprite(renderer->gpu, slot, blockIdx, x, y,
                               transparentColorIndex, palette);
    else
#endif
        menu_render_sw_sprite(renderer->sw, slot, blockIdx, x, y,
                              transparentColorIndex, palette);
}

void menu_render_box(MenuRenderer *renderer, int x, int y, int width,
                     int height, uint8 colorIndex, const tColor *palette) {
    if (!renderer) return;
#if !defined(IS_WASM)
    if (renderer->mode == MENU_RENDER_GPU && renderer->gpu)
        menu_render_gpu_box(renderer->gpu, x, y, width, height,
                            colorIndex, palette);
    else
#endif
        menu_render_sw_box(renderer->sw, x, y, width, height,
                           colorIndex, palette);
}

void menu_render_fill(MenuRenderer *renderer, int x, int y, int width,
                      int height, uint8 colorIndex, const tColor *palette) {
    if (!renderer) return;
#if !defined(IS_WASM)
    if (renderer->mode == MENU_RENDER_GPU && renderer->gpu)
        menu_render_gpu_fill(renderer->gpu, x, y, width, height,
                             colorIndex, palette);
    else
#endif
        menu_render_sw_fill(renderer->sw, x, y, width, height,
                            colorIndex, palette);
}

void menu_render_begin_fade(MenuRenderer *renderer, int direction,
                            int durationFrames) {
    if (!renderer) return;
#if !defined(IS_WASM)
    if (menu_render_effective_mode(renderer) == MENU_RENDER_GPU) {
        if (direction)
            fade_audio_restore();
        menu_render_gpu_begin_fade(renderer->gpu, direction, durationFrames);
    } else {
#endif
        menu_render_sw_begin_fade(renderer->sw, direction, durationFrames);
#if !defined(IS_WASM)
    }
#endif
}

int menu_render_fade_active(MenuRenderer *renderer) {
    if (!renderer) return 0;
#if !defined(IS_WASM)
    if (menu_render_effective_mode(renderer) == MENU_RENDER_GPU)
        return menu_render_gpu_fade_active(renderer->gpu);
    else
#endif
        return menu_render_sw_fade_active(renderer->sw);
}

void menu_render_text(MenuRenderer *renderer, int fontSlot, const char *text,
                      const char *mappingTable, int *charVOffsets,
                      int x, int y, uint8 colorReplace, int alignment,
                      const tColor *palette) {
    if (!renderer) return;
#if !defined(IS_WASM)
    if (renderer->mode == MENU_RENDER_GPU && renderer->gpu)
        menu_render_gpu_text(renderer->gpu, fontSlot, text, mappingTable,
                             charVOffsets, x, y, colorReplace, alignment,
                             palette);
    else
#endif
        menu_render_sw_text(renderer->sw, fontSlot, text, mappingTable,
                            charVOffsets, x, y, colorReplace, alignment,
                            palette);
}

void menu_render_scaled_text(MenuRenderer *renderer, int fontSlot,
                             const char *text, const char *mappingTable,
                             int *charVOffsets, int x, int y,
                             uint8 colorReplace, unsigned int alignment,
                             int clipLeft, int clipRight,
                             const tColor *palette) {
    if (!renderer) return;
#if !defined(IS_WASM)
    if (renderer->mode == MENU_RENDER_GPU && renderer->gpu)
        menu_render_gpu_scaled_text(renderer->gpu, fontSlot, text, mappingTable,
                                    charVOffsets, x, y, colorReplace, alignment,
                                    clipLeft, clipRight, palette);
    else
#endif
        menu_render_sw_scaled_text(renderer->sw, fontSlot, text, mappingTable,
                                   charVOffsets, x, y, colorReplace, alignment,
                                   clipLeft, clipRight, palette);
}

void menu_render_load_car_mesh(MenuRenderer *renderer, int carIdx,
                               const tColor *palette) {
    menu_render_load_car_mesh_variant(renderer, carIdx, 0, palette);
}

void menu_render_load_car_mesh_variant(MenuRenderer *renderer, int carIdx,
                                       int bodyVariant, const tColor *palette) {
    if (!renderer) return;
#if !defined(IS_WASM)
    if (menu_render_wants_gpu_assets(renderer))
        menu_render_gpu_load_car_mesh_variant(renderer->gpu, carIdx, bodyVariant, palette);
#else
    (void)bodyVariant;
#endif
    // SW DrawCar applies the body variant at draw time.
    menu_render_sw_load_car_mesh(renderer->sw, carIdx, palette);
}

void menu_render_draw_car_scene(MenuRenderer *renderer, const MenuRenderCarScene *scene) {
    if (!renderer || !scene) return;
#if !defined(IS_WASM)
    if (renderer->mode == MENU_RENDER_GPU && renderer->gpu)
        menu_render_gpu_draw_car_scene(renderer->gpu, scene);
    else
#endif
        menu_render_sw_draw_car_scene(renderer->sw, scene);
}

void menu_render_free_car_mesh(MenuRenderer *renderer) {
    if (!renderer) return;
#if !defined(IS_WASM)
    if (renderer->gpu)
        menu_render_gpu_free_car_mesh(renderer->gpu);
#endif
    menu_render_sw_free_car_mesh(renderer->sw);
}

void menu_render_draw_car_preview(MenuRenderer *renderer, float angle,
                                  float distance, int carYaw,
                                  int destX, int destY, int destW, int destH) {
    if (!renderer) return;
#if !defined(IS_WASM)
    if (renderer->mode == MENU_RENDER_GPU && renderer->gpu)
        menu_render_gpu_draw_car_preview(renderer->gpu, angle, distance, carYaw,
                                         destX, destY, destW, destH);
    else
#endif
        menu_render_sw_draw_car_preview(renderer->sw, angle, distance, carYaw,
                                        destX, destY, destW, destH);
}

void menu_render_load_track_mesh(MenuRenderer *renderer, const tColor *palette) {
    if (!renderer) return;
#if !defined(IS_WASM)
    if (menu_render_wants_gpu_assets(renderer))
        menu_render_gpu_load_track_mesh(renderer->gpu, palette);
#endif
    menu_render_sw_load_track_mesh(renderer->sw, palette);
}

void menu_render_draw_track_preview(MenuRenderer *renderer, float cameraZ,
                                    int elevation, int yaw,
                                    int destX, int destY, int destW, int destH) {
    if (!renderer) return;
#if !defined(IS_WASM)
    if (renderer->mode == MENU_RENDER_GPU && renderer->gpu)
        menu_render_gpu_draw_track_preview(renderer->gpu, cameraZ, elevation, yaw,
                                           destX, destY, destW, destH);
    else
#endif
        menu_render_sw_draw_track_preview(renderer->sw, cameraZ, elevation, yaw,
                                          destX, destY, destW, destH);
}
