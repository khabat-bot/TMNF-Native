#include "TMNFShader.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

/* 0.16.10: D3D9 shader bytecode -> Metal Shader Language translation.
 * Rewritten from the behaviour of the D3D9 pipeline: source/destination
 * modifiers, relative addressing, missing SM2/SM3 instructions, pixel-shader
 * input semantics (diffuse/specular colour, texture coordinates, fog),
 * vertex-shader outputs, fog uniform and alpha test injection. Written in C
 * for this project after reading the browser port's runtime JavaScript; no
 * code was copied. */

typedef struct {
    int is_pixel;
    int major;
    int minor;
    int has_def[32];
    float defv[32][4];
    /* 0.16.59: registers whose DEF comes from a named HLSL uniform default.
     * D3D9 sets those to the runtime constant file, so the translator must
     * read them from the constant buffer instead of folding the default. */
    uint32_t no_fold_mask;
    int has_defb[16];
    int defb[16];
    uint8_t ps_usage[16];
    uint8_t ps_usage_index[16];
    uint8_t ps_valid[16];
    uint8_t vs_out_usage[16];
    uint8_t vs_out_usage_index[16];
    uint8_t vs_out_valid[16];
    uint32_t cube_mask;
    /* 0.16.60: D3D9 depth-stencil textures bound to these samplers compile as
     * Metal depth2d<float> with hardware sample_compare (shadow maps). */
    uint32_t depth_mask;
    int ps1_r0_used;
} ShaderCtx;

static int reg_type(uint32_t tok) {
    return (int)(((tok >> 28) & 0x7u) | ((tok >> 8) & 0x18u));
}
static int reg_num(uint32_t tok) { return (int)(tok & 0x7FFu); }

static void log_append(char *log, size_t cap, const char *fmt, ...) {
    if (!log || cap == 0u) return;
    size_t used = strlen(log);
    if (used >= cap - 1u) return;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(log + used, cap - used, fmt, ap);
    va_end(ap);
}
static void append_text(char *out, size_t cap, size_t *used, const char *fmt, ...) {
    if (!out || cap == 0u || *used >= cap - 1u) return;
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(out + *used, cap - *used, fmt, ap);
    va_end(ap);
    if (n > 0) {
        *used += (size_t)n;
        if (*used >= cap) *used = cap - 1u;
    }
}
static float bits_to_f32(uint32_t bits) {
    float f = 0.0f;
    memcpy(&f, &bits, 4u);
    return f;
}

/* Fallback parameter count for SM1.x instructions whose length bits are zero. */
static int sm1_param_count(int op, int major, int minor) {
    switch (op) {
        case 0: return 0;
        case 31: return 2;
        case 81: case 48: return 5;
        case 47: return 2;
        case 1: case 6: case 7: case 14: case 15: case 16: case 19: case 35:
        case 36: case 46: case 78: case 79:
            return 2;
        case 2: case 3: case 5: case 8: case 9: case 10: case 11: case 12:
        case 13: case 17: case 20: case 21: case 22: case 23: case 24:
        case 32: case 33:
            return 3;
        case 4: case 18: case 80: case 88: case 90: return 4;
        case 65: return 1;
        case 66: return major >= 2 ? 3 : (minor >= 4 ? 2 : 1);
        case 63: return 2;
        case 41: case 45: return 2;
        case 40: case 27: case 38: return 1;
        case 44: case 42: case 43: case 29: case 39: return 0;
        default: return 0;
    }
}

static int valid_ps_sampler(int sn) { return sn >= 0 && sn < 16; }
static int valid_vs_sampler(int sn) { return sn >= 0 && sn < 4; }
static int shader_sampler_is_cube(const ShaderCtx *ctx, int sn) {
    return ctx && sn >= 0 && sn < 16 && (ctx->cube_mask & (1u << (uint32_t)sn)) != 0u;
}
static int shader_sampler_is_depth(const ShaderCtx *ctx, int sn) {
    return ctx && sn >= 0 && sn < 16 && (ctx->depth_mask & (1u << (uint32_t)sn)) != 0u;
}

static void texcoord_name(int idx, char *out, size_t cap) {
    if (idx <= 0) snprintf(out, cap, "in.uv");
    else if (idx <= 7) snprintf(out, cap, "in.uv%d", idx);
    else snprintf(out, cap, "in.uv");
}

static void vs_out_texcoord_name(int rn, char *out, size_t cap) {
    if (rn <= 0) snprintf(out, cap, "out.uv");
    else if (rn <= 7) snprintf(out, cap, "out.uv%d", rn);
    else snprintf(out, cap, "out.uv");
}

static int texld_sampler_index(const uint32_t *tokens, uint32_t count, uint32_t p,
                               uint32_t end, int major) {
    if (major >= 2) {
        uint32_t pos = p + 1u;      /* skip dst */
        if (pos >= end) return 0;
        uint32_t coord = tokens[pos++];
        if ((coord & 0x00002000u) && pos < end) pos++;
        if (pos >= end) return 0;
        uint32_t samp = tokens[pos];
        if (reg_type(samp) == 10) return reg_num(samp);
        return reg_num(samp);
    }
    if (p >= end) return 0;
    uint32_t dst = tokens[p];
    int rt = reg_type(dst);
    /* ps_1_4 samples the texture stage named by the destination register
     * (texld rN), while ps_1_1..1_3 sample the stage of tex tN. */
    if (rt == 0 || rt == 3) return reg_num(dst);
    return 0;
}

int tmnf_shader_analyze(const uint32_t *tokens, uint32_t count, int is_pixel,
                        TmnfShaderInfo *info) {
    if (!info) return 0;
    memset(info, 0, sizeof(*info));
    info->is_pixel = is_pixel ? 1 : 0;
    if (!tokens || count < 2u) return 0;
    uint32_t ver = tokens[0];
    int ver_ps = ((ver >> 16) == 0xFFFFu);
    int ver_vs = ((ver >> 16) == 0xFFFEu);
    if ((is_pixel && !ver_ps) || (!is_pixel && !ver_vs)) return 0;
    info->version_major = (int)((ver >> 8) & 0xFFu);
    info->version_minor = (int)(ver & 0xFFu);
    uint32_t idx = 1u;
    while (idx < count) {
        uint32_t inst = tokens[idx++];
        if (inst == 0x0000FFFFu) break;
        if ((inst & 0xFFFFu) == 0xFFFEu) {
            uint32_t skip = (inst >> 16) & 0x7FFFu;
            idx += skip;
            continue;
        }
        int op = (int)(inst & 0xFFFFu);
        int pc = (int)((inst >> 24) & 0xFu);
        if (info->version_major < 2 && pc == 0) {
            pc = sm1_param_count(op, info->version_major, info->version_minor);
        }
        uint32_t next = idx + (uint32_t)pc;
        if (next > count) break;
        if (op == 31 && pc >= 2) {
            uint32_t usage_tok = tokens[idx];
            uint32_t dst = tokens[idx + 1u];
            int rt = reg_type(dst);
            int rn = reg_num(dst);
            if (rt == 1 && rn >= 0 && rn < 16 && !is_pixel) {
                info->used_input_mask |= 1u << rn;
                info->dcl_usage[rn] = (uint8_t)(usage_tok & 0x1Fu);
                info->dcl_usage_index[rn] = (uint8_t)((usage_tok >> 16) & 0xFu);
                info->dcl_valid[rn] = 1;
            }
            if (rt == 1 && rn >= 0 && rn < 16 && is_pixel) {
                info->ps_dcl_usage[rn] = (uint8_t)(usage_tok & 0x1Fu);
                info->ps_dcl_usage_index[rn] = (uint8_t)((usage_tok >> 16) & 0xFu);
                info->ps_dcl_valid[rn] = 1;
            }
            if (rt == 6 && rn >= 0 && rn < 16 && !is_pixel && info->version_major >= 3) {
                info->vs_out_usage[rn] = (uint8_t)(usage_tok & 0x1Fu);
                info->vs_out_usage_index[rn] = (uint8_t)((usage_tok >> 16) & 0xFu);
                info->vs_out_valid[rn] = 1;
            }
            if (rt == 10 && rn >= 0 && rn < 16) {
                info->used_sampler_mask |= 1u << rn;
                uint32_t stype = (usage_tok >> 27) & 0xFu;
                if (stype == 3u) info->cube_sampler_mask |= 1u << rn;
            }
        } else if (op == 66 && pc >= 1) {
            int sn = texld_sampler_index(tokens, count, idx, next, info->version_major);
            if (!is_pixel) sn &= 3;
            else if (sn < 0 || sn >= 16) sn = 0;
            info->used_sampler_mask |= 1u << sn;
        }
        if (!is_pixel && op != 81 && op != 48 && op != 47) {
            /* Any source operand of type v# is also an input, even without a
             * DCL (vs_1_1 shaders assembled straight from asm). Skip DCL
             * declaration tokens and relative address operands. */
            int start = (op == 31) ? (int)(idx + 2u) : (int)idx;
            for (uint32_t t = (uint32_t)start; t < next; t++) {
                int rt = reg_type(tokens[t]);
                int rn = reg_num(tokens[t]);
                if (rt == 1 && rn >= 0 && rn < 16) info->used_input_mask |= 1u << rn;
            }
        }
        /* Track the highest float constant register this shader reads so the
         * D3D9 present path snapshots and uploads only that prefix per draw
         * instead of the full 256/224-register file. DEF/DEFI/DEFB payloads
         * are literal bits, not operands, so only their first operand counts. */
        if (op != 48 && op != 47) {
            uint32_t full = is_pixel ? 224u : 256u;
            uint32_t scan_end = next;
            if (op == 81) scan_end = idx + 1u; /* dst c# only */
            for (uint32_t t = idx; t < scan_end; t++) {
                uint32_t tok = tokens[t];
                if (reg_type(tok) != 2) continue;
                int rn = reg_num(tok);
                if ((tok & 0x00002000u) != 0u) {
                    info->const_count = full;
                } else if (rn >= 0 && (uint32_t)rn < full && (uint32_t)rn + 1u > info->const_count) {
                    info->const_count = (uint32_t)rn + 1u;
                }
            }
        }
        idx = next;
    }
    return 1;
}

static void src_expr(ShaderCtx *ctx, uint32_t tok, uint32_t rel, int has_rel,
                     char *out, size_t cap) {
    int rt = reg_type(tok);
    int rn = reg_num(tok);
    unsigned int sw = (tok >> 16) & 0xFFu;
    unsigned int mod = (tok >> 24) & 0xFu;
    char name[512];
    char expr[1024];

    if (rt == 2 && rn >= 0 && rn < 32 && ctx->has_def[rn] &&
        !(ctx->no_fold_mask & (1u << (uint32_t)rn))) {
        float vals[4];
        for (int k = 0; k < 4; k++) {
            int idx = (int)((sw >> (2 * k)) & 3u);
            vals[k] = ctx->defv[rn][idx];
        }
        snprintf(name, sizeof(name), "float4(%.7g, %.7g, %.7g, %.7g)",
                 vals[0], vals[1], vals[2], vals[3]);
        sw = 0xE4u;
    } else if (rt == 0) {
        if (rn < 0 || rn > 31) rn = 0;
        snprintf(name, sizeof(name), "r%d", rn);
    } else if (rt == 1) {
        if (!ctx->is_pixel) {
            if (rn >= 0 && rn < 16) snprintf(name, sizeof(name), "in.v%d", rn);
            else snprintf(name, sizeof(name), "float4(0.0)");
        } else if (ctx->major >= 3 && rn >= 0 && rn < 16 && ctx->ps_valid[rn]) {
            unsigned usage = ctx->ps_usage[rn];
            unsigned uidx = ctx->ps_usage_index[rn];
            char tc[32];
            if (usage == 10u) {
                snprintf(name, sizeof(name), "%s", uidx == 0u ? "in.color" : "in.color1");
            } else if (usage == 5u) {
                texcoord_name((int)uidx, tc, sizeof(tc));
                snprintf(name, sizeof(name), "%s", tc);
            } else if (usage == 11u) {
                snprintf(name, sizeof(name), "float4(in.fog.x, 0.0, 0.0, 0.0)");
            } else {
                texcoord_name(rn, tc, sizeof(tc));
                snprintf(name, sizeof(name), "%s", tc);
            }
        } else if (ctx->major >= 3) {
            if (rn == 0) snprintf(name, sizeof(name), "in.color");
            else if (rn == 1) snprintf(name, sizeof(name), "in.color1");
            else {
                char tc[32];
                texcoord_name(rn, tc, sizeof(tc));
                snprintf(name, sizeof(name), "%s", tc);
            }
        } else {
            snprintf(name, sizeof(name), "%s", rn == 0 ? "in.color" : "in.color1");
        }
    } else if (rt == 2) {
        const char *prefix = ctx->is_pixel ? "pc" : "vc";
        int maxc = ctx->is_pixel ? 223 : 255;
        if (rn < 0) rn = 0;
        if (has_rel) {
            int rel_rt = reg_type(rel);
            if (rel_rt == 15) {
                snprintf(name, sizeof(name), "%s[clamp(%d + aLy, 0, %d)]", prefix, rn, maxc);
            } else {
                snprintf(name, sizeof(name), "%s[clamp(%d + a0x, 0, %d)]", prefix, rn, maxc);
            }
        } else {
            int clamped = rn < maxc ? rn : maxc;
            snprintf(name, sizeof(name), "%s[%d]", prefix, clamped);
        }
    } else if (rt == 3) {
        if (!ctx->is_pixel) {
            snprintf(name, sizeof(name), "float4(float(a0x))");
        } else if (ctx->major < 2) {
            if (rn < 0 || rn > 7) rn = 0;
            snprintf(name, sizeof(name), "t%d", rn);
        } else {
            char tc[32];
            texcoord_name(rn, tc, sizeof(tc));
            snprintf(name, sizeof(name), "%s", tc);
        }
    } else if (rt == 10) {
        snprintf(name, sizeof(name), "float4(0.0)");
    } else if (rt == 11 || rt == 14) {
        int v = (rn >= 0 && rn < 16 && ctx->has_defb[rn]) ? ctx->defb[rn] : 0;
        snprintf(name, sizeof(name), "float4(%.1f)", v ? 1.0f : 0.0f);
    } else if (rt == 15) {
        snprintf(name, sizeof(name), "float4(float(aLy))");
    } else if (rt == 17) {
        if (ctx->is_pixel && rn == 0) {
            snprintf(name, sizeof(name),
                     "float4(floor(in.position.x), floor(in.position.y), in.position.z, 1.0)");
        } else if (ctx->is_pixel) {
            snprintf(name, sizeof(name), "float4(tmnf_front ? 1.0 : -1.0)");
        } else {
            snprintf(name, sizeof(name), "float4(0.0)");
        }
    } else {
        snprintf(name, sizeof(name), "float4(0.0)");
    }

    if (sw == 0xE4u) {
        snprintf(expr, sizeof(expr), "%s", name);
    } else {
        static const char ch[4] = { 'x', 'y', 'z', 'w' };
        snprintf(expr, sizeof(expr), "(%s).%c%c%c%c", name,
                 ch[sw & 3u], ch[(sw >> 2) & 3u],
                 ch[(sw >> 4) & 3u], ch[(sw >> 6) & 3u]);
    }
    switch (mod) {
        case 1: snprintf(out, cap, "-(%s)", expr); break;
        case 2: snprintf(out, cap, "((%s) - float4(0.5))", expr); break;
        case 3: snprintf(out, cap, "(-((%s) - float4(0.5)))", expr); break;
        case 4: snprintf(out, cap, "((%s) * float4(2.0) - float4(1.0))", expr); break;
        case 5: snprintf(out, cap, "(-((%s) * float4(2.0) - float4(1.0)))", expr); break;
        case 6: snprintf(out, cap, "(float4(1.0) - (%s))", expr); break;
        case 7: snprintf(out, cap, "((%s) * float4(2.0))", expr); break;
        case 8: snprintf(out, cap, "((%s) / (((%s).z == 0.0) ? 1.0 : (%s).z))", expr, name, name); break;
        case 9: snprintf(out, cap, "((%s) / (((%s).w == 0.0) ? 1.0 : (%s).w))", expr, name, name); break;
        case 11: snprintf(out, cap, "abs(%s)", expr); break;
        case 12: snprintf(out, cap, "(-abs(%s))", expr); break;
        default: snprintf(out, cap, "%s", expr); break;
    }
}

static uint32_t read_src(ShaderCtx *ctx, const uint32_t *tokens, uint32_t count,
                         uint32_t *pos, uint32_t end, char *out, size_t cap) {
    (void)count;
    if (*pos >= end) {
        snprintf(out, cap, "float4(0.0)");
        return 0u;
    }
    uint32_t tok = tokens[(*pos)++];
    uint32_t rel = 0u;
    int has_rel = 0;
    if ((tok & 0x00002000u) && ctx->major >= 2 && *pos < end) {
        rel = tokens[(*pos)++];
        has_rel = 1;
    }
    src_expr(ctx, tok, rel, has_rel, out, cap);
    return tok;
}

typedef enum {
    DST_NONE = 0,
    DST_VEC,
    DST_SCALAR,
    DST_FOG,
    DST_A0,
    DST_DEPTH
} DstKind;

static DstKind dest_target(ShaderCtx *ctx, uint32_t tok, char *out, size_t cap) {
    int rt = reg_type(tok);
    int rn = reg_num(tok);
    out[0] = '\0';
    if (rt == 0) {
        if (rn < 0 || rn > 31) rn = 0;
        if (ctx->is_pixel && ctx->major < 2 && rn == 0) ctx->ps1_r0_used = 1;
        snprintf(out, cap, "r%d", rn);
        return DST_VEC;
    }
    if (rt == 3) {
        if (!ctx->is_pixel) { snprintf(out, cap, "a0x"); return DST_A0; }
        if (rn < 0 || rn > 7) rn = 0;
        snprintf(out, cap, "t%d", rn);
        return DST_VEC;
    }
    if (rt == 4) {
        if (ctx->is_pixel) return DST_NONE;
        if (rn == 0) { snprintf(out, cap, "out.position"); return DST_VEC; }
        if (rn == 1) { snprintf(out, cap, "out.fog"); return DST_FOG; }
        if (rn == 2) { snprintf(out, cap, "outPts"); return DST_SCALAR; }
        return DST_NONE;
    }
    if (rt == 5) {
        if (ctx->is_pixel) return DST_NONE;
        snprintf(out, cap, "%s", rn == 0 ? "out.color" : "out.color1");
        return DST_VEC;
    }
    if (rt == 6) {
        if (ctx->is_pixel) {
            if (rn < 0 || rn > 7) rn = 0;
            snprintf(out, cap, "t%d", rn);
            return DST_VEC;
        }
        if (ctx->major >= 3 && rn >= 0 && rn < 16 && ctx->vs_out_valid[rn]) {
            unsigned usage = ctx->vs_out_usage[rn];
            unsigned uidx = ctx->vs_out_usage_index[rn];
            if (usage == 0u) { snprintf(out, cap, "out.position"); return DST_VEC; }
            if (usage == 10u) {
                snprintf(out, cap, "%s", uidx == 0u ? "out.color" : "out.color1");
                return DST_VEC;
            }
            if (usage == 11u) { snprintf(out, cap, "out.fog"); return DST_FOG; }
            if (usage == 4u) { snprintf(out, cap, "outPts"); return DST_SCALAR; }
            if (usage == 5u) { vs_out_texcoord_name((int)uidx, out, cap); return DST_VEC; }
            vs_out_texcoord_name(rn, out, cap);
            return DST_VEC;
        }
        vs_out_texcoord_name(rn, out, cap);
        return DST_VEC;
    }
    if (rt == 8) {
        if (!ctx->is_pixel) return DST_NONE;
        if (rn <= 0) snprintf(out, cap, "outColor");
        else if (rn <= 3) snprintf(out, cap, "outColor%d", rn);
        else snprintf(out, cap, "outColor");
        return DST_VEC;
    }
    if (rt == 9) {
        if (ctx->is_pixel) { snprintf(out, cap, "oDepth"); return DST_DEPTH; }
        snprintf(out, cap, "outPts");
        return DST_SCALAR;
    }
    return DST_NONE;
}

static void emit_assign(ShaderCtx *ctx, char *out_msl, size_t out_cap, size_t *used,
                        uint32_t dst, const char *expr, char *log, size_t log_cap,
                        int *ok) {
    (void)log; (void)log_cap; (void)ok;
    char dn[64];
    DstKind kind = dest_target(ctx, dst, dn, sizeof(dn));
    if (kind == DST_NONE) {
        append_text(out_msl, out_cap, used, "    // skipped destination\n");
        return;
    }
    char shifted[2400];
    int shift = (int)((dst >> 24) & 0xFu);
    if (shift == 1) snprintf(shifted, sizeof(shifted), "((%s) * 2.0)", expr);
    else if (shift == 2) snprintf(shifted, sizeof(shifted), "((%s) * 4.0)", expr);
    else if (shift == 3) snprintf(shifted, sizeof(shifted), "((%s) * 8.0)", expr);
    else if (shift == 15) snprintf(shifted, sizeof(shifted), "((%s) * 0.5)", expr);
    else if (shift == 14) snprintf(shifted, sizeof(shifted), "((%s) * 0.25)", expr);
    else if (shift == 13) snprintf(shifted, sizeof(shifted), "((%s) * 0.125)", expr);
    else snprintf(shifted, sizeof(shifted), "%s", expr);
    char val[2600];
    if (dst & 0x00100000u) {
        snprintf(val, sizeof(val), "clamp((%s), float4(0.0), float4(1.0))", shifted);
    } else {
        snprintf(val, sizeof(val), "%s", shifted);
    }
    if (kind == DST_FOG) {
        append_text(out_msl, out_cap, used, "    %s.x = (%s).x;\n", dn, val);
        return;
    }
    if (kind == DST_SCALAR) {
        append_text(out_msl, out_cap, used, "    %s = (%s).x;\n", dn, val);
        return;
    }
    if (kind == DST_A0) {
        append_text(out_msl, out_cap, used, "    %s = int(floor((%s).x + 0.5));\n", dn, val);
        return;
    }
    if (kind == DST_DEPTH) {
        append_text(out_msl, out_cap, used, "    %s = (%s).x;\n", dn, val);
        return;
    }
    int mask = (int)((dst >> 16) & 0xFu);
    if (mask == 0) mask = 0xF;
    if (mask == 0xF) {
        append_text(out_msl, out_cap, used, "    %s = %s;\n", dn, val);
    } else {
        for (int c = 0; c < 4; c++) {
            if (mask & (1 << c)) {
                append_text(out_msl, out_cap, used, "    %s.%c = (%s).%c;\n",
                            dn, "xyzw"[c], val, "xyzw"[c]);
            }
        }
    }
}

static void build_select(char *out, size_t cap, const char *s0, const char *s1,
                         const char *s2, const char *rel, const char *rhs) {
    static const char comp[4] = { 'x', 'y', 'z', 'w' };
    char p[4][1400];
    for (int k = 0; k < 4; k++) {
        snprintf(p[k], sizeof(p[k]), "(((%s).%c %s %s) ? (%s).%c : (%s).%c)",
                 s0, comp[k], rel, rhs, s1, comp[k], s2, comp[k]);
    }
    snprintf(out, cap, "float4(%s, %s, %s, %s)", p[0], p[1], p[2], p[3]);
}

static void build_cmp01(char *out, size_t cap, const char *s0, const char *s1,
                        const char *rel) {
    static const char comp[4] = { 'x', 'y', 'z', 'w' };
    char p[4][1400];
    for (int k = 0; k < 4; k++) {
        snprintf(p[k], sizeof(p[k]), "(((%s).%c %s (%s).%c) ? 1.0 : 0.0)",
                 s0, comp[k], rel, s1, comp[k]);
    }
    snprintf(out, cap, "float4(%s, %s, %s, %s)", p[0], p[1], p[2], p[3]);
}

int tmnf_translate_dx9_shader_masks(const uint32_t *tokens, uint32_t count, int is_pixel,
                                    uint32_t depth_mask, uint32_t cube_mask,
                                    char *out_msl, size_t out_cap,
                                    char *log, size_t log_cap) {
    if (!tokens || count < 2u || !out_msl || out_cap == 0u) return 0;
    if (log && log_cap) log[0] = '\0';
    out_msl[0] = '\0';
    TmnfShaderInfo info;
    if (!tmnf_shader_analyze(tokens, count, is_pixel, &info)) {
        log_append(log, log_cap, "shader: version token 0x%08X is not %s\n",
                   tokens[0], is_pixel ? "pixel shader" : "vertex shader");
        return 0;
    }

    ShaderCtx ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.is_pixel = is_pixel;
    ctx.major = info.version_major;
    ctx.minor = info.version_minor;
    if (!is_pixel) depth_mask &= 0xFu;
    ctx.depth_mask = depth_mask;
    uint32_t cube_override = is_pixel ? cube_mask : (cube_mask & 0xFu);
    for (int i = 0; i < 16; i++) {
        if (info.ps_dcl_valid[i]) {
            ctx.ps_valid[i] = 1;
            ctx.ps_usage[i] = info.ps_dcl_usage[i];
            ctx.ps_usage_index[i] = info.ps_dcl_usage_index[i];
        }
        if (info.vs_out_valid[i]) {
            ctx.vs_out_valid[i] = 1;
            ctx.vs_out_usage[i] = info.vs_out_usage[i];
            ctx.vs_out_usage_index[i] = info.vs_out_usage_index[i];
        }
    }
    uint32_t sampler_mask = is_pixel ? info.used_sampler_mask : (info.used_sampler_mask & 0xFu);
    ctx.cube_mask = (is_pixel ? info.cube_sampler_mask : (info.cube_sampler_mask & 0xFu)) |
                    cube_override;
    if (!is_pixel) ctx.cube_mask &= 0xFu;

    /* Prescan instructions for DEF/DEFB/DEFI constants and sampler indices. */
    uint32_t p = 1u;
    while (p < count) {
        uint32_t inst = tokens[p++];
        if (inst == 0x0000FFFFu) break;
        if ((inst & 0xFFFFu) == 0xFFFEu) {
            uint32_t skip = (inst >> 16) & 0x7FFFu;
            if (skip >= 2u && p + 1u < count && tokens[p] == 0x314D5452u /* 'RTM1' */)
                ctx.no_fold_mask |= tokens[p + 1u];
            p += skip;
            continue;
        }
        int op = (int)(inst & 0xFFFFu);
        int pc = (int)((inst >> 24) & 0xFu);
        if (ctx.major < 2 && pc == 0) pc = sm1_param_count(op, ctx.major, ctx.minor);
        uint32_t end = p + (uint32_t)pc;
        if (end > count) end = count;
        if (op == 81 && p + 5u <= end) {
            uint32_t dst = tokens[p];
            int rn = reg_num(dst);
            if (rn >= 0 && rn < 32) {
                ctx.has_def[rn] = 1;
                for (int k = 0; k < 4; k++) ctx.defv[rn][k] = bits_to_f32(tokens[p + 1u + (uint32_t)k]);
            }
        } else if (op == 47 && p + 2u <= end) {
            int rn = reg_num(tokens[p]) & 0xF;
            ctx.has_defb[rn] = 1;
            ctx.defb[rn] = tokens[p + 1u] ? 1 : 0;
        } else if (op == 66) {
            int sn = texld_sampler_index(tokens, count, p, end, ctx.major);
            if (!is_pixel) {
                if (!valid_vs_sampler(sn)) sn &= 3;
                sampler_mask |= 1u << (sn & 3);
            } else {
                if (!valid_ps_sampler(sn)) sn = 0;
                sampler_mask |= 1u << sn;
            }
        }
        p = end;
    }

    size_t used = 0u;
    append_text(out_msl, out_cap, &used, "#include <metal_stdlib>\nusing namespace metal;\n");
    if (!is_pixel) {
        append_text(out_msl, out_cap, &used, "struct VSIn {\n");
        int any = 0;
        for (int i = 0; i < 16; i++) {
            if (info.used_input_mask & (1u << i)) {
                append_text(out_msl, out_cap, &used, "    float4 v%d [[attribute(%d)]];\n", i, i);
                any = 1;
            }
        }
        if (!any) append_text(out_msl, out_cap, &used, "    float4 v0 [[attribute(0)]];\n");
        append_text(out_msl, out_cap, &used,
                    "};\n"
                    "struct VSOut {\n"
                    "    float4 position [[position]];\n"
                    "    float4 uv;\n"
                    "    float4 uv1;\n"
                    "    float4 uv2;\n"
                    "    float4 uv3;\n"
                    "    float4 uv4;\n"
                    "    float4 uv5;\n"
                    "    float4 uv6;\n"
                    "    float4 uv7;\n"
                    "    float4 color;\n"
                    "    float4 color1;\n"
                    "    float4 fog;\n"
                    "    float4 pts;\n"
                    "};\n");
        append_text(out_msl, out_cap, &used, "vertex VSOut tmnf_vertex(VSIn in [[stage_in]]");
        for (int i = 0; i < 4; i++) {
            if (sampler_mask & (1u << i)) {
                const char *kind = (ctx.cube_mask & (1u << i)) ? "texturecube" :
                                   (shader_sampler_is_depth(&ctx, i) ? "depth2d" : "texture2d");
                append_text(out_msl, out_cap, &used,
                            ", %s<float> u_samp%d [[texture(%d)]], sampler u_samp%d_sampler [[sampler(%d)]]",
                            kind, i, i, i, i);
            }
        }
        append_text(out_msl, out_cap, &used, ", constant float4 *vc [[buffer(1)]]) {\n");
        append_text(out_msl, out_cap, &used,
                    "    (void)vc;\n"
                    "    int a0x = 0;\n"
                    "    int aLy = 0;\n"
                    "    float outPts = 0.0;\n"
                    "    VSOut out;\n"
                    "    out.position = float4(0.0, 0.0, 0.0, 1.0);\n"
                    "    out.uv = float4(0.0);\n"
                    "    out.uv1 = float4(0.0);\n"
                    "    out.uv2 = float4(0.0);\n"
                    "    out.uv3 = float4(0.0);\n"
                    "    out.uv4 = float4(0.0);\n"
                    "    out.uv5 = float4(0.0);\n"
                    "    out.uv6 = float4(0.0);\n"
                    "    out.uv7 = float4(0.0);\n"
                    "    out.color = float4(1.0);\n"
                    "    out.color1 = float4(1.0);\n"
                    "    out.fog = float4(1.0);\n"
                    "    out.pts = float4(0.0);\n");
        for (int i = 0; i < 32; i++) append_text(out_msl, out_cap, &used, "    float4 r%d = float4(0.0);\n", i);
    } else {
        append_text(out_msl, out_cap, &used,
                    "struct PSIn {\n"
                    "    float4 position [[position]];\n"
                    "    float4 uv;\n"
                    "    float4 uv1;\n"
                    "    float4 uv2;\n"
                    "    float4 uv3;\n"
                    "    float4 uv4;\n"
                    "    float4 uv5;\n"
                    "    float4 uv6;\n"
                    "    float4 uv7;\n"
                    "    float4 color;\n"
                    "    float4 color1;\n"
                    "    float4 fog;\n"
                    "    float4 pts;\n"
                    "};\n");
        append_text(out_msl, out_cap, &used, "fragment float4 tmnf_fragment(PSIn in [[stage_in]]");
        for (int i = 0; i < 16; i++) {
            if (sampler_mask & (1u << i)) {
                const char *kind = (ctx.cube_mask & (1u << i)) ? "texturecube" :
                                   (shader_sampler_is_depth(&ctx, i) ? "depth2d" : "texture2d");
                append_text(out_msl, out_cap, &used,
                            ", %s<float> u_samp%d [[texture(%d)]], sampler u_samp%d_sampler [[sampler(%d)]]",
                            kind, i, i, i, i);
            }
        }
        append_text(out_msl, out_cap, &used,
                    ", constant float4 *pc [[buffer(2)]]"
                    ", constant float4 &u_fogColor [[buffer(3)]]"
                    ", constant float4 &u_alphaParams [[buffer(4)]]"
                    ", bool tmnf_front [[front_facing]]) {\n"
                    "    (void)pc;\n"
                    "    int a0x = 0;\n"
                    "    int aLy = 0;\n"
                    "    float oDepth = 0.0;\n"
                    "    float4 outColor = float4(1.0);\n"
                    "    float4 outColor1 = float4(1.0);\n"
                    "    float4 outColor2 = float4(1.0);\n"
                    "    float4 outColor3 = float4(1.0);\n"
                    "    float4 t0 = in.uv;\n"
                    "    float4 t1 = in.uv1;\n"
                    "    float4 t2 = in.uv2;\n"
                    "    float4 t3 = in.uv3;\n"
                    "    float4 t4 = in.uv4;\n"
                    "    float4 t5 = in.uv5;\n"
                    "    float4 t6 = in.uv6;\n"
                    "    float4 t7 = in.uv7;\n");
        for (int i = 0; i < 32; i++) append_text(out_msl, out_cap, &used, "    float4 r%d = float4(0.0);\n", i);
    }

    p = 1u;
    int ok = 1;
    int loop_depth = 0;
    while (p < count) {
        uint32_t inst = tokens[p++];
        if (inst == 0x0000FFFFu) break;
        if ((inst & 0xFFFFu) == 0xFFFEu) {
            uint32_t skip = (inst >> 16) & 0x7FFFu;
            p += skip;
            continue;
        }
        int op = (int)(inst & 0xFFFFu);
        int pc = (int)((inst >> 24) & 0xFu);
        if (ctx.major < 2 && pc == 0) pc = sm1_param_count(op, ctx.major, ctx.minor);
        uint32_t end = p + (uint32_t)pc;
        if (end > count) {
            log_append(log, log_cap, "shader: truncated instruction at token %u\n", p - 1u);
            ok = 0;
            break;
        }
        if (op == 0 || op == 31 || op == 81 || op == 48 || op == 47 ||
            (inst & 0xFFFFu) == 0xFFFDu) { p = end; continue; }
        if (op == 42) { append_text(out_msl, out_cap, &used, "    } else {\n"); p = end; continue; }
        if (op == 43) { append_text(out_msl, out_cap, &used, "    }\n"); p = end; continue; }
        if (op == 40) { append_text(out_msl, out_cap, &used, "    if (true) {\n"); p = end; continue; }
        if (op == 41) {
            char s0[1024], s1[1024];
            uint32_t pos = p;
            read_src(&ctx, tokens, count, &pos, end, s0, sizeof(s0));
            read_src(&ctx, tokens, count, &pos, end, s1, sizeof(s1));
            static const char *ops[8] = { "==", ">", "==", ">=", "<", "!=", "<=", "==" };
            int cmp = (int)((inst >> 16) & 7u);
            append_text(out_msl, out_cap, &used, "    if ((%s).x %s (%s).x) {\n",
                        s0, ops[cmp], s1);
            p = end;
            continue;
        }
        if (op == 27 || op == 38) {
            append_text(out_msl, out_cap, &used, "    for (int _loop%u = 0; _loop%u < 1; _loop%u++) {\n",
                        p, p, p);
            loop_depth++;
            p = end;
            continue;
        }
        if (op == 29 || op == 39) {
            if (loop_depth > 0) {
                append_text(out_msl, out_cap, &used, "    }\n");
                loop_depth--;
            }
            p = end;
            continue;
        }
        if (op == 44) {
            if (loop_depth > 0) append_text(out_msl, out_cap, &used, "    break;\n");
            p = end;
            continue;
        }
        if (op == 45) {
            char s0[1024], s1[1024];
            uint32_t pos = p;
            read_src(&ctx, tokens, count, &pos, end, s0, sizeof(s0));
            read_src(&ctx, tokens, count, &pos, end, s1, sizeof(s1));
            static const char *ops[8] = { "==", ">", "==", ">=", "<", "!=", "<=", "==" };
            int cmp = (int)((inst >> 16) & 7u);
            if (loop_depth > 0)
                append_text(out_msl, out_cap, &used, "    if ((%s).x %s (%s).x) break;\n",
                            s0, ops[cmp], s1);
            p = end;
            continue;
        }
        if (op == 65) {
            char s0[1024];
            uint32_t pos = p;
            read_src(&ctx, tokens, count, &pos, end, s0, sizeof(s0));
            if (is_pixel)
                append_text(out_msl, out_cap, &used,
                            "    if (any((%s).xyz < float3(0.0))) { discard_fragment(); }\n", s0);
            p = end;
            continue;
        }
        if (op == 91 || op == 92) {
            if (p + 1u > end) { p = end; continue; }
            char dn[64];
            uint32_t dst = tokens[p++];
            char s0[1024];
            uint32_t pos = p;
            read_src(&ctx, tokens, count, &pos, end, s0, sizeof(s0));
            if (is_pixel) {
                char expr[1200];
                snprintf(expr, sizeof(expr), "%s(%s)", op == 91 ? "dfdx" : "dfdy", s0);
                emit_assign(&ctx, out_msl, out_cap, &used, dst, expr, log, log_cap, &ok);
            }
            (void)dn;
            p = end;
            continue;
        }
        if (op == 93) { /* TEXLDD */
            if (p + 1u > end) { p = end; continue; }
            uint32_t dst = tokens[p];
            uint32_t pos = p + 1u;
            char coord[1024], ddx[1024], ddy[1024];
            read_src(&ctx, tokens, count, &pos, end, coord, sizeof(coord));
            uint32_t samp = (pos < end) ? tokens[pos++] : 0u;
            int sn = reg_num(samp);
            if (!is_pixel) { if (!valid_vs_sampler(sn)) sn &= 3; }
            else if (!valid_ps_sampler(sn)) sn = 0;
            read_src(&ctx, tokens, count, &pos, end, ddx, sizeof(ddx));
            read_src(&ctx, tokens, count, &pos, end, ddy, sizeof(ddy));
            char expr[6000];
            if (shader_sampler_is_depth(&ctx, sn)) {
                snprintf(expr, sizeof(expr),
                         "float4(u_samp%d.sample_compare(u_samp%d_sampler, (%s).xy, clamp((%s).z, 0.0, 1.0)))",
                         sn, sn, coord, coord);
            } else if (shader_sampler_is_cube(&ctx, sn)) {
                snprintf(expr, sizeof(expr),
                         "u_samp%d.sample(u_samp%d_sampler, (%s).xyz)",
                         sn, sn, coord);
            } else {
                snprintf(expr, sizeof(expr),
                         "u_samp%d.sample(u_samp%d_sampler, (%s).xy, gradient2d((%s).xy, (%s).xy))",
                         sn, sn, coord, ddx, ddy);
            }
            emit_assign(&ctx, out_msl, out_cap, &used, dst, expr, log, log_cap, &ok);
            p = end;
            continue;
        }
        if (op == 95) { /* TEXLDL */
            if (p + 1u > end) { p = end; continue; }
            uint32_t dst = tokens[p];
            uint32_t pos = p + 1u;
            char coord[1024];
            read_src(&ctx, tokens, count, &pos, end, coord, sizeof(coord));
            uint32_t samp = (pos < end) ? tokens[pos++] : 0u;
            int sn = reg_num(samp);
            if (!is_pixel) { if (!valid_vs_sampler(sn)) sn &= 3; }
            else if (!valid_ps_sampler(sn)) sn = 0;
            char expr[3600];
            if (shader_sampler_is_depth(&ctx, sn)) {
                snprintf(expr, sizeof(expr),
                         "float4(u_samp%d.sample_compare(u_samp%d_sampler, (%s).xy, clamp((%s).z, 0.0, 1.0)))",
                         sn, sn, coord, coord);
            } else if (shader_sampler_is_cube(&ctx, sn)) {
                snprintf(expr, sizeof(expr),
                         "u_samp%d.sample(u_samp%d_sampler, (%s).xyz, level((%s).w))",
                         sn, sn, coord, coord);
            } else {
                snprintf(expr, sizeof(expr),
                         "u_samp%d.sample(u_samp%d_sampler, (%s).xy, level((%s).w))",
                         sn, sn, coord, coord);
            }
            emit_assign(&ctx, out_msl, out_cap, &used, dst, expr, log, log_cap, &ok);
            p = end;
            continue;
        }
        if (op == 63) { /* TEXCRD (ps_1_4): copy a texture coordinate register */
            if (p + 1u > end) { p = end; continue; }
            uint32_t dst = tokens[p];
            uint32_t pos = p + 1u;
            char coord[1024];
            read_src(&ctx, tokens, count, &pos, end, coord, sizeof(coord));
            emit_assign(&ctx, out_msl, out_cap, &used, dst, coord, log, log_cap, &ok);
            p = end;
            continue;
        }
        if (op == 66) { /* TEXLD / TEXLDP / TEXLDB / TEX */
            if (ctx.major >= 2) {
                if (p + 1u > end) { p = end; continue; }
                uint32_t dst = tokens[p];
                uint32_t pos = p + 1u;
                char coord[1024];
                read_src(&ctx, tokens, count, &pos, end, coord, sizeof(coord));
                uint32_t samp = (pos < end) ? tokens[pos++] : 0u;
                int sn = reg_num(samp);
                if (!is_pixel) { if (!valid_vs_sampler(sn)) sn = 0; }
                else if (!valid_ps_sampler(sn)) sn = 0;
                int proj = (inst & 0x00010000u) != 0;
                int bias = (inst & 0x00020000u) != 0;
                int cube = shader_sampler_is_cube(&ctx, sn);
                int depth = shader_sampler_is_depth(&ctx, sn);
                char coordbuf[1400];
                if (depth && !cube) {
                    char expr[7000];
                    if (proj) {
                        snprintf(expr, sizeof(expr),
                                 "float4(u_samp%d.sample_compare(u_samp%d_sampler, "
                                 "((%s).xy / ((%s).w == 0.0 ? 1e-6 : (%s).w)), "
                                 "clamp(((%s).z / ((%s).w == 0.0 ? 1e-6 : (%s).w)), 0.0, 1.0)))",
                                 sn, sn, coord, coord, coord, coord, coord, coord);
                    } else {
                        snprintf(expr, sizeof(expr),
                                 "float4(u_samp%d.sample_compare(u_samp%d_sampler, (%s).xy, "
                                 "clamp((%s).z, 0.0, 1.0)))",
                                 sn, sn, coord, coord);
                    }
                    emit_assign(&ctx, out_msl, out_cap, &used, dst, expr, log, log_cap, &ok);
                    p = end;
                    continue;
                }
                if (cube) {
                    if (proj) snprintf(coordbuf, sizeof(coordbuf), "((%s).xyz / ((%s).w == 0.0 ? 1e-6 : (%s).w))", coord, coord, coord);
                    else snprintf(coordbuf, sizeof(coordbuf), "(%s).xyz", coord);
                } else if (proj) {
                    snprintf(coordbuf, sizeof(coordbuf), "((%s).xy / ((%s).w == 0.0 ? 1e-6 : (%s).w))", coord, coord, coord);
                } else {
                    snprintf(coordbuf, sizeof(coordbuf), "(%s).xy", coord);
                }
                char expr[2200];
                if (!is_pixel) {
                    snprintf(expr, sizeof(expr), "u_samp%d.sample(u_samp%d_sampler, %s, level(0.0))",
                             sn, sn, coordbuf);
                } else if (bias) {
                    snprintf(expr, sizeof(expr), "u_samp%d.sample(u_samp%d_sampler, %s, bias((%s).w))",
                             sn, sn, coordbuf, coord);
                } else {
                    snprintf(expr, sizeof(expr), "u_samp%d.sample(u_samp%d_sampler, %s)", sn, sn, coordbuf);
                }
                emit_assign(&ctx, out_msl, out_cap, &used, dst, expr, log, log_cap, &ok);
            } else {
                if (p >= end) { p = end; continue; }
                uint32_t dst = tokens[p];
                int sn = reg_num(dst);
                if (!valid_ps_sampler(sn)) sn = 0;
                char coord[1024];
                if (ctx.minor >= 4 && p + 1u < end) {
                    /* ps_1_4: texld rN, src samples stage N using the source
                     * operand (tM, or a temp register with _dz/_dw projection). */
                    uint32_t pos = p + 1u;
                    read_src(&ctx, tokens, count, &pos, end, coord, sizeof(coord));
                } else {
                    char tc[32];
                    texcoord_name(sn, tc, sizeof(tc));
                    snprintf(coord, sizeof(coord), "%s", tc);
                }
                char expr[2200];
                snprintf(expr, sizeof(expr), "u_samp%d.sample(u_samp%d_sampler, (%s).%s)",
                         sn, sn, coord, shader_sampler_is_cube(&ctx, sn) ? "xyz" : "xy");
                emit_assign(&ctx, out_msl, out_cap, &used, dst, expr, log, log_cap, &ok);
            }
            p = end;
            continue;
        }
        if (op == 17) { /* DST */
            if (p + 3u > end) { p = end; continue; }
            uint32_t dst = tokens[p];
            uint32_t pos = p + 1u;
            char s0[1024], s1[1024], expr[2400];
            read_src(&ctx, tokens, count, &pos, end, s0, sizeof(s0));
            read_src(&ctx, tokens, count, &pos, end, s1, sizeof(s1));
            snprintf(expr, sizeof(expr), "float4(1.0, (%s).y * (%s).y, (%s).z, (%s).w)",
                     s0, s1, s0, s1);
            emit_assign(&ctx, out_msl, out_cap, &used, dst, expr, log, log_cap, &ok);
            p = end;
            continue;
        }
        if (op == 20 || op == 21 || op == 22 || op == 23 || op == 24) { /* matrix ops */
            if (p + 2u > end) { p = end; continue; }
            uint32_t dst = tokens[p];
            uint32_t pos = p + 1u;
            char s0[1024];
            read_src(&ctx, tokens, count, &pos, end, s0, sizeof(s0));
            uint32_t ctok = (pos < end) ? tokens[pos++] : 0u;
            int cr = reg_num(ctok);
            const char *cp = is_pixel ? "pc" : "vc";
            int rows = (op == 20 || op == 22) ? 4 : (op == 24 ? 2 : 3);
            int dp3 = (op == 22 || op == 23 || op == 24);
            char comp[4][1300];
            for (int r = 0; r < 4; r++) {
                if (r < rows) {
                    if (dp3) snprintf(comp[r], sizeof(comp[r]), "dot((%s).xyz, %s[%d].xyz)", s0, cp, cr + r);
                    else snprintf(comp[r], sizeof(comp[r]), "dot(%s, %s[%d])", s0, cp, cr + r);
                } else {
                    snprintf(comp[r], sizeof(comp[r]), "0.0");
                }
            }
            char expr[2400];
            snprintf(expr, sizeof(expr), "float4(%s, %s, %s, %s)", comp[0], comp[1], comp[2], comp[3]);
            emit_assign(&ctx, out_msl, out_cap, &used, dst, expr, log, log_cap, &ok);
            p = end;
            continue;
        }
        if (op == 80 || op == 88 || op == 18 || op == 4 || op == 90 ||
            op == 1 || op == 2 || op == 3 || op == 5 || op == 6 || op == 7 ||
            op == 8 || op == 9 || op == 10 || op == 11 || op == 12 || op == 13 ||
            op == 14 || op == 15 || op == 16 || op == 19 || op == 32 || op == 33 ||
            op == 35 || op == 36 || op == 37 || op == 46 || op == 78 || op == 79) {
            if (p + 1u > end) { p = end; continue; }
            uint32_t dst = tokens[p];
            uint32_t pos = p + 1u;
            char s0[1024], s1[1024], s2[1024], expr[2400];
            s0[0] = s1[0] = s2[0] = '\0';
            if (op == 1 || op == 6 || op == 7 || op == 14 || op == 15 || op == 16 ||
                op == 19 || op == 35 || op == 36 || op == 37 || op == 46 ||
                op == 78 || op == 79) {
                read_src(&ctx, tokens, count, &pos, end, s0, sizeof(s0));
                if (op == 1 || op == 46) snprintf(expr, sizeof(expr), "%s", s0);
                else if (op == 6) snprintf(expr, sizeof(expr), "float4(1.0 / (((%s).x == 0.0) ? 1e-6 : (%s).x))", s0, s0);
                else if (op == 7) snprintf(expr, sizeof(expr), "float4(rsqrt(max(abs((%s).x), 1e-6)))", s0);
                else if (op == 14 || op == 78) snprintf(expr, sizeof(expr), "float4(exp2((%s).x))", s0);
                else if (op == 15 || op == 79) snprintf(expr, sizeof(expr), "float4(log2(max(abs((%s).x), 1e-6)))", s0);
                else if (op == 19) snprintf(expr, sizeof(expr), "fract(%s)", s0);
                else if (op == 35) snprintf(expr, sizeof(expr), "abs(%s)", s0);
                else if (op == 36) snprintf(expr, sizeof(expr), "((%s) * rsqrt(max(dot((%s).xyz, (%s).xyz), 1e-12)))", s0, s0, s0);
                else if (op == 37) snprintf(expr, sizeof(expr), "float4(cos((%s).x), sin((%s).x), 0.0, 1.0)", s0, s0);
                else if (op == 16) snprintf(expr, sizeof(expr), "float4(1.0, max((%s).x, 0.0), (((%s).x > 0.0 && (%s).y > 0.0) ? pow((%s).y, clamp((%s).w, -128.0, 128.0)) : 0.0), 1.0)", s0, s0, s0, s0, s0);
                else snprintf(expr, sizeof(expr), "float4(0.0)");
            } else if (op == 2 || op == 3 || op == 5 || op == 8 || op == 9 ||
                       op == 10 || op == 11 || op == 12 || op == 13 || op == 32 ||
                       op == 33) {
                read_src(&ctx, tokens, count, &pos, end, s0, sizeof(s0));
                read_src(&ctx, tokens, count, &pos, end, s1, sizeof(s1));
                if (op == 2) snprintf(expr, sizeof(expr), "(%s) + (%s)", s0, s1);
                else if (op == 3) snprintf(expr, sizeof(expr), "(%s) - (%s)", s0, s1);
                else if (op == 5) snprintf(expr, sizeof(expr), "(%s) * (%s)", s0, s1);
                else if (op == 8) snprintf(expr, sizeof(expr), "float4(dot((%s).xyz, (%s).xyz))", s0, s1);
                else if (op == 9) snprintf(expr, sizeof(expr), "float4(dot(%s, %s))", s0, s1);
                else if (op == 10) snprintf(expr, sizeof(expr), "min(%s, %s)", s0, s1);
                else if (op == 11) snprintf(expr, sizeof(expr), "max(%s, %s)", s0, s1);
                else if (op == 12) build_cmp01(expr, sizeof(expr), s0, s1, "<");
                else if (op == 13) build_cmp01(expr, sizeof(expr), s0, s1, ">=");
                else if (op == 32) snprintf(expr, sizeof(expr), "float4(pow(max(abs((%s).x), 1e-6), (%s).x))", s0, s1);
                else snprintf(expr, sizeof(expr), "float4(cross((%s).xyz, (%s).xyz), 0.0)", s0, s1);
            } else if (op == 4) {
                read_src(&ctx, tokens, count, &pos, end, s0, sizeof(s0));
                read_src(&ctx, tokens, count, &pos, end, s1, sizeof(s1));
                read_src(&ctx, tokens, count, &pos, end, s2, sizeof(s2));
                snprintf(expr, sizeof(expr), "(%s) * (%s) + (%s)", s0, s1, s2);
            } else if (op == 18) {
                read_src(&ctx, tokens, count, &pos, end, s0, sizeof(s0));
                read_src(&ctx, tokens, count, &pos, end, s1, sizeof(s1));
                read_src(&ctx, tokens, count, &pos, end, s2, sizeof(s2));
                snprintf(expr, sizeof(expr), "mix(%s, %s, %s)", s2, s1, s0);
            } else if (op == 90) {
                read_src(&ctx, tokens, count, &pos, end, s0, sizeof(s0));
                read_src(&ctx, tokens, count, &pos, end, s1, sizeof(s1));
                read_src(&ctx, tokens, count, &pos, end, s2, sizeof(s2));
                snprintf(expr, sizeof(expr), "float4(dot((%s).xy, (%s).xy) + (%s).x)", s0, s1, s2);
            } else { /* CND / CMP */
                read_src(&ctx, tokens, count, &pos, end, s0, sizeof(s0));
                read_src(&ctx, tokens, count, &pos, end, s1, sizeof(s1));
                read_src(&ctx, tokens, count, &pos, end, s2, sizeof(s2));
                if (op == 88) build_select(expr, sizeof(expr), s0, s1, s2, ">=", "0.0");
                else build_select(expr, sizeof(expr), s0, s1, s2, ">", "0.5");
            }
            emit_assign(&ctx, out_msl, out_cap, &used, dst, expr, log, log_cap, &ok);
            p = end;
            continue;
        }
        if (op == 18) { p = end; continue; }
        append_text(out_msl, out_cap, &used, "    // unimpl dx9 op %d\n", op);
        p = end;
    }

    if (!is_pixel) {
        append_text(out_msl, out_cap, &used, "    return out;\n}\n");
    } else {
        if (ctx.major < 2 && ctx.ps1_r0_used) {
            append_text(out_msl, out_cap, &used, "    outColor = r0;\n");
        }
        append_text(out_msl, out_cap, &used,
                    "    if (u_alphaParams.y > 0.5) {\n"
                    "        float _a = outColor.a;\n"
                    "        bool _pass = true;\n"
                    "        if (u_alphaParams.z < 1.5) _pass = false;\n"
                    "        else if (u_alphaParams.z < 2.5) _pass = _a < u_alphaParams.x;\n"
                    "        else if (u_alphaParams.z < 3.5) _pass = abs(_a - u_alphaParams.x) < 0.004;\n"
                    "        else if (u_alphaParams.z < 4.5) _pass = _a <= u_alphaParams.x;\n"
                    "        else if (u_alphaParams.z < 5.5) _pass = _a > u_alphaParams.x;\n"
                    "        else if (u_alphaParams.z < 6.5) _pass = abs(_a - u_alphaParams.x) >= 0.004;\n"
                    "        else if (u_alphaParams.z < 7.5) _pass = _a >= u_alphaParams.x;\n"
                    "        if (!_pass) discard_fragment();\n"
                    "    }\n");
        if (ctx.major < 3) {
            append_text(out_msl, out_cap, &used,
                        "    if (u_fogColor.a > 0.5) {\n"
                        "        outColor.rgb = mix(u_fogColor.rgb, outColor.rgb, float3(clamp(in.fog.x, 0.0, 1.0)));\n"
                        "    }\n");
        }
        append_text(out_msl, out_cap, &used, "    return outColor;\n}\n");
    }
    if (!ok) return 0;
    if (log && log_cap && log[0] == '\0') {
        log_append(log, log_cap, "shader: translated %s SM%d bytecode\n",
                   is_pixel ? "pixel" : "vertex", info.version_major);
    }
    return 1;
}

int tmnf_translate_dx9_shader_depth(const uint32_t *tokens, uint32_t count, int is_pixel,
                                    uint32_t depth_mask, char *out_msl, size_t out_cap,
                                    char *log, size_t log_cap) {
    return tmnf_translate_dx9_shader_masks(tokens, count, is_pixel, depth_mask, 0u,
                                           out_msl, out_cap, log, log_cap);
}

int tmnf_translate_dx9_shader(const uint32_t *tokens, uint32_t count, int is_pixel,
                              char *out_msl, size_t out_cap,
                              char *log, size_t log_cap) {
    return tmnf_translate_dx9_shader_masks(tokens, count, is_pixel, 0u, 0u,
                                           out_msl, out_cap, log, log_cap);
}
