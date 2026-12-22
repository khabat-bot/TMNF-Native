#ifndef X86_JIT_RT_H
#define X86_JIT_RT_H

#include "x86_core.h"
#include "x86_mem.h"

/* =========================================================================
 * Clean-room Dynamic x86-32 -> WebAssembly JIT Runtime Dispatch Table
 *
 * Uses WebAssembly's growable __indirect_function_table so JIT-compiled
 * WASM modules generated client-side from guest memory are invoked via
 * direct WASM-to-WASM call_indirect with zero JS crossing overhead.
 * ========================================================================= */

typedef void (*JitFn)(CpuState * __restrict c, uint64_t stop_insn, int depth);

#define JIT_HT_BITS    17u
#define JIT_HT_SIZE    (1u << JIT_HT_BITS) /* 131072 slots */
#define JIT_HT_MASK    (JIT_HT_SIZE - 1u)
#define JIT_BLACKLIST  0xFFFFFFFFu

/* Fixed shared linear-memory hash table (0x01A00000..0x01B00000, 1 MB total) so
 * JIT-compiled WASM modules can perform zero-crossing inline 1-probe call_rm dispatch! */
#define JIT_KEYS_ADDR  0x01A00000u
#define JIT_SLOTS_ADDR 0x01A80000u
#define g_jit_keys     ((uint32_t *)(uintptr_t)JIT_KEYS_ADDR)
#define g_jit_slots    ((uint32_t *)(uintptr_t)JIT_SLOTS_ADDR)

#define HOT_TBL_SIZE   16384u
#define HOT_TBL_MASK   (HOT_TBL_SIZE - 1u)
#define HOT_THRESHOLD  16u
#define OSR_THRESHOLD  256u
#define HOT_Q_SIZE     4096u
#define HOT_Q_MASK     (HOT_Q_SIZE - 1u)

static uint32_t g_hot_eips[HOT_TBL_SIZE];
static uint16_t g_hot_hits[HOT_TBL_SIZE];

static uint32_t g_hot_queue[HOT_Q_SIZE];
static uint32_t g_hot_qhead = 0u;
static uint32_t g_hot_qtail = 0u;

static inline uint32_t jit_hash(uint32_t eip) {
    return (eip * 2654435761u) >> (32u - JIT_HT_BITS);
}

static inline uint32_t jit_lookup(uint32_t eip) {
    uint32_t idx = jit_hash(eip);
    for (uint32_t probe = 0u; probe < 16u; probe++) {
        uint32_t pos = (idx + probe) & JIT_HT_MASK;
        uint32_t k = g_jit_keys[pos];
        if (k == eip) return g_jit_slots[pos];
        if (k == 0u) return 0u;
    }
    return 0u;
}

static inline void jit_note_hot_thresh(uint32_t eip, uint16_t thresh) {
    uint32_t h = ((eip * 2654435761u) >> 18u) & HOT_TBL_MASK;
    if (g_hot_eips[h] != eip) {
        g_hot_eips[h] = eip;
        g_hot_hits[h] = 1u;
        return;
    }
    uint16_t hits = g_hot_hits[h];
    if (hits < thresh) {
        hits++;
        g_hot_hits[h] = hits;
        if (hits == thresh) {
            uint32_t next = (g_hot_qtail + 1u) & HOT_Q_MASK;
            if (next != g_hot_qhead) {
                g_hot_queue[g_hot_qtail] = eip;
                g_hot_qtail = next;
            }
        }
    }
}

static inline void jit_note_hot(uint32_t eip) {
    jit_note_hot_thresh(eip, HOT_THRESHOLD);
}

__attribute__((export_name("x86_jit_register")))
int x86_jit_register(uint32_t eip, uint32_t slot) {
    if (eip == 0u || slot == 0u) return 0;
    uint32_t idx = jit_hash(eip);
    for (uint32_t probe = 0u; probe < 16u; probe++) {
        uint32_t pos = (idx + probe) & JIT_HT_MASK;
        uint32_t k = g_jit_keys[pos];
        if (k == 0u || k == eip) {
            g_jit_keys[pos] = eip;
            g_jit_slots[pos] = slot;
            return 1;
        }
    }
    return 0;
}

__attribute__((export_name("x86_jit_blacklist")))
int x86_jit_blacklist(uint32_t eip) {
    return x86_jit_register(eip, JIT_BLACKLIST);
}

__attribute__((export_name("x86_jit_pending")))
uint32_t x86_jit_pending(void) {
    return (g_hot_qtail - g_hot_qhead) & HOT_Q_MASK;
}

__attribute__((export_name("x86_jit_pop_hot")))
uint32_t x86_jit_pop_hot(void) {
    if (g_hot_qhead == g_hot_qtail) return 0u;
    uint32_t eip = g_hot_queue[g_hot_qhead];
    g_hot_qhead = (g_hot_qhead + 1u) & HOT_Q_MASK;
    return eip;
}

__attribute__((export_name("x86_jit_clear")))
void x86_jit_clear(void) {
    for (uint32_t i = 0u; i < JIT_HT_SIZE; i++) {
        g_jit_keys[i] = 0u;
        g_jit_slots[i] = 0u;
    }
    for (uint32_t i = 0u; i < HOT_TBL_SIZE; i++) {
        g_hot_eips[i] = 0u;
        g_hot_hits[i] = 0u;
    }
    g_hot_qhead = 0u;
    g_hot_qtail = 0u;
}

/* Forward declarations implemented in x86_core.c */
void x86_exec_until(CpuState *c, uint32_t stop_eip, uint64_t stop_insn, int depth);
void x86_exec_hle(CpuState *c, uint8_t id);
void x86_step_one(CpuState *c);

/* Anchor dummy function of signature JitFn so wasm-ld emits the exact
 * call_indirect type signature in the module and keeps __indirect_function_table live. */
static void jit_dummy_anchor(CpuState * __restrict c, uint64_t stop_insn, int depth) {
    (void)c; (void)stop_insn; (void)depth;
}
static volatile JitFn g_jit_anchor = jit_dummy_anchor;

__attribute__((export_name("x86_jit_call")))
void x86_jit_call(CpuState *c, uint32_t target_eip, uint32_t ret_eip, uint64_t stop_insn, int depth) {
    /* Fast-path 1: Native in-WASM HLE stub (0F 3F <id>) — works for BOTH 0x40xxxx and 0x191xxxx! */
    if (target_eip + 3u < c->mem_limit && mem_r8(c, target_eip) == 0x0Fu && mem_r8(c, target_eip + 1u) == 0x3Fu) {
        uint8_t hle_id = mem_r8(c, target_eip + 2u);
        c->eip = target_eip + 3u;
        exec_hle_op(c, hle_id);
        if (c->eip == ret_eip || c->stop_reason != STOP_LIMIT || c->insn_count >= stop_insn) {
            return;
        }
        x86_exec_until(c, ret_eip, stop_insn, depth + 1);
        return;
    }
    /* Fast-path 1b: 5-byte trampoline E9 rel32 -> 0F 3F <id> in HLE stub area (0x01910000..0x01914000) */
    if (target_eip + 5u < c->mem_limit && mem_r8(c, target_eip) == 0xE9u) {
        int32_t rel = (int32_t)mem_r32(c, target_eip + 1u);
        uint32_t stub = (uint32_t)((int32_t)(target_eip + 5u) + rel);
        if (stub >= 0x01910000u && stub + 3u < 0x01914000u &&
            mem_r8(c, stub) == 0x0Fu && mem_r8(c, stub + 1u) == 0x3Fu) {
            uint8_t hle_id = mem_r8(c, stub + 2u);
            c->eip = stub + 3u;
            exec_hle_op(c, hle_id);
            if (c->eip == ret_eip || c->stop_reason != STOP_LIMIT || c->insn_count >= stop_insn) {
                return;
            }
            x86_exec_until(c, ret_eip, stop_insn, depth + 1);
            return;
        }
    }
    /* Fast-path 2: Win32/COM thunk call directly without entering interpreter loop */
    if (target_eip >= THUNK_BASE_ADDR && target_eip < THUNK_END_ADDR) {
        c->eip = target_eip;
        c->thunk_id = (target_eip - THUNK_BASE_ADDR) / THUNK_STRIDE;
        if (js_dispatch_thunk()) {
            c->stop_reason = STOP_YIELD;
            return;
        }
        if (c->eip == ret_eip || c->stop_reason != STOP_LIMIT || c->insn_count >= stop_insn) {
            return;
        }
        x86_exec_until(c, ret_eip, stop_insn, depth + 1);
        return;
    }
    c->eip = target_eip;
    if (depth < 384 && target_eip >= 0x00401000u && target_eip < THUNK_BASE_ADDR) {
        uint32_t slot = jit_lookup(target_eip);
        if (slot != 0u && slot != JIT_BLACKLIST) {
            ((JitFn)(uintptr_t)slot)(c, stop_insn, depth + 1);
            if (c->eip == ret_eip || c->stop_reason != STOP_LIMIT || c->insn_count >= stop_insn) {
                return;
            }
            x86_exec_until(c, ret_eip, stop_insn, depth + 1);
            return;
        }
        if (slot == 0u) jit_note_hot(target_eip);
    }
    x86_exec_until(c, ret_eip, stop_insn, depth + 1);
}

/* Fast single-entry dispatch for interpreter -> JIT transition */
static inline int jit_try_exec_d(CpuState *c, uint64_t stop_insn, int depth, uint16_t thresh) {
    uint32_t eip = c->eip;
    if (eip < 0x00401000u || eip >= THUNK_BASE_ADDR) return 0;
    uint32_t slot = jit_lookup(eip);
    if (slot == 0u) {
        jit_note_hot_thresh(eip, thresh);
        return 0;
    }
    if (slot == JIT_BLACKLIST) return 0;
    ((JitFn)(uintptr_t)slot)(c, stop_insn, depth);
    return 1;
}

#endif
