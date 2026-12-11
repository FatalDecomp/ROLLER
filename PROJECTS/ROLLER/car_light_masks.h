#ifndef CAR_LIGHT_MASKS_H
#define CAR_LIGHT_MASKS_H

/* Light masks of the car texture files, for the hardware renderer's lit car
 * atlases (brake lights; an option, off by default).
 *
 * The rear lights of the road cars are painted into texture tiles, next to
 * the number plate and the body paint; they are not separate polygons. Tile
 * 20 (tail lights) is used by exactly one polygon per design (the upper rear
 * panel) and tile 5 (rear window, with a small centre light at one edge) by
 * one polygon too (carplans.c, measured). The same red palette colours are
 * used for lights and for some body paint, so a light is a texel that lies in
 * one of the file's rectangles below AND passes the rectangle's colour test.
 *
 * CPU only: no SDL. The caller converts the 8-bit car texture into RGBA and
 * calls car_light_apply() on the result. */

#include "types.h"
#include <stdbool.h>

/* Lit variants of a car atlas. Only the brake variant exists. */
typedef enum {
    CAR_LIGHT_VARIANT_BRAKE = 0,
    CAR_LIGHT_VARIANT_COUNT
} eCarLightVariant;

/* Colour test applied to the texels inside a rectangle. */
typedef enum {
    /* Red light texel: 6-bit palette colour with R >= 10, 4*G <= R and
     * 4*B <= R. Leaves black outlines, the orange number plates, pink,
     * orange and green body paint and the amber indicators unlit. */
    CAR_LIGHT_TEXELS_RED = 0,
    /* Every texel that is not transparent (index 0) and not near black
     * (largest 6-bit channel >= 10). For files whose lights are not painted
     * red (the advanced PULSE, brown lights). */
    CAR_LIGHT_TEXELS_ANY = 1
} eCarLightTexels;

/* A rectangle of one 64x64 tile, inclusive texel coordinates. */
typedef struct {
    uint8 byTile;
    uint8 byX0, byY0, byX1, byY1;
    uint8 byTexels;  /* eCarLightTexels */
} tCarLightRect;

typedef struct {
    const tCarLightRect *pRects;
    int                  iCount;
} tCarLightMask;

/* The mask of one variant for the texture file of a car type (eCarType,
 * carplans.h CarDesigns[].carType). bAdvancedCars selects the Y file for car
 * types 1-8, as LoadCarTexture does (graphics.c). Returns NULL when the file
 * has no lights (CAR_F1WACK) or the arguments are out of range. */
const tCarLightMask *car_light_mask(eCarLightVariant eVariant, int iCarType,
                                    bool bAdvancedCars);

/* True when a texel of colour *pColor (6-bit palette entry) inside the
 * rectangle is a light. */
bool car_light_texel_is_light(const tCarLightRect *pRect, const tColor *pColor);

/* Lit RGB of a light texel (8-bit channels). */
void car_light_lit_rgb(eCarLightVariant eVariant, const tColor *pColor,
                       uint8 abyRgb[3]);

/* Recolours the light texels of pMask in an RGBA atlas laid out like the
 * 8-bit car texture after sort_texture (256 texels wide, 64x64 tiles, four
 * per row; the same layout game_render_hardware.c build_car_atlas uses).
 * pTexData: the 8-bit texture; iNumTiles: its tile count; pPal: the palette
 * the RGBA atlas was converted with. Rectangles of tiles >= iNumTiles are
 * skipped. Returns the number of texels changed. */
int car_light_apply(const tCarLightMask *pMask, eCarLightVariant eVariant,
                    const uint8 *pTexData, int iNumTiles, const tColor *pPal,
                    uint8 *pRgba, int iAtlasW);

#endif /* CAR_LIGHT_MASKS_H */
