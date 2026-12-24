#ifndef TMNFSHADER_H
#define TMNFSHADER_H

#include <stdint.h>
#include <stddef.h>

/* 0.16.7: shader analysis shared by the Metal translator and the D3D9
 * vertex-shader pipeline (which must map vertex declaration elements to the
 * shader's input registers and bind its sampler textures). */
typedef struct TmnfShaderInfo {
    int is_pixel;
    int version_major;
    int version_minor;
    uint32_t used_input_mask;    /* vertex v0..v15 inputs used/declared */
    uint32_t used_sampler_mask;  /* s0..s15 sampled */
    uint8_t dcl_usage[16];
    uint8_t dcl_usage_index[16];
    uint8_t dcl_valid[16];
} TmnfShaderInfo;

int tmnf_shader_analyze(const uint32_t *tokens, uint32_t count, int is_pixel,
                        TmnfShaderInfo *info);

/* Translates DX9 SM2/3 bytecode to Metal Shader Language for the startup path. */
int tmnf_translate_dx9_shader(const uint32_t *tokens, uint32_t count, int is_pixel,
                              char *out_msl, size_t out_cap,
                              char *log, size_t log_cap);

#endif
