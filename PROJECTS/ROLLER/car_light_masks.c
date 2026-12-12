#include "car_light_masks.h"

#include <stddef.h>

/* Rectangles of the brake light texels per car texture file.
 *
 * Tile 20: the tail lights on the upper rear panel. Tile 5: the centre
 * light at one edge of the rear window. The rectangles are the bounding boxes
 * of the red light areas measured in the retail texture files (all 17 car
 * files, X = standard set, Y = advanced set); inside each box the colour test
 * selects the light texels. Not lit:
 *  - RED28.BM (CAR_F1WACK, the formula car): its polygons are flat coloured
 *    and it has no lights.
 *  - The centre light of YPULSE, YGLOBAL and YZIZIN: it is painted in the body
 *    colour there (orange, green), so no rectangle is given.
 * The X and Y files of AUTO, DESILVA, GLOBAL, MILLION, MISSION and REISE have
 * their lights at the same texels; ZIZIN differs, and the PULSE lights are
 * red in X and brown in Y (measured). */

#define RED CAR_LIGHT_TEXELS_RED
#define ANY CAR_LIGHT_TEXELS_ANY

static const tCarLightRect s_aAuto[] = {
    { 20,  0, 32, 13, 54, RED }, { 20, 50, 32, 63, 54, RED },
    {  5, 25,  4, 36,  8, RED },
};
static const tCarLightRect s_aDesilva[] = {
    { 20,  0,  8, 20, 44, RED }, { 20, 43,  8, 63, 44, RED },
    { 20,  0, 52, 18, 62, RED }, { 20, 45, 52, 63, 62, RED },
    {  5, 25,  4, 36,  8, RED },
};
static const tCarLightRect s_aPulseX[] = {
    { 20,  0, 27, 14, 49, RED }, { 20, 49, 27, 63, 49, RED },
    {  5, 25,  4, 36,  8, RED },
};
static const tCarLightRect s_aPulseY[] = {
    { 20,  0, 27, 14, 49, ANY }, { 20, 49, 27, 63, 49, ANY },
};
static const tCarLightRect s_aGlobalX[] = {
    { 20,  1, 12, 15, 43, RED }, { 20, 48, 12, 62, 43, RED },
    {  5, 26, 57, 37, 62, RED },
};
static const tCarLightRect s_aGlobalY[] = {
    { 20,  1, 12, 15, 43, RED }, { 20, 48, 12, 62, 43, RED },
};
static const tCarLightRect s_aMillion[] = {
    { 20,  0, 19, 17, 53, RED }, { 20, 46, 19, 63, 53, RED },
    {  5, 25,  4, 36,  8, RED },
};
static const tCarLightRect s_aMission[] = {
    { 20,  0, 34, 18, 55, RED }, { 20, 45, 34, 63, 55, RED },
    {  5, 25,  4, 36,  8, RED },
};
static const tCarLightRect s_aZizinX[] = {
    { 20,  3, 13, 18, 41, RED }, { 20, 45, 13, 60, 41, RED },
    {  5, 25,  5, 36,  9, RED },
};
static const tCarLightRect s_aZizinY[] = {
    { 20,  3, 10, 24, 45, RED }, { 20, 41, 10, 62, 45, RED },
};
/* REISE (X and Y) and DEATH.BM share the light layout. */
static const tCarLightRect s_aReise[] = {
    { 20,  0,  7, 17, 39, RED }, { 20, 46,  7, 63, 39, RED },
    {  5, 25,  4, 36,  8, RED },
};

#undef RED
#undef ANY

#define CAR_LIGHT_MASK(a) { (a), (int)(sizeof(a) / sizeof((a)[0])) }

static const tCarLightMask s_aBrakeAuto[2]    = { CAR_LIGHT_MASK(s_aAuto),    CAR_LIGHT_MASK(s_aAuto) };
static const tCarLightMask s_aBrakeDesilva[2] = { CAR_LIGHT_MASK(s_aDesilva), CAR_LIGHT_MASK(s_aDesilva) };
static const tCarLightMask s_aBrakePulse[2]   = { CAR_LIGHT_MASK(s_aPulseX),  CAR_LIGHT_MASK(s_aPulseY) };
static const tCarLightMask s_aBrakeGlobal[2]  = { CAR_LIGHT_MASK(s_aGlobalX), CAR_LIGHT_MASK(s_aGlobalY) };
static const tCarLightMask s_aBrakeMillion[2] = { CAR_LIGHT_MASK(s_aMillion), CAR_LIGHT_MASK(s_aMillion) };
static const tCarLightMask s_aBrakeMission[2] = { CAR_LIGHT_MASK(s_aMission), CAR_LIGHT_MASK(s_aMission) };
static const tCarLightMask s_aBrakeZizin[2]   = { CAR_LIGHT_MASK(s_aZizinX),  CAR_LIGHT_MASK(s_aZizinY) };
static const tCarLightMask s_aBrakeReise[2]   = { CAR_LIGHT_MASK(s_aReise),   CAR_LIGHT_MASK(s_aReise) };
static const tCarLightMask s_brakeDeath       = CAR_LIGHT_MASK(s_aReise);

#undef CAR_LIGHT_MASK

const tCarLightMask *car_light_mask(eCarLightVariant eVariant, int iCarType,
                                    bool bAdvancedCars)
{
    /* All variants recolour the same texels. */
    if (eVariant < 0 || eVariant >= CAR_LIGHT_VARIANT_COUNT)
        return NULL;
    /* LoadCarTexture loads the Y file only for car types 1-8. */
    int iSet = bAdvancedCars ? 1 : 0;
    switch (iCarType) {
    case CAR_AUTO:    return &s_aBrakeAuto[iSet];
    case CAR_DESILVA: return &s_aBrakeDesilva[iSet];
    case CAR_PULSE:   return &s_aBrakePulse[iSet];
    case CAR_GLOBAL:  return &s_aBrakeGlobal[iSet];
    case CAR_MILLION: return &s_aBrakeMillion[iSet];
    case CAR_MISSION: return &s_aBrakeMission[iSet];
    case CAR_ZIZIN:   return &s_aBrakeZizin[iSet];
    case CAR_REISE:   return &s_aBrakeReise[iSet];
    case CAR_DEATH:   return &s_brakeDeath;
    default:          return NULL;  /* CAR_F1WACK: no lights */
    }
}

bool car_light_texel_is_light(const tCarLightRect *pRect, const tColor *pColor)
{
    int iR = pColor->byR, iG = pColor->byG, iB = pColor->byB;
    if (pRect->byTexels == CAR_LIGHT_TEXELS_ANY) {
        int iMax = iR > iG ? iR : iG;
        if (iB > iMax) iMax = iB;
        return iMax >= 10;
    }
    return iR >= 10 && 4 * iG <= iR && 4 * iB <= iR;
}

static uint8 car_light_channel(float fValue)
{
    if (fValue <= 0.0f) return 0;
    if (fValue >= 255.0f) return 255;
    return (uint8)(fValue + 0.5f);
}

void car_light_variant_rgb(eCarLightVariant eVariant, const tColor *pColor,
                           const tCarLightStrength *pStrength, uint8 abyRgb[3])
{
    float fIdleScale = pStrength ? pStrength->fIdleScale : CAR_LIGHT_IDLE_SCALE;
    float fLitBoost  = pStrength ? pStrength->fLitBoost  : CAR_LIGHT_LIT_BOOST;

    if (eVariant == CAR_LIGHT_VARIANT_HAZARD) {
        abyRgb[0] = CAR_LIGHT_HAZARD_R;
        abyRgb[1] = CAR_LIGHT_HAZARD_G;
        abyRgb[2] = CAR_LIGHT_HAZARD_B;
        return;
    }

    if (eVariant == CAR_LIGHT_VARIANT_IDLE) {
        /* The base colour as build_car_atlas converts it, scaled: same hue,
         * darker. */
        abyRgb[0] = car_light_channel((float)(pColor->byR * 255 / 63) * fIdleScale);
        abyRgb[1] = car_light_channel((float)(pColor->byG * 255 / 63) * fIdleScale);
        abyRgb[2] = car_light_channel((float)(pColor->byB * 255 / 63) * fIdleScale);
        return;
    }

    /* Lit: full red; green and blue rise with the texel's heat, so the
     * brightest texels turn white-hot and dim edge texels stay red or orange.
     * The light keeps its painted detail through the brightness ramp. */
    int iMax = pColor->byR > pColor->byG ? pColor->byR : pColor->byG;
    if (pColor->byB > iMax) iMax = pColor->byB;
    if (iMax > 63) iMax = 63;
    float t = (float)iMax / 63.0f;
    float fHeat = fLitBoost * t * t * t;
    if (fHeat < 0.0f) fHeat = 0.0f;
    if (fHeat > 1.0f) fHeat = 1.0f;
    abyRgb[0] = 255;
    abyRgb[1] = car_light_channel(40.0f + 215.0f * fHeat);
    abyRgb[2] = car_light_channel(16.0f + 200.0f * fHeat * fHeat);
}

int car_light_apply(const tCarLightMask *pMask, eCarLightVariant eVariant,
                    const tCarLightStrength *pStrength,
                    const uint8 *pTexData, int iNumTiles, const tColor *pPal,
                    uint8 *pRgba, int iAtlasW)
{
    int iChanged = 0;
    if (!pMask || !pTexData || !pPal || !pRgba)
        return 0;
    for (int r = 0; r < pMask->iCount; r++) {
        const tCarLightRect *pRect = &pMask->pRects[r];
        if (pRect->byTile >= iNumTiles || pRect->byX1 > 63 || pRect->byY1 > 63)
            continue;
        int iCol = pRect->byTile % 4, iRow = pRect->byTile / 4;
        for (int y = pRect->byY0; y <= pRect->byY1; y++) {
            for (int x = pRect->byX0; x <= pRect->byX1; x++) {
                /* Same addressing as build_car_atlas. */
                int iSrc = (iRow * 64 + y) * 256 + iCol * 64 + x;
                uint8 byIdx = pTexData[iSrc];
                if (byIdx == 0)
                    continue;  /* transparent */
                if (!car_light_texel_is_light(pRect, &pPal[byIdx]))
                    continue;
                uint8 *pPx = &pRgba[((iRow * 64 + y) * iAtlasW + iCol * 64 + x) * 4];
                car_light_variant_rgb(eVariant, &pPal[byIdx], pStrength, pPx);
                ++iChanged;
            }
        }
    }
    return iChanged;
}
