/* Screen quads of the GPU scene renderer: flat and textured particle quads,
 * the one-quad particle depth (set, then consumed by the next quad), the
 * pause-menu darken quad and the texParticle snapshot taken before a
 * secondary view queues its scene. The ranges are drawn by the passes in
 * scene_render_gpu_passes.c. */

#include "scene_render_gpu_internal.h"
#include <SDL3/SDL.h>
#include <stdbool.h>

/* A particle depth set by scene_render_gpu_set_particle_ndcz(_pervertex)
 * belongs to the next screen quad only. Once that quad is queued or dropped,
 * the depth goes back to 0 (near plane), so a quad whose caller sets no depth
 * (draw_smoke's in-car smoke, the replay panel boxes) draws over the 3D scene
 * like the SW overlay does, instead of reusing the depth of whatever quad came
 * before it (issue #322). */
static void consume_particle_depth(SceneRendererGPU *r)
{
    r->particleNdcZ     = 0.0f;
    r->useParticleNdcZv = false;
}

void scene_render_gpu_screen_quad_flat(SceneRendererGPU *r,
                                       const float ndcX[4], const float ndcY[4],
                                       float cr, float cg, float cb, float ca)
{
    if (!r) return;
    if (r->particleVerts && r->particleVertCount + 6 <= SCENE_GPU_MAX_PARTICLE_VERTS) {
        SceneGPUParticleVertex *v = r->particleVerts + r->particleVertCount;
        /* Two triangles (v0,v1,v2) and (v0,v2,v3) covering the quad. */
        static const int idx[6] = {0, 1, 2, 0, 2, 3};
        bool perZ = r->useParticleNdcZv;
        for (int i = 0; i < 6; i++) {
            int k = idx[i];
            float z = perZ ? r->particleNdcZv[k] : r->particleNdcZ;
            v[i] = (SceneGPUParticleVertex){ndcX[k], ndcY[k], z, cr, cg, cb, ca};
        }
        r->particleVertCount += 6;
    } else if (r->particleVerts) {
        r->capacityDrops.flatParticleQuads++;
    }
    /* Queued or dropped (buffer full), the quad has used its depth. */
    consume_particle_depth(r);
}

void scene_render_gpu_set_particle_ndcz(SceneRendererGPU *r, float ndcZ)
{
    if (!r) return;
    r->particleNdcZ     = ndcZ;
    /* The flat depth replaces any per-vertex depth that no quad consumed. */
    r->useParticleNdcZv = false;
}

void scene_render_gpu_set_particle_ndcz_pervertex(SceneRendererGPU *r, const float ndcZ[4])
{
    if (!r) return;
    r->particleNdcZv[0] = ndcZ[0];
    r->particleNdcZv[1] = ndcZ[1];
    r->particleNdcZv[2] = ndcZ[2];
    r->particleNdcZv[3] = ndcZ[3];
    r->useParticleNdcZv = true;
}

/* Accumulate a textured particle quad for this frame.
 * Returns true if accepted, false if full or texture conflicts (caller falls through to SW). */
bool scene_render_gpu_screen_quad_textured(SceneRendererGPU *r,
                                           const float ndcX[4], const float ndcY[4],
                                           SDL_GPUTexture *tex,
                                           float cr, float cg, float cb, float ca)
{
    if (!r || !r->texParticleVerts || !tex) return false;
    if (r->texParticleVertCount + 6 > SCENE_GPU_MAX_PARTICLE_VERTS) {
        r->capacityDrops.texParticleQuadsVertexLimit++;
        return false;
    }

    /* Extend the last range if it uses the same texture; otherwise open a new one.
     * Only checking the last range (not searching) guarantees each range's vertices
     * are contiguous in the flat buffer even when tiles interleave across particles. */
    int ri;
    if (r->texParticleRangeCount > 0 &&
        r->texParticleRanges[r->texParticleRangeCount - 1].tex == tex) {
        ri = r->texParticleRangeCount - 1;
    } else {
        if (r->texParticleRangeCount >= SCENE_GPU_MAX_TEX_RANGES) {
            r->capacityDrops.texParticleQuadsRangeLimit++;
            return false;
        }
        ri = r->texParticleRangeCount++;
        r->texParticleRanges[ri].tex   = tex;
        r->texParticleRanges[ri].start = r->texParticleVertCount;
        r->texParticleRanges[ri].count = 0;
    }

    static const float uvU[4] = {1.0f, 0.0f, 0.0f, 1.0f};
    static const float uvV[4] = {0.0f, 0.0f, 1.0f, 1.0f};
    static const int idx[6] = {0, 1, 2, 0, 2, 3};
    bool perZ = r->useParticleNdcZv;
    SceneGPUTexParticleVertex *v = r->texParticleVerts + r->texParticleVertCount;
    for (int i = 0; i < 6; i++) {
        int k = idx[i];
        float z = perZ ? r->particleNdcZv[k] : r->particleNdcZ;
        v[i] = (SceneGPUTexParticleVertex){ndcX[k], ndcY[k], z,
                                           uvU[k], uvV[k],
                                           cr, cg, cb, ca};
    }
    r->texParticleVertCount              += 6;
    r->texParticleRanges[ri].count       += 6;
    /* Consumed on success only. On a false return the depth stays set:
     * game_render_quad_screen then queues the same quad through
     * scene_render_gpu_screen_quad_flat, which must use it. */
    consume_particle_depth(r);
    return true;
}

/* Full-screen translucent black quad for the in-race pause-menu darken
 * effect. Uses the textured-particle path
 * (not scene_render_gpu_screen_quad_flat) deliberately: in 2-player mode,
 * flat-particle quads draw as a whole batch BEFORE textured-particle quads
 * in the same final render pass, regardless of queue order -- and each
 * player's composited view (game_render_flush_player_view) is itself an
 * OPAQUE textured-particle quad. A flat darken quad queued after both
 * composites would still get drawn first and be completely painted over by
 * them. Routing through the textured path instead means this quad's
 * position in texParticleRanges (and therefore its draw order) matches
 * when it was actually queued, so calling this after both players' views
 * have been composited correctly draws it on top of both halves. */
bool scene_render_gpu_screen_quad_darken(SceneRendererGPU *r, float alpha)
{
    if (!r || !r->darkenTex) return false;
    float ndcX[4] = { 1.0f, -1.0f, -1.0f, 1.0f };
    float ndcY[4] = { 1.0f,  1.0f, -1.0f, -1.0f };
    return scene_render_gpu_screen_quad_textured(r, ndcX, ndcY, r->darkenTex,
                                                  1.0f, 1.0f, 1.0f, alpha);
}

/* Call before a secondary view's own draw_road() runs (i.e. before any of
 * its scene content -- including real smoke/explosion particles, which use
 * this same texParticle path -- gets queued). Snapshots the current
 * texParticle counts so the next scene_render_gpu_flush_secondary_view()
 * call can correctly discard only what THIS view's own draw_road()
 * contributed, while still preserving an earlier secondary view's own
 * composite quad (added by its caller after ITS flush already ran). */
void scene_render_gpu_secondary_view_will_queue(SceneRendererGPU *r)
{
    if (!r) return;
    r->secPreTexParticleVertCount  = r->texParticleVertCount;
    r->secPreTexParticleRangeCount = r->texParticleRangeCount;
}
