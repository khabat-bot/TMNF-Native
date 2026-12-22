#ifndef TMNFD3D9_H
#define TMNFD3D9_H

#include <stdint.h>

uint32_t tmnf_d3d9_direct3d_create9(uint32_t sdk_ver);
int tmnf_d3d9_dispatch_hle(void *cpu, uint8_t id);

#endif
