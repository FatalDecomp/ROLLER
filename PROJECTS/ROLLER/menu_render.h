#ifndef MENU_RENDER_H
#define MENU_RENDER_H

#include <SDL3/SDL.h>
#include "types.h"
#include "func3.h"

typedef enum {
    MENU_RENDER_GPU,
    MENU_RENDER_SOFTWARE
} MenuRenderMode;

typedef enum {
    MENU_LAYER_BACKGROUND,  // behind 3D preview
    MENU_LAYER_PREVIEW,     // 3D preview (set automatically by draw_*_preview)
    MENU_LAYER_FOREGROUND   // on top of 3D preview
} MenuDrawLayer;

typedef struct MenuRenderer MenuRenderer;

// Lifecycle
MenuRenderer *menu_render_create(SDL_GPUDevice *device, SDL_Window *window);
/* Rebind a software-only renderer after replacing the presentation window. */
void menu_render_set_window(MenuRenderer *pRenderer, SDL_Window *pWindow);
void menu_render_destroy(MenuRenderer *renderer);

// Mode switching
void menu_render_set_mode(MenuRenderer *renderer, MenuRenderMode mode);
MenuRenderMode menu_render_get_mode(MenuRenderer *renderer);
MenuRenderMode menu_render_get_pending_mode(MenuRenderer *renderer);

// Asset conversion
int menu_render_load_blocks(MenuRenderer *renderer, int slot,
                            tBlockHeader *blocks, const tColor *palette);

// Frame lifecycle
void menu_render_begin_frame(MenuRenderer *renderer);
void menu_render_end_frame(MenuRenderer *renderer);

// Draw layer control (GPU only; software backend ignores this)
void menu_render_set_layer(MenuRenderer *renderer, MenuDrawLayer layer);

// Draw calls (between begin_frame / end_frame)
void menu_render_background(MenuRenderer *renderer, int slot);
void menu_render_sprite(MenuRenderer *renderer, int slot, int blockIdx,
                        int x, int y, int transparentColorIndex,
                        const tColor *palette);
void menu_render_box(MenuRenderer *renderer, int x, int y, int width,
                     int height, uint8 colorIndex, const tColor *palette);
void menu_render_fill(MenuRenderer *renderer, int x, int y, int width,
                      int height, uint8 colorIndex, const tColor *palette);

// Fade system
void menu_render_begin_fade(MenuRenderer *renderer, int direction, int durationFrames);
int menu_render_fade_active(MenuRenderer *renderer);

// Text rendering
void menu_render_text(MenuRenderer *renderer, int fontSlot, const char *text,
                      const char *mappingTable, int *charVOffsets,
                      int x, int y, uint8 colorReplace, int alignment,
                      const tColor *palette);
void menu_render_scaled_text(MenuRenderer *renderer, int fontSlot,
                             const char *text, const char *mappingTable,
                             int *charVOffsets, int x, int y,
                             uint8 colorReplace, unsigned int alignment,
                             int clipLeft, int clipRight,
                             const tColor *palette);

// 1 when the next frame draws with the GPU menu renderer (hardware mode
// selected and the GPU menu renderer exists or can be created), else 0.
int menu_render_uses_gpu(MenuRenderer *renderer);

// 3D mesh previews
void menu_render_load_car_mesh(MenuRenderer *renderer, int carIdx, const tColor *palette);
// Same, with the body variant func3.c DrawCar takes as byAnimFrame & 1
// (team-mate livery). Wheel animation stays at frame 0, as in DrawCar.
void menu_render_load_car_mesh_variant(MenuRenderer *renderer, int carIdx,
                                       int bodyVariant, const tColor *palette);

// A car drawn where and how func3.c DrawCar draws it: the camera orbits the
// origin at `distance` with elevation `angle` (TRIG units), the pose is
// Car[0]'s, the projection is SW's (VIEWDIST, xbase, ybase, scr_size) inside
// the SW scene viewport. The GPU path does not round to SW's whole pixels.
// Used by the winner screen.
typedef struct {
    int   carDesign;   // CarDesigns index; must be loaded with load_car_mesh_variant
    int   bodyVariant; // DrawCar byAnimFrame & 1
    float distance;    // DrawCar fDistance
    int   angle;       // DrawCar iAngle
    int   viewportX, viewportY, viewportW, viewportH; // SW scene viewport, 640x400 space
} MenuRenderCarScene;
void menu_render_draw_car_scene(MenuRenderer *renderer, const MenuRenderCarScene *scene);

void menu_render_free_car_mesh(MenuRenderer *renderer);
void menu_render_draw_car_preview(MenuRenderer *renderer, float angle, float distance,
                                  int carYaw,
                                  int destX, int destY, int destW, int destH);

void menu_render_load_track_mesh(MenuRenderer *renderer, const tColor *palette);
void menu_render_draw_track_preview(MenuRenderer *renderer, float cameraZ,
                                    int elevation, int yaw,
                                    int destX, int destY, int destW, int destH);

#endif
