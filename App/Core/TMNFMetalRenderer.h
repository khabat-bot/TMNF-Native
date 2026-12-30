#ifndef TMNFMETALRENDERER_H
#define TMNFMETALRENDERER_H

#include <stdint.h>
#include <stddef.h>

typedef struct TmnfMetalVertex {
    float pos[4];
    /* 0.16.15: final texture coordinates for fixed-function stages 0..3
     * (passthrough/generated coordinates, texture matrix and projection). */
    float uv[4][4];
    float color[4];
    float color1[4];
} TmnfMetalVertex;

/* 0.16.7: a compiled D3D9 vertex/pixel shader draw. The vertex shader is
 * translated from the game's SM2 bytecode to Metal Shader Language, and the
 * vertex buffer holds the converted shader input registers (float4 each, in
 * the order listed in input_regs). */
typedef struct TmnfMetalShaderTexture {
    const uint8_t *rgba;
    uint32_t width;
    uint32_t height;
    uint32_t sampler_state;
    /* 0.16.10: bumped by D3D9 when the source pixels change, so the renderer
     * can cache GPU textures and mip chains between draws. */
    uint32_t revision;
    /* Number of texture levels D3D9 created; >1 enables generated mipmaps. */
    uint32_t mip_levels;
    /* 0.16.58: cube map (rgba holds 6 faces, face-major edge*edge*4). */
    uint32_t is_cube;
    /* 0.16.59: non-zero when this is a D3D9 render-target texture; the
     * renderer resolves it from its persistent render-target cache instead of
     * uploading rgba. */
    uint32_t rt_obj;
    /* 0.16.60: depth-stencil texture (shadow map), sampled as Metal
     * depth2d<float> with hardware compare. */
    uint32_t is_depth;
} TmnfMetalShaderTexture;

/* 0.16.8: fixed-function pixel stage texture stage state (one stage). The
 * fields mirror D3DTSS_* values so the Metal fragment shader can evaluate the
 * D3D9 combiners without compiling a separate pipeline per state change. */
#define TMNF_FIXED_MAX_STAGES 4

typedef struct TmnfMetalFixedStage {
    uint32_t has_texture;
    uint32_t color_op;
    uint32_t color_arg1;
    uint32_t color_arg2;
    uint32_t alpha_op;
    uint32_t alpha_arg1;
    uint32_t alpha_arg2;
    uint32_t tci;
    uint32_t projected;
    uint32_t is_cube;
} TmnfMetalFixedStage;

typedef struct TmnfMetalFixedPixel {
    float texture_factor[4];
    float alpha_ref;
    uint32_t stage_count;
    uint32_t alpha_test;
    uint32_t alpha_func;
    TmnfMetalFixedStage stages[TMNF_FIXED_MAX_STAGES];
    /* 0.16.10: rgb = D3DRS_FOGCOLOR, a > 0.5 when D3DRS_FOGENABLE is on. */
    float fog_color[4];
} TmnfMetalFixedPixel;

typedef struct TmnfMetalShaderPipeline {
    const char *vertex_msl;
    const char *fragment_msl; /* NULL = fixed-function pixel stage */
    /* 0.16.59: content hashes of the MSL sources so the pipeline cache can
     * match entries without strcmp on multi-kilobyte shader text each draw. */
    uint64_t vs_hash;
    uint64_t fs_hash;
    uint32_t input_regs[16];
    uint32_t input_count;
    const float *vertices; /* input_count float4s per vertex */
    /* 0.16.66: fixed-function vertex data (TmnfMetalVertex) paired with a
     * translated pixel shader; vertex_msl/input_count/vertices are unused. */
    uint32_t fixed_vertex;
    const TmnfMetalVertex *fixed_vertices;
    uint32_t vertex_count;
    const float *vs_constants;
    uint32_t vs_constant_count;
    const float *ps_constants;
    uint32_t ps_constant_count;
    uint32_t vertex_sampler_mask;
    uint32_t fragment_sampler_mask;
    uint32_t vertex_cube_mask;
    uint32_t fragment_cube_mask;
    TmnfMetalShaderTexture vertex_textures[4];
    TmnfMetalShaderTexture fragment_textures[16];
    TmnfMetalFixedPixel fixed_pixel;
} TmnfMetalShaderPipeline;

typedef struct TmnfMetalDrawCall {
    const TmnfMetalVertex *vertices;
    uint32_t vertex_count;
    TmnfMetalShaderTexture fixed_textures[TMNF_FIXED_MAX_STAGES];
    TmnfMetalFixedPixel fixed_pixel;
    float texture_factor[4];
    uint32_t blend_state;
    float viewport[4];
    /* Non-NULL when the draw uses a D3D9 shader pipeline instead of the
     * fixed-function vertex path. */
    const TmnfMetalShaderPipeline *shader;
    /* 0.16.10: D3D9 render state parity (depth, cull, scissor, write mask,
     * blend equation/factor, fog and alpha test for translated pixel shaders). */
    uint32_t blend_op_rgb;
    uint32_t blend_op_alpha;
    uint32_t blend_factor;
    uint32_t depth_test;
    uint32_t depth_write;
    uint32_t depth_func;
    uint32_t cull_mode;
    uint32_t scissor_enable;
    float scissor[4];
    uint32_t color_write_mask;
    float fog_color[4];
    float alpha_ref;
    uint32_t alpha_test;
    uint32_t alpha_func;
    /* 0.16.16: mid-frame D3D9 Clear marker (0 = a normal draw). A marker ends
     * the current pass and starts the next one on the same targets, clearing
     * the colour (flags & 1) and/or depth (flags & 2) and/or stencil (flags & 4). */
    uint32_t is_clear;
    uint32_t clear_flags;
    uint32_t clear_color;
    float clear_z;
    uint32_t clear_stencil;
    /* 0.16.57: 1-based slot in the scene's occlusion_queries list when the draw
     * runs inside a D3D9 occlusion query (0 = no query). */
    uint32_t occlusion_query;
    /* 0.16.57: D3DRS_DEPTHBIAS (195) and D3DRS_SLOPESCALEDEPTHBIAS (175). */
    float depth_bias;
    float slope_depth_bias;
    /* 0.16.57: D3DRS_STENCILENABLE (52) .. STENCILWRITEMASK (59). */
    uint32_t stencil_enable;
    uint32_t stencil_func;
    uint32_t stencil_ref;
    uint32_t stencil_mask;
    uint32_t stencil_write_mask;
    uint32_t stencil_fail;
    uint32_t stencil_zfail;
    uint32_t stencil_pass;
    /* 0.16.59: render target this draw/clear applies to (0 = the scene's
     * backbuffer; otherwise a persistent off-screen render target keyed by
     * the D3D9 object id). rt_w/rt_h are its dimensions. rt_face is 0xFFFFFFFF
     * for a 2D target and 0..5 when rendering into a cube-map face. */
    uint32_t rt_obj;
    uint32_t rt_w;
    uint32_t rt_h;
    uint32_t rt_face;
    /* 0.16.60: D3D9 depth-stencil target bound for this draw/clear (0 = the
     * color target's own depth buffer; otherwise the depth texture or
     * standalone depth surface object id). */
    uint32_t ds_obj;
    uint32_t ds_w;
    uint32_t ds_h;
} TmnfMetalDrawCall;

typedef struct TmnfMetalScene {
    uint32_t width;
    uint32_t height;
    float clear_color[4];
    uint32_t draw_count;
    const TmnfMetalDrawCall *draws;
    /* 0.16.57: occlusion query objects (guest ids and per-create serials) whose
     * draws carry occlusion_query slot numbers. The renderer counts the samples
     * that pass the depth/stencil tests and reports them back through
     * tmnf_metal_collect_occlusion_results a few frames later. */
    uint32_t occlusion_count;
    const uint32_t *occlusion_queries;
    const uint32_t *occlusion_serials;
} TmnfMetalScene;

#define TMNF_BLEND_ENABLE        0x00000001u
#define TMNF_BLEND_SRC_SHIFT     1
#define TMNF_BLEND_DST_SHIFT     5
#define TMNF_BLEND_SRCALPHA_SHIFT 9
#define TMNF_BLEND_DSTALPHA_SHIFT 13

#define TMNF_SAMPLER_ADDRU(s)    ((uint32_t)((s) & 0xFu))
#define TMNF_SAMPLER_ADDRV(s)    ((uint32_t)(((s) >> 4) & 0xFu))
#define TMNF_SAMPLER_MAG(s)      ((uint32_t)(((s) >> 8) & 0xFu))
#define TMNF_SAMPLER_MIN(s)      ((uint32_t)(((s) >> 12) & 0xFu))
#define TMNF_SAMPLER_MIP(s)      ((uint32_t)(((s) >> 16) & 0xFu))
#define TMNF_SAMPLER_ANISO(s)    ((uint32_t)(((s) >> 20) & 0x1Fu))
#define TMNF_SAMPLER_PACK_MIP_ANISO(u, v, mag, min, mip, aniso) \
    ((uint32_t)(((u) & 0xFu) | (((v) & 0xFu) << 4) | (((mag) & 0xFu) << 8) | \
                (((min) & 0xFu) << 12) | (((mip) & 0xFu) << 16) | \
                (((aniso) & 0x1Fu) << 20)))
#define TMNF_SAMPLER_PACK_MIP(u, v, mag, min, mip) \
    TMNF_SAMPLER_PACK_MIP_ANISO((u), (v), (mag), (min), (mip), 0u)
#define TMNF_SAMPLER_PACK(u, v, mag, min) \
    TMNF_SAMPLER_PACK_MIP((u), (v), (mag), (min), 2u)

typedef struct TmnfRenderTestResult {
    int passed;
    int shader_ok;
    int pipeline_ok;
    int draw_ok;
    int width;
    int height;
    uint32_t center_r;
    uint32_t center_g;
    uint32_t center_b;
    uint32_t center_a;
    uint32_t expected_r;
    uint32_t expected_g;
    uint32_t expected_b;
    uint32_t expected_a;
} TmnfRenderTestResult;

const TmnfRenderTestResult *tmnf_metal_self_test_run(void);
const char *tmnf_metal_last_log(void);
int tmnf_metal_present_frame(void);
const char *tmnf_metal_present_log(void);
int tmnf_metal_render_scene(const TmnfMetalScene *scene, uint8_t *readback_rgba,
                            size_t readback_cap, char *log, size_t log_cap);
/* 0.16.45: cumulative microseconds spent rendering scenes. */
uint64_t tmnf_metal_render_us_total(void);
/* 0.16.60: cumulative timing breakdown of scene rendering (GPU slot wait,
 * Metal pipeline compilation, texture upload) for slow-frame diagnostics. */
void tmnf_metal_scene_breakdown(uint64_t *wait_us, uint64_t *new_pipe_us,
                                uint64_t *upload_us, uint32_t *new_pipes);
/* 0.16.47: cumulative microseconds spent presenting the latest scene into the
 * MTKView drawable on the main thread. */
uint64_t tmnf_metal_view_present_us_total(void);
/* 0.16.5: presents the latest scene rendered by D3D9 Present into an MTKView
 * drawable (aspect fit). Returns 1 when a frame was presented, 0 when no
 * frame is ready or there is no drawable, -1 on error. */
int tmnf_metal_present_latest_to_view(void *mtk_view, char *log, size_t log_cap);
int tmnf_metal_has_latest(void);
void tmnf_metal_clear_latest(void);
/* Monotonic serial of the latest scene (0 when there is none), used to skip
 * presenting an unchanged frame. */
uint64_t tmnf_metal_latest_serial(void);
/* 0.16.57: drained occlusion query sample counts (one per submitted query,
 * with the query object id and its create serial), and a wait for all
 * in-flight scene command buffers (diagnostics and self-tests). */
int tmnf_metal_collect_occlusion_results(uint32_t *queries, uint32_t *serials,
                                         uint32_t *counts, uint32_t max_results,
                                         uint32_t *out_count);
/* 0.16.62: checks whether an occlusion query is still pending in an
 * unfinished frame command buffer; wait nonzero waits for that command buffer
 * and drains its results first. Returns 1 if the result is still in flight. */
int tmnf_metal_occlusion_query_pending(uint32_t query_obj, uint32_t serial, int wait);
void tmnf_metal_wait_idle(void);

#endif
