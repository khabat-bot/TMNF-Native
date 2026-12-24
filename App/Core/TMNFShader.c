#include "TMNFShader.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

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

static void swizzle_suffix(uint32_t tok, char out[8]) {
    unsigned sw = (tok >> 16) & 0xFFu;
    if (sw == 0xE4u || sw == 0u) { out[0] = '\0'; return; }
    static const char ch[4] = { 'x', 'y', 'z', 'w' };
    out[0] = '.';
    out[1] = ch[sw & 3u];
    out[2] = ch[(sw >> 2) & 3u];
    out[3] = ch[(sw >> 4) & 3u];
    out[4] = ch[(sw >> 6) & 3u];
    out[5] = '\0';
}

static int source_expr(uint32_t tok, int is_pixel, char *out, size_t cap) {
    int rt = reg_type(tok);
    int rn = reg_num(tok);
    char base[64];
    if (rt == 0) snprintf(base, sizeof(base), "r%d", rn);
    else if (rt == 1) {
        if (!is_pixel) snprintf(base, sizeof(base), "in.v%d", rn);
        else snprintf(base, sizeof(base), "in.uv");
    } else if (rt == 2) {
        snprintf(base, sizeof(base), "%s[%d]", is_pixel ? "pc" : "vc", rn);
    } else if (rt == 3) {
        snprintf(base, sizeof(base), "in.uv");
    } else if (rt == 10) {
        snprintf(base, sizeof(base), "u_samp%d", rn);
    } else if (rt == 15) {
        snprintf(base, sizeof(base), "float4(0.0)");
    } else {
        snprintf(base, sizeof(base), "float4(0.0)");
    }
    char sw[8];
    swizzle_suffix(tok, sw);
    snprintf(out, cap, "%s%s", base, sw);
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
        if (rt == 6) { snprintf(out, cap, "out.uv"); return 1; }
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

static uint32_t f32_bits_to_u32(uint32_t bits) { return bits; }

int tmnf_translate_dx9_shader(const uint32_t *tokens, uint32_t count, int is_pixel,
                              char *out_msl, size_t out_cap,
                              char *log, size_t log_cap) {
    if (!tokens || count < 2u || !out_msl || out_cap == 0u) return 0;
    if (log && log_cap) log[0] = '\0';
    out_msl[0] = '\0';

    uint32_t ver = tokens[0];
    int ver_ps = ((ver >> 16) == 0xFFFFu);
    int ver_vs = ((ver >> 16) == 0xFFFEu);
    if ((is_pixel && !ver_ps) || (!is_pixel && !ver_vs)) {
        log_append(log, log_cap, "shader: version token 0x%08X is not %s\n",
                   ver, is_pixel ? "pixel shader" : "vertex shader");
        return 0;
    }

    int used_input[32];
    memset(used_input, 0, sizeof(used_input));
    int used_sampler[16];
    memset(used_sampler, 0, sizeof(used_sampler));

    /* Collect DCL inputs/samplers first so declarations are complete. */
    uint32_t idx = 1u;
    while (idx < count) {
        uint32_t inst = tokens[idx++];
        if (inst == 0x0000FFFFu) break;
        int op = (int)(inst & 0xFFFFu);
        int pc = (int)((inst >> 24) & 0xFu);
        uint32_t next = idx + (uint32_t)pc;
        if (next > count) break;
        if (op == 31 && pc >= 2) {
            uint32_t usage = tokens[idx];
            uint32_t dst = tokens[idx + 1u];
            int rt = reg_type(dst);
            int rn = reg_num(dst);
            if (!is_pixel && rt == 1 && rn >= 0 && rn < 32) used_input[rn] = 1;
            if ((usage & 0x1F) == 5 && is_pixel && rt == 3) used_input[0] = 1;
            (void)usage;
        }
        if (op == 66 && pc >= 3) {
            uint32_t s = tokens[idx + 2u];
            int rn = reg_num(s);
            if (reg_type(s) == 10 && rn >= 0 && rn < 16) used_sampler[rn] = 1;
        }
        idx = next;
    }

    size_t used = 0u;
#define APPEND(...) do { \
    if (used < out_cap - 1u) { \
        int n = snprintf(out_msl + used, out_cap - used, __VA_ARGS__); \
        if (n > 0) used += (size_t)n < out_cap - used ? (size_t)n : out_cap - used - 1u; \
    } \
} while (0)

    APPEND("#include <metal_stdlib>\nusing namespace metal;\n");
    if (!is_pixel) {
        APPEND("struct VSIn {\n");
        int any = 0;
        for (int i = 0; i < 32; i++) {
            if (used_input[i]) {
                APPEND("    float4 v%d [[attribute(%d)]];\n", i, i);
                any = 1;
            }
        }
        if (!any) APPEND("    float4 v0 [[attribute(0)]];\n");
        APPEND("};\nstruct VSOut {\n    float4 position [[position]];\n    float4 uv;\n};\n");
        APPEND("vertex VSOut tmnf_vertex(VSIn in [[stage_in]], constant float4 *vc [[buffer(1)]]) {\n");
        APPEND("    (void)vc;\n    VSOut out;\n    out.position = float4(0.0);\n    out.uv = float4(0.0);\n");
    } else {
        APPEND("struct PSIn {\n    float4 position [[position]];\n    float4 uv;\n};\n");
        APPEND("fragment float4 tmnf_fragment(PSIn in [[stage_in]]");
        for (int i = 0; i < 16; i++) {
            if (used_sampler[i]) {
                APPEND(", texture2d<float> u_samp%d [[texture(%d)]], sampler u_samp%d_sampler [[sampler(%d)]]",
                       i, i, i, i);
            }
        }
        APPEND(") {\n    float4 outColor = float4(0.0);\n");
        for (int i = 0; i < 16; i++) APPEND("    float4 r%d = float4(0.0);\n", i);
    }

    idx = 1u;
    int ok = 1;
    while (idx < count) {
        uint32_t inst = tokens[idx++];
        if (inst == 0x0000FFFFu) break;
        int op = (int)(inst & 0xFFFFu);
        int pc = (int)((inst >> 24) & 0xFu);
        uint32_t next = idx + (uint32_t)pc;
        if (next > count) {
            log_append(log, log_cap, "shader: truncated instruction at token %u\n", idx - 1u);
            ok = 0;
            break;
        }
        if (op == 0) { idx = next; continue; }
        if (op == 31) {
            idx = next;
            continue;
        }
        if (op == 81) {
            /* def c#, f0, f1, f2, f3 */
            if (pc < 5) { idx = next; continue; }
            uint32_t dst = tokens[idx];
            int rn = reg_num(dst);
            float f0, f1, f2, f3;
            uint32_t b0 = f32_bits_to_u32(tokens[idx + 1u]);
            uint32_t b1 = f32_bits_to_u32(tokens[idx + 2u]);
            uint32_t b2 = f32_bits_to_u32(tokens[idx + 3u]);
            uint32_t b3 = f32_bits_to_u32(tokens[idx + 4u]);
            memcpy(&f0, &b0, 4); memcpy(&f1, &b1, 4);
            memcpy(&f2, &b2, 4); memcpy(&f3, &b3, 4);
            APPEND("    const float4 def_c%d = float4(%.7g, %.7g, %.7g, %.7g);\n", rn, f0, f1, f2, f3);
            idx = next;
            continue;
        }
        if (op == 1 || op == 2 || op == 3 || op == 4 || op == 5 || op == 6 || op == 7 ||
            op == 8 || op == 9 || op == 10 || op == 11 || op == 14 || op == 15 ||
            op == 19 || op == 20 || op == 35 || op == 66) {
            uint32_t dst = tokens[idx];
            char dstn[64], s0[96], s1[96], s2[96];
            if (!dest_name(dst, is_pixel, dstn, sizeof(dstn))) {
                log_append(log, log_cap, "shader: unsupported destination register type in opcode %d\n", op);
                ok = 0;
                break;
            }
            if (op == 1) {
                if (pc < 2) { ok = 0; break; }
                source_expr(tokens[idx + 1u], is_pixel, s0, sizeof(s0));
                APPEND("    %s = %s;\n", dstn, s0);
            } else if (op == 2 || op == 3 || op == 5 || op == 10 || op == 11) {
                if (pc < 3) { ok = 0; break; }
                source_expr(tokens[idx + 1u], is_pixel, s0, sizeof(s0));
                source_expr(tokens[idx + 2u], is_pixel, s1, sizeof(s1));
                if (op == 2) APPEND("    %s = (%s) + (%s);\n", dstn, s0, s1);
                else if (op == 3) APPEND("    %s = (%s) - (%s);\n", dstn, s0, s1);
                else if (op == 5) APPEND("    %s = (%s) * (%s);\n", dstn, s0, s1);
                else if (op == 10) APPEND("    %s = min(%s, %s);\n", dstn, s0, s1);
                else APPEND("    %s = max(%s, %s);\n", dstn, s0, s1);
            } else if (op == 4) {
                if (pc < 4) { ok = 0; break; }
                source_expr(tokens[idx + 1u], is_pixel, s0, sizeof(s0));
                source_expr(tokens[idx + 2u], is_pixel, s1, sizeof(s1));
                source_expr(tokens[idx + 3u], is_pixel, s2, sizeof(s2));
                APPEND("    %s = (%s) * (%s) + (%s);\n", dstn, s0, s1, s2);
            } else if (op == 6 || op == 7 || op == 14 || op == 15 || op == 19 || op == 35) {
                if (pc < 2) { ok = 0; break; }
                source_expr(tokens[idx + 1u], is_pixel, s0, sizeof(s0));
                if (op == 6) APPEND("    %s = float4(1.0 / (%s).x);\n", dstn, s0);
                else if (op == 7) APPEND("    %s = float4(rsqrt((%s).x));\n", dstn, s0);
                else if (op == 14) APPEND("    %s = float4(exp((%s).x));\n", dstn, s0);
                else if (op == 15) APPEND("    %s = float4(log(max((%s).x, 1e-8)));\n", dstn, s0);
                else if (op == 19) APPEND("    %s = fract(%s);\n", dstn, s0);
                else APPEND("    %s = abs(%s);\n", dstn, s0);
            } else if (op == 8) {
                if (pc < 3) { ok = 0; break; }
                source_expr(tokens[idx + 1u], is_pixel, s0, sizeof(s0));
                source_expr(tokens[idx + 2u], is_pixel, s1, sizeof(s1));
                APPEND("    %s = float4(dot((%s).xyz, (%s).xyz));\n", dstn, s0, s1);
            } else if (op == 9) {
                if (pc < 3) { ok = 0; break; }
                source_expr(tokens[idx + 1u], is_pixel, s0, sizeof(s0));
                source_expr(tokens[idx + 2u], is_pixel, s1, sizeof(s1));
                APPEND("    %s = float4(dot(%s, %s));\n", dstn, s0, s1);
            } else if (op == 20) {
                /* M4x4 (vs_1_1 / vs_2_0): dst = src * the 4x4 matrix held in
                 * constants c#..c#+3, with the row vector on the left. */
                if (pc < 3) { ok = 0; break; }
                source_expr(tokens[idx + 1u], is_pixel, s0, sizeof(s0));
                int cr = reg_num(tokens[idx + 2u]);
                const char *cp = is_pixel ? "pc" : "vc";
                APPEND("    %s = float4(dot(%s, %s[%d]), dot(%s, %s[%d]), dot(%s, %s[%d]), dot(%s, %s[%d]));\n",
                       dstn, s0, cp, cr, s0, cp, cr + 1, s0, cp, cr + 2, s0, cp, cr + 3);
            } else { /* TEXLD */
                if (pc < 3) { ok = 0; break; }
                source_expr(tokens[idx + 1u], is_pixel, s0, sizeof(s0));
                uint32_t stok = tokens[idx + 2u];
                int sn = reg_num(stok);
                APPEND("    %s = u_samp%d.sample(u_samp%d_sampler, (%s).xy);\n", dstn, sn, sn, s0);
            }
            idx = next;
            continue;
        }
        log_append(log, log_cap, "shader: unsupported opcode %d (0x%04X)\n", op, op);
        ok = 0;
        break;
    }

    if (!is_pixel) APPEND("    return out;\n}\n");
    else APPEND("    return outColor;\n}\n");

#undef APPEND
    if (!ok) return 0;
    if (log && log_cap && log[0] == '\0') {
        log_append(log, log_cap, "shader: translated %s SM%d bytecode\n",
                   is_pixel ? "pixel" : "vertex", (int)((ver >> 8) & 0xFFu));
    }
    return 1;
}
