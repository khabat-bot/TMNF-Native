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

static inline int jit_try_exec_d(CpuState *c, uint32_t stop_eip, uint64_t stop_insn, int depth, uint16_t thresh) {
    return x86_jit_execute_hook(c, stop_eip, stop_insn, depth, thresh);
}

static inline void x86_jit_clear(void) {
    x86_jit_clear_hook();
}

#endif
