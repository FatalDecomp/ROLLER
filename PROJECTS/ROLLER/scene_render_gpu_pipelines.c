/* Pipelines of the GPU scene renderer.
 *
 * One table (s_sceneGpuPipelines) describes every SDL_GPUGraphicsPipeline
 * member of SceneRendererGPU: the shaders it uses, how it is created and the
 * rebuild set it belongs to. scene_gpu_pipelines_build creates the pipelines
 * of the requested sets and replaces the current ones only when every one of
 * them was created; scene_gpu_pipelines_release_all releases all of them.
 *
 * The make_*_pipeline functions hold each pipeline's fixed state. Some of it
 * is deliberate quirk, kept as found (read from the code, effect not
 * measured): the tree pipeline sets depth bias factors without enabling the
 * bias, the car pipeline enables the bias with zero factors, the legacy
 * shadow and track darken pipelines leave the cull mode at its zero value
 * (none), the sign depth pipelines are always single-sample, and the HUD
 * pipeline has no depth target and no sample count (single-sample). */

#include "scene_render_gpu_internal.h"
#include "game_scene_shaders.h"   /* scene vertex/pixel SPIRV+MSL */
#if defined(_WIN32)
#include "game_dxil_shaders.h"    /* scene/car/HUD/particle DXIL */
#endif
#include "game_hud_shaders.h"     /* HUD overlay vertex/pixel */
#include "game_particle_shaders.h" /* particle vertex/pixel */
#include <SDL3/SDL.h>
#include <stdbool.h>
#include <stddef.h>

#if defined(_WIN32)
static bool find_dxil_shader(const unsigned char *pbySpirv,
                             const unsigned char **ppbyDxil,
                             unsigned int *puiDxilSize)
{
#define MATCH_DXIL_SHADER(name) \
    if (pbySpirv == name##_spirv) { \
        *ppbyDxil = name##_dxil; \
        *puiDxilSize = name##_dxil_size; \
        return true; \
    }
    MATCH_DXIL_SHADER(game_scene_vertex)
    MATCH_DXIL_SHADER(game_scene_pixel)
    MATCH_DXIL_SHADER(game_scene_pixel_blend)
    MATCH_DXIL_SHADER(game_scene_track_darken_pixel)
    MATCH_DXIL_SHADER(game_scene_sign_pixel)
    MATCH_DXIL_SHADER(game_car_vertex)
    MATCH_DXIL_SHADER(game_car_pixel)
    MATCH_DXIL_SHADER(game_hud_vertex)
    MATCH_DXIL_SHADER(game_hud_pixel)
    MATCH_DXIL_SHADER(game_particle_vertex)
    MATCH_DXIL_SHADER(game_particle_pixel)
    MATCH_DXIL_SHADER(game_particle_tex_vertex)
    MATCH_DXIL_SHADER(game_particle_tex_pixel)
#undef MATCH_DXIL_SHADER
    return false;
}
#endif

static SDL_GPUShader *load_shader(SDL_GPUDevice *dev, SDL_GPUShaderStage stage,
                                   const unsigned char *spirv, unsigned int spirv_sz,
                                   const unsigned char *msl,   unsigned int msl_sz,
                                   int num_samplers, int num_uniforms)
{
    SDL_GPUShaderFormat fmts = SDL_GetGPUShaderFormats(dev);
    SDL_GPUShaderCreateInfo info = {
        .stage = stage,
        .num_samplers = (Uint32)num_samplers,
        .num_uniform_buffers = (Uint32)num_uniforms
    };
    if (fmts & SDL_GPU_SHADERFORMAT_SPIRV) {
        info.format = SDL_GPU_SHADERFORMAT_SPIRV;
        info.code = spirv; info.code_size = spirv_sz;
        info.entrypoint = "main";
    } else if (fmts & SDL_GPU_SHADERFORMAT_MSL) {
        info.format = SDL_GPU_SHADERFORMAT_MSL;
        info.code = msl; info.code_size = msl_sz;
        info.entrypoint = "main0";
#if defined(_WIN32)
    } else if (fmts & SDL_GPU_SHADERFORMAT_DXIL) {
        const unsigned char *pbyDxil = NULL;
        unsigned int uiDxilSize = 0;
        if (!find_dxil_shader(spirv, &pbyDxil, &uiDxilSize))
            return NULL;
        info.format = SDL_GPU_SHADERFORMAT_DXIL;
        info.code = pbyDxil;
        info.code_size = uiDxilSize;
        info.entrypoint = "main";
#endif
    } else {
        return NULL;
    }
    return SDL_CreateGPUShader(dev, &info);
}

static SDL_GPUGraphicsPipeline *make_scene_pipeline(SceneRendererGPU *r,
                                                     SDL_GPUShader *vert,
                                                     SDL_GPUShader *frag,
                                                     bool blendEnable,
                                                     bool depthBias,
                                                     float biasConst,
                                                     float biasSlope,
                                                     SDL_GPUSampleCount sc,
                                                     SDL_GPUFillMode fillMode)
{
    SDL_GPUVertexAttribute attrs[2] = {
        {.location=0, .format=SDL_GPU_VERTEXELEMENTFORMAT_FLOAT3,
         .offset=(Uint32)offsetof(SceneGPUVertex, x)},
        {.location=1, .format=SDL_GPU_VERTEXELEMENTFORMAT_FLOAT2,
         .offset=(Uint32)offsetof(SceneGPUVertex, u)},
    };
    SDL_GPUVertexBufferDescription binding = {
        .pitch = sizeof(SceneGPUVertex),
        .input_rate = SDL_GPU_VERTEXINPUTRATE_VERTEX
    };
    SDL_GPUColorTargetDescription ct = {
        .format = r->colorTargetFormat
    };
    if (blendEnable) {
        ct.blend_state.enable_blend          = true;
        ct.blend_state.src_color_blendfactor = SDL_GPU_BLENDFACTOR_SRC_ALPHA;
        ct.blend_state.dst_color_blendfactor = SDL_GPU_BLENDFACTOR_ONE_MINUS_SRC_ALPHA;
        ct.blend_state.color_blend_op        = SDL_GPU_BLENDOP_ADD;
        ct.blend_state.src_alpha_blendfactor = SDL_GPU_BLENDFACTOR_ONE;
        ct.blend_state.dst_alpha_blendfactor = SDL_GPU_BLENDFACTOR_ONE_MINUS_SRC_ALPHA;
        ct.blend_state.alpha_blend_op        = SDL_GPU_BLENDOP_ADD;
    }
    SDL_GPUGraphicsPipelineCreateInfo pi = {
        .vertex_shader  = vert,
        .fragment_shader = frag,
        .primitive_type = SDL_GPU_PRIMITIVETYPE_TRIANGLELIST,
        .vertex_input_state = {
            .vertex_attributes     = attrs,
            .num_vertex_attributes = 2,
            .vertex_buffer_descriptions = &binding,
            .num_vertex_buffers         = 1
        },
        .target_info = {
            .color_target_descriptions = &ct,
            .num_color_targets         = 1,
            .has_depth_stencil_target  = true,
            .depth_stencil_format      = SDL_GPU_TEXTUREFORMAT_D32_FLOAT
        },
        .multisample_state = { .sample_count = sc },
        .depth_stencil_state = {
            .enable_depth_test  = true,
            .enable_depth_write = !blendEnable,
            /* LESS_OR_EQUAL when depthBias is set (blend pass and building pass)
             * so coplanar signs/decals at the same depth as the opaque wall they
             * sit on still pass the depth test. */
            .compare_op = depthBias ? SDL_GPU_COMPAREOP_LESS_OR_EQUAL
                                    : SDL_GPU_COMPAREOP_LESS
        }
    };
    pi.rasterizer_state.fill_mode   = fillMode;
    pi.rasterizer_state.front_face  = SDL_GPU_FRONTFACE_COUNTER_CLOCKWISE;
    pi.rasterizer_state.cull_mode   = (r->cullMode == 2) ? SDL_GPU_CULLMODE_BACK
                                    : (r->cullMode == 3) ? SDL_GPU_CULLMODE_FRONT
                                    : SDL_GPU_CULLMODE_NONE;
    if (biasConst != 0.0f || biasSlope != 0.0f) {
        pi.rasterizer_state.enable_depth_bias          = true;
        pi.rasterizer_state.depth_bias_constant_factor = biasConst;
        pi.rasterizer_state.depth_bias_slope_factor    = biasSlope;
    }
    return SDL_CreateGPUGraphicsPipeline(r->device, &pi);
}

/* Shadow pipeline: blend + LESS_OR_EQUAL depth (no write) + large bias.
 * Large bias is required because car shadow quads can be at or slightly
 * below the road surface in NDC space when the car is on the ground. */
static SDL_GPUGraphicsPipeline *make_shadow_pipeline(SceneRendererGPU *r,
                                                      SDL_GPUShader *vert,
                                                      SDL_GPUShader *frag,
                                                      SDL_GPUSampleCount sc,
                                                      SDL_GPUFillMode fillMode)
{
    SDL_GPUVertexAttribute attrs[2] = {
        {.location=0, .format=SDL_GPU_VERTEXELEMENTFORMAT_FLOAT3,
         .offset=(Uint32)offsetof(SceneGPUVertex, x)},
        {.location=1, .format=SDL_GPU_VERTEXELEMENTFORMAT_FLOAT2,
         .offset=(Uint32)offsetof(SceneGPUVertex, u)},
    };
    SDL_GPUVertexBufferDescription binding = { .pitch = sizeof(SceneGPUVertex),
                                               .input_rate = SDL_GPU_VERTEXINPUTRATE_VERTEX };
    SDL_GPUColorTargetDescription ct = {
        .format = r->colorTargetFormat,
        .blend_state = {
            .enable_blend          = true,
            .src_color_blendfactor = SDL_GPU_BLENDFACTOR_SRC_ALPHA,
            .dst_color_blendfactor = SDL_GPU_BLENDFACTOR_ONE_MINUS_SRC_ALPHA,
            .color_blend_op        = SDL_GPU_BLENDOP_ADD,
            .src_alpha_blendfactor = SDL_GPU_BLENDFACTOR_ONE,
            .dst_alpha_blendfactor = SDL_GPU_BLENDFACTOR_ONE_MINUS_SRC_ALPHA,
            .alpha_blend_op        = SDL_GPU_BLENDOP_ADD
        }
    };
    SDL_GPUGraphicsPipelineCreateInfo pi = {
        .vertex_shader   = vert,
        .fragment_shader = frag,
        .primitive_type  = SDL_GPU_PRIMITIVETYPE_TRIANGLELIST,
        .vertex_input_state = { .vertex_attributes = attrs, .num_vertex_attributes = 2,
                                .vertex_buffer_descriptions = &binding, .num_vertex_buffers = 1 },
        .target_info = { .color_target_descriptions = &ct, .num_color_targets = 1,
                         .has_depth_stencil_target = true,
                         .depth_stencil_format = SDL_GPU_TEXTUREFORMAT_D32_FLOAT },
        .multisample_state = { .sample_count = sc },
        /* Shadow is drawn AFTER the car mesh. Car-surface depth (written by the
         * car pass) blocks the shadow where the car body is; only road pixels
         * (D_road ≈ D_shadow) get darkened.  A small bias overcomes fp noise
         * on the coplanar road surface without punching through kerbs. */
        .depth_stencil_state = { .enable_depth_test  = true,
                                 .enable_depth_write = false,
                                 .compare_op         = SDL_GPU_COMPAREOP_LESS_OR_EQUAL },
        .rasterizer_state = { .fill_mode  = fillMode,
                              .front_face = SDL_GPU_FRONTFACE_COUNTER_CLOCKWISE,
                              .enable_depth_bias          = true,
                              .depth_bias_constant_factor = -50.0f,
                              .depth_bias_slope_factor    = -1.0f }
    };
    return SDL_CreateGPUGraphicsPipeline(r->device, &pi);
}

/* Multiply blend (result = srcColor * dstColor): approximates shadow_poly()'s
 * per-pixel palette-darken remap for TRANSPARENT non-textured track quads
 * (see trackDarkenPipeline / shadeLevelTex comments). LESS_OR_EQUAL depth
 * test against the opaque geometry already drawn beneath it, no depth write
 * -- lets two adjacent/overlapping track-darken quads (e.g. at a chunk
 * boundary) both composite rather than the second one losing a depth tie,
 * matching SW's no-depth-buffer painter-style double-darkening at seams. */
static SDL_GPUGraphicsPipeline *make_track_darken_pipeline(SceneRendererGPU *r,
                                                            SDL_GPUShader *vert,
                                                            SDL_GPUShader *frag,
                                                            SDL_GPUSampleCount sc,
                                                            SDL_GPUFillMode fillMode)
{
    SDL_GPUVertexAttribute attrs[2] = {
        {.location=0, .format=SDL_GPU_VERTEXELEMENTFORMAT_FLOAT3,
         .offset=(Uint32)offsetof(SceneGPUVertex, x)},
        {.location=1, .format=SDL_GPU_VERTEXELEMENTFORMAT_FLOAT2,
         .offset=(Uint32)offsetof(SceneGPUVertex, u)},
    };
    SDL_GPUVertexBufferDescription binding = { .pitch = sizeof(SceneGPUVertex),
                                               .input_rate = SDL_GPU_VERTEXINPUTRATE_VERTEX };
    SDL_GPUColorTargetDescription ct = {
        .format = r->colorTargetFormat,
        .blend_state = {
            .enable_blend          = true,
            .src_color_blendfactor = SDL_GPU_BLENDFACTOR_DST_COLOR,
            .dst_color_blendfactor = SDL_GPU_BLENDFACTOR_ZERO,
            .color_blend_op        = SDL_GPU_BLENDOP_ADD,
            .src_alpha_blendfactor = SDL_GPU_BLENDFACTOR_ZERO,
            .dst_alpha_blendfactor = SDL_GPU_BLENDFACTOR_ONE,
            .alpha_blend_op        = SDL_GPU_BLENDOP_ADD
        }
    };
    SDL_GPUGraphicsPipelineCreateInfo pi = {
        .vertex_shader   = vert,
        .fragment_shader = frag,
        .primitive_type  = SDL_GPU_PRIMITIVETYPE_TRIANGLELIST,
        .vertex_input_state = { .vertex_attributes = attrs, .num_vertex_attributes = 2,
                                .vertex_buffer_descriptions = &binding, .num_vertex_buffers = 1 },
        .target_info = { .color_target_descriptions = &ct, .num_color_targets = 1,
                         .has_depth_stencil_target = true,
                         .depth_stencil_format = SDL_GPU_TEXTUREFORMAT_D32_FLOAT },
        .multisample_state = { .sample_count = sc },
        /* Same fp-noise concern as make_shadow_pipeline's bias comment: these
         * quads are ordinary track geometry (walls/floors), and are very
         * plausibly coincident (or a hair further) than an adjacent already-
         * drawn opaque quad at the exact same screen position -- LESS_OR_EQUAL
         * alone can lose that tie to floating-point rounding and silently
         * never draw despite being correctly queued. */
        .depth_stencil_state = { .enable_depth_test  = true,
                                 .enable_depth_write = false,
                                 .compare_op         = SDL_GPU_COMPAREOP_LESS_OR_EQUAL },
        .rasterizer_state = { .fill_mode  = fillMode,
                              .front_face = SDL_GPU_FRONTFACE_COUNTER_CLOCKWISE,
                              .enable_depth_bias          = true,
                              .depth_bias_constant_factor = -50.0f,
                              .depth_bias_slope_factor    = -1.0f }
    };
    return SDL_CreateGPUGraphicsPipeline(r->device, &pi);
}

static SDL_GPUGraphicsPipeline *make_sign_pipeline(SceneRendererGPU *r,
                                                    SDL_GPUShader *vert,
                                                    SDL_GPUShader *frag,
                                                    SDL_GPUSampleCount sc,
                                                    SDL_GPUFillMode fillMode)
{
    SDL_GPUVertexAttribute attrs[2] = {
        {.location=0, .format=SDL_GPU_VERTEXELEMENTFORMAT_FLOAT3,
         .offset=(Uint32)offsetof(SceneGPUVertex, x)},
        {.location=1, .format=SDL_GPU_VERTEXELEMENTFORMAT_FLOAT2,
         .offset=(Uint32)offsetof(SceneGPUVertex, u)},
    };
    SDL_GPUVertexBufferDescription binding = {
        .pitch = sizeof(SceneGPUVertex),
        .input_rate = SDL_GPU_VERTEXINPUTRATE_VERTEX
    };
    SDL_GPUColorTargetDescription ct = {
        .format = r->colorTargetFormat
    };
    SDL_GPUGraphicsPipelineCreateInfo pi = {
        .vertex_shader   = vert,
        .fragment_shader = frag,
        .primitive_type  = SDL_GPU_PRIMITIVETYPE_TRIANGLELIST,
        .vertex_input_state = {
            .vertex_attributes          = attrs,
            .num_vertex_attributes      = 2,
            .vertex_buffer_descriptions = &binding,
            .num_vertex_buffers         = 1
        },
        .target_info = {
            .color_target_descriptions = &ct,
            .num_color_targets         = 1,
            .has_depth_stencil_target  = true,
            .depth_stencil_format      = SDL_GPU_TEXTUREFORMAT_D32_FLOAT
        },
        .multisample_state  = { .sample_count = sc },
        /* Signs drawn last (after opaque, wall, building) so the depth buffer
         * already contains all solid geometry.  LESS_OR_EQUAL + large negative
         * bias lets signs that are coplanar with or slightly behind their wall
         * surface still pass the depth test. */
        .depth_stencil_state = {
            .enable_depth_test  = true,
            .enable_depth_write = true,
            .compare_op         = SDL_GPU_COMPAREOP_LESS_OR_EQUAL
        },
        .rasterizer_state = {
            .fill_mode                  = fillMode,
            .front_face                 = SDL_GPU_FRONTFACE_COUNTER_CLOCKWISE,
            .enable_depth_bias          = true,
            .depth_bias_constant_factor = -4096.0f,
            .depth_bias_clamp           = 0.0f,
            .depth_bias_slope_factor    = -1.0f,
        }
    };
    /* Signs must only be visible from their front face (the side with correct
     * UV).  The back face, which faces the wrong side of the boundary wall,
     * renders with H-flipped texture and must be discarded. */
    pi.rasterizer_state.cull_mode = SDL_GPU_CULLMODE_BACK;
    return SDL_CreateGPUGraphicsPipeline(r->device, &pi);
}

/* Same depth settings as make_sign_pipeline, but no face culling.
 * Used for gen BK BF back-texture sign content: the polygon is back-facing
 * from the camera (dot < 0 triggered texture_back substitution), so BACK
 * culling would discard it. */
static SDL_GPUGraphicsPipeline *make_sign_bk_pipeline(SceneRendererGPU *r,
                                                       SDL_GPUShader *vert,
                                                       SDL_GPUShader *frag,
                                                       SDL_GPUSampleCount sc,
                                                       SDL_GPUFillMode fillMode)
{
    SDL_GPUVertexAttribute attrs[2] = {
        {.location=0, .format=SDL_GPU_VERTEXELEMENTFORMAT_FLOAT3,
         .offset=(Uint32)offsetof(SceneGPUVertex, x)},
        {.location=1, .format=SDL_GPU_VERTEXELEMENTFORMAT_FLOAT2,
         .offset=(Uint32)offsetof(SceneGPUVertex, u)},
    };
    SDL_GPUVertexBufferDescription binding = {
        .pitch = sizeof(SceneGPUVertex),
        .input_rate = SDL_GPU_VERTEXINPUTRATE_VERTEX
    };
    SDL_GPUColorTargetDescription ct = {
        .format = r->colorTargetFormat
    };
    SDL_GPUGraphicsPipelineCreateInfo pi = {
        .vertex_shader   = vert,
        .fragment_shader = frag,
        .primitive_type  = SDL_GPU_PRIMITIVETYPE_TRIANGLELIST,
        .vertex_input_state = {
            .vertex_attributes          = attrs,
            .num_vertex_attributes      = 2,
            .vertex_buffer_descriptions = &binding,
            .num_vertex_buffers         = 1
        },
        .target_info = {
            .color_target_descriptions = &ct,
            .num_color_targets         = 1,
            .has_depth_stencil_target  = true,
            .depth_stencil_format      = SDL_GPU_TEXTUREFORMAT_D32_FLOAT
        },
        .multisample_state  = { .sample_count = sc },
        .depth_stencil_state = {
            .enable_depth_test  = true,
            .enable_depth_write = true,
            .compare_op         = SDL_GPU_COMPAREOP_LESS_OR_EQUAL
        },
        .rasterizer_state = {
            .fill_mode                  = fillMode,
            .cull_mode                  = SDL_GPU_CULLMODE_NONE,
            .front_face                 = SDL_GPU_FRONTFACE_COUNTER_CLOCKWISE,
            .enable_depth_bias          = true,
            .depth_bias_constant_factor = -4096.0f,
            .depth_bias_clamp           = 0.0f,
            .depth_bias_slope_factor    = -1.0f,
        }
    };
    return SDL_CreateGPUGraphicsPipeline(r->device, &pi);
}

/* COMPARE_ALWAYS + depth-write off: sign rendering with depth check done in
 * the fragment shader (game_scene_sign_pixel.hlsl) against a pre-sign depth
 * snapshot.  Non-MSAA only; MSAA falls back to the bias-based signPipeline. */
static SDL_GPUGraphicsPipeline *make_sign_depth_pipeline(SceneRendererGPU *r,
                                                          SDL_GPUShader *vert,
                                                          SDL_GPUShader *fragSign,
                                                          SDL_GPUCullMode cullMode,
                                                          SDL_GPUFillMode fillMode)
{
    SDL_GPUVertexAttribute attrs[2] = {
        {.location=0, .format=SDL_GPU_VERTEXELEMENTFORMAT_FLOAT3,
         .offset=(Uint32)offsetof(SceneGPUVertex, x)},
        {.location=1, .format=SDL_GPU_VERTEXELEMENTFORMAT_FLOAT2,
         .offset=(Uint32)offsetof(SceneGPUVertex, u)},
    };
    SDL_GPUVertexBufferDescription binding = {
        .pitch = sizeof(SceneGPUVertex),
        .input_rate = SDL_GPU_VERTEXINPUTRATE_VERTEX
    };
    SDL_GPUColorTargetDescription ct = {
        .format = r->colorTargetFormat
    };
    SDL_GPUGraphicsPipelineCreateInfo pi = {
        .vertex_shader   = vert,
        .fragment_shader = fragSign,
        .primitive_type  = SDL_GPU_PRIMITIVETYPE_TRIANGLELIST,
        .vertex_input_state = {
            .vertex_attributes          = attrs,
            .num_vertex_attributes      = 2,
            .vertex_buffer_descriptions = &binding,
            .num_vertex_buffers         = 1
        },
        .target_info = {
            .color_target_descriptions = &ct,
            .num_color_targets         = 1,
            .has_depth_stencil_target  = true,
            .depth_stencil_format      = SDL_GPU_TEXTUREFORMAT_D32_FLOAT
        },
        .multisample_state  = { .sample_count = SDL_GPU_SAMPLECOUNT_1 },
        .depth_stencil_state = {
            .enable_depth_test  = true,
            .enable_depth_write = false,
            .compare_op         = SDL_GPU_COMPAREOP_ALWAYS
        },
        .rasterizer_state = {
            .fill_mode  = fillMode,
            .cull_mode  = cullMode,
            .front_face = SDL_GPU_FRONTFACE_COUNTER_CLOCKWISE,
        }
    };
    return SDL_CreateGPUGraphicsPipeline(r->device, &pi);
}

/* LESS_OR_EQUAL + negative bias + no depth write + CULL_NONE: tree billboard
 * sprites win against walls (similar depth) but still lose to the road
 * (genuinely closer to camera → smaller depth value despite bias). */
static SDL_GPUGraphicsPipeline *make_tree_pipeline(SceneRendererGPU *r,
                                                    SDL_GPUShader *vert,
                                                    SDL_GPUShader *fragOp,
                                                    SDL_GPUSampleCount sc,
                                                    SDL_GPUFillMode fillMode)
{
    SDL_GPUVertexAttribute attrs[2] = {
        {.location=0, .format=SDL_GPU_VERTEXELEMENTFORMAT_FLOAT3,
         .offset=(Uint32)offsetof(SceneGPUVertex, x)},
        {.location=1, .format=SDL_GPU_VERTEXELEMENTFORMAT_FLOAT2,
         .offset=(Uint32)offsetof(SceneGPUVertex, u)},
    };
    SDL_GPUVertexBufferDescription binding = {
        .pitch = sizeof(SceneGPUVertex),
        .input_rate = SDL_GPU_VERTEXINPUTRATE_VERTEX
    };
    SDL_GPUColorTargetDescription ct = {
        .format = r->colorTargetFormat
    };
    SDL_GPUGraphicsPipelineCreateInfo pi = {
        .vertex_shader   = vert,
        .fragment_shader = fragOp,
        .primitive_type  = SDL_GPU_PRIMITIVETYPE_TRIANGLELIST,
        .vertex_input_state = {
            .vertex_attributes          = attrs,
            .num_vertex_attributes      = 2,
            .vertex_buffer_descriptions = &binding,
            .num_vertex_buffers         = 1
        },
        .target_info = {
            .color_target_descriptions = &ct,
            .num_color_targets         = 1,
            .has_depth_stencil_target  = true,
            .depth_stencil_format      = SDL_GPU_TEXTUREFORMAT_D32_FLOAT
        },
        .multisample_state  = { .sample_count = sc },
        .depth_stencil_state = {
            .enable_depth_test  = true,
            .enable_depth_write = false,
            .compare_op         = SDL_GPU_COMPAREOP_LESS_OR_EQUAL
        },
        .rasterizer_state = {
            .fill_mode                  = fillMode,
            .cull_mode                  = SDL_GPU_CULLMODE_NONE,
            .front_face                 = SDL_GPU_FRONTFACE_COUNTER_CLOCKWISE,
            .depth_bias_constant_factor = -200.0f,
            .depth_bias_clamp           = 0.0f,
            .depth_bias_slope_factor    = -1.0f,
        }
    };
    return SDL_CreateGPUGraphicsPipeline(r->device, &pi);
}

static SDL_GPUGraphicsPipeline *make_car_pipeline(SceneRendererGPU *r,
                                                   SDL_GPUShader *vert,
                                                   SDL_GPUShader *frag,
                                                   SDL_GPUSampleCount sc,
                                                   SDL_GPUFillMode fillMode)
{
    SDL_GPUVertexAttribute attrs[3] = {
        {.location=0, .format=SDL_GPU_VERTEXELEMENTFORMAT_FLOAT3,
         .offset=(Uint32)offsetof(SceneGPUMeshVertex, position)},
        {.location=1, .format=SDL_GPU_VERTEXELEMENTFORMAT_FLOAT2,
         .offset=(Uint32)offsetof(SceneGPUMeshVertex, uv)},
        {.location=2, .format=SDL_GPU_VERTEXELEMENTFORMAT_FLOAT4,
         .offset=(Uint32)offsetof(SceneGPUMeshVertex, color)}
    };
    SDL_GPUVertexBufferDescription binding = {
        .pitch = sizeof(SceneGPUMeshVertex),
        .input_rate = SDL_GPU_VERTEXINPUTRATE_VERTEX
    };
    SDL_GPUColorTargetDescription ct = {
        .format = r->colorTargetFormat,
        .blend_state = {
            .enable_blend          = true,
            .src_color_blendfactor = SDL_GPU_BLENDFACTOR_SRC_ALPHA,
            .dst_color_blendfactor = SDL_GPU_BLENDFACTOR_ONE_MINUS_SRC_ALPHA,
            .color_blend_op        = SDL_GPU_BLENDOP_ADD,
            .src_alpha_blendfactor = SDL_GPU_BLENDFACTOR_ONE,
            .dst_alpha_blendfactor = SDL_GPU_BLENDFACTOR_ONE_MINUS_SRC_ALPHA,
            .alpha_blend_op        = SDL_GPU_BLENDOP_ADD
        }
    };
    SDL_GPUGraphicsPipelineCreateInfo pi = {
        .vertex_shader  = vert,
        .fragment_shader = frag,
        .primitive_type = SDL_GPU_PRIMITIVETYPE_TRIANGLELIST,
        .vertex_input_state = {
            .vertex_attributes     = attrs,
            .num_vertex_attributes = 3,
            .vertex_buffer_descriptions = &binding,
            .num_vertex_buffers         = 1
        },
        .rasterizer_state = {
            /* CULLMODE_BACK: each polygon's front face (exterior) is rendered;
             * pBacks[] twin polygons (reversed winding) cover the back side.
             * Shadow quad normal points +Z (upward, toward camera) so it is
             * front-facing and renders correctly with this cull mode. */
            .fill_mode  = fillMode,
            .front_face = SDL_GPU_FRONTFACE_COUNTER_CLOCKWISE,
            .cull_mode  = SDL_GPU_CULLMODE_BACK,
            .enable_depth_bias = true,
            //.depth_bias_constant_factor = -50.0f,
            //.depth_bias_clamp = 0.0f,
            //.depth_bias_slope_factor = -1.0f,
        },
        .target_info = {
            .color_target_descriptions = &ct,
            .num_color_targets         = 1,
            .has_depth_stencil_target  = true,
            .depth_stencil_format      = SDL_GPU_TEXTUREFORMAT_D32_FLOAT
        },
        .multisample_state = { .sample_count = sc },
        .depth_stencil_state = {
            .enable_depth_test  = true,
            .enable_depth_write = true,
            .compare_op         = SDL_GPU_COMPAREOP_LESS
        }
    };
    return SDL_CreateGPUGraphicsPipeline(r->device, &pi);
}

static SDL_GPUGraphicsPipeline *make_car_shadow_pipeline(SceneRendererGPU *r,
                                                          SDL_GPUShader *vert,
                                                          SDL_GPUShader *frag,
                                                          SDL_GPUSampleCount sc,
                                                          SDL_GPUFillMode fillMode)
{
    SDL_GPUVertexAttribute attrs[3] = {
        {.location=0, .format=SDL_GPU_VERTEXELEMENTFORMAT_FLOAT3,
         .offset=(Uint32)offsetof(SceneGPUMeshVertex, position)},
        {.location=1, .format=SDL_GPU_VERTEXELEMENTFORMAT_FLOAT2,
         .offset=(Uint32)offsetof(SceneGPUMeshVertex, uv)},
        {.location=2, .format=SDL_GPU_VERTEXELEMENTFORMAT_FLOAT4,
         .offset=(Uint32)offsetof(SceneGPUMeshVertex, color)}
    };
    SDL_GPUVertexBufferDescription binding = {
        .pitch = sizeof(SceneGPUMeshVertex),
        .input_rate = SDL_GPU_VERTEXINPUTRATE_VERTEX
    };
    SDL_GPUColorTargetDescription ct = {
        .format = r->colorTargetFormat,
        .blend_state = {
            .enable_blend          = true,
            .src_color_blendfactor = SDL_GPU_BLENDFACTOR_SRC_ALPHA,
            .dst_color_blendfactor = SDL_GPU_BLENDFACTOR_ONE_MINUS_SRC_ALPHA,
            .color_blend_op        = SDL_GPU_BLENDOP_ADD,
            .src_alpha_blendfactor = SDL_GPU_BLENDFACTOR_ONE,
            .dst_alpha_blendfactor = SDL_GPU_BLENDFACTOR_ONE_MINUS_SRC_ALPHA,
            .alpha_blend_op        = SDL_GPU_BLENDOP_ADD
        }
    };
    SDL_GPUGraphicsPipelineCreateInfo pi = {
        .vertex_shader   = vert,
        .fragment_shader = frag,
        .primitive_type  = SDL_GPU_PRIMITIVETYPE_TRIANGLELIST,
        .vertex_input_state = {
            .vertex_attributes          = attrs,
            .num_vertex_attributes      = 3,
            .vertex_buffer_descriptions = &binding,
            .num_vertex_buffers         = 1
        },
        /* CULL_NONE: shadow quad may be seen at a grazing angle */
        .rasterizer_state = {
            .fill_mode  = fillMode,
            .front_face = SDL_GPU_FRONTFACE_COUNTER_CLOCKWISE,
            .cull_mode  = SDL_GPU_CULLMODE_NONE,
            .enable_depth_bias          = true,
            .depth_bias_constant_factor = -200.0f,
            .depth_bias_slope_factor    = -5.0f,
        },
        .target_info = {
            .color_target_descriptions = &ct,
            .num_color_targets         = 1,
            .has_depth_stencil_target  = true,
            .depth_stencil_format      = SDL_GPU_TEXTUREFORMAT_D32_FLOAT
        },
        .multisample_state = { .sample_count = sc },
        /* Drawn before the car bodies, which paint over it.
         * No depth write: the shadow does not change the depth the bodies test against. */
        .depth_stencil_state = {
            .enable_depth_test  = true,
            .enable_depth_write = false,
            .compare_op         = SDL_GPU_COMPAREOP_LESS_OR_EQUAL
        }
    };
    return SDL_CreateGPUGraphicsPipeline(r->device, &pi);
}

static SDL_GPUGraphicsPipeline *make_sky_pipeline(SceneRendererGPU *r,
                                                      SDL_GPUShader *vert,
                                                      SDL_GPUShader *frag,
                                                      SDL_GPUSampleCount sc)
{
    SDL_GPUVertexAttribute attrs[2] = {
        {.location=0, .format=SDL_GPU_VERTEXELEMENTFORMAT_FLOAT3,
         .offset=(Uint32)offsetof(SceneGPUVertex, x)},
        {.location=1, .format=SDL_GPU_VERTEXELEMENTFORMAT_FLOAT2,
         .offset=(Uint32)offsetof(SceneGPUVertex, u)},
    };
    SDL_GPUVertexBufferDescription binding = {
        .pitch      = sizeof(SceneGPUVertex),
        .input_rate = SDL_GPU_VERTEXINPUTRATE_VERTEX
    };
    SDL_GPUColorTargetDescription ct = {
        .format = r->colorTargetFormat
    };
    SDL_GPUGraphicsPipelineCreateInfo pi = {
        .vertex_shader   = vert,
        .fragment_shader = frag,
        .primitive_type  = SDL_GPU_PRIMITIVETYPE_TRIANGLELIST,
        .vertex_input_state = {
            .vertex_attributes          = attrs,
            .num_vertex_attributes      = 2,
            .vertex_buffer_descriptions = &binding,
            .num_vertex_buffers         = 1
        },
        .target_info = {
            .color_target_descriptions = &ct,
            .num_color_targets         = 1,
            .has_depth_stencil_target  = true,
            .depth_stencil_format      = SDL_GPU_TEXTUREFORMAT_D32_FLOAT
        },
        .multisample_state   = { .sample_count = sc },
        .depth_stencil_state = { .enable_depth_test = false, .enable_depth_write = false }
    };
    pi.rasterizer_state.fill_mode  = SDL_GPU_FILLMODE_FILL;
    pi.rasterizer_state.cull_mode  = SDL_GPU_CULLMODE_NONE;
    pi.rasterizer_state.front_face = SDL_GPU_FRONTFACE_COUNTER_CLOCKWISE;
    return SDL_CreateGPUGraphicsPipeline(r->device, &pi);
}

static SDL_GPUGraphicsPipeline *make_particle_pipeline(SceneRendererGPU *r,
                                                        SDL_GPUShader *vert,
                                                        SDL_GPUShader *frag,
                                                        SDL_GPUSampleCount sc)
{
    SDL_GPUVertexAttribute attrs[2] = {
        {.location=0, .format=SDL_GPU_VERTEXELEMENTFORMAT_FLOAT3,
         .offset=(Uint32)offsetof(SceneGPUParticleVertex, x)},
        {.location=1, .format=SDL_GPU_VERTEXELEMENTFORMAT_FLOAT4,
         .offset=(Uint32)offsetof(SceneGPUParticleVertex, r)},
    };
    SDL_GPUVertexBufferDescription binding = {
        .pitch      = sizeof(SceneGPUParticleVertex),
        .input_rate = SDL_GPU_VERTEXINPUTRATE_VERTEX
    };
    SDL_GPUColorTargetDescription ct = {
        .format = r->colorTargetFormat,
        .blend_state = {
            .enable_blend          = true,
            .src_color_blendfactor = SDL_GPU_BLENDFACTOR_SRC_ALPHA,
            .dst_color_blendfactor = SDL_GPU_BLENDFACTOR_ONE_MINUS_SRC_ALPHA,
            .color_blend_op        = SDL_GPU_BLENDOP_ADD,
            .src_alpha_blendfactor = SDL_GPU_BLENDFACTOR_ONE,
            .dst_alpha_blendfactor = SDL_GPU_BLENDFACTOR_ONE_MINUS_SRC_ALPHA,
            .alpha_blend_op        = SDL_GPU_BLENDOP_ADD
        }
    };
    SDL_GPUGraphicsPipelineCreateInfo pi = {
        .vertex_shader   = vert,
        .fragment_shader = frag,
        .primitive_type  = SDL_GPU_PRIMITIVETYPE_TRIANGLELIST,
        .vertex_input_state = {
            .vertex_attributes          = attrs,
            .num_vertex_attributes      = 2,
            .vertex_buffer_descriptions = &binding,
            .num_vertex_buffers         = 1
        },
        .target_info = {
            .color_target_descriptions = &ct,
            .num_color_targets         = 1,
            .has_depth_stencil_target  = true,
            .depth_stencil_format      = SDL_GPU_TEXTUREFORMAT_D32_FLOAT
        },
        .depth_stencil_state = {
            .enable_depth_test  = true,
            .enable_depth_write = false,
            .compare_op         = SDL_GPU_COMPAREOP_LESS_OR_EQUAL
        },
        .multisample_state = { .sample_count = sc }
    };
    pi.rasterizer_state.fill_mode  = SDL_GPU_FILLMODE_FILL;
    pi.rasterizer_state.cull_mode  = SDL_GPU_CULLMODE_NONE;
    return SDL_CreateGPUGraphicsPipeline(r->device, &pi);
}

static SDL_GPUGraphicsPipeline *make_tex_particle_pipeline(SceneRendererGPU *r,
                                                           SDL_GPUShader *vert,
                                                           SDL_GPUShader *frag,
                                                           SDL_GPUSampleCount sc)
{
    SDL_GPUVertexAttribute attrs[3] = {
        {.location=0, .format=SDL_GPU_VERTEXELEMENTFORMAT_FLOAT3,
         .offset=(Uint32)offsetof(SceneGPUTexParticleVertex, x)},
        {.location=1, .format=SDL_GPU_VERTEXELEMENTFORMAT_FLOAT2,
         .offset=(Uint32)offsetof(SceneGPUTexParticleVertex, u)},
        {.location=2, .format=SDL_GPU_VERTEXELEMENTFORMAT_FLOAT4,
         .offset=(Uint32)offsetof(SceneGPUTexParticleVertex, r)},
    };
    SDL_GPUVertexBufferDescription binding = {
        .pitch      = sizeof(SceneGPUTexParticleVertex),
        .input_rate = SDL_GPU_VERTEXINPUTRATE_VERTEX
    };
    SDL_GPUColorTargetDescription ct = {
        .format = r->colorTargetFormat,
        .blend_state = {
            .enable_blend          = true,
            .src_color_blendfactor = SDL_GPU_BLENDFACTOR_SRC_ALPHA,
            .dst_color_blendfactor = SDL_GPU_BLENDFACTOR_ONE_MINUS_SRC_ALPHA,
            .color_blend_op        = SDL_GPU_BLENDOP_ADD,
            .src_alpha_blendfactor = SDL_GPU_BLENDFACTOR_ONE,
            .dst_alpha_blendfactor = SDL_GPU_BLENDFACTOR_ONE_MINUS_SRC_ALPHA,
            .alpha_blend_op        = SDL_GPU_BLENDOP_ADD
        }
    };
    SDL_GPUGraphicsPipelineCreateInfo pi = {
        .vertex_shader   = vert,
        .fragment_shader = frag,
        .primitive_type  = SDL_GPU_PRIMITIVETYPE_TRIANGLELIST,
        .vertex_input_state = {
            .vertex_attributes          = attrs,
            .num_vertex_attributes      = 3,
            .vertex_buffer_descriptions = &binding,
            .num_vertex_buffers         = 1
        },
        .target_info = {
            .color_target_descriptions = &ct,
            .num_color_targets         = 1,
            .has_depth_stencil_target  = true,
            .depth_stencil_format      = SDL_GPU_TEXTUREFORMAT_D32_FLOAT
        },
        .depth_stencil_state = {
            .enable_depth_test  = true,
            .enable_depth_write = false,
            .compare_op         = SDL_GPU_COMPAREOP_LESS_OR_EQUAL
        },
        .multisample_state = { .sample_count = sc }
    };
    pi.rasterizer_state.fill_mode = SDL_GPU_FILLMODE_FILL;
    pi.rasterizer_state.cull_mode = SDL_GPU_CULLMODE_NONE;
    return SDL_CreateGPUGraphicsPipeline(r->device, &pi);
}

static SDL_GPUGraphicsPipeline *make_hud_pipeline(SceneRendererGPU *r,
                                                   SDL_GPUShader *vert,
                                                   SDL_GPUShader *frag)
{
    SDL_GPUVertexAttribute attrs[2] = {
        {.location=0, .format=SDL_GPU_VERTEXELEMENTFORMAT_FLOAT2,
         .offset=(Uint32)offsetof(SceneGPUHUDVertex, x)},
        {.location=1, .format=SDL_GPU_VERTEXELEMENTFORMAT_FLOAT2,
         .offset=(Uint32)offsetof(SceneGPUHUDVertex, u)}
    };
    SDL_GPUVertexBufferDescription binding = {
        .pitch = sizeof(SceneGPUHUDVertex),
        .input_rate = SDL_GPU_VERTEXINPUTRATE_VERTEX
    };
    SDL_GPUColorTargetDescription ct = {
        .format = r->colorTargetFormat,
        .blend_state = {
            .enable_blend          = true,
            .src_color_blendfactor = SDL_GPU_BLENDFACTOR_SRC_ALPHA,
            .dst_color_blendfactor = SDL_GPU_BLENDFACTOR_ONE_MINUS_SRC_ALPHA,
            .color_blend_op        = SDL_GPU_BLENDOP_ADD,
            .src_alpha_blendfactor = SDL_GPU_BLENDFACTOR_ONE,
            .dst_alpha_blendfactor = SDL_GPU_BLENDFACTOR_ONE_MINUS_SRC_ALPHA,
            .alpha_blend_op        = SDL_GPU_BLENDOP_ADD
        }
    };
    SDL_GPUGraphicsPipelineCreateInfo pi = {
        .vertex_shader  = vert,
        .fragment_shader = frag,
        .primitive_type = SDL_GPU_PRIMITIVETYPE_TRIANGLELIST,
        .vertex_input_state = {
            .vertex_attributes     = attrs,
            .num_vertex_attributes = 2,
            .vertex_buffer_descriptions = &binding,
            .num_vertex_buffers         = 1
        },
        .target_info = {
            .color_target_descriptions = &ct,
            .num_color_targets         = 1,
            .has_depth_stencil_target  = false
        }
    };
    return SDL_CreateGPUGraphicsPipeline(r->device, &pi);
}

/* --------------------------------------------------------------------------
 * Shaders used by the pipelines
 * -------------------------------------------------------------------------- */

typedef enum {
    SCENE_GPU_SHADER_SCENE_VERTEX,
    SCENE_GPU_SHADER_SCENE_PIXEL,
    SCENE_GPU_SHADER_SCENE_PIXEL_BLEND,
    SCENE_GPU_SHADER_TRACK_DARKEN_PIXEL,
    SCENE_GPU_SHADER_SIGN_PIXEL,
    SCENE_GPU_SHADER_CAR_VERTEX,
    SCENE_GPU_SHADER_CAR_PIXEL,
    SCENE_GPU_SHADER_HUD_VERTEX,
    SCENE_GPU_SHADER_HUD_PIXEL,
    SCENE_GPU_SHADER_PARTICLE_VERTEX,
    SCENE_GPU_SHADER_PARTICLE_PIXEL,
    SCENE_GPU_SHADER_TEX_PARTICLE_VERTEX,
    SCENE_GPU_SHADER_TEX_PARTICLE_PIXEL,
    SCENE_GPU_SHADER_COUNT
} SceneGPUShaderId;

static const char *const s_sceneGpuShaderNames[SCENE_GPU_SHADER_COUNT] = {
    "game_scene_vertex",
    "game_scene_pixel",
    "game_scene_pixel_blend",
    "game_scene_track_darken_pixel",
    "game_scene_sign_pixel",
    "game_car_vertex",
    "game_car_pixel",
    "game_hud_vertex",
    "game_hud_pixel",
    "game_particle_vertex",
    "game_particle_pixel",
    "game_particle_tex_vertex",
    "game_particle_tex_pixel",
};

/* The shader byte sizes are static const variables, not constant
 * expressions, so the load arguments live in a switch instead of a table. */
static SDL_GPUShader *load_pipeline_shader(SDL_GPUDevice *device, SceneGPUShaderId id)
{
    switch (id) {
    case SCENE_GPU_SHADER_SCENE_VERTEX:
        return load_shader(device, SDL_GPU_SHADERSTAGE_VERTEX,
        game_scene_vertex_spirv, game_scene_vertex_spirv_size,
        game_scene_vertex_msl,   game_scene_vertex_msl_size, 0, 1);
    case SCENE_GPU_SHADER_SCENE_PIXEL:
        return load_shader(device, SDL_GPU_SHADERSTAGE_FRAGMENT,
        game_scene_pixel_spirv,  game_scene_pixel_spirv_size,
        game_scene_pixel_msl,    game_scene_pixel_msl_size,  1, 1);
    case SCENE_GPU_SHADER_SCENE_PIXEL_BLEND:
        return load_shader(device, SDL_GPU_SHADERSTAGE_FRAGMENT,
        game_scene_pixel_blend_spirv, game_scene_pixel_blend_spirv_size,
        game_scene_pixel_blend_msl,   game_scene_pixel_blend_msl_size,  1, 1);
    case SCENE_GPU_SHADER_TRACK_DARKEN_PIXEL:
        return load_shader(device, SDL_GPU_SHADERSTAGE_FRAGMENT,
        game_scene_track_darken_pixel_spirv, game_scene_track_darken_pixel_spirv_size,
        game_scene_track_darken_pixel_msl,   game_scene_track_darken_pixel_msl_size,  1, 1);
    case SCENE_GPU_SHADER_SIGN_PIXEL:
        return load_shader(device, SDL_GPU_SHADERSTAGE_FRAGMENT,
        game_scene_sign_pixel_spirv,  game_scene_sign_pixel_spirv_size,
        game_scene_sign_pixel_msl,    game_scene_sign_pixel_msl_size,    2, 1);
    case SCENE_GPU_SHADER_CAR_VERTEX:
        return load_shader(device, SDL_GPU_SHADERSTAGE_VERTEX,
        game_car_vertex_spirv, game_car_vertex_spirv_size,
        game_car_vertex_msl,   game_car_vertex_msl_size, 0, 1);
    case SCENE_GPU_SHADER_CAR_PIXEL:
        return load_shader(device, SDL_GPU_SHADERSTAGE_FRAGMENT,
        game_car_pixel_spirv,  game_car_pixel_spirv_size,
        game_car_pixel_msl,    game_car_pixel_msl_size,  1, 1);
    case SCENE_GPU_SHADER_HUD_VERTEX:
        return load_shader(device, SDL_GPU_SHADERSTAGE_VERTEX,
        game_hud_vertex_spirv, game_hud_vertex_spirv_size,
        game_hud_vertex_msl,   game_hud_vertex_msl_size, 0, 0);
    case SCENE_GPU_SHADER_HUD_PIXEL:
        return load_shader(device, SDL_GPU_SHADERSTAGE_FRAGMENT,
        game_hud_pixel_spirv,  game_hud_pixel_spirv_size,
        game_hud_pixel_msl,    game_hud_pixel_msl_size,  1, 1);
    case SCENE_GPU_SHADER_PARTICLE_VERTEX:
        return load_shader(device, SDL_GPU_SHADERSTAGE_VERTEX,
        game_particle_vertex_spirv, game_particle_vertex_spirv_size,
        game_particle_vertex_msl,   game_particle_vertex_msl_size, 0, 0);
    case SCENE_GPU_SHADER_PARTICLE_PIXEL:
        return load_shader(device, SDL_GPU_SHADERSTAGE_FRAGMENT,
        game_particle_pixel_spirv,  game_particle_pixel_spirv_size,
        game_particle_pixel_msl,    game_particle_pixel_msl_size,  0, 0);
    case SCENE_GPU_SHADER_TEX_PARTICLE_VERTEX:
        return load_shader(device, SDL_GPU_SHADERSTAGE_VERTEX,
        game_particle_tex_vertex_spirv, game_particle_tex_vertex_spirv_size,
        game_particle_tex_vertex_msl,   game_particle_tex_vertex_msl_size, 0, 0);
    case SCENE_GPU_SHADER_TEX_PARTICLE_PIXEL:
        return load_shader(device, SDL_GPU_SHADERSTAGE_FRAGMENT,
        game_particle_tex_pixel_spirv,  game_particle_tex_pixel_spirv_size,
        game_particle_tex_pixel_msl,    game_particle_tex_pixel_msl_size,  1, 0);
    case SCENE_GPU_SHADER_COUNT:
        break;
    }
    return NULL;
}

/* A batch loads its shaders, creates its pipelines (in table order) and then
 * releases its shaders again, in the order listed. Batches run in this order;
 * a batch runs when its set is requested. */
typedef enum {
    SCENE_GPU_BATCH_SCENE,
    SCENE_GPU_BATCH_CAR,
    SCENE_GPU_BATCH_HUD,
    SCENE_GPU_BATCH_PARTICLE,
    SCENE_GPU_BATCH_TEX_PARTICLE,
    SCENE_GPU_BATCH_COUNT
} SceneGPUShaderBatchId;

#define SCENE_GPU_MAX_BATCH_SHADERS 5

typedef struct {
    unsigned         set;          /* SCENE_GPU_PIPELINE_SET_* */
    int              shaderCount;
    SceneGPUShaderId shaders[SCENE_GPU_MAX_BATCH_SHADERS];
} SceneGPUShaderBatch;

static const SceneGPUShaderBatch s_sceneGpuShaderBatches[SCENE_GPU_BATCH_COUNT] = {
    [SCENE_GPU_BATCH_SCENE] = {
        SCENE_GPU_PIPELINE_SET_SCENE, 5,
        { SCENE_GPU_SHADER_SCENE_VERTEX, SCENE_GPU_SHADER_SCENE_PIXEL,
          SCENE_GPU_SHADER_SCENE_PIXEL_BLEND, SCENE_GPU_SHADER_TRACK_DARKEN_PIXEL,
          SCENE_GPU_SHADER_SIGN_PIXEL } },
    [SCENE_GPU_BATCH_CAR] = {
        SCENE_GPU_PIPELINE_SET_CAR, 2,
        { SCENE_GPU_SHADER_CAR_VERTEX, SCENE_GPU_SHADER_CAR_PIXEL } },
    [SCENE_GPU_BATCH_HUD] = {
        SCENE_GPU_PIPELINE_SET_HUD, 2,
        { SCENE_GPU_SHADER_HUD_VERTEX, SCENE_GPU_SHADER_HUD_PIXEL } },
    [SCENE_GPU_BATCH_PARTICLE] = {
        SCENE_GPU_PIPELINE_SET_PARTICLE, 2,
        { SCENE_GPU_SHADER_PARTICLE_VERTEX, SCENE_GPU_SHADER_PARTICLE_PIXEL } },
    [SCENE_GPU_BATCH_TEX_PARTICLE] = {
        SCENE_GPU_PIPELINE_SET_PARTICLE, 2,
        { SCENE_GPU_SHADER_TEX_PARTICLE_VERTEX, SCENE_GPU_SHADER_TEX_PARTICLE_PIXEL } },
};

/* --------------------------------------------------------------------------
 * Pipeline table
 * -------------------------------------------------------------------------- */

typedef enum {
    SCENE_GPU_MAKE_SCENE,         /* make_scene_pipeline: blend, depth bias flag, bias factors, sc, fm */
    SCENE_GPU_MAKE_SIGN,          /* make_sign_pipeline: sc, fm */
    SCENE_GPU_MAKE_SIGN_BK,       /* make_sign_bk_pipeline: sc, fm */
    SCENE_GPU_MAKE_SIGN_DEPTH,    /* make_sign_depth_pipeline: cull mode, fm (always 1x) */
    SCENE_GPU_MAKE_SHADOW,        /* make_shadow_pipeline: sc, fm */
    SCENE_GPU_MAKE_TRACK_DARKEN,  /* make_track_darken_pipeline: sc, fm */
    SCENE_GPU_MAKE_SKY,           /* make_sky_pipeline: sc (always FILL) */
    SCENE_GPU_MAKE_TREE,          /* make_tree_pipeline: sc, fm */
    SCENE_GPU_MAKE_CAR,           /* make_car_pipeline: sc, fm */
    SCENE_GPU_MAKE_CAR_SHADOW,    /* make_car_shadow_pipeline: sc, fm */
    SCENE_GPU_MAKE_PARTICLE,      /* make_particle_pipeline: sc (always FILL) */
    SCENE_GPU_MAKE_TEX_PARTICLE,  /* make_tex_particle_pipeline: sc (always FILL) */
    SCENE_GPU_MAKE_HUD            /* make_hud_pipeline: no sc, no fm */
} SceneGPUPipelineMake;

typedef struct {
    const char           *name;      /* for log lines */
    size_t                member;    /* offsetof the SDL_GPUGraphicsPipeline * member */
    SceneGPUShaderBatchId batch;
    SceneGPUPipelineMake  make;
    SceneGPUShaderId      vertex;
    SceneGPUShaderId      fragment;
    /* SCENE_GPU_MAKE_SCENE only */
    bool                  blendEnable;
    bool                  depthBias;
    float                 biasConst;
    float                 biasSlope;
    /* SCENE_GPU_MAKE_SIGN_DEPTH only */
    SDL_GPUCullMode       cullMode;
} SceneGPUPipelineDesc;

/* Creation order and arguments as the renderer has always used them. The
 * sample count and fill mode come from the build call. */
static const SceneGPUPipelineDesc s_sceneGpuPipelines[] = {
    { "opaque", offsetof(SceneRendererGPU, opaquePipeline), SCENE_GPU_BATCH_SCENE, SCENE_GPU_MAKE_SCENE,
      SCENE_GPU_SHADER_SCENE_VERTEX, SCENE_GPU_SHADER_SCENE_PIXEL, false, false, 0.0f, 0.0f, SDL_GPU_CULLMODE_NONE },
    { "blend", offsetof(SceneRendererGPU, blendPipeline), SCENE_GPU_BATCH_SCENE, SCENE_GPU_MAKE_SCENE,
      SCENE_GPU_SHADER_SCENE_VERTEX, SCENE_GPU_SHADER_SCENE_PIXEL_BLEND, true, true, 0.0f, 0.0f, SDL_GPU_CULLMODE_NONE },
    { "building", offsetof(SceneRendererGPU, buildingPipeline), SCENE_GPU_BATCH_SCENE, SCENE_GPU_MAKE_SCENE,
      SCENE_GPU_SHADER_SCENE_VERTEX, SCENE_GPU_SHADER_SCENE_PIXEL, false, true, 0.0f, 0.0f, SDL_GPU_CULLMODE_NONE },
    { "bfBuilding", offsetof(SceneRendererGPU, bfBuildingPipeline), SCENE_GPU_BATCH_SCENE, SCENE_GPU_MAKE_SCENE,
      SCENE_GPU_SHADER_SCENE_VERTEX, SCENE_GPU_SHADER_SCENE_PIXEL, false, true, -200.0f, -1.0f, SDL_GPU_CULLMODE_NONE },
    { "sign", offsetof(SceneRendererGPU, signPipeline), SCENE_GPU_BATCH_SCENE, SCENE_GPU_MAKE_SIGN,
      SCENE_GPU_SHADER_SCENE_VERTEX, SCENE_GPU_SHADER_SCENE_PIXEL, false, false, 0.0f, 0.0f, SDL_GPU_CULLMODE_NONE },
    { "signBk", offsetof(SceneRendererGPU, signBkPipeline), SCENE_GPU_BATCH_SCENE, SCENE_GPU_MAKE_SIGN_BK,
      SCENE_GPU_SHADER_SCENE_VERTEX, SCENE_GPU_SHADER_SCENE_PIXEL, false, false, 0.0f, 0.0f, SDL_GPU_CULLMODE_NONE },
    { "wall", offsetof(SceneRendererGPU, wallPipeline), SCENE_GPU_BATCH_SCENE, SCENE_GPU_MAKE_SCENE,
      SCENE_GPU_SHADER_SCENE_VERTEX, SCENE_GPU_SHADER_SCENE_PIXEL_BLEND, false, true, 0.0f, 0.0f, SDL_GPU_CULLMODE_NONE },
    { "bfWall", offsetof(SceneRendererGPU, bfWallPipeline), SCENE_GPU_BATCH_SCENE, SCENE_GPU_MAKE_SCENE,
      SCENE_GPU_SHADER_SCENE_VERTEX, SCENE_GPU_SHADER_SCENE_PIXEL_BLEND, false, true, -20.0f, 0.0f, SDL_GPU_CULLMODE_NONE },
    { "shadow", offsetof(SceneRendererGPU, shadowPipeline), SCENE_GPU_BATCH_SCENE, SCENE_GPU_MAKE_SHADOW,
      SCENE_GPU_SHADER_SCENE_VERTEX, SCENE_GPU_SHADER_SCENE_PIXEL_BLEND, false, false, 0.0f, 0.0f, SDL_GPU_CULLMODE_NONE },
    { "trackDarken", offsetof(SceneRendererGPU, trackDarkenPipeline), SCENE_GPU_BATCH_SCENE, SCENE_GPU_MAKE_TRACK_DARKEN,
      SCENE_GPU_SHADER_SCENE_VERTEX, SCENE_GPU_SHADER_SCENE_PIXEL, false, false, 0.0f, 0.0f, SDL_GPU_CULLMODE_NONE },
    { "sky", offsetof(SceneRendererGPU, skyPipeline), SCENE_GPU_BATCH_SCENE, SCENE_GPU_MAKE_SKY,
      SCENE_GPU_SHADER_SCENE_VERTEX, SCENE_GPU_SHADER_SCENE_PIXEL, false, false, 0.0f, 0.0f, SDL_GPU_CULLMODE_NONE },
    { "tree", offsetof(SceneRendererGPU, treePipeline), SCENE_GPU_BATCH_SCENE, SCENE_GPU_MAKE_TREE,
      SCENE_GPU_SHADER_SCENE_VERTEX, SCENE_GPU_SHADER_SCENE_PIXEL, false, false, 0.0f, 0.0f, SDL_GPU_CULLMODE_NONE },
    { "trackDarkenBorder", offsetof(SceneRendererGPU, trackDarkenBorderPipeline), SCENE_GPU_BATCH_SCENE, SCENE_GPU_MAKE_TRACK_DARKEN,
      SCENE_GPU_SHADER_SCENE_VERTEX, SCENE_GPU_SHADER_TRACK_DARKEN_PIXEL, false, false, 0.0f, 0.0f, SDL_GPU_CULLMODE_NONE },
    { "signDepth", offsetof(SceneRendererGPU, signDepthPipeline), SCENE_GPU_BATCH_SCENE, SCENE_GPU_MAKE_SIGN_DEPTH,
      SCENE_GPU_SHADER_SCENE_VERTEX, SCENE_GPU_SHADER_SIGN_PIXEL, false, false, 0.0f, 0.0f, SDL_GPU_CULLMODE_BACK },
    { "signBkDepth", offsetof(SceneRendererGPU, signBkDepthPipeline), SCENE_GPU_BATCH_SCENE, SCENE_GPU_MAKE_SIGN_DEPTH,
      SCENE_GPU_SHADER_SCENE_VERTEX, SCENE_GPU_SHADER_SIGN_PIXEL, false, false, 0.0f, 0.0f, SDL_GPU_CULLMODE_NONE },
    { "car", offsetof(SceneRendererGPU, carPipeline), SCENE_GPU_BATCH_CAR, SCENE_GPU_MAKE_CAR,
      SCENE_GPU_SHADER_CAR_VERTEX, SCENE_GPU_SHADER_CAR_PIXEL, false, false, 0.0f, 0.0f, SDL_GPU_CULLMODE_NONE },
    { "carShadow", offsetof(SceneRendererGPU, carShadowPipeline), SCENE_GPU_BATCH_CAR, SCENE_GPU_MAKE_CAR_SHADOW,
      SCENE_GPU_SHADER_CAR_VERTEX, SCENE_GPU_SHADER_CAR_PIXEL, false, false, 0.0f, 0.0f, SDL_GPU_CULLMODE_NONE },
    { "hud", offsetof(SceneRendererGPU, hudPipeline), SCENE_GPU_BATCH_HUD, SCENE_GPU_MAKE_HUD,
      SCENE_GPU_SHADER_HUD_VERTEX, SCENE_GPU_SHADER_HUD_PIXEL, false, false, 0.0f, 0.0f, SDL_GPU_CULLMODE_NONE },
    { "particle", offsetof(SceneRendererGPU, particlePipeline), SCENE_GPU_BATCH_PARTICLE, SCENE_GPU_MAKE_PARTICLE,
      SCENE_GPU_SHADER_PARTICLE_VERTEX, SCENE_GPU_SHADER_PARTICLE_PIXEL, false, false, 0.0f, 0.0f, SDL_GPU_CULLMODE_NONE },
    { "texParticle", offsetof(SceneRendererGPU, texParticlePipeline), SCENE_GPU_BATCH_TEX_PARTICLE, SCENE_GPU_MAKE_TEX_PARTICLE,
      SCENE_GPU_SHADER_TEX_PARTICLE_VERTEX, SCENE_GPU_SHADER_TEX_PARTICLE_PIXEL, false, false, 0.0f, 0.0f, SDL_GPU_CULLMODE_NONE },
};

#define SCENE_GPU_PIPELINE_COUNT ((int)SDL_arraysize(s_sceneGpuPipelines))

static SDL_GPUGraphicsPipeline **pipeline_member(SceneRendererGPU *r, const SceneGPUPipelineDesc *d)
{
    return (SDL_GPUGraphicsPipeline **)((char *)r + d->member);
}

static SDL_GPUGraphicsPipeline *make_pipeline(SceneRendererGPU *r,
                                              const SceneGPUPipelineDesc *d,
                                              SDL_GPUShader *vert,
                                              SDL_GPUShader *frag,
                                              SDL_GPUSampleCount sc,
                                              SDL_GPUFillMode fm)
{
    switch (d->make) {
    case SCENE_GPU_MAKE_SCENE:
        return make_scene_pipeline(r, vert, frag, d->blendEnable, d->depthBias,
                                   d->biasConst, d->biasSlope, sc, fm);
    case SCENE_GPU_MAKE_SIGN:         return make_sign_pipeline(r, vert, frag, sc, fm);
    case SCENE_GPU_MAKE_SIGN_BK:      return make_sign_bk_pipeline(r, vert, frag, sc, fm);
    case SCENE_GPU_MAKE_SIGN_DEPTH:   return make_sign_depth_pipeline(r, vert, frag, d->cullMode, fm);
    case SCENE_GPU_MAKE_SHADOW:       return make_shadow_pipeline(r, vert, frag, sc, fm);
    case SCENE_GPU_MAKE_TRACK_DARKEN: return make_track_darken_pipeline(r, vert, frag, sc, fm);
    case SCENE_GPU_MAKE_SKY:          return make_sky_pipeline(r, vert, frag, sc);
    case SCENE_GPU_MAKE_TREE:         return make_tree_pipeline(r, vert, frag, sc, fm);
    case SCENE_GPU_MAKE_CAR:          return make_car_pipeline(r, vert, frag, sc, fm);
    case SCENE_GPU_MAKE_CAR_SHADOW:   return make_car_shadow_pipeline(r, vert, frag, sc, fm);
    case SCENE_GPU_MAKE_PARTICLE:     return make_particle_pipeline(r, vert, frag, sc);
    case SCENE_GPU_MAKE_TEX_PARTICLE: return make_tex_particle_pipeline(r, vert, frag, sc);
    case SCENE_GPU_MAKE_HUD:          return make_hud_pipeline(r, vert, frag);
    }
    return NULL;
}

/* --------------------------------------------------------------------------
 * Build and release
 * -------------------------------------------------------------------------- */

bool scene_gpu_pipelines_build(SceneRendererGPU *r, unsigned sets,
                               SDL_GPUSampleCount sc, SDL_GPUFillMode fm)
{
    SDL_GPUGraphicsPipeline *built[SDL_arraysize(s_sceneGpuPipelines)] = { NULL };
    bool bAllBuilt = true;
    /* Log only the first failure of a request (see pipelineBuildFailureLogged):
     * the MSAA fallback can repeat the same failing request every frame. */
    bool bLog = !r->pipelineBuildFailureLogged
             || r->pipelineBuildFailedSets     != sets
             || r->pipelineBuildFailedSc       != sc
             || r->pipelineBuildFailedFm       != fm
             || r->pipelineBuildFailedCullMode != r->cullMode;

    for (int b = 0; b < SCENE_GPU_BATCH_COUNT; b++) {
        const SceneGPUShaderBatch *batch = &s_sceneGpuShaderBatches[b];
        if (!(batch->set & sets)) continue;

        SDL_GPUShader *shaders[SCENE_GPU_SHADER_COUNT] = { NULL };
        for (int s = 0; s < batch->shaderCount; s++) {
            SceneGPUShaderId id = batch->shaders[s];
            shaders[id] = load_pipeline_shader(r->device, id);
            if (!shaders[id] && bLog)
                SDL_Log("scene_render_gpu: shader %s could not be loaded (%s)",
                        s_sceneGpuShaderNames[id], SDL_GetError());
        }

        for (int i = 0; i < SCENE_GPU_PIPELINE_COUNT; i++) {
            const SceneGPUPipelineDesc *d = &s_sceneGpuPipelines[i];
            if ((int)d->batch != b) continue;
            SDL_GPUShader *vert = shaders[d->vertex];
            SDL_GPUShader *frag = shaders[d->fragment];
            if (!vert || !frag) {
                if (bLog)
                    SDL_Log("scene_render_gpu: %s pipeline not created: a shader is missing", d->name);
                bAllBuilt = false;
                continue;
            }
            built[i] = make_pipeline(r, d, vert, frag, sc, fm);
            if (!built[i]) {
                if (bLog)
                    SDL_Log("scene_render_gpu: %s pipeline creation failed (%s)", d->name, SDL_GetError());
                bAllBuilt = false;
            }
        }

        for (int s = 0; s < batch->shaderCount; s++) {
            SDL_GPUShader *shader = shaders[batch->shaders[s]];
            if (shader) SDL_ReleaseGPUShader(r->device, shader);
        }
    }

    if (!bAllBuilt) {
        /* Keep the current set: release only what this call created. */
        for (int i = 0; i < SCENE_GPU_PIPELINE_COUNT; i++) {
            if (built[i]) SDL_ReleaseGPUGraphicsPipeline(r->device, built[i]);
        }
        r->pipelineBuildFailureNew     = bLog;
        r->pipelineBuildFailureLogged  = true;
        r->pipelineBuildFailedSets     = sets;
        r->pipelineBuildFailedSc       = sc;
        r->pipelineBuildFailedFm       = fm;
        r->pipelineBuildFailedCullMode = r->cullMode;
        return false;
    }

    r->pipelineBuildFailureLogged = false;
    r->pipelineBuildFailureNew    = false;

    for (int i = 0; i < SCENE_GPU_PIPELINE_COUNT; i++) {
        const SceneGPUPipelineDesc *d = &s_sceneGpuPipelines[i];
        if (!(s_sceneGpuShaderBatches[d->batch].set & sets)) continue;
        SDL_GPUGraphicsPipeline **member = pipeline_member(r, d);
        if (*member) SDL_ReleaseGPUGraphicsPipeline(r->device, *member);
        *member = built[i];
    }
    return true;
}

void scene_gpu_pipelines_release_all(SceneRendererGPU *r)
{
    for (int i = 0; i < SCENE_GPU_PIPELINE_COUNT; i++) {
        SDL_GPUGraphicsPipeline **member = pipeline_member(r, &s_sceneGpuPipelines[i]);
        if (*member) {
            SDL_ReleaseGPUGraphicsPipeline(r->device, *member);
            *member = NULL;
        }
    }
}
