#ifndef TMNFD3D9_H
#define TMNFD3D9_H

#include <stdint.h>
#include <stddef.h>

uint32_t tmnf_d3d9_direct3d_create9(uint32_t sdk_ver);
int tmnf_d3d9_dispatch_hle(void *cpu, uint8_t id);
int tmnf_d3d9_self_test(char *log, size_t log_cap);
/* 0.15.9 (freemilk 10): CreateQuery and device slot arg pops / out pointers. */
int tmnf_d3d9_device_dispatch_self_test(char *log, size_t log_cap);
/* 0.16.7: vertex shader draws use the Metal shader pipeline and the menu
 * vs_2_0 shader renders through Metal. */
int tmnf_d3d9_shader_self_test(char *log, size_t log_cap);
int tmnf_d3d9_menu_shader_self_test(char *log, size_t log_cap);
/* 0.16.18: the menu's fullscreen background shader pattern draws through the
 * shader pipeline + fixed pixel stage and samples stage 0 at the vertex
 * shader's oT0, ignoring D3DTSS_TEXCOORDINDEX. */
int tmnf_d3d9_background_shader_self_test(char *log, size_t log_cap);
/* 0.16.8: fixed-function pixel stage texture stage state, sampler and alpha test. */
int tmnf_d3d9_fixed_pixel_self_test(char *log, size_t log_cap);
/* 0.16.9: texture pool size and release reclamation. */
int tmnf_d3d9_texture_pool_self_test(char *log, size_t log_cap);
/* 0.16.41: vertex buffer pool size and same-frame reclamation of Released
 * buffers (CreateVertexBuffer retries inside one frame). */
int tmnf_d3d9_buffer_pool_self_test(char *log, size_t log_cap);
/* 0.16.10: pixel stage parity (format 32, texcoord1, fog, alpha test) and
 * shader bytecode translation rules. */
int tmnf_d3d9_pixel_shader_self_test(char *log, size_t log_cap);
int tmnf_d3d9_shader_translation_self_test(char *log, size_t log_cap);
/* 0.16.11: D3DX surface loads store an RGBA override on the surface and its
 * texture instead of writing uncompressed pixels into compressed texture data;
 * draw state changes log the texture the game set and the one the draw used. */
int tmnf_d3d9_set_surface_rgba(uint32_t surf_obj, const uint8_t *rgba,
                               uint32_t width, uint32_t height);
int tmnf_d3d9_surface_rgba_override(uint32_t surf_obj, const uint8_t **rgba,
                                    uint32_t *width, uint32_t *height);
void tmnf_d3d9_set_texture_name(uint32_t tex_obj, const char *name);
void tmnf_d3d9_set_surface_name(uint32_t surf_obj, const char *name);
int tmnf_d3d9_draw_texture_self_test(char *log, size_t log_cap);
/* 0.16.12: full D3DCAPS9 values, all bound texture stages applied by the
 * fixed-function pixel stage, and the TSS/per-draw log lines. */
int tmnf_d3d9_multistage_self_test(char *log, size_t log_cap);
/* 0.16.14: texture mip levels have separate guest storage, pitch and surfaces. */
int tmnf_d3d9_texture_levels_self_test(char *log, size_t log_cap);
/* 0.16.15: fixed-function texture coordinate generation (camera-space normal /
 * reflection), texture transform matrices and multi-stream vertex declarations. */
int tmnf_d3d9_texgen_self_test(char *log, size_t log_cap);
/* 0.16.16: mid-frame Clear clears the render target (splitting the Metal pass)
 * without discarding the draws already collected in the frame. */
int tmnf_d3d9_midframe_clear_self_test(char *log, size_t log_cap);
/* 0.16.20: IDirect3DStateBlock9 Capture/Apply and Begin/EndStateBlock restore
 * the saved device state (textures, texture stage state, render state). */
int tmnf_d3d9_stateblock_self_test(char *log, size_t log_cap);
void tmnf_d3d9_log_missing_summary(void);
/* FPS cap for D3D9 Present pacing: 0 = uncapped. Set from tmnf.display.fpsCap. */
void tmnf_d3d9_set_fps_cap(uint32_t fps);
/* 0.16.5: Present/frame counters for the frame-loop log and status. */
typedef struct TmnfD3D9FrameStats {
    uint32_t present_count;
    uint32_t frame_draws;
    uint32_t frame_triangles;
    int last_present_ok;
} TmnfD3D9FrameStats;
void tmnf_d3d9_get_frame_stats(TmnfD3D9FrameStats *out);
/* 0.16.45: cumulative microseconds spent in D3D9 Present. */
uint64_t tmnf_d3d9_present_us_total(void);
/* 0.16.47: cumulative microseconds spent in FPS cap pacing sleep, in all D3D9
 * HLE calls (includes Present), and in draw primitive conversion. */
uint64_t tmnf_d3d9_pace_us_total(void);
uint64_t tmnf_d3d9_hle_us_total(void);
uint64_t tmnf_d3d9_draw_us_total(void);
/* Creates an ID3DXBuffer object holding a copy of data (for D3DXAssembleShader
 * and the D3DX buffer APIs). Returns the guest object address, or 0. */
uint32_t tmnf_d3d9_d3dx_create_buffer(const void *data, uint32_t size);
/* 0.16.58: returns 1 and the face/mip level when surf belongs to a cube
 * texture, so D3DXLoadSurfaceFromFileInMemory can pick the right DDS face. */
int tmnf_d3d9_get_surface_cube_info(uint32_t surf_obj, uint32_t *face, uint32_t *level);
/* 0.16.57: the display mode the emulated Direct3D device advertises and
 * renders at. Set from the device screen before the game starts; the default
 * is 800x600. Width and height are rounded to even values. */
void tmnf_d3d9_set_display_mode(uint32_t width, uint32_t height);
uint32_t tmnf_d3d9_display_width(void);
uint32_t tmnf_d3d9_display_height(void);
/* 0.16.59: the active device's backbuffer/client size (the game can change
 * resolution in its own options via Reset); falls back to the display mode. */
uint32_t tmnf_d3d9_client_width(void);
uint32_t tmnf_d3d9_client_height(void);
/* 0.16.57: graphics quality self-tests: adapter/caps/display mode/sampler
 * anisotropy, occlusion queries, and depth bias + stencil state. */
int tmnf_d3d9_graphics_self_test(char *log, size_t log_cap);
int tmnf_d3d9_occlusion_self_test(char *log, size_t log_cap);
int tmnf_d3d9_graphics_state_self_test(char *log, size_t log_cap);

#endif
