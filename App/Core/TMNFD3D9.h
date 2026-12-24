#ifndef TMNFD3D9_H
#define TMNFD3D9_H

#include <stdint.h>
#include <stddef.h>

uint32_t tmnf_d3d9_direct3d_create9(uint32_t sdk_ver);
int tmnf_d3d9_dispatch_hle(void *cpu, uint8_t id);
int tmnf_d3d9_self_test(char *log, size_t log_cap);
/* 0.15.9 (freemilk 10): CreateQuery and device slot arg pops / out pointers. */
int tmnf_d3d9_device_dispatch_self_test(char *log, size_t log_cap);
void tmnf_d3d9_log_missing_summary(void);
/* FPS cap for D3D9 Present pacing: 0 = uncapped. Set from tmnf.display.fpsCap. */
void tmnf_d3d9_set_fps_cap(uint32_t fps);
/* Creates an ID3DXBuffer object holding a copy of data (for D3DXAssembleShader
 * and the D3DX buffer APIs). Returns the guest object address, or 0. */
uint32_t tmnf_d3d9_d3dx_create_buffer(const void *data, uint32_t size);

#endif
