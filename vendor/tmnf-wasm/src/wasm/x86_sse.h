#ifndef X86_SSE_H
#define X86_SSE_H

#include "x86_mem.h"

/* Helper to read 128-bit XMM or mem128 */
static inline XmmReg read_xmm_rm128(CpuState *c, const ModRM *m) {
    XmmReg r;
    if (m->is_reg) r = c->xmm[m->rm];
    else mem_r128(c, m->addr, &r);
    return r;
}

static inline float read_xmm_rm32(CpuState *c, const ModRM *m) {
    return m->is_reg ? c->xmm[m->rm].f32[0] : mem_rf32(c, m->addr);
}

static inline double read_xmm_rm64(CpuState *c, const ModRM *m) {
    return m->is_reg ? c->xmm[m->rm].f64[0] : mem_rf64(c, m->addr);
}

static inline uint32_t sse_cmp_f32(float a, float b, uint8_t pred) {
    int res = 0;
    int unord = __builtin_isnan(a) || __builtin_isnan(b);
    switch (pred & 7) {
        case 0: res = !unord && a == b; break;
        case 1: res = !unord && a < b; break;
        case 2: res = !unord && a <= b; break;
        case 3: res = unord; break;
        case 4: res = unord || a != b; break;
        case 5: res = unord || !(a < b); break;
        case 6: res = unord || !(a <= b); break;
        case 7: res = !unord; break;
    }
    return res ? 0xFFFFFFFFu : 0u;
}

static inline uint64_t sse_cmp_f64(double a, double b, uint8_t pred) {
    int res = 0;
    int unord = __builtin_isnan(a) || __builtin_isnan(b);
    switch (pred & 7) {
        case 0: res = !unord && a == b; break;
        case 1: res = !unord && a < b; break;
        case 2: res = !unord && a <= b; break;
        case 3: res = unord; break;
        case 4: res = unord || a != b; break;
        case 5: res = unord || !(a < b); break;
        case 6: res = unord || !(a <= b); break;
        case 7: res = !unord; break;
    }
    return res ? 0xFFFFFFFFFFFFFFFFull : 0ull;
}

static inline int32_t sse_round_f32(const CpuState *c, float x) {
    uint32_t rc = (c->mxcsr >> 13) & 3u;
    switch (rc) {
        case 0: return (int32_t)__builtin_rintf(x);
        case 1: return (int32_t)__builtin_floorf(x);
        case 2: return (int32_t)__builtin_ceilf(x);
        case 3: return (int32_t)__builtin_truncf(x);
    }
    return (int32_t)__builtin_rintf(x);
}

static inline int32_t sse_round_f64(const CpuState *c, double x) {
    uint32_t rc = (c->mxcsr >> 13) & 3u;
    switch (rc) {
        case 0: return (int32_t)__builtin_rint(x);
        case 1: return (int32_t)__builtin_floor(x);
        case 2: return (int32_t)__builtin_ceil(x);
        case 3: return (int32_t)__builtin_trunc(x);
    }
    return (int32_t)__builtin_rint(x);
}

/* prefix_simd: 0 = none, 1 = 0x66, 2 = 0xF3, 3 = 0xF2 */
static int exec_sse(CpuState *c, uint8_t op2, int prefix_simd, uint32_t seg_base) {
    switch (op2) {
    /* MOVUPS / MOVUPD / MOVSS / MOVSD */
    case 0x10: {
        ModRM m = decode_modrm(c, seg_base);
        if (prefix_simd == 2) { /* MOVSS xmm, xmm/m32 */
            if (m.is_reg) {
                c->xmm[m.reg].f32[0] = c->xmm[m.rm].f32[0];
            } else {
                c->xmm[m.reg].u64[0] = 0; c->xmm[m.reg].u64[1] = 0;
                c->xmm[m.reg].f32[0] = mem_rf32(c, m.addr);
            }
        } else if (prefix_simd == 3) { /* MOVSD xmm, xmm/m64 */
            if (m.is_reg) {
                c->xmm[m.reg].f64[0] = c->xmm[m.rm].f64[0];
            } else {
                c->xmm[m.reg].u64[1] = 0;
                c->xmm[m.reg].f64[0] = mem_rf64(c, m.addr);
            }
        } else { /* MOVUPS / MOVUPD */
            c->xmm[m.reg] = read_xmm_rm128(c, &m);
        }
        return 1;
    }
    case 0x11: {
        ModRM m = decode_modrm(c, seg_base);
        if (prefix_simd == 2) { /* MOVSS xmm/m32, xmm */
            if (m.is_reg) c->xmm[m.rm].f32[0] = c->xmm[m.reg].f32[0];
            else mem_wf32(c, m.addr, c->xmm[m.reg].f32[0]);
        } else if (prefix_simd == 3) { /* MOVSD xmm/m64, xmm */
            if (m.is_reg) c->xmm[m.rm].f64[0] = c->xmm[m.reg].f64[0];
            else mem_wf64(c, m.addr, c->xmm[m.reg].f64[0]);
        } else {
            if (m.is_reg) c->xmm[m.rm] = c->xmm[m.reg];
            else mem_w128(c, m.addr, &c->xmm[m.reg]);
        }
        return 1;
    }
    case 0x12: { /* MOVLPS / MOVHLPS / MOVLPD / MOVDDUP / MOVSLDUP */
        ModRM m = decode_modrm(c, seg_base);
        if (prefix_simd == 0) {
            if (m.is_reg) c->xmm[m.reg].u64[0] = c->xmm[m.rm].u64[1];
            else c->xmm[m.reg].u64[0] = mem_r64(c, m.addr);
        } else if (prefix_simd == 1) {
            c->xmm[m.reg].u64[0] = m.is_reg ? c->xmm[m.rm].u64[0] : mem_r64(c, m.addr);
        } else if (prefix_simd == 3) {
            double v = read_xmm_rm64(c, &m);
            c->xmm[m.reg].f64[0] = v; c->xmm[m.reg].f64[1] = v;
        } else if (prefix_simd == 2) {
            XmmReg s = read_xmm_rm128(c, &m);
            c->xmm[m.reg].f32[0] = s.f32[0]; c->xmm[m.reg].f32[1] = s.f32[0];
            c->xmm[m.reg].f32[2] = s.f32[2]; c->xmm[m.reg].f32[3] = s.f32[2];
        }
        return 1;
    }
    case 0x13: { /* MOVLPS / MOVLPD m64, xmm */
        ModRM m = decode_modrm(c, seg_base);
        mem_w64(c, m.addr, c->xmm[m.reg].u64[0]);
        return 1;
    }
    case 0x14: { /* UNPCKLPS / UNPCKLPD */
        ModRM m = decode_modrm(c, seg_base);
        XmmReg s = read_xmm_rm128(c, &m);
        XmmReg d = c->xmm[m.reg];
        if (prefix_simd == 1) {
            c->xmm[m.reg].f64[0] = d.f64[0]; c->xmm[m.reg].f64[1] = s.f64[0];
        } else {
            c->xmm[m.reg].f32[0] = d.f32[0]; c->xmm[m.reg].f32[1] = s.f32[0];
            c->xmm[m.reg].f32[2] = d.f32[1]; c->xmm[m.reg].f32[3] = s.f32[1];
        }
        return 1;
    }
    case 0x15: { /* UNPCKHPS / UNPCKHPD */
        ModRM m = decode_modrm(c, seg_base);
        XmmReg s = read_xmm_rm128(c, &m);
        XmmReg d = c->xmm[m.reg];
        if (prefix_simd == 1) {
            c->xmm[m.reg].f64[0] = d.f64[1]; c->xmm[m.reg].f64[1] = s.f64[1];
        } else {
            c->xmm[m.reg].f32[0] = d.f32[2]; c->xmm[m.reg].f32[1] = s.f32[2];
            c->xmm[m.reg].f32[2] = d.f32[3]; c->xmm[m.reg].f32[3] = s.f32[3];
        }
        return 1;
    }
    case 0x16: { /* MOVHPS / MOVLHPS / MOVHPD */
        ModRM m = decode_modrm(c, seg_base);
        if (m.is_reg) c->xmm[m.reg].u64[1] = c->xmm[m.rm].u64[0];
        else c->xmm[m.reg].u64[1] = mem_r64(c, m.addr);
        return 1;
    }
    case 0x17: { /* MOVHPS / MOVHPD m64, xmm */
        ModRM m = decode_modrm(c, seg_base);
        mem_w64(c, m.addr, c->xmm[m.reg].u64[1]);
        return 1;
    }

    /* MOVAPS / MOVAPD */
    case 0x28: {
        ModRM m = decode_modrm(c, seg_base);
        c->xmm[m.reg] = read_xmm_rm128(c, &m);
        return 1;
    }
    case 0x29: {
        ModRM m = decode_modrm(c, seg_base);
        if (m.is_reg) c->xmm[m.rm] = c->xmm[m.reg];
        else mem_w128(c, m.addr, &c->xmm[m.reg]);
        return 1;
    }
    case 0x2A: { /* CVTSI2SS / CVTSI2SD / CVTPI2PS / CVTPI2PD */
        ModRM m = decode_modrm(c, seg_base);
        if (prefix_simd == 2) {
            c->xmm[m.reg].f32[0] = (float)(int32_t)read_rm32(c, &m);
        } else if (prefix_simd == 3) {
            c->xmm[m.reg].f64[0] = (double)(int32_t)read_rm32(c, &m);
        } else {
            uint64_t v = m.is_reg ? c->mmx[m.rm] : mem_r64(c, m.addr);
            int32_t lo = (int32_t)(v & 0xFFFFFFFFu);
            int32_t hi = (int32_t)(v >> 32);
            if (prefix_simd == 1) {
                c->xmm[m.reg].f64[0] = (double)lo; c->xmm[m.reg].f64[1] = (double)hi;
            } else {
                c->xmm[m.reg].f32[0] = (float)lo; c->xmm[m.reg].f32[1] = (float)hi;
            }
        }
        return 1;
    }
    case 0x2B: { /* MOVNTPS / MOVNTPD */
        ModRM m = decode_modrm(c, seg_base);
        mem_w128(c, m.addr, &c->xmm[m.reg]);
        return 1;
    }
    case 0x2C: { /* CVTTSS2SI / CVTTSD2SI */
        ModRM m = decode_modrm(c, seg_base);
        if (prefix_simd == 2) c->gpr[m.reg] = (uint32_t)(int32_t)__builtin_truncf(read_xmm_rm32(c, &m));
        else if (prefix_simd == 3) c->gpr[m.reg] = (uint32_t)(int32_t)__builtin_trunc(read_xmm_rm64(c, &m));
        else return 0;
        return 1;
    }
    case 0x2D: { /* CVTSS2SI / CVTSD2SI */
        ModRM m = decode_modrm(c, seg_base);
        if (prefix_simd == 2) c->gpr[m.reg] = (uint32_t)sse_round_f32(c, read_xmm_rm32(c, &m));
        else if (prefix_simd == 3) c->gpr[m.reg] = (uint32_t)sse_round_f64(c, read_xmm_rm64(c, &m));
        else return 0;
        return 1;
    }
    case 0x2E: /* UCOMISS / UCOMISD */
    case 0x2F: { /* COMISS / COMISD */
        ModRM m = decode_modrm(c, seg_base);
        double a, b;
        if (prefix_simd == 1) { a = c->xmm[m.reg].f64[0]; b = read_xmm_rm64(c, &m); }
        else                  { a = (double)c->xmm[m.reg].f32[0]; b = (double)read_xmm_rm32(c, &m); }
        uint32_t f = c->eflags & ~(ZF_MASK | PF_MASK | CF_MASK | OF_MASK | SF_MASK | AF_MASK);
        if (__builtin_isnan(a) || __builtin_isnan(b)) f |= ZF_MASK | PF_MASK | CF_MASK;
        else if (a < b) f |= CF_MASK;
        else if (a == b) f |= ZF_MASK;
        c->eflags = f;
        return 1;
    }

    case 0x50: { /* MOVMSKPS / MOVMSKPD */
        ModRM m = decode_modrm(c, seg_base);
        uint32_t mask = 0;
        if (prefix_simd == 1) {
            if (c->xmm[m.rm].u64[0] >> 63) mask |= 1;
            if (c->xmm[m.rm].u64[1] >> 63) mask |= 2;
        } else {
            for (int i = 0; i < 4; i++) if (c->xmm[m.rm].u32[i] >> 31) mask |= (1u << i);
        }
        c->gpr[m.reg] = mask;
        return 1;
    }
    case 0x51: { /* SQRTPS/PD/SS/SD */
        ModRM m = decode_modrm(c, seg_base);
        if (prefix_simd == 2) c->xmm[m.reg].f32[0] = __builtin_sqrtf(read_xmm_rm32(c, &m));
        else if (prefix_simd == 3) c->xmm[m.reg].f64[0] = __builtin_sqrt(read_xmm_rm64(c, &m));
        else if (prefix_simd == 1) {
            XmmReg s = read_xmm_rm128(c, &m);
            c->xmm[m.reg].f64[0] = __builtin_sqrt(s.f64[0]);
            c->xmm[m.reg].f64[1] = __builtin_sqrt(s.f64[1]);
        } else {
            XmmReg s = read_xmm_rm128(c, &m);
            for (int i = 0; i < 4; i++) c->xmm[m.reg].f32[i] = __builtin_sqrtf(s.f32[i]);
        }
        return 1;
    }
    case 0x52: { /* RSQRTPS / RSQRTSS */
        ModRM m = decode_modrm(c, seg_base);
        if (prefix_simd == 2) c->xmm[m.reg].f32[0] = 1.0f / __builtin_sqrtf(read_xmm_rm32(c, &m));
        else {
            XmmReg s = read_xmm_rm128(c, &m);
            for (int i = 0; i < 4; i++) c->xmm[m.reg].f32[i] = 1.0f / __builtin_sqrtf(s.f32[i]);
        }
        return 1;
    }
    case 0x53: { /* RCPPS / RCPSS */
        ModRM m = decode_modrm(c, seg_base);
        if (prefix_simd == 2) c->xmm[m.reg].f32[0] = 1.0f / read_xmm_rm32(c, &m);
        else {
            XmmReg s = read_xmm_rm128(c, &m);
            for (int i = 0; i < 4; i++) c->xmm[m.reg].f32[i] = 1.0f / s.f32[i];
        }
        return 1;
    }
    case 0x54: { /* ANDPS / ANDPD */
        ModRM m = decode_modrm(c, seg_base);
        XmmReg s = read_xmm_rm128(c, &m);
        c->xmm[m.reg].u64[0] &= s.u64[0]; c->xmm[m.reg].u64[1] &= s.u64[1];
        return 1;
    }
    case 0x55: { /* ANDNPS / ANDNPD */
        ModRM m = decode_modrm(c, seg_base);
        XmmReg s = read_xmm_rm128(c, &m);
        c->xmm[m.reg].u64[0] = (~c->xmm[m.reg].u64[0]) & s.u64[0];
        c->xmm[m.reg].u64[1] = (~c->xmm[m.reg].u64[1]) & s.u64[1];
        return 1;
    }
    case 0x56: { /* ORPS / ORPD */
        ModRM m = decode_modrm(c, seg_base);
        XmmReg s = read_xmm_rm128(c, &m);
        c->xmm[m.reg].u64[0] |= s.u64[0]; c->xmm[m.reg].u64[1] |= s.u64[1];
        return 1;
    }
    case 0x57: { /* XORPS / XORPD */
        ModRM m = decode_modrm(c, seg_base);
        XmmReg s = read_xmm_rm128(c, &m);
        c->xmm[m.reg].u64[0] ^= s.u64[0]; c->xmm[m.reg].u64[1] ^= s.u64[1];
        return 1;
    }
    case 0x58: case 0x59: case 0x5C: case 0x5D: case 0x5E: case 0x5F: {
        /* ADD/MUL/SUB/MIN/DIV/MAX PS/PD/SS/SD */
        ModRM m = decode_modrm(c, seg_base);
        if (prefix_simd == 2) {
            float a = c->xmm[m.reg].f32[0], b = read_xmm_rm32(c, &m), r = a;
            if (op2 == 0x58) r = a + b;
            else if (op2 == 0x59) r = a * b;
            else if (op2 == 0x5C) r = a - b;
            else if (op2 == 0x5D) r = (a < b) ? a : b;
            else if (op2 == 0x5E) r = a / b;
            else if (op2 == 0x5F) r = (a > b) ? a : b;
            c->xmm[m.reg].f32[0] = r;
        } else if (prefix_simd == 3) {
            double a = c->xmm[m.reg].f64[0], b = read_xmm_rm64(c, &m), r = a;
            if (op2 == 0x58) r = a + b;
            else if (op2 == 0x59) r = a * b;
            else if (op2 == 0x5C) r = a - b;
            else if (op2 == 0x5D) r = (a < b) ? a : b;
            else if (op2 == 0x5E) r = a / b;
            else if (op2 == 0x5F) r = (a > b) ? a : b;
            c->xmm[m.reg].f64[0] = r;
        } else if (prefix_simd == 1) {
            XmmReg s = read_xmm_rm128(c, &m);
            for (int i = 0; i < 2; i++) {
                double a = c->xmm[m.reg].f64[i], b = s.f64[i], r = a;
                if (op2 == 0x58) r = a + b;
                else if (op2 == 0x59) r = a * b;
                else if (op2 == 0x5C) r = a - b;
                else if (op2 == 0x5D) r = (a < b) ? a : b;
                else if (op2 == 0x5E) r = a / b;
                else if (op2 == 0x5F) r = (a > b) ? a : b;
                c->xmm[m.reg].f64[i] = r;
            }
        } else {
            XmmReg s = read_xmm_rm128(c, &m);
            for (int i = 0; i < 4; i++) {
                float a = c->xmm[m.reg].f32[i], b = s.f32[i], r = a;
                if (op2 == 0x58) r = a + b;
                else if (op2 == 0x59) r = a * b;
                else if (op2 == 0x5C) r = a - b;
                else if (op2 == 0x5D) r = (a < b) ? a : b;
                else if (op2 == 0x5E) r = a / b;
                else if (op2 == 0x5F) r = (a > b) ? a : b;
                c->xmm[m.reg].f32[i] = r;
            }
        }
        return 1;
    }
    case 0x5A: { /* CVTPS2PD / CVTPD2PS / CVTSS2SD / CVTSD2SS */
        ModRM m = decode_modrm(c, seg_base);
        if (prefix_simd == 2) c->xmm[m.reg].f64[0] = (double)read_xmm_rm32(c, &m);
        else if (prefix_simd == 3) c->xmm[m.reg].f32[0] = (float)read_xmm_rm64(c, &m);
        else if (prefix_simd == 1) {
            XmmReg s = read_xmm_rm128(c, &m);
            c->xmm[m.reg].f32[0] = (float)s.f64[0];
            c->xmm[m.reg].f32[1] = (float)s.f64[1];
            c->xmm[m.reg].u64[1] = 0;
        } else {
            uint64_t raw = m.is_reg ? c->xmm[m.rm].u64[0] : mem_r64(c, m.addr);
            float f0, f1;
            uint32_t u0 = (uint32_t)raw, u1 = (uint32_t)(raw >> 32);
            __builtin_memcpy(&f0, &u0, 4); __builtin_memcpy(&f1, &u1, 4);
            c->xmm[m.reg].f64[0] = (double)f0;
            c->xmm[m.reg].f64[1] = (double)f1;
        }
        return 1;
    }
    case 0x5B: { /* CVTDQ2PS / CVTPS2DQ / CVTTPS2DQ */
        ModRM m = decode_modrm(c, seg_base);
        XmmReg s = read_xmm_rm128(c, &m);
        if (prefix_simd == 0) {
            for (int i = 0; i < 4; i++) c->xmm[m.reg].f32[i] = (float)s.i32[i];
        } else if (prefix_simd == 1) {
            for (int i = 0; i < 4; i++) c->xmm[m.reg].i32[i] = sse_round_f32(c, s.f32[i]);
        } else if (prefix_simd == 2) {
            for (int i = 0; i < 4; i++) c->xmm[m.reg].i32[i] = (int32_t)__builtin_truncf(s.f32[i]);
        }
        return 1;
    }

    /* Packed integer & MOVD/MOVQ/MOVDQA/MOVDQU/PSHUFD/PXOR/POR/PAND */
    case 0x6E: { /* MOVD xmm/mm, r/m32 */
        ModRM m = decode_modrm(c, seg_base);
        uint32_t v = read_rm32(c, &m);
        if (prefix_simd == 1) {
            c->xmm[m.reg].u64[0] = (uint64_t)v;
            c->xmm[m.reg].u64[1] = 0;
        } else {
            c->mmx[m.reg] = (uint64_t)v;
        }
        return 1;
    }
    case 0x7E: { /* MOVD r/m32, xmm/mm  OR  F3: MOVQ xmm, xmm/m64 */
        ModRM m = decode_modrm(c, seg_base);
        if (prefix_simd == 2) {
            uint64_t v = m.is_reg ? c->xmm[m.rm].u64[0] : mem_r64(c, m.addr);
            c->xmm[m.reg].u64[0] = v; c->xmm[m.reg].u64[1] = 0;
        } else if (prefix_simd == 1) {
            write_rm32(c, &m, c->xmm[m.reg].u32[0]);
        } else {
            write_rm32(c, &m, (uint32_t)c->mmx[m.reg]);
        }
        return 1;
    }
    case 0x6F: { /* MOVDQA / MOVDQU / MOVQ mm */
        ModRM m = decode_modrm(c, seg_base);
        if (prefix_simd == 1 || prefix_simd == 2) {
            c->xmm[m.reg] = read_xmm_rm128(c, &m);
        } else {
            c->mmx[m.reg] = m.is_reg ? c->mmx[m.rm] : mem_r64(c, m.addr);
        }
        return 1;
    }
    case 0x7F: { /* MOVDQA / MOVDQU / MOVQ mm store */
        ModRM m = decode_modrm(c, seg_base);
        if (prefix_simd == 1 || prefix_simd == 2) {
            if (m.is_reg) c->xmm[m.rm] = c->xmm[m.reg];
            else mem_w128(c, m.addr, &c->xmm[m.reg]);
        } else {
            if (m.is_reg) c->mmx[m.rm] = c->mmx[m.reg];
            else mem_w64(c, m.addr, c->mmx[m.reg]);
        }
        return 1;
    }
    case 0xD6: { /* 66: MOVQ xmm/m64, xmm */
        ModRM m = decode_modrm(c, seg_base);
        if (prefix_simd == 1) {
            if (m.is_reg) { c->xmm[m.rm].u64[0] = c->xmm[m.reg].u64[0]; c->xmm[m.rm].u64[1] = 0; }
            else mem_w64(c, m.addr, c->xmm[m.reg].u64[0]);
            return 1;
        }
        return 0;
    }
    case 0x70: { /* PSHUFD / PSHUFHW / PSHUFLW */
        ModRM m = decode_modrm(c, seg_base);
        uint8_t imm = fetch8(c);
        XmmReg s = read_xmm_rm128(c, &m);
        if (prefix_simd == 1) {
            for (int i = 0; i < 4; i++) c->xmm[m.reg].u32[i] = s.u32[(imm >> (i * 2)) & 3];
        } else if (prefix_simd == 2) {
            c->xmm[m.reg].u64[0] = s.u64[0];
            for (int i = 0; i < 4; i++) c->xmm[m.reg].u16[4 + i] = s.u16[4 + ((imm >> (i * 2)) & 3)];
        } else if (prefix_simd == 3) {
            c->xmm[m.reg].u64[1] = s.u64[1];
            for (int i = 0; i < 4; i++) c->xmm[m.reg].u16[i] = s.u16[(imm >> (i * 2)) & 3];
        } else {
            uint64_t mv = m.is_reg ? c->mmx[m.rm] : mem_r64(c, m.addr);
            uint16_t w[4] = { (uint16_t)mv, (uint16_t)(mv>>16), (uint16_t)(mv>>32), (uint16_t)(mv>>48) };
            uint64_t res = 0;
            for (int i = 0; i < 4; i++) res |= ((uint64_t)w[(imm >> (i * 2)) & 3]) << (i * 16);
            c->mmx[m.reg] = res;
        }
        return 1;
    }
    case 0x77: /* EMMS */
        c->fpu_tw = 0xFFFFu;
        return 1;

    case 0xC2: { /* CMPPS/PD/SS/SD */
        ModRM m = decode_modrm(c, seg_base);
        uint8_t pred = fetch8(c);
        if (prefix_simd == 2) {
            c->xmm[m.reg].u32[0] = sse_cmp_f32(c->xmm[m.reg].f32[0], read_xmm_rm32(c, &m), pred);
        } else if (prefix_simd == 3) {
            c->xmm[m.reg].u64[0] = sse_cmp_f64(c->xmm[m.reg].f64[0], read_xmm_rm64(c, &m), pred);
        } else if (prefix_simd == 1) {
            XmmReg s = read_xmm_rm128(c, &m);
            c->xmm[m.reg].u64[0] = sse_cmp_f64(c->xmm[m.reg].f64[0], s.f64[0], pred);
            c->xmm[m.reg].u64[1] = sse_cmp_f64(c->xmm[m.reg].f64[1], s.f64[1], pred);
        } else {
            XmmReg s = read_xmm_rm128(c, &m);
            for (int i = 0; i < 4; i++) c->xmm[m.reg].u32[i] = sse_cmp_f32(c->xmm[m.reg].f32[i], s.f32[i], pred);
        }
        return 1;
    }
    case 0xC6: { /* SHUFPS / SHUFPD */
        ModRM m = decode_modrm(c, seg_base);
        uint8_t imm = fetch8(c);
        XmmReg s = read_xmm_rm128(c, &m);
        XmmReg d = c->xmm[m.reg];
        if (prefix_simd == 1) {
            c->xmm[m.reg].f64[0] = d.f64[imm & 1];
            c->xmm[m.reg].f64[1] = s.f64[(imm >> 1) & 1];
        } else {
            c->xmm[m.reg].f32[0] = d.f32[imm & 3];
            c->xmm[m.reg].f32[1] = d.f32[(imm >> 2) & 3];
            c->xmm[m.reg].f32[2] = s.f32[(imm >> 4) & 3];
            c->xmm[m.reg].f32[3] = s.f32[(imm >> 6) & 3];
        }
        return 1;
    }

    case 0xD4: case 0xDB: case 0xDF: case 0xEB: case 0xEF: case 0xF4:
    case 0xFC: case 0xFD: case 0xFE: case 0xF8: case 0xF9: case 0xFA: case 0xFB:
    case 0x74: case 0x75: case 0x76: case 0x64: case 0x65: case 0x66:
    case 0x60: case 0x61: case 0x62: case 0x68: case 0x69: case 0x6A:
    case 0x6C: case 0x6D: case 0xD5: case 0xE5: case 0xE7: {
        ModRM m = decode_modrm(c, seg_base);
        if (op2 == 0xE7) { /* MOVNTDQ / MOVNTQ */
            if (prefix_simd == 1) mem_w128(c, m.addr, &c->xmm[m.reg]);
            else mem_w64(c, m.addr, c->mmx[m.reg]);
            return 1;
        }
        if (prefix_simd == 1) {
            XmmReg s = read_xmm_rm128(c, &m);
            XmmReg *d = &c->xmm[m.reg];
            XmmReg orig = *d;
            switch (op2) {
                case 0xDB: d->u64[0] &= s.u64[0]; d->u64[1] &= s.u64[1]; break;
                case 0xDF: d->u64[0] = (~d->u64[0]) & s.u64[0]; d->u64[1] = (~d->u64[1]) & s.u64[1]; break;
                case 0xEB: d->u64[0] |= s.u64[0]; d->u64[1] |= s.u64[1]; break;
                case 0xEF: d->u64[0] ^= s.u64[0]; d->u64[1] ^= s.u64[1]; break;
                case 0xF4: /* PMULUDQ xmm */
                    d->u64[0] = (uint64_t)orig.u32[0] * (uint64_t)s.u32[0];
                    d->u64[1] = (uint64_t)orig.u32[2] * (uint64_t)s.u32[2];
                    break;
                case 0xFC: for (int i=0;i<16;i++) d->u8[i]  += s.u8[i];  break;
                case 0xFD: for (int i=0;i<8;i++)  d->u16[i] += s.u16[i]; break;
                case 0xFE: for (int i=0;i<4;i++)  d->u32[i] += s.u32[i]; break;
                case 0xD4: for (int i=0;i<2;i++)  d->u64[i] += s.u64[i]; break;
                case 0xF8: for (int i=0;i<16;i++) d->u8[i]  -= s.u8[i];  break;
                case 0xF9: for (int i=0;i<8;i++)  d->u16[i] -= s.u16[i]; break;
                case 0xFA: for (int i=0;i<4;i++)  d->u32[i] -= s.u32[i]; break;
                case 0xFB: for (int i=0;i<2;i++)  d->u64[i] -= s.u64[i]; break;
                case 0x74: for (int i=0;i<16;i++) d->u8[i]  = (d->u8[i]  == s.u8[i])  ? 0xFFu : 0; break;
                case 0x75: for (int i=0;i<8;i++)  d->u16[i] = (d->u16[i] == s.u16[i]) ? 0xFFFFu : 0; break;
                case 0x76: for (int i=0;i<4;i++)  d->u32[i] = (d->u32[i] == s.u32[i]) ? 0xFFFFFFFFu : 0; break;
                case 0x64: for (int i=0;i<16;i++) d->u8[i]  = (d->i8[i]  > s.i8[i])  ? 0xFFu : 0; break;
                case 0x65: for (int i=0;i<8;i++)  d->u16[i] = (d->i16[i] > s.i16[i]) ? 0xFFFFu : 0; break;
                case 0x66: for (int i=0;i<4;i++)  d->u32[i] = (d->i32[i] > s.i32[i]) ? 0xFFFFFFFFu : 0; break;
                case 0x60: for (int i=0;i<8;i++) { d->u8[2*i] = orig.u8[i]; d->u8[2*i+1] = s.u8[i]; } break;
                case 0x61: for (int i=0;i<4;i++) { d->u16[2*i] = orig.u16[i]; d->u16[2*i+1] = s.u16[i]; } break;
                case 0x62: for (int i=0;i<2;i++) { d->u32[2*i] = orig.u32[i]; d->u32[2*i+1] = s.u32[i]; } break;
                case 0x68: for (int i=0;i<8;i++) { d->u8[2*i] = orig.u8[8+i]; d->u8[2*i+1] = s.u8[8+i]; } break;
                case 0x69: for (int i=0;i<4;i++) { d->u16[2*i] = orig.u16[4+i]; d->u16[2*i+1] = s.u16[4+i]; } break;
                case 0x6A: for (int i=0;i<2;i++) { d->u32[2*i] = orig.u32[2+i]; d->u32[2*i+1] = s.u32[2+i]; } break;
                case 0x6C: d->u64[0] = orig.u64[0]; d->u64[1] = s.u64[0]; break;
                case 0x6D: d->u64[0] = orig.u64[1]; d->u64[1] = s.u64[1]; break;
                case 0xD5: for (int i=0;i<8;i++) d->i16[i] = (int16_t)(d->i16[i] * s.i16[i]); break;
                case 0xE5: for (int i=0;i<8;i++) d->i16[i] = (int16_t)(((int32_t)d->i16[i] * (int32_t)s.i16[i]) >> 16); break;
                default: return 0;
            }
            return 1;
        } else {
            uint64_t sv = m.is_reg ? c->mmx[m.rm] : mem_r64(c, m.addr);
            uint64_t dv = c->mmx[m.reg];
            uint64_t res = dv;
            switch (op2) {
                case 0xDB: res = dv & sv; break;
                case 0xDF: res = (~dv) & sv; break;
                case 0xEB: res = dv | sv; break;
                case 0xEF: res = dv ^ sv; break;
                case 0xD4: res = dv + sv; break; /* PADDQ mm */
                case 0xFB: res = dv - sv; break; /* PSUBQ mm */
                case 0xF4: res = (uint64_t)(uint32_t)dv * (uint64_t)(uint32_t)sv; break; /* PMULUDQ mm */
                case 0xFE: {
                    uint32_t lo = (uint32_t)dv + (uint32_t)sv;
                    uint32_t hi = (uint32_t)(dv >> 32) + (uint32_t)(sv >> 32);
                    res = ((uint64_t)hi << 32) | lo;
                    break;
                }
                case 0xFA: {
                    uint32_t lo = (uint32_t)dv - (uint32_t)sv;
                    uint32_t hi = (uint32_t)(dv >> 32) - (uint32_t)(sv >> 32);
                    res = ((uint64_t)hi << 32) | lo;
                    break;
                }
                case 0x62: res = ((uint64_t)(uint32_t)sv << 32) | (uint32_t)dv; break;
                case 0x6A: res = ((uint64_t)(uint32_t)(sv >> 32) << 32) | (uint32_t)(dv >> 32); break;
                default: return 0;
            }
            c->mmx[m.reg] = res;
            return 1;
        }
    }
    case 0x71: case 0x72: case 0x73: { /* PSRL/PSRA/PSLL imm8 */
        ModRM m = decode_modrm(c, seg_base);
        uint8_t imm = fetch8(c);
        if (prefix_simd == 1) {
            XmmReg *d = &c->xmm[m.rm];
            if (op2 == 0x71) {
                for (int i=0;i<8;i++) {
                    if (m.reg == 2) d->u16[i] = (imm >= 16) ? 0 : (uint16_t)(d->u16[i] >> imm);
                    else if (m.reg == 4) d->i16[i] = (imm >= 16) ? (d->i16[i] >> 15) : (int16_t)(d->i16[i] >> imm);
                    else if (m.reg == 6) d->u16[i] = (imm >= 16) ? 0 : (uint16_t)(d->u16[i] << imm);
                }
                return 1;
            } else if (op2 == 0x72) {
                for (int i=0;i<4;i++) {
                    if (m.reg == 2) d->u32[i] = (imm >= 32) ? 0 : (d->u32[i] >> imm);
                    else if (m.reg == 4) d->i32[i] = (imm >= 32) ? (d->i32[i] >> 31) : (d->i32[i] >> imm);
                    else if (m.reg == 6) d->u32[i] = (imm >= 32) ? 0 : (d->u32[i] << imm);
                }
                return 1;
            } else if (op2 == 0x73) {
                if (m.reg == 2) {
                    for (int i=0;i<2;i++) d->u64[i] = (imm >= 64) ? 0 : (d->u64[i] >> imm);
                } else if (m.reg == 6) {
                    for (int i=0;i<2;i++) d->u64[i] = (imm >= 64) ? 0 : (d->u64[i] << imm);
                } else if (m.reg == 3) { /* PSRLDQ */
                    XmmReg t = *d;
                    for (int i=0;i<16;i++) d->u8[i] = (i + imm < 16) ? t.u8[i + imm] : 0;
                } else if (m.reg == 7) { /* PSLLDQ */
                    XmmReg t = *d;
                    for (int i=0;i<16;i++) d->u8[i] = (i >= imm) ? t.u8[i - imm] : 0;
                }
                return 1;
            }
        } else {
            /* MMX shifts */
            uint64_t v = c->mmx[m.rm];
            if (op2 == 0x73) {
                if (m.reg == 2) c->mmx[m.rm] = (imm >= 64) ? 0 : (v >> imm);
                else if (m.reg == 6) c->mmx[m.rm] = (imm >= 64) ? 0 : (v << imm);
                else return 0;
                return 1;
            } else if (op2 == 0x72) {
                uint32_t lo = (uint32_t)v, hi = (uint32_t)(v >> 32);
                if (m.reg == 2) { lo = (imm >= 32) ? 0 : (lo >> imm); hi = (imm >= 32) ? 0 : (hi >> imm); }
                else if (m.reg == 4) { lo = (uint32_t)((int32_t)lo >> (imm >= 32 ? 31 : imm)); hi = (uint32_t)((int32_t)hi >> (imm >= 32 ? 31 : imm)); }
                else if (m.reg == 6) { lo = (imm >= 32) ? 0 : (lo << imm); hi = (imm >= 32) ? 0 : (hi << imm); }
                else return 0;
                c->mmx[m.rm] = ((uint64_t)hi << 32) | lo;
                return 1;
            } else if (op2 == 0x71) {
                uint64_t out = 0;
                for (int i = 0; i < 4; i++) {
                    uint16_t w = (uint16_t)(v >> (i * 16));
                    if (m.reg == 2) w = (imm >= 16) ? 0 : (uint16_t)(w >> imm);
                    else if (m.reg == 4) w = (uint16_t)((int16_t)w >> (imm >= 16 ? 15 : imm));
                    else if (m.reg == 6) w = (imm >= 16) ? 0 : (uint16_t)(w << imm);
                    out |= ((uint64_t)w) << (i * 16);
                }
                c->mmx[m.rm] = out;
                return 1;
            }
        }
        return 0;
    }
    case 0xD7: { /* PMOVMSKB */
        ModRM m = decode_modrm(c, seg_base);
        uint32_t mask = 0;
        if (prefix_simd == 1) {
            for (int i=0;i<16;i++) if (c->xmm[m.rm].u8[i] & 0x80u) mask |= (1u << i);
        } else {
            uint64_t v = c->mmx[m.rm];
            for (int i=0;i<8;i++) if ((v >> (i*8 + 7)) & 1u) mask |= (1u << i);
        }
        c->gpr[m.reg] = mask;
        return 1;
    }
    case 0xAE: { /* LDMXCSR / STMXCSR / FXSAVE / FXRSTOR / fences */
        ModRM m = decode_modrm(c, seg_base);
        if (m.is_reg) return 1; /* LFENCE/MFENCE/SFENCE */
        if (m.reg == 2) { c->mxcsr = mem_r32(c, m.addr); return 1; }
        if (m.reg == 3) { mem_w32(c, m.addr, c->mxcsr); return 1; }
        if (m.reg == 7) { return 1; } /* CLFLUSH */
        return 1; /* FXSAVE/FXRSTOR stub */
    }
    }
    return 0;
}

#endif
