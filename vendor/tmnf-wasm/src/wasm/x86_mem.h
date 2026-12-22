#ifndef X86_MEM_H
#define X86_MEM_H

#include "x86_core.h"

#define CPU ((CpuState *)(uintptr_t)CPU_STATE_ADDR)

/* JS math imports for transcendental x87 instructions */
__attribute__((import_module("env"), import_name("js_sin")))   extern double js_sin(double x);
__attribute__((import_module("env"), import_name("js_cos")))   extern double js_cos(double x);
__attribute__((import_module("env"), import_name("js_tan")))   extern double js_tan(double x);
__attribute__((import_module("env"), import_name("js_atan2"))) extern double js_atan2(double y, double x);
__attribute__((import_module("env"), import_name("js_pow")))   extern double js_pow(double b, double e);
__attribute__((import_module("env"), import_name("js_log2")))  extern double js_log2(double x);
__attribute__((import_module("env"), import_name("js_fmod")))  extern double js_fmod(double x, double y);
__attribute__((import_module("env"), import_name("js_dispatch_thunk"))) extern int js_dispatch_thunk(void);

/* Pure-WASM IEEE-754 double sin/cos (Cody-Waite 3-part pi/2 reduction + 15/16-deg Taylor, <0.5 ULP for |x|<1e7) */
static inline double wasm_sin_kernel(double r) {
    double z = r * r;
    return r + r * z * (-0.16666666666666665741 + z * (0.0083333333333333332177 + z * (
        -0.00019841269841269841270 + z * (2.7557319223985892511e-6 + z * (
        -2.5052108385441718775e-8 + z * (1.6059043836821614599e-10 + z * (
        -7.6471637318198164759e-13)))))));
}
static inline double wasm_cos_kernel(double r) {
    double z = r * r;
    return 1.0 - 0.5 * z + z * z * (0.041666666666666664354 + z * (-0.0013888888888888889419 + z * (
        2.4801587301587301587e-5 + z * (-2.7557319223985892511e-7 + z * (
        2.0876756987868098979e-9 + z * (-1.1470745597729724714e-11 + z * (
        4.7794773323873852974e-14)))))));
}
static inline double wasm_sin(double x) {
    if (__builtin_expect(__builtin_fabs(x) < 1.0e7, 1)) {
        double dn = __builtin_rint(x * 0.63661977236758134308);
        int64_t n = (int64_t)dn;
        double r = ((x - dn * 1.57079632673412561417e+00) - dn * 6.07710050650619224932e-11) - dn * 2.02226624879595063154e-21;
        switch ((int)(n & 3)) {
            case 0: return  wasm_sin_kernel(r);
            case 1: return  wasm_cos_kernel(r);
            case 2: return -wasm_sin_kernel(r);
            default: return -wasm_cos_kernel(r);
        }
    }
    return js_sin(x);
}
static inline double wasm_cos(double x) {
    if (__builtin_expect(__builtin_fabs(x) < 1.0e7, 1)) {
        double dn = __builtin_rint(x * 0.63661977236758134308);
        int64_t n = (int64_t)dn;
        double r = ((x - dn * 1.57079632673412561417e+00) - dn * 6.07710050650619224932e-11) - dn * 2.02226624879595063154e-21;
        switch ((int)(n & 3)) {
            case 0: return  wasm_cos_kernel(r);
            case 1: return -wasm_sin_kernel(r);
            case 2: return -wasm_cos_kernel(r);
            default: return  wasm_sin_kernel(r);
        }
    }
    return js_cos(x);
}
static inline void wasm_sincos(double x, double *out_s, double *out_c) {
    if (__builtin_expect(__builtin_fabs(x) < 1.0e7, 1)) {
        double dn = __builtin_rint(x * 0.63661977236758134308);
        int64_t n = (int64_t)dn;
        double r = ((x - dn * 1.57079632673412561417e+00) - dn * 6.07710050650619224932e-11) - dn * 2.02226624879595063154e-21;
        double s = wasm_sin_kernel(r), c = wasm_cos_kernel(r);
        switch ((int)(n & 3)) {
            case 0: *out_s =  s; *out_c =  c; return;
            case 1: *out_s =  c; *out_c = -s; return;
            case 2: *out_s = -s; *out_c = -c; return;
            default: *out_s = -c; *out_c =  s; return;
        }
    }
    *out_s = js_sin(x);
    *out_c = js_cos(x);
}
static inline double wasm_exp(double x) {
    if (__builtin_expect(x > -700.0 && x < 700.0, 1)) {
        double dn = __builtin_rint(x * 1.44269504088896340736);
        int64_t k = (int64_t)dn;
        double r = (x - dn * 0.693147180369123816490) - dn * 1.90821492927058770002e-10;
        double p = 1.0 + r * (1.0 + r * (0.5 + r * (0.16666666666666665741 + r * (
            0.041666666666666664354 + r * (0.0083333333333333332177 + r * (
            0.0013888888888888889419 + r * (0.00019841269841269841270 + r * (
            2.4801587301587301587e-5 + r * (2.7557319223985892511e-6 + r * (
            2.7557319223985892511e-7 + r * (2.5052108385441718775e-8 + r * (
            2.0876756987868098979e-9))))))))))));
        uint64_t bits = (uint64_t)(k + 1023) << 52;
        double scale;
        __builtin_memcpy(&scale, &bits, 8);
        return p * scale;
    }
    return js_pow(2.71828182845904523536, x);
}

static inline int check_addr(CpuState * __restrict c, uint32_t addr, uint32_t size) {
    /* Single unsigned range check catching null guard (< 0x1000), wraparound, and >= mem_limit */
    if (__builtin_expect((addr - 0x1000u) > (c->mem_limit - 0x1000u - size), 0)) {
        c->stop_reason = STOP_FAULT;
        c->fault_addr = addr;
        return 0;
    }
    return 1;
}

static inline uint8_t mem_r8(CpuState *c, uint32_t addr) {
    if (!check_addr(c, addr, 1)) return 0;
    return *(const uint8_t *)(uintptr_t)addr;
}

static inline uint16_t mem_r16(CpuState *c, uint32_t addr) {
    if (!check_addr(c, addr, 2)) return 0;
    uint16_t v;
    __builtin_memcpy(&v, (const void *)(uintptr_t)addr, 2);
    return v;
}

static inline uint32_t mem_r32(CpuState *c, uint32_t addr) {
    if (!check_addr(c, addr, 4)) return 0;
    uint32_t v;
    __builtin_memcpy(&v, (const void *)(uintptr_t)addr, 4);
    return v;
}

static inline uint64_t mem_r64(CpuState *c, uint32_t addr) {
    if (!check_addr(c, addr, 8)) return 0;
    uint64_t v;
    __builtin_memcpy(&v, (const void *)(uintptr_t)addr, 8);
    return v;
}

static inline float mem_rf32(CpuState *c, uint32_t addr) {
    if (!check_addr(c, addr, 4)) return 0.0f;
    float v;
    __builtin_memcpy(&v, (const void *)(uintptr_t)addr, 4);
    return v;
}

static inline double mem_rf64(CpuState *c, uint32_t addr) {
    if (!check_addr(c, addr, 8)) return 0.0;
    double v;
    __builtin_memcpy(&v, (const void *)(uintptr_t)addr, 8);
    return v;
}

static inline void mem_r128(CpuState *c, uint32_t addr, XmmReg *out) {
    if (!check_addr(c, addr, 16)) { out->u64[0] = 0; out->u64[1] = 0; return; }
    __builtin_memcpy(out, (const void *)(uintptr_t)addr, 16);
}

static inline void mem_w8(CpuState *c, uint32_t addr, uint8_t v) {
    if (!check_addr(c, addr, 1)) return;
    *(uint8_t *)(uintptr_t)addr = v;
}

static inline void mem_w16(CpuState *c, uint32_t addr, uint16_t v) {
    if (!check_addr(c, addr, 2)) return;
    __builtin_memcpy((void *)(uintptr_t)addr, &v, 2);
}

static inline void mem_w32(CpuState *c, uint32_t addr, uint32_t v) {
    if (!check_addr(c, addr, 4)) return;
    __builtin_memcpy((void *)(uintptr_t)addr, &v, 4);
}

static inline void mem_w64(CpuState *c, uint32_t addr, uint64_t v) {
    if (!check_addr(c, addr, 8)) return;
    __builtin_memcpy((void *)(uintptr_t)addr, &v, 8);
}

static inline void mem_wf32(CpuState *c, uint32_t addr, float v) {
    if (!check_addr(c, addr, 4)) return;
    __builtin_memcpy((void *)(uintptr_t)addr, &v, 4);
}

static inline void mem_wf64(CpuState *c, uint32_t addr, double v) {
    if (!check_addr(c, addr, 8)) return;
    __builtin_memcpy((void *)(uintptr_t)addr, &v, 8);
}

static inline void mem_w128(CpuState *c, uint32_t addr, const XmmReg *in) {
    if (!check_addr(c, addr, 16)) return;
    __builtin_memcpy((void *)(uintptr_t)addr, in, 16);
}

/* Fast fetch helpers advancing c->eip (instruction-start bounds checked once in x86_interp_loop) */
static inline uint8_t fetch8(CpuState * __restrict c) {
    uint32_t ip = c->eip;
    c->eip = ip + 1u;
    return *(const uint8_t *)(uintptr_t)ip;
}
static inline int8_t fetchs8(CpuState * __restrict c) { return (int8_t)fetch8(c); }
static inline uint16_t fetch16(CpuState * __restrict c) {
    uint32_t ip = c->eip;
    uint16_t v;
    __builtin_memcpy(&v, (const void *)(uintptr_t)ip, 2);
    c->eip = ip + 2u;
    return v;
}
static inline uint32_t fetch32(CpuState * __restrict c) {
    uint32_t ip = c->eip;
    uint32_t v;
    __builtin_memcpy(&v, (const void *)(uintptr_t)ip, 4);
    c->eip = ip + 4u;
    return v;
}

/* Stack helpers */
static inline void push32(CpuState *c, uint32_t v) {
    c->gpr[REG_ESP] -= 4;
    mem_w32(c, c->gpr[REG_ESP], v);
}
static inline uint32_t pop32(CpuState *c) {
    uint32_t v = mem_r32(c, c->gpr[REG_ESP]);
    c->gpr[REG_ESP] += 4;
    return v;
}
static inline void push16(CpuState *c, uint16_t v) {
    c->gpr[REG_ESP] -= 2;
    mem_w16(c, c->gpr[REG_ESP], v);
}
static inline uint16_t pop16(CpuState *c) {
    uint16_t v = mem_r16(c, c->gpr[REG_ESP]);
    c->gpr[REG_ESP] += 2;
    return v;
}

/* Register 8/16/32 accessors */
static inline uint8_t get_r8(const CpuState *c, int r) {
    if (r < 4) return (uint8_t)(c->gpr[r] & 0xFFu);
    return (uint8_t)((c->gpr[r - 4] >> 8) & 0xFFu);
}
static inline void set_r8(CpuState *c, int r, uint8_t v) {
    if (r < 4) c->gpr[r] = (c->gpr[r] & 0xFFFFFF00u) | (uint32_t)v;
    else       c->gpr[r - 4] = (c->gpr[r - 4] & 0xFFFF00FFu) | ((uint32_t)v << 8);
}
static inline uint16_t get_r16(const CpuState *c, int r) {
    return (uint16_t)(c->gpr[r] & 0xFFFFu);
}
static inline void set_r16(CpuState *c, int r, uint16_t v) {
    c->gpr[r] = (c->gpr[r] & 0xFFFF0000u) | (uint32_t)v;
}

/* Parity lookup (1 if even number of 1-bits in low byte) */
static inline uint32_t parity8(uint8_t v) {
    v ^= v >> 4;
    v ^= v >> 2;
    v ^= v >> 1;
    return (v & 1u) ? 0u : PF_MASK;
}

static inline void set_flags_logic8(CpuState *c, uint8_t r) {
    uint32_t f = c->eflags & ~(CF_MASK | OF_MASK | SF_MASK | ZF_MASK | PF_MASK | AF_MASK);
    if (r == 0) f |= ZF_MASK;
    if (r & 0x80u) f |= SF_MASK;
    f |= parity8(r);
    c->eflags = f;
}
static inline void set_flags_logic16(CpuState *c, uint16_t r) {
    uint32_t f = c->eflags & ~(CF_MASK | OF_MASK | SF_MASK | ZF_MASK | PF_MASK | AF_MASK);
    if (r == 0) f |= ZF_MASK;
    if (r & 0x8000u) f |= SF_MASK;
    f |= parity8((uint8_t)r);
    c->eflags = f;
}
static inline void set_flags_logic32(CpuState *c, uint32_t r) {
    uint32_t f = c->eflags & ~(CF_MASK | OF_MASK | SF_MASK | ZF_MASK | PF_MASK | AF_MASK);
    if (r == 0) f |= ZF_MASK;
    if (r & 0x80000000u) f |= SF_MASK;
    f |= parity8((uint8_t)r);
    c->eflags = f;
}

static inline uint8_t alu_add8(CpuState *c, uint8_t a, uint8_t b, uint32_t cin) {
    uint32_t res = (uint32_t)a + (uint32_t)b + cin;
    uint8_t r = (uint8_t)res;
    uint32_t f = c->eflags & ~(CF_MASK | OF_MASK | SF_MASK | ZF_MASK | PF_MASK | AF_MASK);
    if (res > 0xFFu) f |= CF_MASK;
    if (r == 0) f |= ZF_MASK;
    if (r & 0x80u) f |= SF_MASK;
    if ((~(a ^ b) & (a ^ r)) & 0x80u) f |= OF_MASK;
    if (((a ^ b ^ r) & 0x10u)) f |= AF_MASK;
    f |= parity8(r);
    c->eflags = f;
    return r;
}
static inline uint16_t alu_add16(CpuState *c, uint16_t a, uint16_t b, uint32_t cin) {
    uint32_t res = (uint32_t)a + (uint32_t)b + cin;
    uint16_t r = (uint16_t)res;
    uint32_t f = c->eflags & ~(CF_MASK | OF_MASK | SF_MASK | ZF_MASK | PF_MASK | AF_MASK);
    if (res > 0xFFFFu) f |= CF_MASK;
    if (r == 0) f |= ZF_MASK;
    if (r & 0x8000u) f |= SF_MASK;
    if ((~(a ^ b) & (a ^ r)) & 0x8000u) f |= OF_MASK;
    if (((a ^ b ^ r) & 0x10u)) f |= AF_MASK;
    f |= parity8((uint8_t)r);
    c->eflags = f;
    return r;
}
static inline uint32_t alu_add32(CpuState *c, uint32_t a, uint32_t b, uint32_t cin) {
    uint64_t res = (uint64_t)a + (uint64_t)b + (uint64_t)cin;
    uint32_t r = (uint32_t)res;
    uint32_t f = c->eflags & ~(CF_MASK | OF_MASK | SF_MASK | ZF_MASK | PF_MASK | AF_MASK);
    if (res > 0xFFFFFFFFull) f |= CF_MASK;
    if (r == 0) f |= ZF_MASK;
    if (r & 0x80000000u) f |= SF_MASK;
    if ((~(a ^ b) & (a ^ r)) & 0x80000000u) f |= OF_MASK;
    if (((a ^ b ^ r) & 0x10u)) f |= AF_MASK;
    f |= parity8((uint8_t)r);
    c->eflags = f;
    return r;
}

static inline uint8_t alu_sub8(CpuState *c, uint8_t a, uint8_t b, uint32_t bin) {
    uint32_t res = (uint32_t)a - (uint32_t)b - bin;
    uint8_t r = (uint8_t)res;
    uint32_t f = c->eflags & ~(CF_MASK | OF_MASK | SF_MASK | ZF_MASK | PF_MASK | AF_MASK);
    if ((uint32_t)a < (uint32_t)b + bin) f |= CF_MASK;
    if (r == 0) f |= ZF_MASK;
    if (r & 0x80u) f |= SF_MASK;
    if (((a ^ b) & (a ^ r)) & 0x80u) f |= OF_MASK;
    if (((a ^ b ^ r) & 0x10u)) f |= AF_MASK;
    f |= parity8(r);
    c->eflags = f;
    return r;
}
static inline uint16_t alu_sub16(CpuState *c, uint16_t a, uint16_t b, uint32_t bin) {
    uint32_t res = (uint32_t)a - (uint32_t)b - bin;
    uint16_t r = (uint16_t)res;
    uint32_t f = c->eflags & ~(CF_MASK | OF_MASK | SF_MASK | ZF_MASK | PF_MASK | AF_MASK);
    if ((uint32_t)a < (uint32_t)b + bin) f |= CF_MASK;
    if (r == 0) f |= ZF_MASK;
    if (r & 0x8000u) f |= SF_MASK;
    if (((a ^ b) & (a ^ r)) & 0x8000u) f |= OF_MASK;
    if (((a ^ b ^ r) & 0x10u)) f |= AF_MASK;
    f |= parity8((uint8_t)r);
    c->eflags = f;
    return r;
}
static inline uint32_t alu_sub32(CpuState *c, uint32_t a, uint32_t b, uint32_t bin) {
    uint64_t sub = (uint64_t)b + (uint64_t)bin;
    uint32_t r = (uint32_t)((uint64_t)a - sub);
    uint32_t f = c->eflags & ~(CF_MASK | OF_MASK | SF_MASK | ZF_MASK | PF_MASK | AF_MASK);
    if ((uint64_t)a < sub) f |= CF_MASK;
    if (r == 0) f |= ZF_MASK;
    if (r & 0x80000000u) f |= SF_MASK;
    if (((a ^ b) & (a ^ r)) & 0x80000000u) f |= OF_MASK;
    if (((a ^ b ^ r) & 0x10u)) f |= AF_MASK;
    f |= parity8((uint8_t)r);
    c->eflags = f;
    return r;
}

static inline int eval_cc(const CpuState *c, int cc) {
    uint32_t f = c->eflags;
    int cf = (f & CF_MASK) != 0;
    int pf = (f & PF_MASK) != 0;
    int zf = (f & ZF_MASK) != 0;
    int sf = (f & SF_MASK) != 0;
    int of = (f & OF_MASK) != 0;
    switch (cc & 0xF) {
        case 0x0: return of;
        case 0x1: return !of;
        case 0x2: return cf;
        case 0x3: return !cf;
        case 0x4: return zf;
        case 0x5: return !zf;
        case 0x6: return cf || zf;
        case 0x7: return !cf && !zf;
        case 0x8: return sf;
        case 0x9: return !sf;
        case 0xA: return pf;
        case 0xB: return !pf;
        case 0xC: return sf != of;
        case 0xD: return sf == of;
        case 0xE: return zf || (sf != of);
        case 0xF: return !zf && (sf == of);
    }
    return 0;
}

/* Decoded ModRM operand */
typedef struct {
    int is_reg;
    int reg;
    int rm;
    uint32_t addr;
} ModRM;

static inline ModRM decode_modrm(CpuState *c, uint32_t seg_base) {
    uint8_t b = fetch8(c);
    int mod = (b >> 6) & 3;
    int reg = (b >> 3) & 7;
    int rm  = b & 7;
    ModRM m;
    m.reg = reg;
    m.rm = rm;
    if (mod == 3) {
        m.is_reg = 1;
        m.addr = 0;
        return m;
    }
    m.is_reg = 0;
    uint32_t ea = 0;
    if (rm == 4) {
        uint8_t sib = fetch8(c);
        int scale = (sib >> 6) & 3;
        int idx   = (sib >> 3) & 7;
        int base  = sib & 7;
        if (base == 5 && mod == 0) {
            ea = fetch32(c);
        } else {
            ea = c->gpr[base];
        }
        if (idx != 4) {
            ea += c->gpr[idx] << scale;
        }
    } else if (mod == 0 && rm == 5) {
        ea = fetch32(c);
    } else {
        ea = c->gpr[rm];
    }
    if (mod == 1) {
        ea += (uint32_t)(int32_t)fetchs8(c);
    } else if (mod == 2) {
        ea += fetch32(c);
    }
    m.addr = ea + seg_base;
    return m;
}

static inline uint8_t read_rm8(CpuState *c, const ModRM *m) {
    return m->is_reg ? get_r8(c, m->rm) : mem_r8(c, m->addr);
}
static inline void write_rm8(CpuState *c, const ModRM *m, uint8_t v) {
    if (m->is_reg) set_r8(c, m->rm, v); else mem_w8(c, m->addr, v);
}
static inline uint16_t read_rm16(CpuState *c, const ModRM *m) {
    return m->is_reg ? get_r16(c, m->rm) : mem_r16(c, m->addr);
}
static inline void write_rm16(CpuState *c, const ModRM *m, uint16_t v) {
    if (m->is_reg) set_r16(c, m->rm, v); else mem_w16(c, m->addr, v);
}
static inline uint32_t read_rm32(CpuState *c, const ModRM *m) {
    return m->is_reg ? c->gpr[m->rm] : mem_r32(c, m->addr);
}
static inline void write_rm32(CpuState *c, const ModRM *m, uint32_t v) {
    if (m->is_reg) c->gpr[m->rm] = v; else mem_w32(c, m->addr, v);
}

#endif
