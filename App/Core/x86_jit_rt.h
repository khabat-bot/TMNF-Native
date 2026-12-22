#ifndef X86_JIT_RT_H
#define X86_JIT_RT_H

#include "x86_core.h"
#include <stdint.h>

/* Step 2 ships the interpreter path. These hooks stay in place so an arm64
 * JIT can replace them later without changing the interpreter. */
#define HOT_THRESHOLD 16u
#define OSR_THRESHOLD 256u
#define JIT_BLACKLIST 0xFFFFFFFFu

static int g_jit_anchor = 0;

static inline int jit_try_exec_d(CpuState *c, uint64_t stop_insn, int depth, uint16_t thresh) {
    (void)c;
    (void)stop_insn;
    (void)depth;
    (void)thresh;
    return 0;
}

static inline void x86_jit_clear(void) {
    /* No JIT table yet. */
}

#endif
