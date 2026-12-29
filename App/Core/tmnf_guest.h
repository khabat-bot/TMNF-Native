#ifndef TMNF_GUEST_H
#define TMNF_GUEST_H

#include <stdint.h>
#include <stddef.h>

extern uint8_t *g_tmnf_guest_base;
extern uint32_t g_tmnf_guest_size;
/* Preferred load address of the game image (0x00400000 unless rebased). The
 * fast HLE handlers that touch image data add (g_tmnf_image_base - 0x400000). */
extern uint32_t g_tmnf_image_base;

static inline uintptr_t tmnf_guest_ptr(uint32_t addr) {
    return (uintptr_t)(g_tmnf_guest_base + (size_t)addr);
}

/* Plain C seam between the guest core and the native host. */
int tmnf_core_dispatch_hle(void *cpu, uint8_t id);
int tmnf_core_dispatch_thunk(void *cpu, uint32_t thunk_id);
int tmnf_pe_build_test_image(uint8_t *out, uint32_t cap, uint32_t *out_size);
int tmnf_pe_build_import_test_image(uint8_t *out, uint32_t cap, uint32_t *out_size);

#endif
