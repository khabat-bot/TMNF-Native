#ifndef TMNFD3DX_H
#define TMNFD3DX_H

#include <stdint.h>
#include <stddef.h>

/* Assembles D3DX shader assembly text (vs_2_0 / ps_2_0 / vs_3_0 / ps_3_0) into
 * Direct3D 9 shader bytecode tokens. The tokens end with 0x0000FFFF.
 * Returns 1 on success and writes the token count (including END) to out_count;
 * returns 0 on error and puts a message in log. */
int tmnf_d3dx_assemble_shader(const char *src, uint32_t len,
                              uint32_t *tokens, uint32_t token_cap,
                              uint32_t *out_count, char *log, size_t log_cap);
/* 0.16.7: compiles the supported HLSL subset (ps_2_0 / vs_2_0) to D3D9
 * shader bytecode for the D3D9 shader-pipeline self-tests. */
int tmnf_d3dx_compile_hlsl_to_tokens(const char *src, uint32_t len,
                                     const char *fn_name, const char *profile,
                                     uint32_t *tokens, uint32_t token_cap,
                                     uint32_t *out_count, char *log, size_t log_cap);

/* D3DXSEMANTIC, used by D3DXGetShaderInputSemantics / OutputSemantics. */
typedef struct {
    uint32_t usage;
    uint32_t usage_index;
} TmnfD3dxSemantic;

/* D3DXIMAGE_INFO subset filled by the D3DX image helpers. */
typedef struct {
    uint32_t width;
    uint32_t height;
    uint32_t depth;
    uint32_t mip_levels;
    uint32_t format;
    uint32_t resource_type;
    uint32_t file_format;
} TmnfD3dxImageInfo;

/* Shader token decoding (real D3DXAssembleShader output or any D3D9 shader
 * token stream). Return 1 on success, 0 on bad input. */
int tmnf_d3dx_shader_input_semantics(const uint32_t *tokens, uint32_t token_count,
                                     TmnfD3dxSemantic *out, uint32_t *out_count);
int tmnf_d3dx_shader_output_semantics(const uint32_t *tokens, uint32_t token_count,
                                      TmnfD3dxSemantic *out, uint32_t *out_count);
int tmnf_d3dx_shader_samplers(const uint32_t *tokens, uint32_t token_count,
                              int *out_regs, uint32_t *out_count);
int tmnf_d3dx_shader_constant_count(const uint32_t *tokens, uint32_t token_count);

/* Matrix and plane math (row-major 4x4 matrices, D3DX conventions). */
void tmnf_d3dx_matrix_transpose(const float in[16], float out[16]);
int tmnf_d3dx_matrix_inverse(const float in[16], float out[16], float *determinant);
void tmnf_d3dx_matrix_translation(float x, float y, float z, float out[16]);
void tmnf_d3dx_plane_transform(const float plane[4], const float matrix[16], float out[4]);

/* Image header parsing and decoding. Supported files: BMP (8/24/32-bit),
 * PNG (8-bit color types 0/2/3/4/6), baseline JPEG, DDS (DXT1/3/5 and
 * uncompressed), TGA (true-color, grayscale, colormapped; raw and RLE).
 * Decode writes tightly packed RGBA8 pixels. Returns 1 on success. The caller
 * frees *rgba. */
int tmnf_d3dx_get_image_info(const void *data, uint32_t size, TmnfD3dxImageInfo *info);
int tmnf_d3dx_decode_image(const void *data, uint32_t size, uint8_t **rgba,
                           uint32_t *width, uint32_t *height);

/* Image encoding for save calls. file_format: 0 = BMP, 2 = PNG, 3 = DDS.
 * Input is tightly packed RGBA8. Returns 1 on success; caller frees *out. */
int tmnf_d3dx_encode_image(const uint8_t *rgba, uint32_t width, uint32_t height,
                           uint32_t file_format, uint8_t **out, uint32_t *out_size);

/* Guest-level dispatcher used by the d3dx9_30.dll thunk handlers. Returns the
 * guest EAX value (HRESULT or pointer) and writes a log message without the
 * "d3dx9_30.dll!" prefix. guest_esp is the handler's guest stack pointer; a
 * small region below it is used for re-entrant D3D9 calls. */
uint32_t tmnf_d3dx_guest_dispatch(const char *name, const uint32_t *args, int nargs,
                                  uint32_t guest_esp, char *log, size_t log_cap);
/* 0.16.0: nonzero when the named D3DX call returns a float in ST(0). */
int tmnf_d3dx_guest_returns_float(const char *name);
/* 0.16.3: host dispatch for the guest ID3DXConstantTable COM stubs (HLE ids
 * 0x80..0x9A) and the per-run state reset called from tmnf_win32_reset. */
int tmnf_d3dx_dispatch_hle(void *cpu, uint8_t id);
void tmnf_d3dx_reset_state(void);

/* File helpers implemented in TMNFWin32.c (resolve through the Game folder). */
int tmnf_d3dx_read_file_path(const char *winpath, uint8_t **data, uint32_t *size);
int tmnf_d3dx_write_file_path(const char *winpath, const uint8_t *data, uint32_t size);

/* Self-tests for the guest-facing texture, surface and shader paths. */
int tmnf_d3dx_self_test_guest(char *log, size_t log_cap);
int tmnf_d3dx_self_test_texture(char *log, size_t log_cap);
int tmnf_d3dx_self_test_surface(char *log, size_t log_cap);
/* 0.16.11: D3DX surface loads into compressed textures (RGBA override, source
 * rect offset, ColorKey, DXT4 decode) without overflowing texture memory. */
int tmnf_d3dx_self_test_surface_formats(char *log, size_t log_cap);

#endif
