#ifndef CAR_MESH_GPU_H
#define CAR_MESH_GPU_H

/* Car body mesh for the hardware renderer, shared by the race renderer
 * (game_render_hardware.c) and the menu renderer (menu_render_gpu.c).
 *
 * Builds the body polygons of one car design as vertices and indices in car
 * space (game coordinates: X forward, Y lateral, Z up), for one wheel
 * animation frame and one body variant. CPU only: the caller builds and
 * uploads the texture atlas and the GPU buffers, and adds its own shadow. */

#include "types.h"
#include "carplans.h"  /* tAnimation */
#include <stdbool.h>

/* Layout used by the car mesh pipelines (menu_mesh and game_car shaders):
 * 36 bytes, position, uv, colour. */
typedef struct {
    float position[3];
    float uv[2];
    float color[4];
} CarMeshGpuVertex;

/* Upper bounds per car polygon: a front quad and a reversed back quad. */
#define CAR_MESH_GPU_MAX_VERTICES_PER_POLYGON 8
#define CAR_MESH_GPU_MAX_INDICES_PER_POLYGON  12

/* The car texture atlas as the mesh sees it: 256 texels wide, 64x64 tiles,
 * 4 tiles per row, one white row at the bottom. */
typedef struct {
    bool  hasAtlas;  /* false: every polygon is flat coloured */
    int   numTiles;  /* tiles in the atlas */
    float atlasH;    /* atlas height in texels (1.0 when there is no atlas) */
    float whiteU;    /* a white texel, sampled by flat coloured polygons */
    float whiteV;
} CarMeshGpuAtlas;

/* Fills the atlas description. hasAtlas is true when the atlas texture
 * exists and numTiles > 0. Without an atlas the white texel is (0.5, 0.5),
 * the centre of the 1x1 white texture the callers bind instead. */
CarMeshGpuAtlas car_mesh_gpu_atlas(bool atlasExists, int numTiles, int atlasH);

/* Texture word of a polygon after the animation lookup. Entries 0-3 are
 * wheel animations and take animFrame; entries 4 and up are body variants
 * and take bodyVariant. A frame past the entry's count falls back to 0. */
uint32 car_mesh_gpu_resolve_tex(uint32 rawTex, const tAnimation *pAnms,
                                int animFrame, int bodyVariant);

/* Builds the body of car design designIdx (0..CAR_DESIGN_DEATH):
 *  - one front quad per polygon without SURFACE_FLAG_SKIP_RENDER;
 *  - one reversed back quad per FLIP_BACKFACE polygon (pBacks[] texture when
 *    the polygon also has SURFACE_FLAG_BACK, else the front texture). Each
 *    back vertex keeps the texture corner it has on the front face.
 * Polygons with only SURFACE_FLAG_BACK get no back quad.
 * advancedCars: TEX_OFF_ADVANCED_CARS is on (flat colour remap applies).
 * vertices and indices must hold numPols times the per-polygon maximum.
 * Returns false (counts 0) when the design has no polygons or coordinates. */
bool car_mesh_gpu_build_body(int designIdx, int animFrame, int bodyVariant,
                             const tColor *pal, bool advancedCars,
                             const CarMeshGpuAtlas *atlas,
                             CarMeshGpuVertex *vertices, uint32 *indices,
                             int *outVertCount, int *outIdxCount);

#endif /* CAR_MESH_GPU_H */
