#include "x86_core.h"
#include "x86_mem.h"
#include "x86_fpu.h"
#include "x86_sse.h"
#include "x86_hle.h"
#include "x86_jit_rt.h"
#include "x86_jit_arm64.h"

static int g_recomp_enabled = 1;
static void *g_jit_hook_context = NULL;
static TmnfJitExecuteFn g_jit_hook_execute = NULL;
static TmnfJitClearFn g_jit_hook_clear = NULL;

/* 0.16.55: test-only HLE handler for ids exec_hle_op does not know (see
 * x86_core.h); set by the JIT self-test. */
int (*g_x86_test_hle)(CpuState *c, uint8_t id) = NULL;

/* 0.16.47: runtime interpreter opcode histogram for the frame log. Index
 * 0..255 is a one-byte opcode, 256+op2 is a 0x0F two-byte opcode. */
static uint64_t g_interp_op_counts[X86_INTERP_OP_PROFILE_SIZE];

void x86_interp_op_profile_snapshot(uint64_t *out) {
    if (!out) return;
    for (unsigned i = 0u; i < X86_INTERP_OP_PROFILE_SIZE; i++) out[i] = g_interp_op_counts[i];
}

void x86_set_jit_hook(void *context, TmnfJitExecuteFn execute, TmnfJitClearFn clear) {
    g_jit_hook_context = context;
    g_jit_hook_execute = execute;
    g_jit_hook_clear = clear;
}

int x86_jit_execute_hook(CpuState *c, uint32_t stop_eip, uint64_t stop_insn, int depth, uint16_t threshold) {
    if (!g_jit_hook_execute || !c) return 0;
    return g_jit_hook_execute(g_jit_hook_context, c, stop_eip, stop_insn, depth, threshold);
}

void x86_jit_clear_hook(void) {
    if (g_jit_hook_clear) g_jit_hook_clear(g_jit_hook_context);
}

void x86_get_jit_hook(void **context, TmnfJitExecuteFn *execute, TmnfJitClearFn *clear) {
    if (context) *context = g_jit_hook_context;
    if (execute) *execute = g_jit_hook_execute;
    if (clear) *clear = g_jit_hook_clear;
}

void x86_set_recomp(int enabled) {
    g_recomp_enabled = enabled ? 1 : 0;
}

static inline void try_recomp_t(CpuState *c, uint32_t stop_eip, uint64_t stop_insn, int depth, uint16_t thresh) {
    if (!g_recomp_enabled || depth >= 384) return;
    while (c->eip != stop_eip &&
           c->stop_reason == STOP_LIMIT && c->insn_count < stop_insn) {
        uint32_t before = c->eip;
        uint64_t insns_before = c->insn_count;
        if (!jit_try_exec_d(c, stop_eip, stop_insn, depth, thresh)) break;
        if (c->eip == before) break;
        /* A block that did not advance the instruction count would loop
         * here forever; hand the work back to the interpreter. */
        if (c->insn_count <= insns_before) break;
    }
}

static inline void try_recomp(CpuState *c, uint32_t stop_eip, uint64_t stop_insn, int depth) {
    try_recomp_t(c, stop_eip, stop_insn, depth, HOT_THRESHOLD);
}

static inline void try_recomp_osr(CpuState *c, uint32_t stop_eip, uint64_t stop_insn, int depth) {
    try_recomp_t(c, stop_eip, stop_insn, depth, OSR_THRESHOLD);
}

/* 0.16.52: the interpreter re-enters the JIT from inside a branch, call or
 * ret instruction. When the JIT then raises a data fault, its eip already
 * names the faulting guest instruction (the call/ret target's code); remember
 * that so the post-instruction fixup in x86_interp_loop does not overwrite it
 * with this instruction's start_eip. The 0.16.51 crash log reported the
 * interpreter's GetCount `ret` at 0x81AF02 instead of the JIT's faulting
 * 0x984AB2 because of this. */
static inline void try_recomp_tail(CpuState *c, uint32_t stop_eip, uint64_t stop_insn,
                                   int depth, uint16_t thresh, int *from_tail) {
    if (c->stop_reason != STOP_LIMIT) return;
    try_recomp_t(c, stop_eip, stop_insn, depth, thresh);
    if (c->stop_reason == STOP_FAULT) *from_tail = 1;
}

/* Optional fast-path ALU dispatch for 8/16/32 bit (op 0..7 = ADD,OR,ADC,SBB,AND,SUB,XOR,CMP) */
static inline uint8_t exec_alu8(CpuState *c, int op, uint8_t a, uint8_t b, int *write) {
    *write = 1;
    uint32_t cf = (c->eflags & CF_MASK) ? 1u : 0u;
    switch (op) {
        case 0: return alu_add8(c, a, b, 0);
        case 1: { uint8_t r = a | b; set_flags_logic8(c, r); return r; }
        case 2: return alu_add8(c, a, b, cf);
        case 3: return alu_sub8(c, a, b, cf);
        case 4: { uint8_t r = a & b; set_flags_logic8(c, r); return r; }
        case 5: return alu_sub8(c, a, b, 0);
        case 6: { uint8_t r = a ^ b; set_flags_logic8(c, r); return r; }
        case 7: alu_sub8(c, a, b, 0); *write = 0; return a;
    }
    return a;
}

static inline uint16_t exec_alu16(CpuState *c, int op, uint16_t a, uint16_t b, int *write) {
    *write = 1;
    uint32_t cf = (c->eflags & CF_MASK) ? 1u : 0u;
    switch (op) {
        case 0: return alu_add16(c, a, b, 0);
        case 1: { uint16_t r = a | b; set_flags_logic16(c, r); return r; }
        case 2: return alu_add16(c, a, b, cf);
        case 3: return alu_sub16(c, a, b, cf);
        case 4: { uint16_t r = a & b; set_flags_logic16(c, r); return r; }
        case 5: return alu_sub16(c, a, b, 0);
        case 6: { uint16_t r = a ^ b; set_flags_logic16(c, r); return r; }
        case 7: alu_sub16(c, a, b, 0); *write = 0; return a;
    }
    return a;
}

static inline uint32_t exec_alu32(CpuState *c, int op, uint32_t a, uint32_t b, int *write) {
    *write = 1;
    uint32_t cf = (c->eflags & CF_MASK) ? 1u : 0u;
    switch (op) {
        case 0: return alu_add32(c, a, b, 0);
        case 1: { uint32_t r = a | b; set_flags_logic32(c, r); return r; }
        case 2: return alu_add32(c, a, b, cf);
        case 3: return alu_sub32(c, a, b, cf);
        case 4: { uint32_t r = a & b; set_flags_logic32(c, r); return r; }
        case 5: return alu_sub32(c, a, b, 0);
        case 6: { uint32_t r = a ^ b; set_flags_logic32(c, r); return r; }
        case 7: alu_sub32(c, a, b, 0); *write = 0; return a;
    }
    return a;
}

/* Shift / rotate helpers */
static uint8_t exec_shift8(CpuState *c, int op, uint8_t v, uint8_t cnt) {
    cnt &= 31;
    if (cnt == 0) return v;
    uint32_t f = c->eflags;
    uint8_t r = v;
    switch (op) {
    case 0: { /* ROL */
        uint8_t s = cnt & 7;
        r = s ? (uint8_t)((v << s) | (v >> (8 - s))) : v;
        f = (f & ~(CF_MASK | OF_MASK)) | (r & 1u);
        if (cnt == 1 && (((r >> 7) ^ (r & 1u)) & 1u)) f |= OF_MASK;
        c->eflags = f; return r;
    }
    case 1: { /* ROR */
        uint8_t s = cnt & 7;
        r = s ? (uint8_t)((v >> s) | (v << (8 - s))) : v;
        f = (f & ~(CF_MASK | OF_MASK)) | ((r >> 7) & 1u);
        if (cnt == 1 && (((r >> 7) ^ (r >> 6)) & 1u)) f |= OF_MASK;
        c->eflags = f; return r;
    }
    case 2: { /* RCL */
        uint8_t s = cnt % 9;
        uint32_t cf = (f & CF_MASK) ? 1u : 0u;
        for (uint8_t i = 0; i < s; i++) {
            uint32_t new_cf = (r >> 7) & 1u;
            r = (uint8_t)((r << 1) | cf);
            cf = new_cf;
        }
        f = (f & ~(CF_MASK | OF_MASK)) | cf;
        if (cnt == 1 && (((r >> 7) ^ cf) & 1u)) f |= OF_MASK;
        c->eflags = f; return r;
    }
    case 3: { /* RCR */
        uint8_t s = cnt % 9;
        uint32_t cf = (f & CF_MASK) ? 1u : 0u;
        uint8_t orig = r;
        for (uint8_t i = 0; i < s; i++) {
            uint32_t new_cf = r & 1u;
            r = (uint8_t)((r >> 1) | (cf << 7));
            cf = new_cf;
        }
        f = (f & ~(CF_MASK | OF_MASK)) | cf;
        if (cnt == 1 && (((orig >> 7) ^ (r >> 7)) & 1u)) f |= OF_MASK;
        c->eflags = f; return r;
    }
    case 4: case 6: { /* SHL / SAL */
        uint32_t cf = (cnt <= 8) ? ((v >> (8 - cnt)) & 1u) : 0u;
        r = (cnt < 8) ? (uint8_t)(v << cnt) : 0;
        set_flags_logic8(c, r);
        c->eflags |= cf;
        if (cnt == 1 && (((r >> 7) ^ cf) & 1u)) c->eflags |= OF_MASK;
        return r;
    }
    case 5: { /* SHR */
        uint32_t cf = (cnt <= 8) ? ((v >> (cnt - 1)) & 1u) : 0u;
        r = (cnt < 8) ? (uint8_t)(v >> cnt) : 0;
        set_flags_logic8(c, r);
        c->eflags |= cf;
        if (cnt == 1 && (v & 0x80u)) c->eflags |= OF_MASK;
        return r;
    }
    case 7: { /* SAR */
        int8_t sv = (int8_t)v;
        uint32_t cf = (cnt < 8) ? ((v >> (cnt - 1)) & 1u) : ((v >> 7) & 1u);
        r = (cnt < 8) ? (uint8_t)(sv >> cnt) : (sv < 0 ? 0xFFu : 0u);
        set_flags_logic8(c, r);
        c->eflags |= cf;
        return r;
    }
    }
    return r;
}

static uint16_t exec_shift16(CpuState *c, int op, uint16_t v, uint8_t cnt) {
    cnt &= 31;
    if (cnt == 0) return v;
    uint32_t f = c->eflags;
    uint16_t r = v;
    switch (op) {
    case 0: {
        uint8_t s = cnt & 15;
        r = s ? (uint16_t)((v << s) | (v >> (16 - s))) : v;
        f = (f & ~(CF_MASK | OF_MASK)) | (r & 1u);
        if (cnt == 1 && (((r >> 15) ^ (r & 1u)) & 1u)) f |= OF_MASK;
        c->eflags = f; return r;
    }
    case 1: {
        uint8_t s = cnt & 15;
        r = s ? (uint16_t)((v >> s) | (v << (16 - s))) : v;
        f = (f & ~(CF_MASK | OF_MASK)) | ((r >> 15) & 1u);
        if (cnt == 1 && (((r >> 15) ^ (r >> 14)) & 1u)) f |= OF_MASK;
        c->eflags = f; return r;
    }
    case 2: {
        uint8_t s = cnt % 17;
        uint32_t cf = (f & CF_MASK) ? 1u : 0u;
        for (uint8_t i = 0; i < s; i++) {
            uint32_t ncf = (r >> 15) & 1u;
            r = (uint16_t)((r << 1) | cf);
            cf = ncf;
        }
        f = (f & ~(CF_MASK | OF_MASK)) | cf;
        if (cnt == 1 && (((r >> 15) ^ cf) & 1u)) f |= OF_MASK;
        c->eflags = f; return r;
    }
    case 3: {
        uint8_t s = cnt % 17;
        uint32_t cf = (f & CF_MASK) ? 1u : 0u;
        uint16_t orig = r;
        for (uint8_t i = 0; i < s; i++) {
            uint32_t ncf = r & 1u;
            r = (uint16_t)((r >> 1) | (cf << 15));
            cf = ncf;
        }
        f = (f & ~(CF_MASK | OF_MASK)) | cf;
        if (cnt == 1 && (((orig >> 15) ^ (r >> 15)) & 1u)) f |= OF_MASK;
        c->eflags = f; return r;
    }
    case 4: case 6: {
        uint32_t cf = (cnt <= 16) ? ((v >> (16 - cnt)) & 1u) : 0u;
        r = (cnt < 16) ? (uint16_t)(v << cnt) : 0;
        set_flags_logic16(c, r);
        c->eflags |= cf;
        if (cnt == 1 && (((r >> 15) ^ cf) & 1u)) c->eflags |= OF_MASK;
        return r;
    }
    case 5: {
        uint32_t cf = (cnt <= 16) ? ((v >> (cnt - 1)) & 1u) : 0u;
        r = (cnt < 16) ? (uint16_t)(v >> cnt) : 0;
        set_flags_logic16(c, r);
        c->eflags |= cf;
        if (cnt == 1 && (v & 0x8000u)) c->eflags |= OF_MASK;
        return r;
    }
    case 7: {
        int16_t sv = (int16_t)v;
        uint32_t cf = (cnt < 16) ? ((v >> (cnt - 1)) & 1u) : ((v >> 15) & 1u);
        r = (cnt < 16) ? (uint16_t)(sv >> cnt) : (sv < 0 ? 0xFFFFu : 0u);
        set_flags_logic16(c, r);
        c->eflags |= cf;
        return r;
    }
    }
    return r;
}

static uint32_t exec_shift32(CpuState *c, int op, uint32_t v, uint8_t cnt) {
    cnt &= 31;
    if (cnt == 0) return v;
    uint32_t f = c->eflags;
    uint32_t r = v;
    switch (op) {
    case 0: {
        r = (v << cnt) | (v >> (32 - cnt));
        f = (f & ~(CF_MASK | OF_MASK)) | (r & 1u);
        if (cnt == 1 && (((r >> 31) ^ (r & 1u)) & 1u)) f |= OF_MASK;
        c->eflags = f; return r;
    }
    case 1: {
        r = (v >> cnt) | (v << (32 - cnt));
        f = (f & ~(CF_MASK | OF_MASK)) | ((r >> 31) & 1u);
        if (cnt == 1 && (((r >> 31) ^ (r >> 30)) & 1u)) f |= OF_MASK;
        c->eflags = f; return r;
    }
    case 2: {
        uint32_t cf = (f & CF_MASK) ? 1u : 0u;
        for (uint8_t i = 0; i < cnt; i++) {
            uint32_t ncf = (r >> 31) & 1u;
            r = (r << 1) | cf;
            cf = ncf;
        }
        f = (f & ~(CF_MASK | OF_MASK)) | cf;
        if (cnt == 1 && (((r >> 31) ^ cf) & 1u)) f |= OF_MASK;
        c->eflags = f; return r;
    }
    case 3: {
        uint32_t cf = (f & CF_MASK) ? 1u : 0u;
        uint32_t orig = r;
        for (uint8_t i = 0; i < cnt; i++) {
            uint32_t ncf = r & 1u;
            r = (r >> 1) | (cf << 31);
            cf = ncf;
        }
        f = (f & ~(CF_MASK | OF_MASK)) | cf;
        if (cnt == 1 && (((orig >> 31) ^ (r >> 31)) & 1u)) f |= OF_MASK;
        c->eflags = f; return r;
    }
    case 4: case 6: {
        uint32_t cf = (v >> (32 - cnt)) & 1u;
        r = v << cnt;
        set_flags_logic32(c, r);
        c->eflags |= cf;
        if (cnt == 1 && (((r >> 31) ^ cf) & 1u)) c->eflags |= OF_MASK;
        return r;
    }
    case 5: {
        uint32_t cf = (v >> (cnt - 1)) & 1u;
        r = v >> cnt;
        set_flags_logic32(c, r);
        c->eflags |= cf;
        if (cnt == 1 && (v & 0x80000000u)) c->eflags |= OF_MASK;
        return r;
    }
    case 7: {
        uint32_t cf = (v >> (cnt - 1)) & 1u;
        r = (uint32_t)((int32_t)v >> cnt);
        set_flags_logic32(c, r);
        c->eflags |= cf;
        return r;
    }
    }
    return r;
}

static inline uint32_t inc_preserve_cf32(CpuState *c, uint32_t v) {
    uint32_t old_cf = c->eflags & CF_MASK;
    uint32_t r = alu_add32(c, v, 1, 0);
    c->eflags = (c->eflags & ~CF_MASK) | old_cf;
    return r;
}
static inline uint32_t dec_preserve_cf32(CpuState *c, uint32_t v) {
    uint32_t old_cf = c->eflags & CF_MASK;
    uint32_t r = alu_sub32(c, v, 1, 0);
    c->eflags = (c->eflags & ~CF_MASK) | old_cf;
    return r;
}
static inline uint16_t inc_preserve_cf16(CpuState *c, uint16_t v) {
    uint32_t old_cf = c->eflags & CF_MASK;
    uint16_t r = alu_add16(c, v, 1, 0);
    c->eflags = (c->eflags & ~CF_MASK) | old_cf;
    return r;
}
static inline uint16_t dec_preserve_cf16(CpuState *c, uint16_t v) {
    uint32_t old_cf = c->eflags & CF_MASK;
    uint16_t r = alu_sub16(c, v, 1, 0);
    c->eflags = (c->eflags & ~CF_MASK) | old_cf;
    return r;
}
static inline uint8_t inc_preserve_cf8(CpuState *c, uint8_t v) {
    uint32_t old_cf = c->eflags & CF_MASK;
    uint8_t r = alu_add8(c, v, 1, 0);
    c->eflags = (c->eflags & ~CF_MASK) | old_cf;
    return r;
}
static inline uint8_t dec_preserve_cf8(CpuState *c, uint8_t v) {
    uint32_t old_cf = c->eflags & CF_MASK;
    uint8_t r = alu_sub8(c, v, 1, 0);
    c->eflags = (c->eflags & ~CF_MASK) | old_cf;
    return r;
}

void x86_init(uint32_t mem_limit) {
    CpuState *c = CPU;
    __builtin_memset(c, 0, sizeof(CpuState));
    c->eflags = 0x00000202u;
    c->fs_base = TEB_DEFAULT_ADDR;
    c->fpu_cw = 0x037Fu;
    c->fpu_tw = 0xFFFFu;
    c->mxcsr = 0x1F80u;
    c->mem_limit = mem_limit;
    hle_slab_reset();
    x86_jit_clear();
    x86_jit_arm64_install_default();
    (void)g_jit_anchor;
}

int x86_slab_free(uint32_t ptr) {
    return hle_slab_free(ptr);
}

uint32_t x86_slab_size(uint32_t ptr) {
    return hle_slab_size(ptr);
}

void x86_exec_hle(CpuState *c, uint8_t id) {
    exec_hle_op(c, id);
}

void x86_hle_mipmap_stats(uint32_t out[6]) {
    if (!out) return;
    for (int i = 0; i < 6; i++) out[i] = g_hle_mm_stats[i];
}

void x86_hle_plspot_stats(uint32_t out[6]) {
    if (!out) return;
    for (int i = 0; i < 6; i++) out[i] = g_hle_pls_stats[i];
}

/* 0.16.56: counters for the leaf fast-HLE handlers and BlowfishCBC_Read. */
void x86_hle_leaf_stats(uint32_t out[6]) {
    if (!out) return;
    for (int i = 0; i < 6; i++) out[i] = g_hle_leaf_stats[i];
}

void x86_hle_bcbc_stats(uint32_t out[5]) {
    if (!out) return;
    for (int i = 0; i < 5; i++) out[i] = g_hle_bcbc_stats[i];
}

/* 0.16.58: counters for the fid/leaf getters and the zlib inflate handler. */
void x86_hle_fid_stats(uint32_t out[8]) {
    if (!out) return;
    for (int i = 0; i < 8; i++) out[i] = g_hle_fid_stats[i];
}

void x86_hle_zlib_stats(uint32_t out[6]) {
    if (!out) return;
    for (int i = 0; i < 6; i++) out[i] = g_hle_zlib_stats[i];
}

/* 0.16.54: 0F 3F <id> executed from inside a compiled block (inline call of
 * the same exec_hle_op() the interpreter uses). */
int x86_jit_hle_step(CpuState *c, uint32_t id) {
    if (!c || id > 0xFFu) return 0;
    exec_hle_op(c, (uint8_t)id);
    return 1;
}

/* 0.16.53: which 0xD9 (x87) forms the interpreter still runs because the JIT
 * does not translate them, indexed by the ModRM byte. The frame log reports
 * the top ones so the next log shows which x87 form to add to the JIT. */
static uint32_t g_x87_d9_forms[256];
void x86_x87_d9_profile_snapshot(uint32_t *out) {
    if (!out) return;
    __builtin_memcpy(out, g_x87_d9_forms, sizeof(g_x87_d9_forms));
}

int x86_jit_sse_step(CpuState *c, uint32_t op2, int prefix_simd, uint32_t seg) {
    if (!c || op2 > 0xFFu) return 0;
    uint32_t seg_base = seg == 1u ? c->fs_base : (seg == 2u ? c->gs_base : 0u);
    return exec_sse(c, (uint8_t)op2, prefix_simd, seg_base);
}

/* 0.16.46: string instructions for compiled blocks. Same code as the
 * interpreter's switch cases, so results and partial fault state match. */
int x86_jit_string_step(CpuState *c, uint8_t op, int op16, int rep, uint32_t seg) {
    if (!c) return 0;
    uint32_t seg_base = seg == 1u ? c->fs_base : (seg == 2u ? c->gs_base : 0u);
    switch (op) {
        case 0xA4: { /* MOVSB */
            int32_t dir = (c->eflags & DF_MASK) ? -1 : 1;
            uint32_t cnt = rep ? c->gpr[REG_ECX] : 1u;
            if (rep && dir == 1 && seg_base == 0 && cnt > 0 &&
                check_addr(c, c->gpr[REG_ESI], cnt) && check_addr(c, c->gpr[REG_EDI], cnt)) {
                __builtin_memmove((void *)tmnf_guest_ptr(c->gpr[REG_EDI]), (const void *)tmnf_guest_ptr(c->gpr[REG_ESI]), cnt);
                c->gpr[REG_ESI] += cnt; c->gpr[REG_EDI] += cnt; c->gpr[REG_ECX] = 0;
            } else {
                while (cnt--) {
                    mem_w8(c, c->gpr[REG_EDI], mem_r8(c, c->gpr[REG_ESI] + seg_base));
                    if (c->stop_reason != STOP_LIMIT) return 1;
                    c->gpr[REG_ESI] += (uint32_t)dir; c->gpr[REG_EDI] += (uint32_t)dir;
                }
                if (rep) c->gpr[REG_ECX] = 0;
            }
            return 1;
        }
        case 0xA5: { /* MOVSW / MOVSD */
            uint32_t sz = op16 ? 2u : 4u;
            int32_t dir = (c->eflags & DF_MASK) ? -(int32_t)sz : (int32_t)sz;
            uint32_t cnt = rep ? c->gpr[REG_ECX] : 1u;
            if (rep && dir > 0 && seg_base == 0 && cnt > 0 && cnt < 0x10000000u &&
                check_addr(c, c->gpr[REG_ESI], cnt * sz) && check_addr(c, c->gpr[REG_EDI], cnt * sz)) {
                uint32_t bytes = cnt * sz;
                __builtin_memmove((void *)tmnf_guest_ptr(c->gpr[REG_EDI]), (const void *)tmnf_guest_ptr(c->gpr[REG_ESI]), bytes);
                c->gpr[REG_ESI] += bytes; c->gpr[REG_EDI] += bytes; c->gpr[REG_ECX] = 0;
            } else {
                while (cnt--) {
                    if (op16) mem_w16(c, c->gpr[REG_EDI], mem_r16(c, c->gpr[REG_ESI] + seg_base));
                    else      mem_w32(c, c->gpr[REG_EDI], mem_r32(c, c->gpr[REG_ESI] + seg_base));
                    if (c->stop_reason != STOP_LIMIT) return 1;
                    c->gpr[REG_ESI] += (uint32_t)dir; c->gpr[REG_EDI] += (uint32_t)dir;
                }
                if (rep) c->gpr[REG_ECX] = 0;
            }
            return 1;
        }
        case 0xA6: { /* CMPSB */
            int32_t dir = (c->eflags & DF_MASK) ? -1 : 1;
            uint32_t cnt = rep ? c->gpr[REG_ECX] : 1u;
            while (cnt) {
                uint8_t a = mem_r8(c, c->gpr[REG_ESI] + seg_base);
                uint8_t b = mem_r8(c, c->gpr[REG_EDI]);
                if (c->stop_reason != STOP_LIMIT) return 1;
                alu_sub8(c, a, b, 0);
                c->gpr[REG_ESI] += (uint32_t)dir; c->gpr[REG_EDI] += (uint32_t)dir;
                cnt--;
                if (rep == 3 && !(c->eflags & ZF_MASK)) break;
                if (rep == 2 &&  (c->eflags & ZF_MASK)) break;
            }
            if (rep) c->gpr[REG_ECX] = cnt;
            return 1;
        }
        case 0xA7: { /* CMPSW / CMPSD */
            uint32_t sz = op16 ? 2u : 4u;
            int32_t dir = (c->eflags & DF_MASK) ? -(int32_t)sz : (int32_t)sz;
            uint32_t cnt = rep ? c->gpr[REG_ECX] : 1u;
            while (cnt) {
                if (op16) alu_sub16(c, mem_r16(c, c->gpr[REG_ESI] + seg_base), mem_r16(c, c->gpr[REG_EDI]), 0);
                else      alu_sub32(c, mem_r32(c, c->gpr[REG_ESI] + seg_base), mem_r32(c, c->gpr[REG_EDI]), 0);
                if (c->stop_reason != STOP_LIMIT) return 1;
                c->gpr[REG_ESI] += (uint32_t)dir; c->gpr[REG_EDI] += (uint32_t)dir;
                cnt--;
                if (rep == 3 && !(c->eflags & ZF_MASK)) break;
                if (rep == 2 &&  (c->eflags & ZF_MASK)) break;
            }
            if (rep) c->gpr[REG_ECX] = cnt;
            return 1;
        }
        case 0xAA: { /* STOSB */
            int32_t dir = (c->eflags & DF_MASK) ? -1 : 1;
            uint8_t al = get_r8(c, 0);
            uint32_t cnt = rep ? c->gpr[REG_ECX] : 1u;
            if (rep && dir == 1 && cnt > 0 && check_addr(c, c->gpr[REG_EDI], cnt)) {
                __builtin_memset((void *)tmnf_guest_ptr(c->gpr[REG_EDI]), al, cnt);
                c->gpr[REG_EDI] += cnt; c->gpr[REG_ECX] = 0;
            } else {
                while (cnt--) {
                    mem_w8(c, c->gpr[REG_EDI], al);
                    if (c->stop_reason != STOP_LIMIT) return 1;
                    c->gpr[REG_EDI] += (uint32_t)dir;
                }
                if (rep) c->gpr[REG_ECX] = 0;
            }
            return 1;
        }
        case 0xAB: { /* STOSW / STOSD */
            uint32_t sz = op16 ? 2u : 4u;
            int32_t dir = (c->eflags & DF_MASK) ? -(int32_t)sz : (int32_t)sz;
            uint32_t cnt = rep ? c->gpr[REG_ECX] : 1u;
            if (rep && !op16 && dir > 0 && cnt > 0 && cnt < 0x10000000u && check_addr(c, c->gpr[REG_EDI], cnt * 4)) {
                uint32_t *dst = (uint32_t *)tmnf_guest_ptr(c->gpr[REG_EDI]);
                uint32_t eax = c->gpr[0];
                for (uint32_t i = 0; i < cnt; i++) dst[i] = eax;
                c->gpr[REG_EDI] += cnt * 4; c->gpr[REG_ECX] = 0;
            } else {
                while (cnt--) {
                    if (op16) mem_w16(c, c->gpr[REG_EDI], get_r16(c, 0));
                    else      mem_w32(c, c->gpr[REG_EDI], c->gpr[0]);
                    if (c->stop_reason != STOP_LIMIT) return 1;
                    c->gpr[REG_EDI] += (uint32_t)dir;
                }
                if (rep) c->gpr[REG_ECX] = 0;
            }
            return 1;
        }
        case 0xAC: { /* LODSB */
            int32_t dir = (c->eflags & DF_MASK) ? -1 : 1;
            uint32_t cnt = rep ? c->gpr[REG_ECX] : 1u;
            while (cnt--) {
                set_r8(c, 0, mem_r8(c, c->gpr[REG_ESI] + seg_base));
                c->gpr[REG_ESI] += (uint32_t)dir;
            }
            if (rep) c->gpr[REG_ECX] = 0;
            return 1;
        }
        case 0xAD: { /* LODSW / LODSD */
            uint32_t sz = op16 ? 2u : 4u;
            int32_t dir = (c->eflags & DF_MASK) ? -(int32_t)sz : (int32_t)sz;
            uint32_t cnt = rep ? c->gpr[REG_ECX] : 1u;
            while (cnt--) {
                if (op16) set_r16(c, 0, mem_r16(c, c->gpr[REG_ESI] + seg_base));
                else      c->gpr[0] = mem_r32(c, c->gpr[REG_ESI] + seg_base);
                c->gpr[REG_ESI] += (uint32_t)dir;
            }
            if (rep) c->gpr[REG_ECX] = 0;
            return 1;
        }
        case 0xAE: { /* SCASB */
            int32_t dir = (c->eflags & DF_MASK) ? -1 : 1;
            uint8_t al = get_r8(c, 0);
            uint32_t cnt = rep ? c->gpr[REG_ECX] : 1u;
            while (cnt) {
                uint8_t b = mem_r8(c, c->gpr[REG_EDI]);
                if (c->stop_reason != STOP_LIMIT) return 1;
                alu_sub8(c, al, b, 0);
                c->gpr[REG_EDI] += (uint32_t)dir;
                cnt--;
                if (rep == 3 && !(c->eflags & ZF_MASK)) break;
                if (rep == 2 &&  (c->eflags & ZF_MASK)) break;
            }
            if (rep) c->gpr[REG_ECX] = cnt;
            return 1;
        }
        case 0xAF: { /* SCASW / SCASD */
            uint32_t sz = op16 ? 2u : 4u;
            int32_t dir = (c->eflags & DF_MASK) ? -(int32_t)sz : (int32_t)sz;
            uint32_t cnt = rep ? c->gpr[REG_ECX] : 1u;
            while (cnt) {
                if (op16) alu_sub16(c, get_r16(c, 0), mem_r16(c, c->gpr[REG_EDI]), 0);
                else      alu_sub32(c, c->gpr[0], mem_r32(c, c->gpr[REG_EDI]), 0);
                if (c->stop_reason != STOP_LIMIT) return 1;
                c->gpr[REG_EDI] += (uint32_t)dir;
                cnt--;
                if (rep == 3 && !(c->eflags & ZF_MASK)) break;
                if (rep == 2 &&  (c->eflags & ZF_MASK)) break;
            }
            if (rep) c->gpr[REG_ECX] = cnt;
            return 1;
        }
        default:
            return 0;
    }
}

/* 0.16.46: DIV/IDIV (F6/F7 /6,/7) for compiled blocks, same results and
 * DIV0 fault state as the interpreter cases. */
int x86_jit_div_step(CpuState *c, uint8_t op, int op16, uint32_t seg) {
    if (!c) return 0;
    uint32_t seg_base = seg == 1u ? c->fs_base : (seg == 2u ? c->gs_base : 0u);
    ModRM m = decode_modrm(c, seg_base);
    if (op == 0xF6) {
        uint8_t v = read_rm8(c, &m);
        if (m.reg == 6) {
            if (v == 0) { c->stop_reason = STOP_FAULT; c->fault_kind = FAULT_DIV0; c->fault_addr = 0; return 1; }
            uint16_t ax = get_r16(c, 0);
            set_r8(c, 0, (uint8_t)(ax / v));
            set_r8(c, 4, (uint8_t)(ax % v));
            return 1;
        }
        if (m.reg == 7) {
            int8_t d = (int8_t)v;
            if (d == 0) { c->stop_reason = STOP_FAULT; c->fault_kind = FAULT_DIV0; c->fault_addr = 0; return 1; }
            int16_t ax = (int16_t)get_r16(c, 0);
            set_r8(c, 0, (uint8_t)(int8_t)(ax / d));
            set_r8(c, 4, (uint8_t)(int8_t)(ax % d));
            return 1;
        }
        return 0;
    }
    if (op != 0xF7) return 0;
    if (op16) {
        uint16_t v = read_rm16(c, &m);
        if (m.reg == 6) {
            if (v == 0) { c->stop_reason = STOP_FAULT; c->fault_kind = FAULT_DIV0; c->fault_addr = 0; return 1; }
            uint32_t n = ((uint32_t)get_r16(c, REG_EDX) << 16) | get_r16(c, 0);
            set_r16(c, 0, (uint16_t)(n / v)); set_r16(c, REG_EDX, (uint16_t)(n % v));
            return 1;
        }
        if (m.reg == 7) {
            int16_t d = (int16_t)v;
            if (d == 0) { c->stop_reason = STOP_FAULT; c->fault_kind = FAULT_DIV0; c->fault_addr = 0; return 1; }
            int32_t n = (int32_t)(((uint32_t)get_r16(c, REG_EDX) << 16) | get_r16(c, 0));
            set_r16(c, 0, (uint16_t)(int16_t)(n / d)); set_r16(c, REG_EDX, (uint16_t)(int16_t)(n % d));
            return 1;
        }
        return 0;
    } else {
        uint32_t v = read_rm32(c, &m);
        if (m.reg == 6) {
            if (v == 0) { c->stop_reason = STOP_FAULT; c->fault_kind = FAULT_DIV0; c->fault_addr = 0; return 1; }
            uint64_t n = ((uint64_t)c->gpr[REG_EDX] << 32) | c->gpr[0];
            c->gpr[0] = (uint32_t)(n / v); c->gpr[REG_EDX] = (uint32_t)(n % v);
            return 1;
        }
        if (m.reg == 7) {
            int32_t d = (int32_t)v;
            if (d == 0) { c->stop_reason = STOP_FAULT; c->fault_kind = FAULT_DIV0; c->fault_addr = 0; return 1; }
            int64_t n = (int64_t)(((uint64_t)c->gpr[REG_EDX] << 32) | c->gpr[0]);
            c->gpr[0] = (uint32_t)(int32_t)(n / d); c->gpr[REG_EDX] = (uint32_t)(int32_t)(n % d);
            return 1;
        }
        return 0;
    }
}

uint32_t x86_get_state_ptr(void) {
    return CPU_STATE_ADDR;
}

static uint32_t x86_interp_loop(CpuState *c, uint32_t stop_eip, uint64_t stop_insn, int depth) {
    if (c->eip != stop_eip) try_recomp(c, stop_eip, stop_insn, depth);
    if (c->stop_reason != STOP_LIMIT) return c->stop_reason;

    while (c->insn_count < stop_insn && c->stop_reason == STOP_LIMIT) {
        uint32_t start_eip = c->eip;
        int tail_recomp = 0;
        if (start_eip == stop_eip) return STOP_LIMIT;
        c->last_eip = start_eip;

        /* Check thunk trap or host return sentinel */
        if (start_eip >= THUNK_BASE_ADDR && start_eip < THUNK_END_ADDR) {
            c->thunk_id = (start_eip - THUNK_BASE_ADDR) / THUNK_STRIDE;
            if (js_dispatch_thunk()) {
                c->stop_reason = STOP_YIELD;
                return STOP_YIELD;
            }
            if (c->stop_reason != STOP_LIMIT) return c->stop_reason;
            if (c->eip == stop_eip) return STOP_LIMIT;
            try_recomp(c, stop_eip, stop_insn, depth);
            continue;
        }
        if (start_eip == HOST_RETURN_ADDR) {
            c->stop_reason = STOP_RET_HOST;
            return STOP_RET_HOST;
        }
        /* Single per-instruction EIP bounds check (allows unchecked fast fetch8/16/32) */
        if (__builtin_expect((start_eip - 0x1000u) > (c->mem_limit - 0x1010u), 0)) {
            c->stop_reason = STOP_FAULT;
            c->fault_kind = FAULT_FETCH;
            c->fault_addr = start_eip;
            x86_jit_arm64_trace_bad_fetch(start_eip, c->last_eip);
            return STOP_FAULT;
        }

        c->insn_count++;
        c->tsc += 4;

        /* Parse prefixes */
        int op16 = 0;
        int rep = 0;          /* 0=none, 2=F2 REPNE, 3=F3 REP/REPE */
        int prefix_simd = 0;  /* 0=none, 1=66, 2=F3, 3=F2 */
        uint32_t seg_base = 0;
        uint8_t op = 0;

        for (;;) {
            op = fetch8(c);
            if (c->stop_reason != STOP_LIMIT) return c->stop_reason;
            if (op == 0x66) { op16 = 1; if (prefix_simd == 0) prefix_simd = 1; continue; }
            if (op == 0xF3) { rep = 3; prefix_simd = 2; continue; }
            if (op == 0xF2) { rep = 2; prefix_simd = 3; continue; }
            if (op == 0x64) { seg_base = c->fs_base; continue; }
            if (op == 0x65) { seg_base = c->gs_base; continue; }
            if (op == 0xF0 || op == 0x2E || op == 0x3E || op == 0x26 || op == 0x36 || op == 0x67) continue;
            break;
        }

        if (op != 0x0F) g_interp_op_counts[op] += 1u;

        switch (op) {
        /* ===== 0x00..0x3F: Standard ALU ops ===== */
        case 0x00: case 0x08: case 0x10: case 0x18: case 0x20: case 0x28: case 0x30: case 0x38: {
            ModRM m = decode_modrm(c, seg_base);
            int w; uint8_t r = exec_alu8(c, op >> 3, read_rm8(c, &m), get_r8(c, m.reg), &w);
            if (w) write_rm8(c, &m, r);
            break;
        }
        case 0x01: case 0x09: case 0x11: case 0x19: case 0x21: case 0x29: case 0x31: case 0x39: {
            ModRM m = decode_modrm(c, seg_base);
            int w;
            if (op16) {
                uint16_t r = exec_alu16(c, op >> 3, read_rm16(c, &m), get_r16(c, m.reg), &w);
                if (w) write_rm16(c, &m, r);
            } else {
                uint32_t r = exec_alu32(c, op >> 3, read_rm32(c, &m), c->gpr[m.reg], &w);
                if (w) write_rm32(c, &m, r);
            }
            break;
        }
        case 0x02: case 0x0A: case 0x12: case 0x1A: case 0x22: case 0x2A: case 0x32: case 0x3A: {
            ModRM m = decode_modrm(c, seg_base);
            int w; uint8_t r = exec_alu8(c, op >> 3, get_r8(c, m.reg), read_rm8(c, &m), &w);
            if (w) set_r8(c, m.reg, r);
            break;
        }
        case 0x03: case 0x0B: case 0x13: case 0x1B: case 0x23: case 0x2B: case 0x33: case 0x3B: {
            ModRM m = decode_modrm(c, seg_base);
            int w;
            if (op16) {
                uint16_t r = exec_alu16(c, op >> 3, get_r16(c, m.reg), read_rm16(c, &m), &w);
                if (w) set_r16(c, m.reg, r);
            } else {
                uint32_t r = exec_alu32(c, op >> 3, c->gpr[m.reg], read_rm32(c, &m), &w);
                if (w) c->gpr[m.reg] = r;
            }
            break;
        }
        case 0x04: case 0x0C: case 0x14: case 0x1C: case 0x24: case 0x2C: case 0x34: case 0x3C: {
            uint8_t imm = fetch8(c);
            int w; uint8_t r = exec_alu8(c, op >> 3, get_r8(c, 0), imm, &w);
            if (w) set_r8(c, 0, r);
            break;
        }
        case 0x05: case 0x0D: case 0x15: case 0x1D: case 0x25: case 0x2D: case 0x35: case 0x3D: {
            int w;
            if (op16) {
                uint16_t r = exec_alu16(c, op >> 3, get_r16(c, 0), fetch16(c), &w);
                if (w) set_r16(c, 0, r);
            } else {
                uint32_t r = exec_alu32(c, op >> 3, c->gpr[0], fetch32(c), &w);
                if (w) c->gpr[0] = r;
            }
            break;
        }

        /* ===== 0x40..0x4F: INC / DEC r32/16 ===== */
        case 0x40: case 0x41: case 0x42: case 0x43: case 0x44: case 0x45: case 0x46: case 0x47:
            if (op16) set_r16(c, op & 7, inc_preserve_cf16(c, get_r16(c, op & 7)));
            else      c->gpr[op & 7] = inc_preserve_cf32(c, c->gpr[op & 7]);
            break;
        case 0x48: case 0x49: case 0x4A: case 0x4B: case 0x4C: case 0x4D: case 0x4E: case 0x4F:
            if (op16) set_r16(c, op & 7, dec_preserve_cf16(c, get_r16(c, op & 7)));
            else      c->gpr[op & 7] = dec_preserve_cf32(c, c->gpr[op & 7]);
            break;

        /* ===== 0x50..0x5F: PUSH / POP r32/16 ===== */
        case 0x50: case 0x51: case 0x52: case 0x53: case 0x54: case 0x55: case 0x56: case 0x57:
            if (op16) push16(c, get_r16(c, op & 7));
            else      push32(c, c->gpr[op & 7]);
            break;
        case 0x58: case 0x59: case 0x5A: case 0x5B: case 0x5C: case 0x5D: case 0x5E: case 0x5F:
            if (op16) set_r16(c, op & 7, pop16(c));
            else      c->gpr[op & 7] = pop32(c);
            break;

        case 0x60: { /* PUSHAD */
            uint32_t old_esp = c->gpr[REG_ESP];
            push32(c, c->gpr[0]); push32(c, c->gpr[1]); push32(c, c->gpr[2]); push32(c, c->gpr[3]);
            push32(c, old_esp);   push32(c, c->gpr[5]); push32(c, c->gpr[6]); push32(c, c->gpr[7]);
            break;
        }
        case 0x61: { /* POPAD */
            c->gpr[7] = pop32(c); c->gpr[6] = pop32(c); c->gpr[5] = pop32(c);
            (void)pop32(c); /* skip ESP */
            c->gpr[3] = pop32(c); c->gpr[2] = pop32(c); c->gpr[1] = pop32(c); c->gpr[0] = pop32(c);
            break;
        }

        case 0x68:
            if (op16) push16(c, fetch16(c));
            else      push32(c, fetch32(c));
            break;
        case 0x6A:
            if (op16) push16(c, (uint16_t)(int16_t)fetchs8(c));
            else      push32(c, (uint32_t)(int32_t)fetchs8(c));
            break;

        case 0x69: case 0x6B: { /* IMUL r, r/m, imm32/imm8 */
            ModRM m = decode_modrm(c, seg_base);
            if (op16) {
                int16_t a = (int16_t)read_rm16(c, &m);
                int16_t b = (op == 0x69) ? (int16_t)fetch16(c) : (int16_t)fetchs8(c);
                int32_t prod = (int32_t)a * (int32_t)b;
                set_r16(c, m.reg, (uint16_t)prod);
                int ovf = (prod != (int32_t)(int16_t)prod);
                c->eflags = (c->eflags & ~(CF_MASK | OF_MASK)) | (ovf ? (CF_MASK | OF_MASK) : 0);
            } else {
                int32_t a = (int32_t)read_rm32(c, &m);
                int32_t b = (op == 0x69) ? (int32_t)fetch32(c) : (int32_t)fetchs8(c);
                int64_t prod = (int64_t)a * (int64_t)b;
                c->gpr[m.reg] = (uint32_t)prod;
                int ovf = (prod != (int64_t)(int32_t)prod);
                c->eflags = (c->eflags & ~(CF_MASK | OF_MASK)) | (ovf ? (CF_MASK | OF_MASK) : 0);
            }
            break;
        }

        /* ===== 0x70..0x7F: Jcc rel8 ===== */
        case 0x70: case 0x71: case 0x72: case 0x73: case 0x74: case 0x75: case 0x76: case 0x77:
        case 0x78: case 0x79: case 0x7A: case 0x7B: case 0x7C: case 0x7D: case 0x7E: case 0x7F: {
            int8_t rel = fetchs8(c);
            if (eval_cc(c, op & 0xF)) {
                c->eip += (uint32_t)(int32_t)rel;
                if (rel < 0 && c->eip != stop_eip)
                    try_recomp_tail(c, stop_eip, stop_insn, depth, OSR_THRESHOLD, &tail_recomp);
            }
            break;
        }

        /* ===== 0x80..0x83: Group 1 ALU r/m, imm ===== */
        case 0x80: case 0x82: {
            ModRM m = decode_modrm(c, seg_base);
            uint8_t imm = fetch8(c);
            int w; uint8_t r = exec_alu8(c, m.reg, read_rm8(c, &m), imm, &w);
            if (w) write_rm8(c, &m, r);
            break;
        }
        case 0x81: {
            ModRM m = decode_modrm(c, seg_base);
            int w;
            if (op16) {
                uint16_t imm = fetch16(c);
                uint16_t r = exec_alu16(c, m.reg, read_rm16(c, &m), imm, &w);
                if (w) write_rm16(c, &m, r);
            } else {
                uint32_t imm = fetch32(c);
                uint32_t r = exec_alu32(c, m.reg, read_rm32(c, &m), imm, &w);
                if (w) write_rm32(c, &m, r);
            }
            break;
        }
        case 0x83: {
            ModRM m = decode_modrm(c, seg_base);
            int8_t imm = fetchs8(c);
            int w;
            if (op16) {
                uint16_t r = exec_alu16(c, m.reg, read_rm16(c, &m), (uint16_t)(int16_t)imm, &w);
                if (w) write_rm16(c, &m, r);
            } else {
                uint32_t r = exec_alu32(c, m.reg, read_rm32(c, &m), (uint32_t)(int32_t)imm, &w);
                if (w) write_rm32(c, &m, r);
            }
            break;
        }

        case 0x84: { ModRM m = decode_modrm(c, seg_base); set_flags_logic8(c, read_rm8(c, &m) & get_r8(c, m.reg)); break; }
        case 0x85: {
            ModRM m = decode_modrm(c, seg_base);
            if (op16) set_flags_logic16(c, read_rm16(c, &m) & get_r16(c, m.reg));
            else      set_flags_logic32(c, read_rm32(c, &m) & c->gpr[m.reg]);
            break;
        }
        case 0x86: {
            ModRM m = decode_modrm(c, seg_base);
            uint8_t a = read_rm8(c, &m), b = get_r8(c, m.reg);
            write_rm8(c, &m, b); set_r8(c, m.reg, a);
            break;
        }
        case 0x87: {
            ModRM m = decode_modrm(c, seg_base);
            if (op16) {
                uint16_t a = read_rm16(c, &m), b = get_r16(c, m.reg);
                write_rm16(c, &m, b); set_r16(c, m.reg, a);
            } else {
                uint32_t a = read_rm32(c, &m), b = c->gpr[m.reg];
                write_rm32(c, &m, b); c->gpr[m.reg] = a;
            }
            break;
        }
        case 0x88: { ModRM m = decode_modrm(c, seg_base); write_rm8(c, &m, get_r8(c, m.reg)); break; }
        case 0x89: {
            ModRM m = decode_modrm(c, seg_base);
            if (op16) write_rm16(c, &m, get_r16(c, m.reg));
            else      write_rm32(c, &m, c->gpr[m.reg]);
            break;
        }
        case 0x8A: { ModRM m = decode_modrm(c, seg_base); set_r8(c, m.reg, read_rm8(c, &m)); break; }
        case 0x8B: {
            ModRM m = decode_modrm(c, seg_base);
            if (op16) set_r16(c, m.reg, read_rm16(c, &m));
            else      c->gpr[m.reg] = read_rm32(c, &m);
            break;
        }
        case 0x8C: { /* MOV r/m16, Sreg */
            ModRM m = decode_modrm(c, seg_base);
            uint16_t v = (m.reg == 4) ? 0x003Bu : 0x0023u;
            write_rm16(c, &m, v);
            break;
        }
        case 0x8D: { /* LEA */
            ModRM m = decode_modrm(c, 0);
            if (op16) set_r16(c, m.reg, (uint16_t)m.addr);
            else      c->gpr[m.reg] = m.addr;
            break;
        }
        case 0x8E: { /* MOV Sreg, r/m16 */ (void)decode_modrm(c, seg_base); break; }
        case 0x8F: { /* POP r/m32 */
            uint32_t val = pop32(c);
            ModRM m = decode_modrm(c, seg_base);
            write_rm32(c, &m, val);
            break;
        }

        /* ===== 0x90..0x9F ===== */
        case 0x90: break; /* NOP */
        case 0x91: case 0x92: case 0x93: case 0x94: case 0x95: case 0x96: case 0x97: {
            int r = op & 7;
            if (op16) {
                uint16_t t = get_r16(c, 0); set_r16(c, 0, get_r16(c, r)); set_r16(c, r, t);
            } else {
                uint32_t t = c->gpr[0]; c->gpr[0] = c->gpr[r]; c->gpr[r] = t;
            }
            break;
        }
        case 0x98: /* CBW / CWDE */
            if (op16) set_r16(c, 0, (uint16_t)(int16_t)(int8_t)(c->gpr[0] & 0xFFu));
            else      c->gpr[0] = (uint32_t)(int32_t)(int16_t)(c->gpr[0] & 0xFFFFu);
            break;
        case 0x99: /* CWD / CDQ */
            if (op16) set_r16(c, REG_EDX, (c->gpr[0] & 0x8000u) ? 0xFFFFu : 0u);
            else      c->gpr[REG_EDX] = (c->gpr[0] & 0x80000000u) ? 0xFFFFFFFFu : 0u;
            break;
        case 0x9B: break; /* FWAIT */
        case 0x9C: push32(c, c->eflags); break;
        case 0x9D: c->eflags = (pop32(c) & 0x00254DD5u) | 0x202u; break;
        case 0x9E: { /* SAHF */
            uint8_t ah = get_r8(c, 4);
            c->eflags = (c->eflags & ~0xD5u) | (ah & 0xD5u);
            break;
        }
        case 0x9F: /* LAHF */
            set_r8(c, 4, (uint8_t)((c->eflags & 0xD5u) | 0x02u));
            break;

        /* ===== 0xA0..0xAF: Direct moffs & String ops ===== */
        case 0xA0: set_r8(c, 0, mem_r8(c, fetch32(c) + seg_base)); break;
        case 0xA1: {
            uint32_t a = fetch32(c) + seg_base;
            if (op16) set_r16(c, 0, mem_r16(c, a));
            else      c->gpr[0] = mem_r32(c, a);
            break;
        }
        case 0xA2: mem_w8(c, fetch32(c) + seg_base, get_r8(c, 0)); break;
        case 0xA3: {
            uint32_t a = fetch32(c) + seg_base;
            if (op16) mem_w16(c, a, get_r16(c, 0));
            else      mem_w32(c, a, c->gpr[0]);
            break;
        }
        case 0xA4: { /* MOVSB */
            int32_t dir = (c->eflags & DF_MASK) ? -1 : 1;
            uint32_t cnt = rep ? c->gpr[REG_ECX] : 1u;
            if (rep && dir == 1 && seg_base == 0 && cnt > 0 &&
                check_addr(c, c->gpr[REG_ESI], cnt) && check_addr(c, c->gpr[REG_EDI], cnt)) {
                __builtin_memmove((void *)tmnf_guest_ptr(c->gpr[REG_EDI]), (const void *)tmnf_guest_ptr(c->gpr[REG_ESI]), cnt);
                c->gpr[REG_ESI] += cnt; c->gpr[REG_EDI] += cnt; c->gpr[REG_ECX] = 0;
            } else {
                while (cnt--) {
                    mem_w8(c, c->gpr[REG_EDI], mem_r8(c, c->gpr[REG_ESI] + seg_base));
                    if (c->stop_reason != STOP_LIMIT) return c->stop_reason;
                    c->gpr[REG_ESI] += (uint32_t)dir; c->gpr[REG_EDI] += (uint32_t)dir;
                }
                if (rep) c->gpr[REG_ECX] = 0;
            }
            break;
        }
        case 0xA5: { /* MOVSW / MOVSD */
            uint32_t sz = op16 ? 2u : 4u;
            int32_t dir = (c->eflags & DF_MASK) ? -(int32_t)sz : (int32_t)sz;
            uint32_t cnt = rep ? c->gpr[REG_ECX] : 1u;
            if (rep && dir > 0 && seg_base == 0 && cnt > 0 && cnt < 0x10000000u &&
                check_addr(c, c->gpr[REG_ESI], cnt * sz) && check_addr(c, c->gpr[REG_EDI], cnt * sz)) {
                uint32_t bytes = cnt * sz;
                __builtin_memmove((void *)tmnf_guest_ptr(c->gpr[REG_EDI]), (const void *)tmnf_guest_ptr(c->gpr[REG_ESI]), bytes);
                c->gpr[REG_ESI] += bytes; c->gpr[REG_EDI] += bytes; c->gpr[REG_ECX] = 0;
            } else {
                while (cnt--) {
                    if (op16) mem_w16(c, c->gpr[REG_EDI], mem_r16(c, c->gpr[REG_ESI] + seg_base));
                    else      mem_w32(c, c->gpr[REG_EDI], mem_r32(c, c->gpr[REG_ESI] + seg_base));
                    if (c->stop_reason != STOP_LIMIT) return c->stop_reason;
                    c->gpr[REG_ESI] += (uint32_t)dir; c->gpr[REG_EDI] += (uint32_t)dir;
                }
                if (rep) c->gpr[REG_ECX] = 0;
            }
            break;
        }
        case 0xA6: { /* CMPSB */
            int32_t dir = (c->eflags & DF_MASK) ? -1 : 1;
            uint32_t cnt = rep ? c->gpr[REG_ECX] : 1u;
            while (cnt) {
                uint8_t a = mem_r8(c, c->gpr[REG_ESI] + seg_base);
                uint8_t b = mem_r8(c, c->gpr[REG_EDI]);
                if (c->stop_reason != STOP_LIMIT) return c->stop_reason;
                alu_sub8(c, a, b, 0);
                c->gpr[REG_ESI] += (uint32_t)dir; c->gpr[REG_EDI] += (uint32_t)dir;
                cnt--;
                if (rep == 3 && !(c->eflags & ZF_MASK)) break;
                if (rep == 2 &&  (c->eflags & ZF_MASK)) break;
            }
            if (rep) c->gpr[REG_ECX] = cnt;
            break;
        }
        case 0xA7: { /* CMPSW / CMPSD */
            uint32_t sz = op16 ? 2u : 4u;
            int32_t dir = (c->eflags & DF_MASK) ? -(int32_t)sz : (int32_t)sz;
            uint32_t cnt = rep ? c->gpr[REG_ECX] : 1u;
            while (cnt) {
                if (op16) alu_sub16(c, mem_r16(c, c->gpr[REG_ESI] + seg_base), mem_r16(c, c->gpr[REG_EDI]), 0);
                else      alu_sub32(c, mem_r32(c, c->gpr[REG_ESI] + seg_base), mem_r32(c, c->gpr[REG_EDI]), 0);
                if (c->stop_reason != STOP_LIMIT) return c->stop_reason;
                c->gpr[REG_ESI] += (uint32_t)dir; c->gpr[REG_EDI] += (uint32_t)dir;
                cnt--;
                if (rep == 3 && !(c->eflags & ZF_MASK)) break;
                if (rep == 2 &&  (c->eflags & ZF_MASK)) break;
            }
            if (rep) c->gpr[REG_ECX] = cnt;
            break;
        }
        case 0xA8: set_flags_logic8(c, get_r8(c, 0) & fetch8(c)); break;
        case 0xA9:
            if (op16) set_flags_logic16(c, get_r16(c, 0) & fetch16(c));
            else      set_flags_logic32(c, c->gpr[0] & fetch32(c));
            break;
        case 0xAA: { /* STOSB */
            int32_t dir = (c->eflags & DF_MASK) ? -1 : 1;
            uint8_t al = get_r8(c, 0);
            uint32_t cnt = rep ? c->gpr[REG_ECX] : 1u;
            if (rep && dir == 1 && cnt > 0 && check_addr(c, c->gpr[REG_EDI], cnt)) {
                __builtin_memset((void *)tmnf_guest_ptr(c->gpr[REG_EDI]), al, cnt);
                c->gpr[REG_EDI] += cnt; c->gpr[REG_ECX] = 0;
            } else {
                while (cnt--) {
                    mem_w8(c, c->gpr[REG_EDI], al);
                    if (c->stop_reason != STOP_LIMIT) return c->stop_reason;
                    c->gpr[REG_EDI] += (uint32_t)dir;
                }
                if (rep) c->gpr[REG_ECX] = 0;
            }
            break;
        }
        case 0xAB: { /* STOSW / STOSD */
            uint32_t sz = op16 ? 2u : 4u;
            int32_t dir = (c->eflags & DF_MASK) ? -(int32_t)sz : (int32_t)sz;
            uint32_t cnt = rep ? c->gpr[REG_ECX] : 1u;
            if (rep && !op16 && dir > 0 && cnt > 0 && cnt < 0x10000000u && check_addr(c, c->gpr[REG_EDI], cnt * 4)) {
                uint32_t *dst = (uint32_t *)tmnf_guest_ptr(c->gpr[REG_EDI]);
                uint32_t eax = c->gpr[0];
                for (uint32_t i = 0; i < cnt; i++) dst[i] = eax;
                c->gpr[REG_EDI] += cnt * 4; c->gpr[REG_ECX] = 0;
            } else {
                while (cnt--) {
                    if (op16) mem_w16(c, c->gpr[REG_EDI], get_r16(c, 0));
                    else      mem_w32(c, c->gpr[REG_EDI], c->gpr[0]);
                    if (c->stop_reason != STOP_LIMIT) return c->stop_reason;
                    c->gpr[REG_EDI] += (uint32_t)dir;
                }
                if (rep) c->gpr[REG_ECX] = 0;
            }
            break;
        }
        case 0xAC: { /* LODSB */
            int32_t dir = (c->eflags & DF_MASK) ? -1 : 1;
            uint32_t cnt = rep ? c->gpr[REG_ECX] : 1u;
            while (cnt--) {
                set_r8(c, 0, mem_r8(c, c->gpr[REG_ESI] + seg_base));
                c->gpr[REG_ESI] += (uint32_t)dir;
            }
            if (rep) c->gpr[REG_ECX] = 0;
            break;
        }
        case 0xAD: { /* LODSW / LODSD */
            uint32_t sz = op16 ? 2u : 4u;
            int32_t dir = (c->eflags & DF_MASK) ? -(int32_t)sz : (int32_t)sz;
            uint32_t cnt = rep ? c->gpr[REG_ECX] : 1u;
            while (cnt--) {
                if (op16) set_r16(c, 0, mem_r16(c, c->gpr[REG_ESI] + seg_base));
                else      c->gpr[0] = mem_r32(c, c->gpr[REG_ESI] + seg_base);
                c->gpr[REG_ESI] += (uint32_t)dir;
            }
            if (rep) c->gpr[REG_ECX] = 0;
            break;
        }
        case 0xAE: { /* SCASB */
            int32_t dir = (c->eflags & DF_MASK) ? -1 : 1;
            uint8_t al = get_r8(c, 0);
            uint32_t cnt = rep ? c->gpr[REG_ECX] : 1u;
            while (cnt) {
                uint8_t b = mem_r8(c, c->gpr[REG_EDI]);
                if (c->stop_reason != STOP_LIMIT) return c->stop_reason;
                alu_sub8(c, al, b, 0);
                c->gpr[REG_EDI] += (uint32_t)dir;
                cnt--;
                if (rep == 3 && !(c->eflags & ZF_MASK)) break;
                if (rep == 2 &&  (c->eflags & ZF_MASK)) break;
            }
            if (rep) c->gpr[REG_ECX] = cnt;
            break;
        }
        case 0xAF: { /* SCASW / SCASD */
            uint32_t sz = op16 ? 2u : 4u;
            int32_t dir = (c->eflags & DF_MASK) ? -(int32_t)sz : (int32_t)sz;
            uint32_t cnt = rep ? c->gpr[REG_ECX] : 1u;
            while (cnt) {
                if (op16) alu_sub16(c, get_r16(c, 0), mem_r16(c, c->gpr[REG_EDI]), 0);
                else      alu_sub32(c, c->gpr[0], mem_r32(c, c->gpr[REG_EDI]), 0);
                if (c->stop_reason != STOP_LIMIT) return c->stop_reason;
                c->gpr[REG_EDI] += (uint32_t)dir;
                cnt--;
                if (rep == 3 && !(c->eflags & ZF_MASK)) break;
                if (rep == 2 &&  (c->eflags & ZF_MASK)) break;
            }
            if (rep) c->gpr[REG_ECX] = cnt;
            break;
        }

        /* ===== 0xB0..0xBF: MOV reg, imm ===== */
        case 0xB0: case 0xB1: case 0xB2: case 0xB3: case 0xB4: case 0xB5: case 0xB6: case 0xB7:
            set_r8(c, op & 7, fetch8(c));
            break;
        case 0xB8: case 0xB9: case 0xBA: case 0xBB: case 0xBC: case 0xBD: case 0xBE: case 0xBF:
            if (op16) set_r16(c, op & 7, fetch16(c));
            else      c->gpr[op & 7] = fetch32(c);
            break;

        /* ===== 0xC0..0xDF ===== */
        case 0xC0: { ModRM m = decode_modrm(c, seg_base); uint8_t imm = fetch8(c); write_rm8(c, &m, exec_shift8(c, m.reg, read_rm8(c, &m), imm)); break; }
        case 0xC1: {
            ModRM m = decode_modrm(c, seg_base); uint8_t imm = fetch8(c);
            if (op16) write_rm16(c, &m, exec_shift16(c, m.reg, read_rm16(c, &m), imm));
            else      write_rm32(c, &m, exec_shift32(c, m.reg, read_rm32(c, &m), imm));
            break;
        }
        case 0xC2: { uint16_t n = fetch16(c); c->eip = pop32(c); c->gpr[REG_ESP] += n;
            if (c->eip != stop_eip) try_recomp_tail(c, stop_eip, stop_insn, depth, HOT_THRESHOLD, &tail_recomp); break; }
        case 0xC3: c->eip = pop32(c);
            if (c->eip != stop_eip) try_recomp_tail(c, stop_eip, stop_insn, depth, HOT_THRESHOLD, &tail_recomp); break;
        case 0xC6: { ModRM m = decode_modrm(c, seg_base); write_rm8(c, &m, fetch8(c)); break; }
        case 0xC7: {
            ModRM m = decode_modrm(c, seg_base);
            if (op16) write_rm16(c, &m, fetch16(c));
            else      write_rm32(c, &m, fetch32(c));
            break;
        }
        case 0xC8: { /* ENTER */
            uint16_t sz = fetch16(c); (void)fetch8(c);
            push32(c, c->gpr[REG_EBP]);
            c->gpr[REG_EBP] = c->gpr[REG_ESP];
            c->gpr[REG_ESP] -= sz;
            break;
        }
        case 0xC9: /* LEAVE */
            c->gpr[REG_ESP] = c->gpr[REG_EBP];
            c->gpr[REG_EBP] = pop32(c);
            break;
        case 0xCC: c->stop_reason = STOP_INT3; return STOP_INT3;
        case 0xCD: { (void)fetch8(c); c->stop_reason = STOP_INT3; return STOP_INT3; }

        case 0xD0: { ModRM m = decode_modrm(c, seg_base); write_rm8(c, &m, exec_shift8(c, m.reg, read_rm8(c, &m), 1)); break; }
        case 0xD1: {
            ModRM m = decode_modrm(c, seg_base);
            if (op16) write_rm16(c, &m, exec_shift16(c, m.reg, read_rm16(c, &m), 1));
            else      write_rm32(c, &m, exec_shift32(c, m.reg, read_rm32(c, &m), 1));
            break;
        }
        case 0xD2: { ModRM m = decode_modrm(c, seg_base); write_rm8(c, &m, exec_shift8(c, m.reg, read_rm8(c, &m), get_r8(c, REG_ECX))); break; }
        case 0xD3: {
            ModRM m = decode_modrm(c, seg_base); uint8_t cl = get_r8(c, REG_ECX);
            if (op16) write_rm16(c, &m, exec_shift16(c, m.reg, read_rm16(c, &m), cl));
            else      write_rm32(c, &m, exec_shift32(c, m.reg, read_rm32(c, &m), cl));
            break;
        }
        case 0xD7: /* XLAT */
            set_r8(c, 0, mem_r8(c, c->gpr[REG_EBX] + (uint32_t)get_r8(c, 0) + seg_base));
            break;

        /* x87 FPU */
        case 0xD8: case 0xD9: case 0xDA: case 0xDB: case 0xDC: case 0xDD: case 0xDE: case 0xDF:
            if (op == 0xD9 && g_tmnf_guest_base && c->eip < c->mem_limit)
                g_x87_d9_forms[g_tmnf_guest_base[c->eip]]++;
            if (!exec_fpu(c, op, seg_base)) {
                c->eip = start_eip; c->unimpl_eip = start_eip; c->unimpl_opcode = op;
                c->stop_reason = STOP_UNIMPL; return STOP_UNIMPL;
            }
            break;

        /* ===== 0xE0..0xFF ===== */
        case 0xE0: { int8_t rel = fetchs8(c); if (--c->gpr[REG_ECX] != 0 && !(c->eflags & ZF_MASK)) c->eip += (uint32_t)(int32_t)rel; break; }
        case 0xE1: { int8_t rel = fetchs8(c); if (--c->gpr[REG_ECX] != 0 &&  (c->eflags & ZF_MASK)) c->eip += (uint32_t)(int32_t)rel; break; }
        case 0xE2: { int8_t rel = fetchs8(c); if (--c->gpr[REG_ECX] != 0) c->eip += (uint32_t)(int32_t)rel; break; }
        case 0xE3: { int8_t rel = fetchs8(c); if (c->gpr[REG_ECX] == 0) c->eip += (uint32_t)(int32_t)rel; break; }
        case 0xE8: { int32_t rel = (int32_t)fetch32(c); push32(c, c->eip); c->eip += (uint32_t)rel;
            if (c->eip != stop_eip) try_recomp_tail(c, stop_eip, stop_insn, depth, HOT_THRESHOLD, &tail_recomp); break; }
        case 0xE9: { int32_t rel = (int32_t)fetch32(c); c->eip += (uint32_t)rel;
            if (c->eip != stop_eip) try_recomp_tail(c, stop_eip, stop_insn, depth, HOT_THRESHOLD, &tail_recomp); break; }
        case 0xEB: { int8_t  rel = fetchs8(c); c->eip += (uint32_t)(int32_t)rel;
            if (rel < 0 && c->eip != stop_eip) try_recomp_tail(c, stop_eip, stop_insn, depth, OSR_THRESHOLD, &tail_recomp); break; }
        case 0xF4: c->stop_reason = STOP_HLT; return STOP_HLT;
        case 0xF5: c->eflags ^= CF_MASK; break;
        case 0xF8: c->eflags &= ~CF_MASK; break;
        case 0xF9: c->eflags |= CF_MASK; break;
        case 0xFC: c->eflags &= ~DF_MASK; break;
        case 0xFD: c->eflags |= DF_MASK; break;

        case 0xF6: { /* Group 3 byte */
            ModRM m = decode_modrm(c, seg_base);
            uint8_t v = read_rm8(c, &m);
            switch (m.reg) {
                case 0: case 1: set_flags_logic8(c, v & fetch8(c)); break;
                case 2: write_rm8(c, &m, (uint8_t)~v); break;
                case 3: write_rm8(c, &m, alu_sub8(c, 0, v, 0)); break;
                case 4: { /* MUL r/m8 */
                    uint16_t p = (uint16_t)get_r8(c, 0) * (uint16_t)v;
                    set_r16(c, 0, p);
                    c->eflags = (c->eflags & ~(CF_MASK | OF_MASK)) | ((p > 0xFFu) ? (CF_MASK | OF_MASK) : 0);
                    break;
                }
                case 5: { /* IMUL r/m8 */
                    int16_t p = (int16_t)(int8_t)get_r8(c, 0) * (int16_t)(int8_t)v;
                    set_r16(c, 0, (uint16_t)p);
                    int ov = (p != (int16_t)(int8_t)p);
                    c->eflags = (c->eflags & ~(CF_MASK | OF_MASK)) | (ov ? (CF_MASK | OF_MASK) : 0);
                    break;
                }
                case 6: { /* DIV r/m8 */
                    if (v == 0) { c->stop_reason = STOP_FAULT; c->fault_kind = FAULT_DIV0; c->fault_addr = 0; return STOP_FAULT; }
                    uint16_t ax = get_r16(c, 0);
                    set_r8(c, 0, (uint8_t)(ax / v));
                    set_r8(c, 4, (uint8_t)(ax % v));
                    break;
                }
                case 7: { /* IDIV r/m8 */
                    int8_t d = (int8_t)v;
                    if (d == 0) { c->stop_reason = STOP_FAULT; c->fault_kind = FAULT_DIV0; c->fault_addr = 0; return STOP_FAULT; }
                    int16_t ax = (int16_t)get_r16(c, 0);
                    set_r8(c, 0, (uint8_t)(int8_t)(ax / d));
                    set_r8(c, 4, (uint8_t)(int8_t)(ax % d));
                    break;
                }
            }
            break;
        }
        case 0xF7: { /* Group 3 word/dword */
            ModRM m = decode_modrm(c, seg_base);
            if (op16) {
                uint16_t v = read_rm16(c, &m);
                switch (m.reg) {
                    case 0: case 1: set_flags_logic16(c, v & fetch16(c)); break;
                    case 2: write_rm16(c, &m, (uint16_t)~v); break;
                    case 3: write_rm16(c, &m, alu_sub16(c, 0, v, 0)); break;
                    case 4: {
                        uint32_t p = (uint32_t)get_r16(c, 0) * (uint32_t)v;
                        set_r16(c, 0, (uint16_t)p); set_r16(c, REG_EDX, (uint16_t)(p >> 16));
                        c->eflags = (c->eflags & ~(CF_MASK | OF_MASK)) | ((p >> 16) ? (CF_MASK | OF_MASK) : 0);
                        break;
                    }
                    case 5: {
                        int32_t p = (int32_t)(int16_t)get_r16(c, 0) * (int32_t)(int16_t)v;
                        set_r16(c, 0, (uint16_t)p); set_r16(c, REG_EDX, (uint16_t)(p >> 16));
                        int ov = (p != (int32_t)(int16_t)p);
                        c->eflags = (c->eflags & ~(CF_MASK | OF_MASK)) | (ov ? (CF_MASK | OF_MASK) : 0);
                        break;
                    }
                    case 6: {
                        if (v == 0) { c->stop_reason = STOP_FAULT; c->fault_kind = FAULT_DIV0; c->fault_addr = 0; return STOP_FAULT; }
                        uint32_t n = ((uint32_t)get_r16(c, REG_EDX) << 16) | get_r16(c, 0);
                        set_r16(c, 0, (uint16_t)(n / v)); set_r16(c, REG_EDX, (uint16_t)(n % v));
                        break;
                    }
                    case 7: {
                        int16_t d = (int16_t)v;
                        if (d == 0) { c->stop_reason = STOP_FAULT; c->fault_kind = FAULT_DIV0; c->fault_addr = 0; return STOP_FAULT; }
                        int32_t n = (int32_t)(((uint32_t)get_r16(c, REG_EDX) << 16) | get_r16(c, 0));
                        set_r16(c, 0, (uint16_t)(int16_t)(n / d)); set_r16(c, REG_EDX, (uint16_t)(int16_t)(n % d));
                        break;
                    }
                }
            } else {
                uint32_t v = read_rm32(c, &m);
                switch (m.reg) {
                    case 0: case 1: set_flags_logic32(c, v & fetch32(c)); break;
                    case 2: write_rm32(c, &m, ~v); break;
                    case 3: write_rm32(c, &m, alu_sub32(c, 0, v, 0)); break;
                    case 4: {
                        uint64_t p = (uint64_t)c->gpr[0] * (uint64_t)v;
                        c->gpr[0] = (uint32_t)p; c->gpr[REG_EDX] = (uint32_t)(p >> 32);
                        c->eflags = (c->eflags & ~(CF_MASK | OF_MASK)) | ((p >> 32) ? (CF_MASK | OF_MASK) : 0);
                        break;
                    }
                    case 5: {
                        int64_t p = (int64_t)(int32_t)c->gpr[0] * (int64_t)(int32_t)v;
                        c->gpr[0] = (uint32_t)p; c->gpr[REG_EDX] = (uint32_t)(p >> 32);
                        int ov = (p != (int64_t)(int32_t)p);
                        c->eflags = (c->eflags & ~(CF_MASK | OF_MASK)) | (ov ? (CF_MASK | OF_MASK) : 0);
                        break;
                    }
                    case 6: {
                        if (v == 0) { c->stop_reason = STOP_FAULT; c->fault_kind = FAULT_DIV0; c->fault_addr = 0; return STOP_FAULT; }
                        uint64_t n = ((uint64_t)c->gpr[REG_EDX] << 32) | c->gpr[0];
                        c->gpr[0] = (uint32_t)(n / v); c->gpr[REG_EDX] = (uint32_t)(n % v);
                        break;
                    }
                    case 7: {
                        int32_t d = (int32_t)v;
                        if (d == 0) { c->stop_reason = STOP_FAULT; c->fault_kind = FAULT_DIV0; c->fault_addr = 0; return STOP_FAULT; }
                        int64_t n = (int64_t)(((uint64_t)c->gpr[REG_EDX] << 32) | c->gpr[0]);
                        c->gpr[0] = (uint32_t)(int32_t)(n / d); c->gpr[REG_EDX] = (uint32_t)(int32_t)(n % d);
                        break;
                    }
                }
            }
            break;
        }
        case 0xFE: {
            ModRM m = decode_modrm(c, seg_base);
            if (m.reg == 0) write_rm8(c, &m, inc_preserve_cf8(c, read_rm8(c, &m)));
            else if (m.reg == 1) write_rm8(c, &m, dec_preserve_cf8(c, read_rm8(c, &m)));
            else goto unimpl;
            break;
        }
        case 0xFF: {
            ModRM m = decode_modrm(c, seg_base);
            switch (m.reg) {
                case 0:
                    if (op16) write_rm16(c, &m, inc_preserve_cf16(c, read_rm16(c, &m)));
                    else      write_rm32(c, &m, inc_preserve_cf32(c, read_rm32(c, &m)));
                    break;
                case 1:
                    if (op16) write_rm16(c, &m, dec_preserve_cf16(c, read_rm16(c, &m)));
                    else      write_rm32(c, &m, dec_preserve_cf32(c, read_rm32(c, &m)));
                    break;
                case 2: { uint32_t target = read_rm32(c, &m); push32(c, c->eip); c->eip = target;
                    if (c->eip != stop_eip) try_recomp_tail(c, stop_eip, stop_insn, depth, HOT_THRESHOLD, &tail_recomp); break; }
                case 4: { c->eip = read_rm32(c, &m);
                    if (c->eip != stop_eip) try_recomp_tail(c, stop_eip, stop_insn, depth, HOT_THRESHOLD, &tail_recomp); break; }
                case 6:
                    if (op16) push16(c, read_rm16(c, &m));
                    else      push32(c, read_rm32(c, &m));
                    break;
                default: goto unimpl;
            }
            break;
        }

        /* ===== 0x0F Two-Byte Opcodes ===== */
        case 0x0F: {
            uint8_t op2 = fetch8(c);
            if (c->stop_reason != STOP_LIMIT) return c->stop_reason;
            g_interp_op_counts[0x100u + op2] += 1u;

            /* Fast check for SSE / SSE2 / MMX opcodes */
            if ((op2 >= 0x10 && op2 <= 0x17) || (op2 >= 0x28 && op2 <= 0x2F) ||
                (op2 >= 0x50 && op2 <= 0x7F) || op2 == 0xAE || op2 == 0xC2 ||
                op2 == 0xC6 || op2 >= 0xD0) {
                if (exec_sse(c, op2, prefix_simd, seg_base)) break;
                c->eip = start_eip; c->unimpl_eip = start_eip;
                c->unimpl_opcode = 0x0F00u | op2; c->unimpl_prefix = (uint32_t)prefix_simd;
                c->stop_reason = STOP_UNIMPL; return STOP_UNIMPL;
            }

            switch (op2) {
            case 0x18: case 0x19: case 0x1A: case 0x1B: case 0x1C: case 0x1D: case 0x1E: case 0x1F:
                (void)decode_modrm(c, seg_base); /* PREFETCH / Multi-byte NOP */
                break;

            case 0x31: /* RDTSC */ {
                uint64_t t = c->insn_count * 4ULL;
                c->gpr[REG_EAX] = (uint32_t)t;
                c->gpr[REG_EDX] = (uint32_t)(t >> 32);
                break;
            }

            case 0x40: case 0x41: case 0x42: case 0x43: case 0x44: case 0x45: case 0x46: case 0x47:
            case 0x48: case 0x49: case 0x4A: case 0x4B: case 0x4C: case 0x4D: case 0x4E: case 0x4F: {
                ModRM m = decode_modrm(c, seg_base);
                if (eval_cc(c, op2 & 0xF)) {
                    if (op16) set_r16(c, m.reg, read_rm16(c, &m));
                    else      c->gpr[m.reg] = read_rm32(c, &m);
                }
                break;
            }
            case 0x80: case 0x81: case 0x82: case 0x83: case 0x84: case 0x85: case 0x86: case 0x87:
            case 0x88: case 0x89: case 0x8A: case 0x8B: case 0x8C: case 0x8D: case 0x8E: case 0x8F: {
                int32_t rel = (int32_t)fetch32(c);
                if (eval_cc(c, op2 & 0xF)) {
                    c->eip += (uint32_t)rel;
                    if (rel < 0 && c->eip != stop_eip)
                        try_recomp_tail(c, stop_eip, stop_insn, depth, OSR_THRESHOLD, &tail_recomp);
                }
                break;
            }
            case 0x90: case 0x91: case 0x92: case 0x93: case 0x94: case 0x95: case 0x96: case 0x97:
            case 0x98: case 0x99: case 0x9A: case 0x9B: case 0x9C: case 0x9D: case 0x9E: case 0x9F: {
                ModRM m = decode_modrm(c, seg_base);
                write_rm8(c, &m, eval_cc(c, op2 & 0xF) ? 1u : 0u);
                break;
            }
            case 0xA2: { /* CPUID: report GenuineIntel Pentium 4 w/ MMX, SSE, SSE2 */
                uint32_t leaf = c->gpr[REG_EAX];
                if (leaf == 0) {
                    c->gpr[REG_EAX] = 1;
                    c->gpr[REG_EBX] = 0x756E6547u; /* "Genu" */
                    c->gpr[REG_EDX] = 0x49656E69u; /* "ineI" */
                    c->gpr[REG_ECX] = 0x6C65746Eu; /* "ntel" */
                } else if (leaf == 1) {
                    c->gpr[REG_EAX] = 0x00000F29u;
                    c->gpr[REG_EBX] = 0x00010800u;
                    c->gpr[REG_ECX] = 0x00000000u;
                    /* FPU|TSC|CX8|CMOV|MMX|FXSR|SSE|SSE2 */
                    c->gpr[REG_EDX] = (1u<<0)|(1u<<4)|(1u<<8)|(1u<<15)|(1u<<23)|(1u<<24)|(1u<<25)|(1u<<26);
                } else {
                    c->gpr[REG_EAX] = c->gpr[REG_EBX] = c->gpr[REG_ECX] = c->gpr[REG_EDX] = 0;
                }
                break;
            }
            case 0xA3: case 0xAB: case 0xB3: case 0xBB: { /* BT, BTS, BTR, BTC r/m32, r32 */
                ModRM m = decode_modrm(c, seg_base);
                int32_t bit = (int32_t)c->gpr[m.reg];
                uint32_t mask = 1u << (bit & 31);
                uint32_t v;
                uint32_t eff_addr = m.addr + (uint32_t)((bit >> 5) * 4);
                if (m.is_reg) v = c->gpr[m.rm];
                else v = mem_r32(c, eff_addr);
                if (v & mask) c->eflags |= CF_MASK; else c->eflags &= ~CF_MASK;
                if (op2 == 0xAB) v |= mask;
                else if (op2 == 0xB3) v &= ~mask;
                else if (op2 == 0xBB) v ^= mask;
                if (op2 != 0xA3) {
                    if (m.is_reg) c->gpr[m.rm] = v;
                    else mem_w32(c, eff_addr, v);
                }
                break;
            }
            case 0xBA: { /* BT/BTS/BTR/BTC r/m32, imm8 */
                ModRM m = decode_modrm(c, seg_base);
                uint8_t bit = fetch8(c) & 31;
                uint32_t mask = 1u << bit;
                uint32_t v = read_rm32(c, &m);
                if (v & mask) c->eflags |= CF_MASK; else c->eflags &= ~CF_MASK;
                if (m.reg == 5) write_rm32(c, &m, v | mask);
                else if (m.reg == 6) write_rm32(c, &m, v & ~mask);
                else if (m.reg == 7) write_rm32(c, &m, v ^ mask);
                break;
            }
            case 0xA4: case 0xA5: { /* SHLD */
                ModRM m = decode_modrm(c, seg_base);
                uint8_t cnt = ((op2 == 0xA4) ? fetch8(c) : get_r8(c, REG_ECX)) & 31;
                if (cnt) {
                    uint32_t dst = read_rm32(c, &m), src = c->gpr[m.reg];
                    uint32_t cf = (dst >> (32 - cnt)) & 1u;
                    uint32_t res = (dst << cnt) | (src >> (32 - cnt));
                    write_rm32(c, &m, res);
                    set_flags_logic32(c, res);
                    c->eflags |= cf;
                }
                break;
            }
            case 0xAC: case 0xAD: { /* SHRD */
                ModRM m = decode_modrm(c, seg_base);
                uint8_t cnt = ((op2 == 0xAC) ? fetch8(c) : get_r8(c, REG_ECX)) & 31;
                if (cnt) {
                    uint32_t dst = read_rm32(c, &m), src = c->gpr[m.reg];
                    uint32_t cf = (dst >> (cnt - 1)) & 1u;
                    uint32_t res = (dst >> cnt) | (src << (32 - cnt));
                    write_rm32(c, &m, res);
                    set_flags_logic32(c, res);
                    c->eflags |= cf;
                }
                break;
            }
            case 0xAF: { /* IMUL r, r/m */
                ModRM m = decode_modrm(c, seg_base);
                if (op16) {
                    int32_t p = (int32_t)(int16_t)get_r16(c, m.reg) * (int32_t)(int16_t)read_rm16(c, &m);
                    set_r16(c, m.reg, (uint16_t)p);
                    int ov = (p != (int32_t)(int16_t)p);
                    c->eflags = (c->eflags & ~(CF_MASK | OF_MASK)) | (ov ? (CF_MASK | OF_MASK) : 0);
                } else {
                    int64_t p = (int64_t)(int32_t)c->gpr[m.reg] * (int64_t)(int32_t)read_rm32(c, &m);
                    c->gpr[m.reg] = (uint32_t)p;
                    int ov = (p != (int64_t)(int32_t)p);
                    c->eflags = (c->eflags & ~(CF_MASK | OF_MASK)) | (ov ? (CF_MASK | OF_MASK) : 0);
                }
                break;
            }
            case 0xB0: { /* CMPXCHG r/m8, r8 */
                ModRM m = decode_modrm(c, seg_base);
                uint8_t dst = read_rm8(c, &m), al = get_r8(c, 0);
                alu_sub8(c, al, dst, 0);
                if (al == dst) write_rm8(c, &m, get_r8(c, m.reg));
                else set_r8(c, 0, dst);
                break;
            }
            case 0xB1: { /* CMPXCHG r/m32, r32 */
                ModRM m = decode_modrm(c, seg_base);
                if (op16) {
                    uint16_t dst = read_rm16(c, &m), ax = get_r16(c, 0);
                    alu_sub16(c, ax, dst, 0);
                    if (ax == dst) write_rm16(c, &m, get_r16(c, m.reg));
                    else set_r16(c, 0, dst);
                } else {
                    uint32_t dst = read_rm32(c, &m), eax = c->gpr[0];
                    alu_sub32(c, eax, dst, 0);
                    if (eax == dst) write_rm32(c, &m, c->gpr[m.reg]);
                    else c->gpr[0] = dst;
                }
                break;
            }
            case 0xB6: { /* MOVZX r, r/m8 */
                ModRM m = decode_modrm(c, seg_base);
                uint32_t v = (uint32_t)read_rm8(c, &m);
                if (op16) set_r16(c, m.reg, (uint16_t)v);
                else      c->gpr[m.reg] = v;
                break;
            }
            case 0xB7: { /* MOVZX r32, r/m16 */
                ModRM m = decode_modrm(c, seg_base);
                c->gpr[m.reg] = (uint32_t)read_rm16(c, &m);
                break;
            }
            case 0xBC: { /* BSF */
                ModRM m = decode_modrm(c, seg_base);
                uint32_t v = read_rm32(c, &m);
                if (v == 0) { c->eflags |= ZF_MASK; }
                else { c->eflags &= ~ZF_MASK; c->gpr[m.reg] = (uint32_t)__builtin_ctz(v); }
                break;
            }
            case 0xBD: { /* BSR */
                ModRM m = decode_modrm(c, seg_base);
                uint32_t v = read_rm32(c, &m);
                if (v == 0) { c->eflags |= ZF_MASK; }
                else { c->eflags &= ~ZF_MASK; c->gpr[m.reg] = (uint32_t)(31 - __builtin_clz(v)); }
                break;
            }
            case 0xBE: { /* MOVSX r, r/m8 */
                ModRM m = decode_modrm(c, seg_base);
                int32_t v = (int32_t)(int8_t)read_rm8(c, &m);
                if (op16) set_r16(c, m.reg, (uint16_t)v);
                else      c->gpr[m.reg] = (uint32_t)v;
                break;
            }
            case 0xBF: { /* MOVSX r32, r/m16 */
                ModRM m = decode_modrm(c, seg_base);
                c->gpr[m.reg] = (uint32_t)(int32_t)(int16_t)read_rm16(c, &m);
                break;
            }
            case 0xC0: { /* XADD r/m8, r8 */
                ModRM m = decode_modrm(c, seg_base);
                uint8_t dst = read_rm8(c, &m), src = get_r8(c, m.reg);
                write_rm8(c, &m, alu_add8(c, dst, src, 0));
                set_r8(c, m.reg, dst);
                break;
            }
            case 0xC1: { /* XADD r/m32, r32 */
                ModRM m = decode_modrm(c, seg_base);
                uint32_t dst = read_rm32(c, &m), src = c->gpr[m.reg];
                write_rm32(c, &m, alu_add32(c, dst, src, 0));
                c->gpr[m.reg] = dst;
                break;
            }
            case 0xC7: { /* CMPXCHG8B */
                ModRM m = decode_modrm(c, seg_base);
                if (m.reg == 1) {
                    uint64_t mem = mem_r64(c, m.addr);
                    uint64_t edxeax = ((uint64_t)c->gpr[REG_EDX] << 32) | c->gpr[REG_EAX];
                    if (mem == edxeax) {
                        c->eflags |= ZF_MASK;
                        uint64_t ecxebx = ((uint64_t)c->gpr[REG_ECX] << 32) | c->gpr[REG_EBX];
                        mem_w64(c, m.addr, ecxebx);
                    } else {
                        c->eflags &= ~ZF_MASK;
                        c->gpr[REG_EAX] = (uint32_t)mem;
                        c->gpr[REG_EDX] = (uint32_t)(mem >> 32);
                    }
                    break;
                }
                c->eip = start_eip; c->unimpl_eip = start_eip; c->unimpl_opcode = 0x0FC7u;
                c->stop_reason = STOP_UNIMPL; return STOP_UNIMPL;
            }
            case 0xC8: case 0xC9: case 0xCA: case 0xCB: case 0xCC: case 0xCD: case 0xCE: case 0xCF:
                c->gpr[op2 & 7] = __builtin_bswap32(c->gpr[op2 & 7]);
                break;

            case 0x3F: { /* Native in-WASM C HLE accelerator: 0F 3F <u8 id> */
                uint8_t hle_id = fetch8(c);
                exec_hle_op(c, hle_id);
                if (c->stop_reason == STOP_LIMIT && c->eip != stop_eip)
                    try_recomp_tail(c, stop_eip, stop_insn, depth, HOT_THRESHOLD, &tail_recomp);
                break;
            }

            default:
                c->eip = start_eip; c->unimpl_eip = start_eip; c->unimpl_opcode = 0x0F00u | op2;
                c->stop_reason = STOP_UNIMPL; return STOP_UNIMPL;
            }
            break;
        }

        default:
        unimpl:
            c->eip = start_eip;
            c->unimpl_eip = start_eip;
            c->unimpl_opcode = op;
            c->unimpl_prefix = (uint32_t)prefix_simd;
            c->stop_reason = STOP_UNIMPL;
            return STOP_UNIMPL;
        }

        /* 0.16.46: the JIT stopped at this eip because it cannot translate it.
         * The instruction just ran in the interpreter; go back to the JIT at
         * the next eip instead of interpreting on until the next branch. */
        if (__builtin_expect(x86_jit_retry_eip == start_eip && x86_jit_retry_eip != 0u, 0)) {
            x86_jit_retry_eip = 0u;
            if (c->stop_reason == STOP_LIMIT && c->eip != stop_eip)
                try_recomp_tail(c, stop_eip, stop_insn, depth, HOT_THRESHOLD, &tail_recomp);
        }

        if (c->stop_reason != STOP_LIMIT) {
            /* 0.15.8: a data fault leaves eip after the decoded instruction.
             * Report the faulting instruction, as x86 does on a page fault,
             * so the 16 bytes at eip are the instruction that faulted.
             * 0.16.52: not when the fault came from re-entering the JIT above:
             * the JIT already set eip to its faulting instruction. */
            if (c->stop_reason == STOP_FAULT && c->fault_kind == FAULT_DATA &&
                !tail_recomp) {
                c->eip = start_eip;
            }
            return c->stop_reason;
        }
    }
    return STOP_LIMIT;
}

void x86_exec_until(CpuState *c, uint32_t stop_eip, uint64_t stop_insn, int depth) {
    (void)x86_interp_loop(c, stop_eip, stop_insn, depth);
}

void x86_step_one(CpuState *c) {
    (void)x86_interp_loop(c, 0xFFFFFFFFu, c->insn_count + 1u, 10000);
}

uint32_t x86_run(uint32_t max_steps) {
    CpuState *c = CPU;
    c->stop_reason = STOP_LIMIT;
    uint64_t stop_insn = c->insn_count + (uint64_t)max_steps;
    return x86_interp_loop(c, 0xFFFFFFFFu, stop_insn, 0);
}
