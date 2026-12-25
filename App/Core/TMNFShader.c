#include "TMNFShader.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

typedef struct {
    int is_pixel;
    int has_def[32];
    float defv[32][4];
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
            if (rt == 10 && rn >= 0 && rn < 16) {
                /* A declared sampler. It only needs binding when texld uses it;
                 * mark it here as well so the renderer can bind a texture for
                 * shaders whose texld appears before the declaration. */
                info->used_sampler_mask |= 1u << rn;
            }
        } else if (op == 66 && pc >= 3) {
            uint32_t s = tokens[idx + 2u];
            int rn = reg_num(s);
            if (reg_type(s) == 10 && rn >= 0 && rn < 16) {
                info->used_sampler_mask |= 1u << rn;
            }
        }
        if (!is_pixel && op != 81 && op != 48 && op != 47) {
            /* Any source operand of type v# is also an input, even without a
             * DCL (vs_1_1 shaders assembled straight from asm). */
            int start = (op == 31) ? (int)(idx + 2u) : (int)idx;
            for (uint32_t t = (uint32_t)start; t < next; t++) {
                int rt = reg_type(tokens[t]);
                int rn = reg_num(tokens[t]);
                if (rt == 1 && rn >= 0 && rn < 16) info->used_input_mask |= 1u << rn;
            }
        }
        idx = next;
    }
    return 1;
}

static int source_expr(ShaderCtx *ctx, uint32_t tok, char *out, size_t cap) {
    int rt = reg_type(tok);
    int rn = reg_num(tok);
    unsigned int sw = (tok >> 16) & 0xFFu;
    unsigned int mod = (tok >> 24) & 0xFu;
    char base[512];
    char expr[640];
    if (rt == 2 && rn < 32 && ctx->has_def[rn]) {
        float vals[4];
        for (int k = 0; k < 4; k++) {
            int idx = (int)((sw >> (2 * k)) & 3u);
            vals[k] = ctx->defv[rn][idx];
        }
        snprintf(base, sizeof(base), "float4(%.7g, %.7g, %.7g, %.7g)",
                 vals[0], vals[1], vals[2], vals[3]);
        snprintf(expr, sizeof(expr), "%s", base);
    } else {
        char name[64];
        if (rt == 0) snprintf(name, sizeof(name), "r%d", rn);
        else if (rt == 1) {
            if (ctx->is_pixel) snprintf(name, sizeof(name), "in.color");
            else snprintf(name, sizeof(name), "in.v%d", rn);
        } else if (rt == 2) {
            snprintf(name, sizeof(name), "%s[%d]", ctx->is_pixel ? "pc" : "vc", rn);
        } else if (rt == 3) {
            if (ctx->is_pixel && rn == 1) snprintf(name, sizeof(name), "in.uv1");
            else if (ctx->is_pixel && rn == 2) snprintf(name, sizeof(name), "in.uv2");
            else if (ctx->is_pixel && rn == 3) snprintf(name, sizeof(name), "in.uv3");
            else snprintf(name, sizeof(name), "in.uv");
        } else if (rt == 10) {
            snprintf(name, sizeof(name), "u_samp%d", rn);
        } else {
            snprintf(name, sizeof(name), "float4(0.0)");
        }
        if (sw == 0xE4u) {
            snprintf(base, sizeof(base), "%s", name);
        } else {
            static const char ch[4] = { 'x', 'y', 'z', 'w' };
            snprintf(base, sizeof(base), "%s.%c%c%c%c", name,
                     ch[sw & 3u], ch[(sw >> 2) & 3u],
                     ch[(sw >> 4) & 3u], ch[(sw >> 6) & 3u]);
        }
        snprintf(expr, sizeof(expr), "%s", base);
    }
    switch (mod) {
        case 1: snprintf(out, cap, "-(%s)", expr); break;
        case 2: snprintf(out, cap, "((%s) - float4(0.5))", expr); break;
        case 3: snprintf(out, cap, "(-((%s) - float4(0.5)))", expr); break;
        case 4: snprintf(out, cap, "((%s) * float4(2.0) - float4(1.0))", expr); break;
        case 5: snprintf(out, cap, "(-((%s) * float4(2.0) - float4(1.0)))", expr); break;
        case 6: snprintf(out, cap, "(float4(1.0) - (%s))", expr); break;
        case 7: snprintf(out, cap, "((%s) * float4(2.0))", expr); break;
        case 11: snprintf(out, cap, "abs(%s)", expr); break;
        case 12: snprintf(out, cap, "(-abs(%s))", expr); break;
        default: snprintf(out, cap, "%s", expr); break;
    }
    return 0;
}

static int dest_name(uint32_t tok, int is_pixel, char *out, size_t cap) {
    int rt = reg_type(tok);
    int rn = reg_num(tok);
    if (rt == 0) { snprintf(out, cap, "r%d", rn); return 1; }
    if (!is_pixel) {
        if (rt == 4) {
            if (rn == 0) snprintf(out, cap, "out.position");
            else if (rn == 1) snprintf(out, cap, "out.fog");
            else snprintf(out, cap, "out.pts");
            return 1;
        }
        if (rt == 5) { snprintf(out, cap, "out.color"); return 1; }
        if (rt == 6) {
            if (rn == 0) snprintf(out, cap, "out.uv");
            else if (rn == 1) snprintf(out, cap, "out.uv1");
            else if (rn == 2) snprintf(out, cap, "out.uv2");
            else if (rn == 3) snprintf(out, cap, "out.uv3");
            else snprintf(out, cap, "out.uv");
            return 1;
        }
        if (rt == 9) { snprintf(out, cap, "out.pts"); return 1; }
    } else {
        if (rt == 8) {
            if (rn == 0) snprintf(out, cap, "outColor");
            else { snprintf(out, cap, "outColor%d", rn); return 0; }
            return 1;
        }
        if (rt == 3) { snprintf(out, cap, "t%d", rn); return 1; }
    }
    return 0;
}

static void build_select(char *out, size_t cap, const char *s0, const char *s1,
                         const char *s2, const char *rel, const char *rhs) {
    static const char comp[4] = { 'x', 'y', 'z', 'w' };
    char p[4][640];
    for (int k = 0; k < 4; k++) {
        snprintf(p[k], sizeof(p[k]), "(((%s).%c %s %s) ? (%s).%c : (%s).%c)",
                 s0, comp[k], rel, rhs, s1, comp[k], s2, comp[k]);
    }
    snprintf(out, cap, "float4(%s, %s, %s, %s)", p[0], p[1], p[2], p[3]);
}

static void emit_assign(char *out_msl, size_t out_cap, size_t *used, uint32_t dst,
                        const char *expr, int is_pixel, char *log, size_t log_cap,
                        int *ok) {
    char dn[64];
    if (!dest_name(dst, is_pixel, dn, sizeof(dn))) {
        log_append(log, log_cap, "shader: unsupported destination register\n");
        *ok = 0;
        return;
    }
    char val[2400];
    if (dst & 0x00100000u) snprintf(val, sizeof(val), "clamp((%s), float4(0.0), float4(1.0))", expr);
    else snprintf(val, sizeof(val), "%s", expr);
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

int tmnf_translate_dx9_shader(const uint32_t *tokens, uint32_t count, int is_pixel,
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
    int used_input[32];
    memset(used_input, 0, sizeof(used_input));
    for (int i = 0; i < 16; i++) {
        if (info.used_input_mask & (1u << i)) used_input[i] = 1;
    }
    int used_sampler[16];
    memset(used_sampler, 0, sizeof(used_sampler));
    for (int i = 0; i < 16; i++) {
        if (info.used_sampler_mask & (1u << i)) used_sampler[i] = 1;
    }

    /* Collect def constant values. */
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
        uint32_t next = idx + (uint32_t)pc;
        if (next > count) break;
        if (op == 81 && pc >= 5) {
            uint32_t dst = tokens[idx];
            int rn = reg_num(dst);
            if (rn >= 0 && rn < 32) {
                ctx.has_def[rn] = 1;
                for (int k = 0; k < 4; k++) ctx.defv[rn][k] = bits_to_f32(tokens[idx + 1u + (uint32_t)k]);
            }
        }
        idx = next;
    }

    size_t used = 0u;
    append_text(out_msl, out_cap, &used, "#include <metal_stdlib>\nusing namespace metal;\n");
    if (!is_pixel) {
        append_text(out_msl, out_cap, &used, "struct VSIn {\n");
        int any = 0;
        for (int i = 0; i < 16; i++) {
            if (used_input[i]) {
                append_text(out_msl, out_cap, &used, "    float4 v%d [[attribute(%d)]];\n", i, i);
                any = 1;
            }
        }
        if (!any) append_text(out_msl, out_cap, &used, "    float4 v0 [[attribute(0)]];\n");
        append_text(out_msl, out_cap, &used, "};\nstruct VSOut {\n    float4 position [[position]];\n    float4 uv;\n    float4 uv1;\n    float4 uv2;\n    float4 uv3;\n    float4 color;\n    float4 fog;\n    float4 pts;\n};\n");
        append_text(out_msl, out_cap, &used, "vertex VSOut tmnf_vertex(VSIn in [[stage_in]]");
        for (int i = 0; i < 16; i++) {
            if (used_sampler[i]) {
                append_text(out_msl, out_cap, &used,
                            ", texture2d<float> u_samp%d [[texture(%d)]], sampler u_samp%d_sampler [[sampler(%d)]]",
                            i, i, i, i);
            }
        }
        append_text(out_msl, out_cap, &used, ", constant float4 *vc [[buffer(1)]]) {\n");
        append_text(out_msl, out_cap, &used,
                    "    (void)vc;\n    VSOut out;\n    out.position = float4(0.0, 0.0, 0.0, 1.0);\n"
                    "    out.uv = float4(0.0);\n    out.uv1 = float4(0.0);\n"
                    "    out.uv2 = float4(0.0);\n    out.uv3 = float4(0.0);\n"
                    "    out.color = float4(1.0);\n    out.fog = float4(1.0);\n"
                    "    out.pts = float4(0.0, 0.0, 0.0, 1.0);\n");
        for (int i = 0; i < 16; i++) append_text(out_msl, out_cap, &used, "    float4 r%d = float4(0.0);\n", i);
    } else {
        append_text(out_msl, out_cap, &used,
                    "struct PSIn {\n    float4 position [[position]];\n    float4 uv;\n"
                    "    float4 uv1;\n    float4 uv2;\n    float4 uv3;\n    float4 color;\n    float4 fog;\n    float4 pts;\n};\n");
        append_text(out_msl, out_cap, &used, "fragment float4 tmnf_fragment(PSIn in [[stage_in]]");
        for (int i = 0; i < 16; i++) {
            if (used_sampler[i]) {
                append_text(out_msl, out_cap, &used,
                            ", texture2d<float> u_samp%d [[texture(%d)]], sampler u_samp%d_sampler [[sampler(%d)]]",
                            i, i, i, i);
            }
        }
        append_text(out_msl, out_cap, &used, ", constant float4 *pc [[buffer(2)]]) {\n    (void)pc;\n    float4 outColor = float4(0.0);\n");
        for (int i = 0; i < 16; i++) append_text(out_msl, out_cap, &used, "    float4 r%d = float4(0.0);\n", i);
    }

    idx = 1u;
    int ok = 1;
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
        uint32_t next = idx + (uint32_t)pc;
        if (next > count) {
            log_append(log, log_cap, "shader: truncated instruction at token %u\n", idx - 1u);
            ok = 0;
            break;
        }
        if (op == 0 || op == 31 || op == 81) { idx = next; continue; }
        if (op == 42) { append_text(out_msl, out_cap, &used, "    } else {\n"); idx = next; continue; }
        if (op == 43) { append_text(out_msl, out_cap, &used, "    }\n"); idx = next; continue; }
        if (op == 40) { append_text(out_msl, out_cap, &used, "    if (true) {\n"); idx = next; continue; }
        if (op == 41) {
            if (pc < 2) { ok = 0; break; }
            char s0[640], s1[640];
            source_expr(&ctx, tokens[idx], s0, sizeof(s0));
            source_expr(&ctx, tokens[idx + 1u], s1, sizeof(s1));
            static const char *ops[8] = { "==", ">", "==", ">=", "<", "!=", "<=", "==" };
            int cmp = (int)((inst >> 16) & 7u);
            append_text(out_msl, out_cap, &used, "    if ((%s).x %s (%s).x) {\n",
                        s0, ops[cmp], s1);
            idx = next;
            continue;
        }
        if (op == 65) {
            if (pc < 1) { ok = 0; break; }
            char s0[640];
            source_expr(&ctx, tokens[idx], s0, sizeof(s0));
            if (is_pixel)
                append_text(out_msl, out_cap, &used,
                            "    if (any((%s).xyz < float3(0.0))) { discard_fragment(); }\n", s0);
            idx = next;
            continue;
        }
        if (op == 1 || op == 2 || op == 3 || op == 4 || op == 5 || op == 6 || op == 7 ||
            op == 8 || op == 9 || op == 10 || op == 11 || op == 14 || op == 15 ||
            op == 19 || op == 20 || op == 35 || op == 66 || op == 80 || op == 88) {
            int minpc = 2;
            if (op == 2 || op == 3 || op == 5 || op == 8 || op == 9 || op == 10 ||
                op == 11 || op == 20 || op == 66) minpc = 3;
            if (op == 4 || op == 80 || op == 88) minpc = 4;
            if (pc < minpc) { ok = 0; break; }
            uint32_t dst = tokens[idx];
            char s0[640], s1[640], s2[640], expr[2400];
            if (op == 1) {
                source_expr(&ctx, tokens[idx + 1u], s0, sizeof(s0));
                snprintf(expr, sizeof(expr), "%s", s0);
            } else if (op == 2 || op == 3 || op == 5 || op == 10 || op == 11) {
                source_expr(&ctx, tokens[idx + 1u], s0, sizeof(s0));
                source_expr(&ctx, tokens[idx + 2u], s1, sizeof(s1));
                if (op == 2) snprintf(expr, sizeof(expr), "(%s) + (%s)", s0, s1);
                else if (op == 3) snprintf(expr, sizeof(expr), "(%s) - (%s)", s0, s1);
                else if (op == 5) snprintf(expr, sizeof(expr), "(%s) * (%s)", s0, s1);
                else if (op == 10) snprintf(expr, sizeof(expr), "min(%s, %s)", s0, s1);
                else snprintf(expr, sizeof(expr), "max(%s, %s)", s0, s1);
            } else if (op == 4) {
                source_expr(&ctx, tokens[idx + 1u], s0, sizeof(s0));
                source_expr(&ctx, tokens[idx + 2u], s1, sizeof(s1));
                source_expr(&ctx, tokens[idx + 3u], s2, sizeof(s2));
                snprintf(expr, sizeof(expr), "(%s) * (%s) + (%s)", s0, s1, s2);
            } else if (op == 6 || op == 7 || op == 14 || op == 15 || op == 19 || op == 35) {
                source_expr(&ctx, tokens[idx + 1u], s0, sizeof(s0));
                if (op == 6) snprintf(expr, sizeof(expr), "float4(1.0 / ((%s).x == 0.0 ? 1e-6 : (%s).x))", s0, s0);
                else if (op == 7) snprintf(expr, sizeof(expr), "float4(rsqrt(max(abs((%s).x), 1e-6)))", s0);
                else if (op == 14) snprintf(expr, sizeof(expr), "float4(exp2((%s).x))", s0);
                else if (op == 15) snprintf(expr, sizeof(expr), "float4(log2(max(abs((%s).x), 1e-6)))", s0);
                else if (op == 19) snprintf(expr, sizeof(expr), "fract(%s)", s0);
                else snprintf(expr, sizeof(expr), "abs(%s)", s0);
            } else if (op == 8) {
                source_expr(&ctx, tokens[idx + 1u], s0, sizeof(s0));
                source_expr(&ctx, tokens[idx + 2u], s1, sizeof(s1));
                snprintf(expr, sizeof(expr), "float4(dot((%s).xyz, (%s).xyz))", s0, s1);
            } else if (op == 9) {
                source_expr(&ctx, tokens[idx + 1u], s0, sizeof(s0));
                source_expr(&ctx, tokens[idx + 2u], s1, sizeof(s1));
                snprintf(expr, sizeof(expr), "float4(dot(%s, %s))", s0, s1);
            } else if (op == 20) {
                source_expr(&ctx, tokens[idx + 1u], s0, sizeof(s0));
                int cr = reg_num(tokens[idx + 2u]);
                const char *cp = is_pixel ? "pc" : "vc";
                snprintf(expr, sizeof(expr),
                         "float4(dot(%s, %s[%d]), dot(%s, %s[%d]), dot(%s, %s[%d]), dot(%s, %s[%d]))",
                         s0, cp, cr, s0, cp, cr + 1, s0, cp, cr + 2, s0, cp, cr + 3);
            } else if (op == 80 || op == 88) {
                source_expr(&ctx, tokens[idx + 1u], s0, sizeof(s0));
                source_expr(&ctx, tokens[idx + 2u], s1, sizeof(s1));
                source_expr(&ctx, tokens[idx + 3u], s2, sizeof(s2));
                if (op == 88) build_select(expr, sizeof(expr), s0, s1, s2, ">=", "0.0");
                else build_select(expr, sizeof(expr), s0, s1, s2, ">", "0.5");
            } else { /* TEXLD / TEXLDP */
                source_expr(&ctx, tokens[idx + 1u], s0, sizeof(s0));
                int sn = reg_num(tokens[idx + 2u]);
                if (sn < 0 || sn > 15) sn = 0;
                int proj = (inst & 0x00010000u) != 0;
                const char *coord = proj ? "((%s).xy / (%s).w)" : "(%s).xy";
                char coordbuf[700];
                if (proj) snprintf(coordbuf, sizeof(coordbuf), coord, s0, s0);
                else snprintf(coordbuf, sizeof(coordbuf), coord, s0);
                if (is_pixel) {
                    snprintf(expr, sizeof(expr), "u_samp%d.sample(u_samp%d_sampler, %s)",
                             sn, sn, coordbuf);
                } else {
                    snprintf(expr, sizeof(expr), "u_samp%d.sample(u_samp%d_sampler, %s, level(0.0))",
                             sn, sn, coordbuf);
                }
            }
            emit_assign(out_msl, out_cap, &used, dst, expr, is_pixel, log, log_cap, &ok);
            if (!ok) break;
            idx = next;
            continue;
        }
        log_append(log, log_cap, "shader: unsupported opcode %d (0x%04X)\n", op, op);
        ok = 0;
        break;
    }

    if (!is_pixel) append_text(out_msl, out_cap, &used, "    return out;\n}\n");
    else append_text(out_msl, out_cap, &used, "    return outColor;\n}\n");
    if (!ok) return 0;
    if (log && log_cap && log[0] == '\0') {
        log_append(log, log_cap, "shader: translated %s SM%d bytecode\n",
                   is_pixel ? "pixel" : "vertex", info.version_major);
    }
    return 1;
}
