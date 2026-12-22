#ifndef TMNFCORE_H
#define TMNFCORE_H

#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Native host table for HLE opcodes and Win32 thunk traps. */
typedef struct TmnfCoreCallbacks {
    void *context;
    int (*hle)(void *context, void *cpu, uint8_t id);
    int (*thunk)(void *context, void *cpu, uint32_t thunk_id);
} TmnfCoreCallbacks;

typedef struct TmnfSelfTestResult {
    int passed;
    int hle_called;
    uint32_t stop_reason;
    uint32_t final_eax;
    uint32_t final_ebx;
    uint32_t final_ecx;
    uint32_t final_edx;
    uint32_t final_eip;
    uint32_t final_eflags;
    uint64_t instructions;
    uint32_t memory_bytes;
    uint32_t code_bytes;
} TmnfSelfTestResult;

/* The host owns the guest memory and gives its base pointer to the core. */
int tmnf_core_init(uint8_t *memory, uint32_t size);
void tmnf_core_set_callbacks(const TmnfCoreCallbacks *callbacks);

/* Runs the hand-assembled x86 blob and returns the last result. */
const TmnfSelfTestResult *tmnf_self_test_run(void);

#ifdef __cplusplus
}
#endif

#endif
