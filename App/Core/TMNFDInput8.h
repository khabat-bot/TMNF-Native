#ifndef TMNFDINPUT8_H
#define TMNFDINPUT8_H

#include <stdint.h>
#include <stddef.h>

typedef struct TmnfDInputInfo {
    int created;
    int devices;
} TmnfDInputInfo;

uint32_t tmnf_dinput8_direct_input8_create(uint32_t hinst, uint32_t version,
                                          uint32_t riid_ptr, uint32_t out_ptr,
                                          uint32_t outer);
int tmnf_dinput8_dispatch_hle(void *cpu, uint8_t id);
void tmnf_dinput8_get_info(TmnfDInputInfo *out);

#endif
