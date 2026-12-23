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

/* Plain C input state the game layer and Swift GameInputRouter feed. */
void tmnf_dinput8_reset(void);
void tmnf_dinput8_set_key(uint8_t dik, int down);
void tmnf_dinput8_release_all(void);
void tmnf_dinput8_set_mouse_button(int button, int down);
void tmnf_dinput8_set_pointer(float nx, float ny);
void tmnf_dinput8_move_mouse(int32_t dx, int32_t dy);

/* Synthetic DirectInput8 CreateDevice + GetDeviceState self test. */
int tmnf_dinput8_self_test(char *log, size_t log_cap);

#endif
