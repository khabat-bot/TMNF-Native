#ifndef TMNFSHADER_H
#define TMNFSHADER_H

#include <stdint.h>
#include <stddef.h>

/* 0.16.7: shader analysis shared by the Metal translator and the D3D9
 * vertex-shader pipeline (which must map vertex declaration elements to the
 * shader's input registers and bind its sampler textures).
 * 0.16.10: also records pixel-shader input declarations and vertex-shader
 * output declarations so the Metal translator can map every register. */
typedef struct TmnfShaderInfo {
    int is_pixel;
    int version_major;
    int version_minor;
    uint32_t used_input_mask;    /* vertex v0..v15 inputs used/declared */
    uint32_t used_sampler_mask;  /* s0..s15 sampled */
    uint32_t cube_sampler_mask;  /* s0..s15 declared as cube samplers */
    uint8_t dcl_usage[16];
    uint8_t dcl_usage_index[16];
    uint8_t dcl_valid[16];
    uint8_t ps_dcl_usage[16];
    uint8_t ps_dcl_usage_index[16];
    uint8_t ps_dcl_valid[16];
    uint8_t vs_out_usage[16];
    uint8_t vs_out_usage_index[16];
    uint8_t vs_out_valid[16];
    /* Highest constant register referenced by the shader, plus one (0 when
     * none are read). Registers after this are never uploaded per draw. */
    uint32_t const_count;
} TmnfShaderInfo;

int tmnf_shader_analyze(const uint32_t *tokens, uint32_t count, int is_pixel,
                        TmnfShaderInfo *info);

/* Translates DX9 SM2/3 bytecode to Metal Shader Language for the startup path. */
int tmnf_translate_dx9_shader(const uint32_t *tokens, uint32_t count, int is_pixel,
                              char *out_msl, size_t out_cap,
                              char *log, size_t log_cap);

/* 0.16.60: depth_mask marks bytecode samplers bound to D3D9 depth-stencil
 * textures (shadow maps); they compile to Metal depth2d<float> and sample with
 * hardware sample_compare.
 * 0.16.64: cube_mask marks samplers bound to cube textures. SM1 shaders have
 * no dcl_cube token, so the bound stage texture decides the sampler type. */
int tmnf_translate_dx9_shader_masks(const uint32_t *tokens, uint32_t count, int is_pixel,
                                    uint32_t depth_mask, uint32_t cube_mask,
                                    char *out_msl, size_t out_cap,
                                    char *log, size_t log_cap);
int tmnf_translate_dx9_shader_depth(const uint32_t *tokens, uint32_t count, int is_pixel,
                                    uint32_t depth_mask, char *out_msl, size_t out_cap,
                                    char *log, size_t log_cap);

#endif
