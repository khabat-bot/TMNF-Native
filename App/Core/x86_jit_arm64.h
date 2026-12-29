#ifndef X86_JIT_ARM64_H
#define X86_JIT_ARM64_H

#include <stdint.h>
#include <stddef.h>
#include "x86_core.h"

/* arm64 x86 -> native block JIT.
 *
 * The JIT plugs into the existing interpreter hook (x86_set_jit_hook): the
 * interpreter calls the hook at a basic-block entry (function entry, branch,
 * call return, backward jump OSR). The hook looks up or compiles a native
 * block for CpuState.eip and runs it. Blocks end at control transfers and
 * before any instruction the JIT does not translate; the interpreter handles
 * those instructions and the next branch/call comes back to the hook.
 *
 * Everything the JIT does is exact against the interpreter in x86_core.c:
 * registers, flags (CF/PF/AF/ZF/SF/OF), memory, faults, calls and returns.
 * SSE, string and DIV/IDIV instructions and HLE stubs run through helpers
 * called from the compiled blocks; the rest is left to the interpreter.
 *
 * When executable memory cannot be mapped (for example an iOS build without
 * a JIT entitlement) the JIT stays off and the interpreter runs unchanged.
 */

typedef struct TmnfJitArm64Stats {
    uint64_t blocks_compiled;
    uint64_t blocks_executed;
    uint64_t guest_instructions;
    uint64_t exit_fallthrough;
    uint64_t exit_branch;
    uint64_t exit_budget;
    uint64_t exit_unsupported;
    uint64_t exit_fault;
    uint64_t exit_invalidate;
    uint64_t cache_flushes;
} TmnfJitArm64Stats;

/* Self-test log is written to `log` (NUL terminated) and the function returns
 * 1 on pass, 0 on fail. It installs the JIT hook for its own duration and
 * restores the previous hook afterwards. */
int tmnf_jit_arm64_self_test(char *log, size_t log_cap);

/* Measured JIT speed versus interpreter for `iters` iterations of a hot
 * loop (a function that runs `iters` times with a workload of ~24 guest
 * instructions per iteration). Fills out_* when non-NULL. Returns 1 ok. */
int tmnf_jit_arm64_bench(uint32_t iters, double *out_ips_interp,
                         double *out_ips_jit, uint64_t *out_insns);

/* Differential fuzz (host diagnostics): random x86 programs through the
 * interpreter and the JIT, comparing the final state. */
int tmnf_jit_arm64_fuzz_test(char *log, size_t log_cap, int iters, uint32_t seed);

/* Installs the JIT hook as the default hook (called from x86_init when the
 * JIT is compiled for arm64). Safe to call on any architecture. */
void x86_jit_arm64_install_default(void);

/* 1 when the JIT is compiled in and has executable memory available. */
int x86_jit_arm64_available(void);
void x86_jit_arm64_set_enabled(int enabled);
int x86_jit_arm64_enabled(void);
void x86_jit_arm64_flush(void);
void x86_jit_arm64_get_stats(TmnfJitArm64Stats *out);
/* 0.16.45: top unsupported opcodes that ended JIT blocks, for diagnostics. */
size_t x86_jit_arm64_unsup_summary(char *out, size_t cap);

/* 0.16.46: eip of an instruction the JIT gave back to the interpreter because
 * it could not translate it at that address. Once the interpreter has run
 * that instruction, it re-enters the JIT at the next eip instead of staying
 * in the interpreter until the next branch. 0 means none. */
extern uint32_t x86_jit_retry_eip;

/* Interpreter fetch fault at eip: dumps the JIT trace ring (diagnostics). */
void x86_jit_arm64_trace_bad_fetch(uint32_t eip, uint32_t last_eip);

/* Optional trace logger: called for the first JIT steps (init, hook, first
 * compile/run). The app points it at the persistent log file. */
typedef void (*TmnfJitLogFn)(const char *line);
void x86_jit_arm64_set_log(TmnfJitLogFn fn);

/* Test helpers (unit tests only). */
void x86_jit_arm64_test_force_unavailable(int on);
int x86_jit_arm64_test_hook_limits(int mode, uint64_t stop_insn, uint64_t *out_insns);
/* 0.16.55: the 0F 3F stop exit (a handler that yields with its own eip, as
 * D3D9 Present does) on a stub called from a guest loop so it also runs from
 * a compiled stub block. Returns 1 when every yield kept the handler's eip. */
int x86_jit_arm64_test_hle_stop(uint32_t *out_yields);
/* 0.16.58: a CALL into a fast-HLE patched entry runs the handler inline from
 * the caller's compiled block (handled and declined cases). Returns 1 when
 * both matched the guest result and ran inline. */
int x86_jit_arm64_test_hle_inline(uint32_t *out_calls, uint32_t *out_declines);
void x86_jit_arm64_test_trace_start(void);
int x86_jit_arm64_test_trace_contains(const char *needle);
int x86_jit_arm64_test_last_code(const uint8_t **out, uint32_t *len);

#endif
