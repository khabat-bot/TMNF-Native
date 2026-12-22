#ifndef X86_FPU_H
#define X86_FPU_H

#include "x86_mem.h"

static inline double fpu_get(const CpuState *c, int i) {
    return c->fpu_st[(c->fpu_top + (uint32_t)i) & 7u];
}
static inline void fpu_set(CpuState *c, int i, double v) {
    c->fpu_st[(c->fpu_top + (uint32_t)i) & 7u] = v;
}
static inline void fpu_push(CpuState *c, double v) {
    c->fpu_top = (c->fpu_top - 1u) & 7u;
    c->fpu_st[c->fpu_top] = v;
}
static inline double fpu_pop(CpuState *c) {
    double v = c->fpu_st[c->fpu_top];
    c->fpu_top = (c->fpu_top + 1u) & 7u;
    return v;
}

static inline double fpu_round_mode(const CpuState *c, double x) {
    uint32_t rc = (c->fpu_cw >> 10) & 3u;
    switch (rc) {
        case 0: return __builtin_rint(x);   /* nearest even */
        case 1: return __builtin_floor(x);  /* down (-inf) */
        case 2: return __builtin_ceil(x);   /* up (+inf) */
        case 3: return __builtin_trunc(x);  /* truncate toward zero */
    }
    return __builtin_rint(x);
}

static inline void fpu_set_cc(CpuState *c, double a, double b) {
    c->fpu_sw &= ~(0x4500u); /* clear C0(8), C2(10), C3(14) */
    if (__builtin_isnan(a) || __builtin_isnan(b)) {
        c->fpu_sw |= 0x4500u; /* C3=1, C2=1, C0=1 */
    } else if (a > b) {
        /* all 0 */
    } else if (a < b) {
        c->fpu_sw |= 0x0100u; /* C0=1 */
    } else {
        c->fpu_sw |= 0x4000u; /* C3=1 */
    }
}

static inline void fpu_set_eflags_cmp(CpuState *c, double a, double b) {
    uint32_t f = c->eflags & ~(ZF_MASK | PF_MASK | CF_MASK | OF_MASK | SF_MASK | AF_MASK);
    if (__builtin_isnan(a) || __builtin_isnan(b)) {
        f |= ZF_MASK | PF_MASK | CF_MASK;
    } else if (a < b) {
        f |= CF_MASK;
    } else if (a == b) {
        f |= ZF_MASK;
    }
    c->eflags = f;
}

/* Convert 80-bit x87 extended float (10 bytes) to IEEE-754 double */
static inline double fpu_load_f80(CpuState *c, uint32_t addr) {
    uint64_t mant = mem_r64(c, addr);
    uint16_t se   = mem_r16(c, addr + 8);
    int sign = (se >> 15) & 1;
    int exp  = se & 0x7FFF;
    if (exp == 0 && mant == 0) return sign ? -0.0 : 0.0;
    if (exp == 0x7FFF) {
        if ((mant & 0x7FFFFFFFFFFFFFFFull) == 0) return sign ? -__builtin_inf() : __builtin_inf();
        return __builtin_nan("");
    }
    double val = (double)mant * js_pow(2.0, (double)(exp - 16383 - 63));
    return sign ? -val : val;
}

static inline void fpu_store_f80(CpuState *c, uint32_t addr, double d) {
    uint64_t bits;
    __builtin_memcpy(&bits, &d, 8);
    uint16_t sign = (uint16_t)((bits >> 63) & 1u);
    uint32_t exp  = (uint32_t)((bits >> 52) & 0x7FFu);
    uint64_t frac = bits & 0xFFFFFFFFFFFFFull;
    uint16_t se;
    uint64_t mant;
    if (exp == 0 && frac == 0) {
        se = sign << 15;
        mant = 0;
    } else if (exp == 0x7FFu) {
        se = (uint16_t)((sign << 15) | 0x7FFFu);
        mant = frac ? (0xC000000000000000ull | (frac << 11)) : 0x8000000000000000ull;
    } else {
        int e = (int)exp - 1023 + 16383;
        se = (uint16_t)((sign << 15) | (e & 0x7FFF));
        mant = 0x8000000000000000ull | (frac << 11);
    }
    mem_w64(c, addr, mant);
    mem_w16(c, addr + 8, se);
}

static int exec_fpu(CpuState *c, uint8_t op, uint32_t seg_base) {
    ModRM m = decode_modrm(c, seg_base);
    int reg = m.reg;
    int rm  = m.rm;

    switch (op) {
    case 0xD8: {
        double src = m.is_reg ? fpu_get(c, rm) : (double)mem_rf32(c, m.addr);
        double st0 = fpu_get(c, 0);
        switch (reg) {
            case 0: fpu_set(c, 0, st0 + src); break;
            case 1: fpu_set(c, 0, st0 * src); break;
            case 2: fpu_set_cc(c, st0, src); break;
            case 3: fpu_set_cc(c, st0, src); fpu_pop(c); break;
            case 4: fpu_set(c, 0, st0 - src); break;
            case 5: fpu_set(c, 0, src - st0); break;
            case 6: fpu_set(c, 0, st0 / src); break;
            case 7: fpu_set(c, 0, src / st0); break;
        }
        return 1;
    }

    case 0xD9: {
        if (!m.is_reg) {
            switch (reg) {
                case 0: fpu_push(c, (double)mem_rf32(c, m.addr)); return 1;
                case 2: mem_wf32(c, m.addr, (float)fpu_get(c, 0)); return 1;
                case 3: mem_wf32(c, m.addr, (float)fpu_pop(c)); return 1;
                case 4: /* FLDENV */ c->fpu_cw = mem_r16(c, m.addr); c->fpu_sw = mem_r16(c, m.addr + 4); return 1;
                case 5: /* FLDCW */ c->fpu_cw = mem_r16(c, m.addr); return 1;
                case 6: /* FNSTENV */
                    mem_w32(c, m.addr, c->fpu_cw);
                    mem_w32(c, m.addr + 4, (c->fpu_sw & ~0x3800u) | ((c->fpu_top & 7u) << 11));
                    mem_w32(c, m.addr + 8, c->fpu_tw);
                    return 1;
                case 7: /* FNSTCW */ mem_w16(c, m.addr, (uint16_t)c->fpu_cw); return 1;
            }
            return 0;
        }
        uint8_t modrm_byte = (uint8_t)(0xC0u | (reg << 3) | rm);
        if (reg == 0) { fpu_push(c, fpu_get(c, rm)); return 1; } /* FLD ST(i) */
        if (reg == 1) { /* FXCH ST(i) */
            double t = fpu_get(c, 0);
            fpu_set(c, 0, fpu_get(c, rm));
            fpu_set(c, rm, t);
            return 1;
        }
        switch (modrm_byte) {
            case 0xD0: return 1; /* FNOP */
            case 0xE0: fpu_set(c, 0, -fpu_get(c, 0)); return 1; /* FCHS */
            case 0xE1: fpu_set(c, 0, __builtin_fabs(fpu_get(c, 0))); return 1; /* FABS */
            case 0xE4: fpu_set_cc(c, fpu_get(c, 0), 0.0); return 1; /* FTST */
            case 0xE5: { /* FXAM */
                double v = fpu_get(c, 0);
                uint64_t bits; __builtin_memcpy(&bits, &v, 8);
                c->fpu_sw &= ~0x4700u;
                if (bits >> 63) c->fpu_sw |= 0x0200u; /* C1 = sign */
                if (__builtin_isnan(v)) c->fpu_sw |= 0x0100u;
                else if (__builtin_isinf(v)) c->fpu_sw |= 0x0500u;
                else if (v == 0.0) c->fpu_sw |= 0x4000u;
                else c->fpu_sw |= 0x0400u;
                return 1;
            }
            case 0xE8: fpu_push(c, 1.0); return 1; /* FLD1 */
            case 0xE9: fpu_push(c, 3.32192809488736234787); return 1; /* FLDL2T */
            case 0xEA: fpu_push(c, 1.44269504088896340736); return 1; /* FLDL2E */
            case 0xEB: fpu_push(c, 3.14159265358979323846); return 1; /* FLDPI */
            case 0xEC: fpu_push(c, 0.30102999566398119521); return 1; /* FLDLG2 */
            case 0xED: fpu_push(c, 0.69314718055994530942); return 1; /* FLDLN2 */
            case 0xEE: fpu_push(c, 0.0); return 1; /* FLDZ */
            case 0xF0: fpu_set(c, 0, js_pow(2.0, fpu_get(c, 0)) - 1.0); return 1; /* F2XM1 */
            case 0xF1: { /* FYL2X */
                double x = fpu_pop(c);
                fpu_set(c, 0, fpu_get(c, 0) * js_log2(x));
                return 1;
            }
            case 0xF2: { /* FPTAN */
                fpu_set(c, 0, js_tan(fpu_get(c, 0)));
                fpu_push(c, 1.0);
                c->fpu_sw &= ~0x0400u;
                return 1;
            }
            case 0xF3: { /* FPATAN */
                double x = fpu_pop(c);
                fpu_set(c, 0, js_atan2(fpu_get(c, 0), x));
                return 1;
            }
            case 0xF4: { /* FXTRACT */
                double v = fpu_get(c, 0);
                if (v == 0.0) { fpu_set(c, 0, -__builtin_inf()); fpu_push(c, v); }
                else {
                    double e = __builtin_floor(js_log2(__builtin_fabs(v)));
                    fpu_set(c, 0, e);
                    fpu_push(c, v / js_pow(2.0, e));
                }
                return 1;
            }
            case 0xF5: /* FPREM1 */
            case 0xF8: { /* FPREM */
                double a = fpu_get(c, 0), b = fpu_get(c, 1);
                double r = js_fmod(a, b);
                if (modrm_byte == 0xF5 && __builtin_fabs(r) > __builtin_fabs(b) * 0.5) {
                    r += (r > 0 ? -__builtin_fabs(b) : __builtin_fabs(b));
                }
                fpu_set(c, 0, r);
                c->fpu_sw &= ~0x0400u;
                return 1;
            }
            case 0xF6: c->fpu_top = (c->fpu_top - 1u) & 7u; return 1; /* FDECSTP */
            case 0xF7: c->fpu_top = (c->fpu_top + 1u) & 7u; return 1; /* FINCSTP */
            case 0xF9: { /* FYL2XP1 */
                double x = fpu_pop(c);
                fpu_set(c, 0, fpu_get(c, 0) * js_log2(x + 1.0));
                return 1;
            }
            case 0xFA: fpu_set(c, 0, __builtin_sqrt(fpu_get(c, 0))); return 1; /* FSQRT */
            case 0xFB: { /* FSINCOS */
                double a = fpu_get(c, 0), s, co;
                wasm_sincos(a, &s, &co);
                fpu_set(c, 0, s);
                fpu_push(c, co);
                c->fpu_sw &= ~0x0400u;
                return 1;
            }
            case 0xFC: fpu_set(c, 0, fpu_round_mode(c, fpu_get(c, 0))); return 1; /* FRNDINT */
            case 0xFD: fpu_set(c, 0, fpu_get(c, 0) * js_pow(2.0, __builtin_trunc(fpu_get(c, 1)))); return 1; /* FSCALE */
            case 0xFE: fpu_set(c, 0, wasm_sin(fpu_get(c, 0))); c->fpu_sw &= ~0x0400u; return 1; /* FSIN */
            case 0xFF: fpu_set(c, 0, wasm_cos(fpu_get(c, 0))); c->fpu_sw &= ~0x0400u; return 1; /* FCOS */
        }
        return 0;
    }

    case 0xDA: {
        if (!m.is_reg) {
            double src = (double)(int32_t)mem_r32(c, m.addr);
            double st0 = fpu_get(c, 0);
            switch (reg) {
                case 0: fpu_set(c, 0, st0 + src); break;
                case 1: fpu_set(c, 0, st0 * src); break;
                case 2: fpu_set_cc(c, st0, src); break;
                case 3: fpu_set_cc(c, st0, src); fpu_pop(c); break;
                case 4: fpu_set(c, 0, st0 - src); break;
                case 5: fpu_set(c, 0, src - st0); break;
                case 6: fpu_set(c, 0, st0 / src); break;
                case 7: fpu_set(c, 0, src / st0); break;
            }
            return 1;
        }
        switch (reg) {
            case 0: if (c->eflags & CF_MASK) fpu_set(c, 0, fpu_get(c, rm)); return 1; /* FCMOVB */
            case 1: if (c->eflags & ZF_MASK) fpu_set(c, 0, fpu_get(c, rm)); return 1; /* FCMOVE */
            case 2: if (c->eflags & (CF_MASK | ZF_MASK)) fpu_set(c, 0, fpu_get(c, rm)); return 1; /* FCMOVBE */
            case 3: if (c->eflags & PF_MASK) fpu_set(c, 0, fpu_get(c, rm)); return 1; /* FCMOVU */
            case 5: if (rm == 1) { fpu_set_cc(c, fpu_get(c, 0), fpu_get(c, 1)); fpu_pop(c); fpu_pop(c); return 1; } /* FUCOMPP */
        }
        return 0;
    }

    case 0xDB: {
        if (!m.is_reg) {
            switch (reg) {
                case 0: fpu_push(c, (double)(int32_t)mem_r32(c, m.addr)); return 1; /* FILD m32 */
                case 1: mem_w32(c, m.addr, (uint32_t)(int32_t)__builtin_trunc(fpu_pop(c))); return 1; /* FISTTP m32 */
                case 2: mem_w32(c, m.addr, (uint32_t)(int32_t)fpu_round_mode(c, fpu_get(c, 0))); return 1; /* FIST m32 */
                case 3: mem_w32(c, m.addr, (uint32_t)(int32_t)fpu_round_mode(c, fpu_pop(c))); return 1; /* FISTP m32 */
                case 5: fpu_push(c, fpu_load_f80(c, m.addr)); return 1; /* FLD m80 */
                case 7: fpu_store_f80(c, m.addr, fpu_pop(c)); return 1; /* FSTP m80 */
            }
            return 0;
        }
        switch (reg) {
            case 0: if (!(c->eflags & CF_MASK)) fpu_set(c, 0, fpu_get(c, rm)); return 1; /* FCMOVNB */
            case 1: if (!(c->eflags & ZF_MASK)) fpu_set(c, 0, fpu_get(c, rm)); return 1; /* FCMOVNE */
            case 2: if (!(c->eflags & (CF_MASK | ZF_MASK))) fpu_set(c, 0, fpu_get(c, rm)); return 1; /* FCMOVNBE */
            case 3: if (!(c->eflags & PF_MASK)) fpu_set(c, 0, fpu_get(c, rm)); return 1; /* FCMOVNU */
            case 4:
                if (rm == 2) { c->fpu_sw &= 0x7F00u; return 1; } /* FNCLEX */
                if (rm == 3) { c->fpu_cw = 0x037Fu; c->fpu_sw = 0; c->fpu_tw = 0xFFFFu; c->fpu_top = 0; return 1; } /* FNINIT */
                return 0;
            case 5: fpu_set_eflags_cmp(c, fpu_get(c, 0), fpu_get(c, rm)); return 1; /* FUCOMI */
            case 6: fpu_set_eflags_cmp(c, fpu_get(c, 0), fpu_get(c, rm)); return 1; /* FCOMI */
        }
        return 0;
    }

    case 0xDC: {
        if (!m.is_reg) {
            double src = mem_rf64(c, m.addr);
            double st0 = fpu_get(c, 0);
            switch (reg) {
                case 0: fpu_set(c, 0, st0 + src); break;
                case 1: fpu_set(c, 0, st0 * src); break;
                case 2: fpu_set_cc(c, st0, src); break;
                case 3: fpu_set_cc(c, st0, src); fpu_pop(c); break;
                case 4: fpu_set(c, 0, st0 - src); break;
                case 5: fpu_set(c, 0, src - st0); break;
                case 6: fpu_set(c, 0, st0 / src); break;
                case 7: fpu_set(c, 0, src / st0); break;
            }
            return 1;
        }
        double st0 = fpu_get(c, 0);
        double sti = fpu_get(c, rm);
        switch (reg) {
            case 0: fpu_set(c, rm, sti + st0); return 1; /* FADD ST(i), ST(0) */
            case 1: fpu_set(c, rm, sti * st0); return 1; /* FMUL ST(i), ST(0) */
            case 4: fpu_set(c, rm, st0 - sti); return 1; /* FSUBR ST(i), ST(0) */
            case 5: fpu_set(c, rm, sti - st0); return 1; /* FSUB ST(i), ST(0) */
            case 6: fpu_set(c, rm, st0 / sti); return 1; /* FDIVR ST(i), ST(0) */
            case 7: fpu_set(c, rm, sti / st0); return 1; /* FDIV ST(i), ST(0) */
        }
        return 0;
    }

    case 0xDD: {
        if (!m.is_reg) {
            switch (reg) {
                case 0: fpu_push(c, mem_rf64(c, m.addr)); return 1; /* FLD m64 */
                case 1: mem_w64(c, m.addr, (uint64_t)(int64_t)__builtin_trunc(fpu_pop(c))); return 1; /* FISTTP m64 */
                case 2: mem_wf64(c, m.addr, fpu_get(c, 0)); return 1; /* FST m64 */
                case 3: mem_wf64(c, m.addr, fpu_pop(c)); return 1; /* FSTP m64 */
                case 4: /* FRSTOR */
                    c->fpu_cw = mem_r16(c, m.addr);
                    c->fpu_sw = mem_r16(c, m.addr + 4);
                    c->fpu_top = (c->fpu_sw >> 11) & 7u;
                    for (int i = 0; i < 8; i++) fpu_set(c, i, fpu_load_f80(c, m.addr + 28 + (uint32_t)i * 10));
                    return 1;
                case 6: /* FNSAVE */
                    mem_w32(c, m.addr, c->fpu_cw);
                    mem_w32(c, m.addr + 4, (c->fpu_sw & ~0x3800u) | ((c->fpu_top & 7u) << 11));
                    mem_w32(c, m.addr + 8, c->fpu_tw);
                    for (int i = 0; i < 8; i++) fpu_store_f80(c, m.addr + 28 + (uint32_t)i * 10, fpu_get(c, i));
                    c->fpu_cw = 0x037Fu; c->fpu_sw = 0; c->fpu_top = 0;
                    return 1;
                case 7: /* FNSTSW m16 */
                    mem_w16(c, m.addr, (uint16_t)((c->fpu_sw & ~0x3800u) | ((c->fpu_top & 7u) << 11)));
                    return 1;
            }
            return 0;
        }
        switch (reg) {
            case 0: return 1; /* FFREE ST(i) */
            case 2: fpu_set(c, rm, fpu_get(c, 0)); return 1; /* FST ST(i) */
            case 3: fpu_set(c, rm, fpu_get(c, 0)); fpu_pop(c); return 1; /* FSTP ST(i) */
            case 4: fpu_set_cc(c, fpu_get(c, 0), fpu_get(c, rm)); return 1; /* FUCOM ST(i) */
            case 5: fpu_set_cc(c, fpu_get(c, 0), fpu_get(c, rm)); fpu_pop(c); return 1; /* FUCOMP ST(i) */
        }
        return 0;
    }

    case 0xDE: {
        if (!m.is_reg) {
            double src = (double)(int16_t)mem_r16(c, m.addr);
            double st0 = fpu_get(c, 0);
            switch (reg) {
                case 0: fpu_set(c, 0, st0 + src); break;
                case 1: fpu_set(c, 0, st0 * src); break;
                case 2: fpu_set_cc(c, st0, src); break;
                case 3: fpu_set_cc(c, st0, src); fpu_pop(c); break;
                case 4: fpu_set(c, 0, st0 - src); break;
                case 5: fpu_set(c, 0, src - st0); break;
                case 6: fpu_set(c, 0, st0 / src); break;
                case 7: fpu_set(c, 0, src / st0); break;
            }
            return 1;
        }
        double st0 = fpu_get(c, 0);
        double sti = fpu_get(c, rm);
        switch (reg) {
            case 0: fpu_set(c, rm, sti + st0); fpu_pop(c); return 1; /* FADDP */
            case 1: fpu_set(c, rm, sti * st0); fpu_pop(c); return 1; /* FMULP */
            case 3: if (rm == 1) { fpu_set_cc(c, st0, fpu_get(c, 1)); fpu_pop(c); fpu_pop(c); return 1; } break; /* FCOMPP */
            case 4: fpu_set(c, rm, st0 - sti); fpu_pop(c); return 1; /* FSUBRP */
            case 5: fpu_set(c, rm, sti - st0); fpu_pop(c); return 1; /* FSUBP */
            case 6: fpu_set(c, rm, st0 / sti); fpu_pop(c); return 1; /* FDIVRP */
            case 7: fpu_set(c, rm, sti / st0); fpu_pop(c); return 1; /* FDIVP */
        }
        return 0;
    }

    case 0xDF: {
        if (!m.is_reg) {
            switch (reg) {
                case 0: fpu_push(c, (double)(int16_t)mem_r16(c, m.addr)); return 1; /* FILD m16 */
                case 1: mem_w16(c, m.addr, (uint16_t)(int16_t)__builtin_trunc(fpu_pop(c))); return 1; /* FISTTP m16 */
                case 2: mem_w16(c, m.addr, (uint16_t)(int16_t)fpu_round_mode(c, fpu_get(c, 0))); return 1; /* FIST m16 */
                case 3: mem_w16(c, m.addr, (uint16_t)(int16_t)fpu_round_mode(c, fpu_pop(c))); return 1; /* FISTP m16 */
                case 5: fpu_push(c, (double)(int64_t)mem_r64(c, m.addr)); return 1; /* FILD m64 */
                case 7: mem_w64(c, m.addr, (uint64_t)(int64_t)fpu_round_mode(c, fpu_pop(c))); return 1; /* FISTP m64 */
            }
            return 0;
        }
        if (reg == 4 && rm == 0) { /* FNSTSW AX */
            set_r16(c, REG_EAX, (uint16_t)((c->fpu_sw & ~0x3800u) | ((c->fpu_top & 7u) << 11)));
            return 1;
        }
        if (reg == 5) { fpu_set_eflags_cmp(c, fpu_get(c, 0), fpu_get(c, rm)); fpu_pop(c); return 1; } /* FUCOMIP */
        if (reg == 6) { fpu_set_eflags_cmp(c, fpu_get(c, 0), fpu_get(c, rm)); fpu_pop(c); return 1; } /* FCOMIP */
        if (reg == 0) { fpu_pop(c); return 1; } /* FFREEP */
        return 0;
    }
    }
    return 0;
}

#endif
