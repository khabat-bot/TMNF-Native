#include "TMNFD3DX.h"
#include "TMNFD3D9.h"
#include "TMNFWin32.h"
#include "TMNFCore.h"
#include "tmnf_guest.h"
#include "x86_core.h"

#include <ctype.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <zlib.h>

/* D3DX shader assembly -> Direct3D 9 shader bytecode tokens.
 *
 * D3DXAssembleShader (0.15.6) is the first real d3dx9 call the game makes
 * that the game treats as a compile step: it passes the text of one of its
 * shaders (382 bytes in the 0.15.5 log), then feeds the returned bytecode
 * buffer to IDirect3DDevice9::CreateVertexShader / CreatePixelShader. The
 * token layout follows the Direct3D 9 shader binary format and the same
 * conventions as the browser port (vendor/tmnf-wasm/src/runtime/dx9_shader.js
 * reads the tokens back: version 0xFFFE0200 / 0xFFFF0200, 0x0000FFFF end,
 * DCL 31, DEF 81, DEFI 48, DEFB 47, and the SM2 instruction opcodes). */

#define D3DX_ASM_MAX_TOKS 4096

typedef struct {
    char text[32];
    uint8_t kind; /* 0 = end, 1 = word/number, 2 = punctuation, 3 = newline */
} D3dxTok;

typedef struct {
    int reg_type;
    int reg_num;
    int rel;        /* 0 none, 1 = a0.x, 2 = aL */
    int swizzle;    /* packed 2-bit swizzle (0xE4 = xyzw) */
    int write_mask; /* 4-bit dest write mask */
    int mod;        /* source modifier 0..12 */
    int sat;        /* dest _sat */
    int shift;      /* dest shift 0..15 */
    int pp;         /* dest _pp */
} AsmOperand;

typedef struct {
    D3dxTok *toks;
    int ntoks;
    uint32_t *tokens;
    uint32_t out_count;
    uint32_t cap;
    int is_ps;
    int major;
    int minor;
    int line;
    char *log;
    size_t log_cap;
    int failed;
} D3DXAsm;

typedef struct {
    const char *name;
    uint16_t op;
    uint8_t nparams;
} D3dxOpDef;

static const D3dxOpDef kD3dxOps[] = {
    { "nop", 0, 0 },
    { "mov", 1, 2 }, { "add", 2, 3 }, { "sub", 3, 3 }, { "mad", 4, 4 }, { "mul", 5, 3 },
    { "rcp", 6, 2 }, { "rsq", 7, 2 }, { "dp3", 8, 3 }, { "dp4", 9, 3 },
    { "min", 10, 3 }, { "max", 11, 3 }, { "slt", 12, 3 }, { "sge", 13, 3 },
    { "exp", 14, 2 }, { "log", 15, 2 }, { "lit", 16, 2 }, { "dst", 17, 3 },
    { "lrp", 18, 4 }, { "frc", 19, 2 },
    { "m4x4", 20, 3 }, { "m4x3", 21, 3 }, { "m3x4", 22, 3 }, { "m3x3", 23, 3 }, { "m3x2", 24, 3 },
    { "call", 25, 1 }, { "callnz", 26, 2 }, { "loop", 27, 2 }, { "ret", 28, 0 },
    { "endloop", 29, 0 }, { "label", 30, 1 },
    { "pow", 32, 3 }, { "crs", 33, 3 }, { "sgn", 34, 2 }, { "abs", 35, 2 }, { "nrm", 36, 2 },
    { "sincos", 37, 2 }, { "rep", 38, 1 }, { "endrep", 39, 0 }, { "if", 40, 1 },
    { "ifc", 41, 2 }, { "else", 42, 0 }, { "endif", 43, 0 }, { "break", 44, 0 },
    { "breakc", 45, 2 }, { "mova", 46, 2 },
    { "phase", 0xFFFD, 0 }, { "texkill", 65, 1 },
    { "tex", 66, 1 }, { "texld", 66, 3 }, { "texldp", 66, 3 }, { "texldb", 66, 3 },
    { "texldd", 93, 5 }, { "texldl", 95, 3 }, { "dsx", 91, 2 }, { "dsy", 92, 2 },
    { "dp2add", 90, 4 }, { "cmp", 88, 4 }, { "cnd", 80, 4 }, { "breakp", 96, 1 },
    { "setp", 94, 3 }, { "texcrd", 63, 2 },
    { NULL, 0, 0 }
};

static void asm_log(D3DXAsm *a, const char *fmt, ...) {
    if (!a->log || a->log_cap == 0u) return;
    size_t used = strlen(a->log);
    if (used >= a->log_cap - 1u) return;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(a->log + used, a->log_cap - used, fmt, ap);
    va_end(ap);
}

static int asm_fail(D3DXAsm *a, const char *fmt, ...) {
    if (!a->failed) {
        a->failed = 1;
        if (a->log && a->log_cap > 0u) {
            size_t used = strlen(a->log);
            if (used < a->log_cap - 1u) {
                int n = snprintf(a->log + used, a->log_cap - used, "shader assemble error line %d: ", a->line);
                if (n > 0) used += (size_t)n;
                if (used < a->log_cap - 1u) {
                    va_list ap;
                    va_start(ap, fmt);
                    vsnprintf(a->log + used, a->log_cap - used, fmt, ap);
                    va_end(ap);
                }
            }
        }
    }
    return 0;
}

static int emit_tok(D3DXAsm *a, uint32_t tok) {
    if (a->out_count >= a->cap) return asm_fail(a, "shader is too large (%u tokens)", a->cap);
    a->tokens[a->out_count++] = tok;
    return 1;
}

/* ---- Lexer ---------------------------------------------------------------- */

static int lex_shader(const char *src, uint32_t len, D3dxTok *toks, int cap) {
    int n = 0;
    uint32_t i = 0u;
    while (i < len) {
        unsigned char c = (unsigned char)src[i];
        if (c == ' ' || c == '\t' || c == '\r') { i++; continue; }
        if (c == ';' || (c == '/' && i + 1u < len && src[i + 1u] == '/')) {
            while (i < len && src[i] != '\n') i++;
            continue;
        }
        if (c == '/' && i + 1u < len && src[i + 1u] == '*') {
            i += 2u;
            while (i + 1u < len && !(src[i] == '*' && src[i + 1u] == '/')) {
                if (src[i] == '\n') {
                    if (n < cap) { toks[n].text[0] = '\0'; toks[n].kind = 3; n++; }
                }
                i++;
            }
            if (i + 1u < len) i += 2u; else i = len;
            continue;
        }
        if (c == '\n') {
            if (n < cap) { toks[n].text[0] = '\0'; toks[n].kind = 3; n++; }
            i++;
            continue;
        }
        if (n >= cap) return -1;
        if (isalpha(c) || c == '_') {
            int k = 0;
            while (i < len && (isalnum((unsigned char)src[i]) || src[i] == '_')) {
                if (k < 31) toks[n].text[k++] = src[i];
                i++;
            }
            /* Shader versions can use dots (vs.1.1, ps.1.4): keep the whole
             * version as one word instead of splitting it at the dot. */
            if (i + 1 < len && src[i] == '.' && isdigit((unsigned char)src[i + 1]) &&
                k == 2 && (strncasecmp(toks[n].text, "vs", 2) == 0 || strncasecmp(toks[n].text, "ps", 2) == 0)) {
                while (i < len && (isdigit((unsigned char)src[i]) || src[i] == '.')) {
                    if (k < 31) toks[n].text[k++] = src[i];
                    i++;
                }
            }
            toks[n].text[k] = '\0';
            toks[n].kind = 1;
            n++;
            continue;
        }
        if (isdigit(c) || (c == '.' && i + 1u < len && isdigit((unsigned char)src[i + 1u]))) {
            int k = 0;
            while (i < len) {
                char nc = src[i];
                if (isalnum((unsigned char)nc) || nc == '.') {
                    if (k < 31) toks[n].text[k++] = nc;
                    i++;
                } else if ((nc == '+' || nc == '-') && k > 0 &&
                           (toks[n].text[k - 1] == 'e' || toks[n].text[k - 1] == 'E')) {
                    if (k < 31) toks[n].text[k++] = nc;
                    i++;
                } else {
                    break;
                }
            }
            toks[n].text[k] = '\0';
            toks[n].kind = 1;
            n++;
            continue;
        }
        toks[n].text[0] = (char)c;
        toks[n].text[1] = '\0';
        toks[n].kind = 2;
        n++;
        i++;
    }
    return n;
}

/* ---- Register names ------------------------------------------------------- */

static int reg_token(int type, int num) {
    return (int)((((uint32_t)type & 7u) << 28) | ((((uint32_t)type >> 3) & 3u) << 11) | ((uint32_t)num & 0x7FFu));
}

static int reg_from_name(const char *prefix, int num, int has_num, int *type, int *out_num) {
    if (strcasecmp(prefix, "r") == 0 && has_num) { *type = 0; *out_num = num; return 1; }
    if (strcasecmp(prefix, "v") == 0 && has_num) { *type = 1; *out_num = num; return 1; }
    if (strcasecmp(prefix, "c") == 0) { *type = 2; *out_num = has_num ? num : 0; return 1; }
    if (strcasecmp(prefix, "t") == 0 && has_num) { *type = 3; *out_num = num; return 1; }
    if (strcasecmp(prefix, "a") == 0 && has_num && num == 0) { *type = 3; *out_num = 0; return 1; }
    if (strcasecmp(prefix, "aL") == 0) { *type = 15; *out_num = 0; return 1; }
    if (strcasecmp(prefix, "b") == 0 && has_num) { *type = 14; *out_num = num; return 1; }
    if (strcasecmp(prefix, "i") == 0 && has_num) { *type = 7; *out_num = num; return 1; }
    if (strcasecmp(prefix, "s") == 0 && has_num) { *type = 10; *out_num = num; return 1; }
    if (strcasecmp(prefix, "p") == 0 && has_num) { *type = 19; *out_num = num; return 1; }
    if (strcasecmp(prefix, "oPos") == 0) { *type = 4; *out_num = 0; return 1; }
    if (strcasecmp(prefix, "oFog") == 0) { *type = 4; *out_num = 1; return 1; }
    if (strcasecmp(prefix, "oPts") == 0) { *type = 4; *out_num = 2; return 1; }
    if (strcasecmp(prefix, "oDepth") == 0) { *type = 9; *out_num = 0; return 1; }
    if (strcasecmp(prefix, "oD") == 0 && has_num) { *type = 5; *out_num = num; return 1; }
    if (strcasecmp(prefix, "oC") == 0 && has_num) { *type = 8; *out_num = num; return 1; }
    if (strcasecmp(prefix, "oT") == 0 && has_num) { *type = 6; *out_num = num; return 1; }
    if (strcasecmp(prefix, "o") == 0 && has_num) { *type = 6; *out_num = num; return 1; }
    if (strcasecmp(prefix, "vPos") == 0) { *type = 17; *out_num = 0; return 1; }
    if (strcasecmp(prefix, "vFace") == 0) { *type = 17; *out_num = 1; return 1; }
    return 0;
}

static int swz_index(char c) {
    switch (tolower((unsigned char)c)) {
        case 'x': case 'r': return 0;
        case 'y': case 'g': return 1;
        case 'z': case 'b': return 2;
        case 'w': case 'a': return 3;
        default: return -1;
    }
}

static int parse_swizzle(const char *s, int *sw_out, int *mask_out) {
    int len = (int)strlen(s);
    if (len < 1 || len > 4) return 0;
    int vals[4] = { 0, 1, 2, 3 };
    int mask = 0;
    for (int i = 0; i < len; i++) {
        int c = swz_index(s[i]);
        if (c < 0) return 0;
        vals[i] = c;
        mask |= 1 << c;
    }
    if (len == 1) {
        vals[1] = vals[2] = vals[3] = vals[0];
        mask = 0xF;
    } else if (len == 2) {
        vals[2] = 2; vals[3] = 3;
    } else if (len == 3) {
        vals[3] = 3;
    }
    *sw_out = vals[0] | (vals[1] << 2) | (vals[2] << 4) | (vals[3] << 6);
    *mask_out = mask;
    return 1;
}

static int is_punct(const D3dxTok *t, const char *s) {
    return t->kind == 2 && t->text[0] == s[0] && t->text[1] == '\0';
}

/* Applies one source/destination modifier token (or the suffix attached
 * directly to a register name, like t0_bx2 in ps_1_1 assembly). */
static int asm_apply_suffix(AsmOperand *op, const char *s, int is_dst) {
    if (strcasecmp(s, "_sat") == 0) op->sat = 1;
    else if (strcasecmp(s, "_pp") == 0) op->pp = 1;
    else if (strcasecmp(s, "_x2") == 0) { if (is_dst) op->shift = 1; else op->mod = 7; }
    else if (strcasecmp(s, "_x4") == 0) { if (is_dst) op->shift = 2; else op->mod = 7; }
    else if (strcasecmp(s, "_x8") == 0) { if (is_dst) op->shift = 3; else op->mod = 7; }
    else if (strcasecmp(s, "_d2") == 0) { if (is_dst) op->shift = 15; }
    else if (strcasecmp(s, "_d4") == 0) { if (is_dst) op->shift = 14; }
    else if (strcasecmp(s, "_d8") == 0) { if (is_dst) op->shift = 13; }
    else if (strcasecmp(s, "_bx2") == 0) op->mod = 4;
    else if (strcasecmp(s, "_bias") == 0) op->mod = 2;
    else if (strcasecmp(s, "_biasneg") == 0) op->mod = 3;
    else if (strcasecmp(s, "_sign") == 0) op->mod = 4;
    else if (strcasecmp(s, "_signneg") == 0) op->mod = 5;
    else if (strcasecmp(s, "_comp") == 0) op->mod = 6;
    else if (strcasecmp(s, "_dz") == 0) op->mod = 8;
    else if (strcasecmp(s, "_dw") == 0) op->mod = 9;
    else if (strcasecmp(s, "_da") == 0) op->mod = 10;
    else if (strcasecmp(s, "_abs") == 0) op->mod = 11;
    else if (strcasecmp(s, "_absneg") == 0) op->mod = 12;
    else return 0;
    return 1;
}

/* Parses one destination or source operand at *idx. */
static int parse_operand(D3DXAsm *a, int *idx, AsmOperand *op, int is_dst) {
    memset(op, 0, sizeof(*op));
    op->reg_type = -1;
    op->swizzle = 0xE4;
    op->write_mask = 0xF;
    int i = *idx;
    while (i < a->ntoks && is_punct(&a->toks[i], ",")) i++;
    int neg = 0;
    int comp = 0;
    int absval = 0;

    if (i < a->ntoks && is_punct(&a->toks[i], "-")) { neg = 1; i++; }
    if (i + 1 < a->ntoks && a->toks[i].kind == 1 && strcmp(a->toks[i].text, "1") == 0 &&
        is_punct(&a->toks[i + 1], "-")) {
        comp = 1;
        neg = 0;
        i += 2;
    }
    if (i < a->ntoks && a->toks[i].kind == 1 && strcasecmp(a->toks[i].text, "abs") == 0) {
        absval = 1;
        i++;
        if (i < a->ntoks && is_punct(&a->toks[i], "(")) i++;
    }
    if (i >= a->ntoks || a->toks[i].kind != 1) {
        *idx = i;
        return asm_fail(a, "expected a register");
    }
    char name[32];
    snprintf(name, sizeof(name), "%s", a->toks[i].text);
    i++;
    char prefix[24];
    size_t k = 0;
    while (name[k] && !isdigit((unsigned char)name[k]) && k < sizeof(prefix) - 1) {
        prefix[k] = name[k];
        k++;
    }
    prefix[k] = '\0';
    char attached[24];
    attached[0] = '\0';
    int num = 0;
    int has_num = 0;
    while (name[k] && isdigit((unsigned char)name[k])) {
        has_num = 1;
        num = num * 10 + (name[k] - '0');
        k++;
    }
    if (name[k] == '_') {
        snprintf(attached, sizeof(attached), "%s", name + k);
        name[k] = '\0';
    }
    if (name[k] != '\0') {
        *idx = i;
        return asm_fail(a, "bad register name '%s'", name);
    }
    if (!reg_from_name(prefix, num, has_num, &op->reg_type, &op->reg_num)) {
        *idx = i;
        return asm_fail(a, "unknown register '%s'", name);
    }

    /* c[a0.x + N] / c[aL + N] / c[N] */
    if (i < a->ntoks && is_punct(&a->toks[i], "[")) {
        i++;
        int base = 0;
        int rel = 0;
        int sign = 1;
        int have = 0;
        if (i < a->ntoks && a->toks[i].kind == 1) {
            if (strcasecmp(a->toks[i].text, "aL") == 0) {
                rel = 2;
                have = 1;
                i++;
            } else if (strcasecmp(a->toks[i].text, "a0") == 0) {
                rel = 1;
                have = 1;
                i++;
                if (i + 1 < a->ntoks && is_punct(&a->toks[i], ".") && a->toks[i + 1].kind == 1) {
                    i += 2; /* .x */
                }
            } else {
                char *end = NULL;
                long v = strtol(a->toks[i].text, &end, 0);
                if (end && *end == '\0' && v >= 0) {
                    base = (int)v;
                    have = 1;
                    i++;
                }
            }
        }
        while (i < a->ntoks && (is_punct(&a->toks[i], "+") || is_punct(&a->toks[i], "-"))) {
            sign = is_punct(&a->toks[i], "-") ? -1 : 1;
            i++;
            if (i < a->ntoks && a->toks[i].kind == 1) {
                base += sign * atoi(a->toks[i].text);
                i++;
            }
        }
        if (i < a->ntoks && is_punct(&a->toks[i], "]")) i++;
        if (!have && rel == 0) {
            *idx = i;
            return asm_fail(a, "bad constant register index");
        }
        op->rel = rel;
        if (rel) op->reg_num = base;
        else if (base) op->reg_num = base;
        else if (!have) op->reg_num = 0;
    }

    /* .swizzle / .write mask */
    if (i + 1 < a->ntoks && is_punct(&a->toks[i], ".") && a->toks[i + 1].kind == 1) {
        int sw = 0, mask = 0;
        if (!parse_swizzle(a->toks[i + 1].text, &sw, &mask)) {
            *idx = i + 2;
            return asm_fail(a, "bad swizzle '.%s'", a->toks[i + 1].text);
        }
        op->swizzle = sw;
        op->write_mask = mask;
        if (is_dst) {
            int dm = 0;
            for (int q = 0; a->toks[i + 1].text[q]; q++) {
                int c = swz_index(a->toks[i + 1].text[q]);
                if (c >= 0) dm |= 1 << c;
            }
            if (dm) op->write_mask = dm;
        }
        i += 2;
    }

    /* Suffix modifiers: _sat / _x2 / _bx2 / _dz / _abs ...
     * Also accept a suffix glued to the register name (t0_bx2). */
    if (attached[0]) (void)asm_apply_suffix(op, attached, is_dst);
    while (i < a->ntoks && a->toks[i].kind == 1 && a->toks[i].text[0] == '_') {
        if (!asm_apply_suffix(op, a->toks[i].text, is_dst)) break;
        i++;
    }
    if (absval && i < a->ntoks && is_punct(&a->toks[i], ")") ) i++;
    if (absval) op->mod = (op->mod == 1) ? 12 : 11;
    if (comp) op->mod = 6;
    else if (neg) {
        if (op->mod == 0) op->mod = 1;
        else if (op->mod == 2) op->mod = 3;
        else if (op->mod == 4) op->mod = 5;
        else if (op->mod == 11) op->mod = 12;
    }
    if (!is_dst) {
        /* Swizzle defaults to xyzw; a single component already replicated. */
        if (op->mod < 0 || op->mod > 12) op->mod = 0;
    }
    *idx = i;
    return 1;
}

static int emit_dst(D3DXAsm *a, const AsmOperand *op) {
    uint32_t tok = (uint32_t)reg_token(op->reg_type, op->reg_num);
    tok |= (uint32_t)(op->write_mask & 0xF) << 16;
    if (op->sat) tok |= 0x00100000u;
    if (op->pp) tok |= 0x00040000u;
    tok |= (uint32_t)(op->shift & 0xF) << 24;
    return emit_tok(a, tok);
}

static int emit_src(D3DXAsm *a, const AsmOperand *op) {
    uint32_t tok = (uint32_t)reg_token(op->reg_type, op->reg_num);
    tok |= (uint32_t)(op->swizzle & 0xFF) << 16;
    tok |= (uint32_t)(op->mod & 0xF) << 24;
    if (op->rel) tok |= 0x00002000u;
    if (!emit_tok(a, tok)) return 0;
    if (op->rel == 1) {
        /* a0.x as the relative register */
        if (!emit_tok(a, (uint32_t)(reg_token(3, 0) | (0 << 16)))) return 0;
    } else if (op->rel == 2) {
        /* aL as the relative register */
        if (!emit_tok(a, (uint32_t)reg_token(15, 0))) return 0;
    }
    return 1;
}

static int parse_number(D3DXAsm *a, int *idx, int as_float, uint32_t *bits) {
    int i = *idx;
    while (i < a->ntoks && is_punct(&a->toks[i], ",")) i++;
    int neg = 0;
    if (i < a->ntoks && is_punct(&a->toks[i], "-")) { neg = 1; i++; }
    if (i >= a->ntoks || a->toks[i].kind != 1) return 0;
    const char *s = a->toks[i].text;
    if (as_float) {
        char *end = NULL;
        double v = strtod(s, &end);
        if (!end || *end != '\0') return 0;
        if (neg) v = -v;
        float f = (float)v;
        uint32_t b;
        memcpy(&b, &f, sizeof(b));
        *bits = b;
    } else {
        char *end = NULL;
        long v = strtol(s, &end, 0);
        if (!end || *end != '\0') return 0;
        if (neg) v = -v;
        *bits = (uint32_t)(int32_t)v;
    }
    *idx = i + 1;
    return 1;
}

static int usage_from_name(const char *s, int *usage, int *index, int *is_sampler, int *tex_type) {
    /* dcl_2d s0 / dcl_3d s0 start with a digit, so handle them before the
     * alpha prefix scan below. */
    if ((strncasecmp(s, "2d", 2) == 0 || strncasecmp(s, "3d", 2) == 0) &&
        (s[2] == '\0' || isdigit((unsigned char)s[2]))) {
        *is_sampler = 1;
        *tex_type = (s[0] == '2') ? 2 : 4;
        *usage = 0;
        *index = atoi(s + 2);
        return 1;
    }
    char base[32];
    size_t k = 0;
    int idx = 0;
    while (s[k] && !isdigit((unsigned char)s[k]) && k < sizeof(base) - 1) {
        base[k] = (char)tolower((unsigned char)s[k]);
        k++;
    }
    base[k] = '\0';
    while (s[k] && isdigit((unsigned char)s[k])) {
        idx = idx * 10 + (s[k] - '0');
        k++;
    }
    *is_sampler = 0;
    *tex_type = 0;
    *index = idx;
    *usage = 0;
    if (strcmp(base, "2d") == 0) { *is_sampler = 1; *tex_type = 2; return 1; }
    if (strcmp(base, "cube") == 0) { *is_sampler = 1; *tex_type = 3; return 1; }
    if (strcmp(base, "volume") == 0) { *is_sampler = 1; *tex_type = 4; return 1; }
    if (strcmp(base, "position") == 0) { *usage = 0; return 1; }
    if (strcmp(base, "blendweight") == 0) { *usage = 1; return 1; }
    if (strcmp(base, "blendindices") == 0) { *usage = 2; return 1; }
    if (strcmp(base, "normal") == 0) { *usage = 3; return 1; }
    if (strcmp(base, "psize") == 0) { *usage = 4; return 1; }
    if (strcmp(base, "texcoord") == 0) { *usage = 5; return 1; }
    if (strcmp(base, "tangent") == 0) { *usage = 6; return 1; }
    if (strcmp(base, "binormal") == 0) { *usage = 7; return 1; }
    if (strcmp(base, "tessellatefactor") == 0) { *usage = 8; return 1; }
    if (strcmp(base, "positiont") == 0) { *usage = 9; return 1; }
    if (strcmp(base, "color") == 0) { *usage = 10; return 1; }
    if (strcmp(base, "fog") == 0) { *usage = 11; return 1; }
    if (strcmp(base, "depth") == 0) { *usage = 12; return 1; }
    if (strcmp(base, "sample") == 0) { *usage = 13; return 1; }
    return 0;
}

static int parse_version(const char *w, int *ver, int *is_ps, int *major, int *minor) {
    int ps = 0;
    const char *p = w;
    if (strncasecmp(p, "vs", 2) == 0) { ps = 0; p += 2; }
    else if (strncasecmp(p, "ps", 2) == 0) { ps = 1; p += 2; }
    else return 0;
    /* D3DX accepts both separators: vs.1.1 and vs_1_1 (any case), and
     * likewise ps.1.4 / ps_1_4. */
    if (p[0] != '.' && p[0] != '_') return 0;
    p++;
    if (!isdigit((unsigned char)p[0])) return 0;
    int ma = p[0] - '0';
    if (p[1] != '.' && p[1] != '_') return 0;
    if (!isdigit((unsigned char)p[2])) return 0;
    int mi = p[2] - '0';
    if (ma < 1 || ma > 3 || mi > 9) return 0;
    *ver = (int)((ps ? 0xFFFF0000u : 0xFFFE0000u) | ((uint32_t)ma << 8) | (uint32_t)mi);
    *is_ps = ps;
    *major = ma;
    *minor = mi;
    return 1;
}

static void lower_str(char *s) {
    for (; *s; s++) *s = (char)tolower((unsigned char)*s);
}

/* Strips destination modifiers from a mnemonic (mov_sat, mul_x2, if_gt ...). */
static void split_mnemonic(char *mn, int *sat, int *shift, int *cmp) {
    *sat = 0;
    *shift = 0;
    *cmp = -1;
    for (;;) {
        char *us = strrchr(mn, '_');
        if (!us || us == mn) break;
        const char *suf = us + 1;
        if (strcmp(suf, "sat") == 0) { *sat = 1; *us = '\0'; }
        else if (strcmp(suf, "pp") == 0) { *us = '\0'; }
        else if (strcmp(suf, "x2") == 0) { *shift = 1; *us = '\0'; }
        else if (strcmp(suf, "x4") == 0) { *shift = 2; *us = '\0'; }
        else if (strcmp(suf, "x8") == 0) { *shift = 3; *us = '\0'; }
        else if (strcmp(suf, "d2") == 0) { *shift = 15; *us = '\0'; }
        else if (strcmp(suf, "d4") == 0) { *shift = 14; *us = '\0'; }
        else if (strcmp(suf, "d8") == 0) { *shift = 13; *us = '\0'; }
        else if (strcmp(suf, "gt") == 0) { *cmp = 1; *us = '\0'; }
        else if (strcmp(suf, "eq") == 0) { *cmp = 2; *us = '\0'; }
        else if (strcmp(suf, "ge") == 0) { *cmp = 3; *us = '\0'; }
        else if (strcmp(suf, "lt") == 0) { *cmp = 4; *us = '\0'; }
        else if (strcmp(suf, "ne") == 0) { *cmp = 5; *us = '\0'; }
        else if (strcmp(suf, "le") == 0) { *cmp = 6; *us = '\0'; }
        else break;
    }
}

static const D3dxOpDef *find_op(const char *base) {
    for (int i = 0; kD3dxOps[i].name; i++) {
        if (strcmp(kD3dxOps[i].name, base) == 0) return &kD3dxOps[i];
    }
    return NULL;
}

/* Skips to the end of the current line. */
static void skip_line(D3DXAsm *a, int *idx) {
    while (*idx < a->ntoks && a->toks[*idx].kind != 3) (*idx)++;
    if (*idx < a->ntoks) (*idx)++;
}

static int assemble_dcl(D3DXAsm *a, int i, const char *usage_name, int *out_i) {
    int idx = i;
    if (!usage_name || !usage_name[0]) {
        if (idx >= a->ntoks || a->toks[idx].kind != 1) {
            return asm_fail(a, "dcl needs a usage and a register");
        }
        usage_name = a->toks[idx].text;
        idx++;
    }
    AsmOperand dst;
    if (!parse_operand(a, &idx, &dst, 1)) return 0;
    int usage = 0, uidx = 0, is_sampler = 0, tex_type = 0;
    if (!usage_from_name(usage_name, &usage, &uidx, &is_sampler, &tex_type)) {
        return asm_fail(a, "unknown dcl usage '%s'", usage_name);
    }
    uint32_t usage_tok = is_sampler ? ((uint32_t)tex_type << 27) : ((uint32_t)(usage & 0x1F) | ((uint32_t)(uidx & 0xF) << 16));
    if (!emit_tok(a, 31u | (2u << 24))) return 0;
    if (!emit_tok(a, usage_tok)) return 0;
    if (!emit_tok(a, (uint32_t)(reg_token(dst.reg_type, dst.reg_num) | (0xF << 16)))) return 0;
    *out_i = idx;
    return 1;
}

int tmnf_d3dx_assemble_shader(const char *src, uint32_t len,
                              uint32_t *tokens, uint32_t token_cap,
                              uint32_t *out_count, char *log, size_t log_cap) {
    if (log && log_cap > 0u) log[0] = '\0';
    if (out_count) *out_count = 0u;
    if (!src || len == 0u || !tokens || token_cap == 0u) {
        if (log && log_cap > 0u) snprintf(log, log_cap, "shader assemble error: empty source");
        return 0;
    }
    D3dxTok *toks = (D3dxTok *)calloc(D3DX_ASM_MAX_TOKS, sizeof(D3dxTok));
    if (!toks) {
        if (log && log_cap > 0u) snprintf(log, log_cap, "shader assemble error: out of host memory");
        return 0;
    }
    int n = lex_shader(src, len, toks, D3DX_ASM_MAX_TOKS);
    if (n < 0) {
        if (log && log_cap > 0u) snprintf(log, log_cap, "shader assemble error: source too long");
        free(toks);
        return 0;
    }
    D3DXAsm a;
    memset(&a, 0, sizeof(a));
    a.toks = toks;
    a.ntoks = n;
    a.tokens = tokens;
    a.cap = token_cap;
    a.log = log;
    a.log_cap = log_cap;
    a.line = 1;

    int i = 0;
    while (i < n && toks[i].kind == 3) { a.line++; i++; }
    if (i >= n) {
        asm_fail(&a, "missing shader version");
        free(toks);
        return 0;
    }
    int ver = 0;
    if (toks[i].kind != 1 || !parse_version(toks[i].text, &ver, &a.is_ps, &a.major, &a.minor)) {
        asm_fail(&a, "unsupported shader version '%s'", toks[i].text);
        free(toks);
        return 0;
    }
    emit_tok(&a, (uint32_t)ver);
    i++;
    while (i < n && !a.failed) {
        if (toks[i].kind == 3) { a.line++; i++; continue; }
        /* ps_1_1 assembly allows a leading '+' on an instruction line. */
        if (toks[i].kind == 2 && is_punct(&toks[i], "+")) { i++; continue; }
        if (toks[i].kind != 1) {
            asm_fail(&a, "expected an instruction, got '%s'", toks[i].text);
            break;
        }
        char mn[48];
        snprintf(mn, sizeof(mn), "%s", toks[i].text);
        lower_str(mn);
        i++;

        if (strcmp(mn, "end") == 0) break;

        /* Declarations carry the usage in the mnemonic: dcl_position v0,
         * dcl_texcoord0 v1, dcl_2d s0 ... */
        if (strncmp(mn, "dcl", 3) == 0 && (mn[3] == '_' || (mn[3] != '\0' && mn[3] != ' '))) {
            int start = (mn[3] == '_') ? 4 : 3;
            if (!assemble_dcl(&a, i, mn + start, &i)) break;
            continue;
        }
        if (strcmp(mn, "dcl") == 0) {
            if (!assemble_dcl(&a, i, NULL, &i)) break;
            continue;
        }
        if (strcmp(mn, "def") == 0) {
            AsmOperand dst;
            if (!parse_operand(&a, &i, &dst, 1)) break;
            if (dst.reg_type != 2) {
                asm_fail(&a, "def needs a constant register");
                break;
            }
            if (!emit_tok(&a, 81u | (5u << 24))) break;
            if (!emit_tok(&a, (uint32_t)(reg_token(2, dst.reg_num) | (0xF << 16)))) break;
            for (int k = 0; k < 4; k++) {
                uint32_t bits = 0;
                if (!parse_number(&a, &i, 1, &bits)) {
                    asm_fail(&a, "def needs 4 float values");
                    break;
                }
                if (!emit_tok(&a, bits)) break;
            }
            continue;
        }
        if (strcmp(mn, "defi") == 0) {
            AsmOperand dst;
            if (!parse_operand(&a, &i, &dst, 1)) break;
            if (dst.reg_type != 7) {
                asm_fail(&a, "defi needs an integer constant register");
                break;
            }
            if (!emit_tok(&a, 48u | (5u << 24))) break;
            if (!emit_tok(&a, (uint32_t)(reg_token(7, dst.reg_num) | (0xF << 16)))) break;
            for (int k = 0; k < 4; k++) {
                uint32_t bits = 0;
                if (!parse_number(&a, &i, 0, &bits)) {
                    asm_fail(&a, "defi needs 4 integer values");
                    break;
                }
                if (!emit_tok(&a, bits)) break;
            }
            continue;
        }
        if (strcmp(mn, "defb") == 0) {
            AsmOperand dst;
            if (!parse_operand(&a, &i, &dst, 1)) break;
            if (dst.reg_type != 14) {
                asm_fail(&a, "defb needs a boolean constant register");
                break;
            }
            uint32_t val = 0;
            if (i < a.ntoks && a.toks[i].kind == 1) {
                if (strcasecmp(a.toks[i].text, "true") == 0) val = 1;
                else if (strcasecmp(a.toks[i].text, "false") == 0) val = 0;
                else val = (strtol(a.toks[i].text, NULL, 0) != 0) ? 1 : 0;
                i++;
            } else {
                asm_fail(&a, "defb needs a boolean value");
                break;
            }
            if (!emit_tok(&a, 47u | (2u << 24))) break;
            if (!emit_tok(&a, (uint32_t)(reg_token(14, dst.reg_num) | (0xF << 16)))) break;
            if (!emit_tok(&a, val)) break;
            continue;
        }

        int sat = 0, shift = 0, cmp = -1;
        split_mnemonic(mn, &sat, &shift, &cmp);
        uint16_t op = 0;
        int np = 0;
        int is_if = 0, is_breakc = 0;
        if (strcmp(mn, "if_") == 0) strcpy(mn, "if");
        const D3dxOpDef *def = find_op(mn);
        if (!def && cmp >= 0 && strcmp(mn, "if") == 0) {
            op = 41;
            np = 2;
            is_if = 1;
        } else if (!def && cmp >= 0 && strcmp(mn, "breakc") == 0) {
            op = 45;
            np = 2;
            is_breakc = 1;
        } else if (def) {
            op = def->op;
            np = def->nparams;
            if (op == 40 && cmp >= 0) { op = 41; np = 2; }
            if (op == 41) is_if = 1;
            if (op == 45) is_breakc = 1;
        } else {
            asm_fail(&a, "unknown instruction '%s'", mn);
            break;
        }
        if (op == 37 && a.major >= 3) np = 4; /* SM3 SINCOS has four parameters */
        /* ps_1_4 texld has two operands (dst, texcoord); ps_2_0+ adds the sampler. */
        if (op == 66 && strcmp(mn, "texld") == 0 && a.is_ps && a.major == 1 && a.minor == 4) np = 2;
        uint32_t inst = (uint32_t)op | ((uint32_t)np << 24);
        if (is_if || is_breakc) {
            if (cmp < 0) {
                asm_fail(&a, "'%s' needs a comparison suffix (_gt, _ge, _lt, _le, _eq, _ne)", mn);
                break;
            }
            inst |= (uint32_t)cmp << 16;
        }
        if (op == 66) {
            if (strcmp(mn, "texldp") == 0) inst |= 0x00010000u;
            else if (strcmp(mn, "texldb") == 0) inst |= 0x00020000u;
        }
        if (!emit_tok(&a, inst)) break;

        int ok = 1;
        /* Instructions whose parameters are all source registers (the
         * predicate tests, loop/rep counts and texkill). */
        int src_only = (op == 65 || op == 40 || op == 41 || op == 45 || op == 96 ||
                        op == 38 || op == 27 || op == 25 || op == 26 || op == 30);
        for (int p = 0; p < np && ok; p++) {
            int is_dst = (p == 0 && !src_only);
            AsmOperand o;
            if (!parse_operand(&a, &i, &o, is_dst)) { ok = 0; break; }
            if (is_dst) {
                o.sat |= sat;
                o.shift = shift;
                if (!emit_dst(&a, &o)) ok = 0;
            } else {
                if (!emit_src(&a, &o)) ok = 0;
            }
        }
        if (!ok) break;
        while (i < a.ntoks && a.toks[i].kind != 3) i++;
        if (i < a.ntoks) { i++; a.line++; }
    }
    if (!a.failed) emit_tok(&a, 0x0000FFFFu);
    int ok = !a.failed;
    if (ok && out_count) *out_count = a.out_count;
    free(toks);
    return ok;
}

/* ==========================================================================
 * 0.16.1: small HLSL ps_2_0 compiler used by D3DXCompileShader.
 * Covers the subset the game's pixel shaders use: object-like #define lines,
 * struct input declarations, sampler/texture declarations, tex2D and scalar/
 * vector math. The translated ps_2_0 assembly goes through the assembler
 * above, so the returned bytes are the same real shader token stream.
 * ========================================================================== */

#define HLSL_MAX_TOKENS 16384
#define HLSL_MAX_MACROS 64
#define HLSL_MAX_STRUCTS 16
#define HLSL_MAX_FIELDS 32
#define HLSL_MAX_SAMPLERS 16
#define HLSL_MAX_GLOBALS 48
#define HLSL_MAX_FUNCS 8
#define HLSL_MAX_PARAMS 16
#define HLSL_MAX_VARS 32
#define HLSL_MAX_ACCESS 48
#define HLSL_MAX_INPUTS 32
#define HLSL_MAX_CONSTS 32
#define HLSL_MAX_ARRAY 8
#define HLSL_ASM_CAP 65536

typedef struct { char name[32]; char value[256]; } HMacro;
typedef struct { char text[64]; int kind; int line; } HTok; /* 1 word/num, 2 punct */
typedef struct { char name[40]; int width; char sem[32]; int array_count; int elem; } HField;
typedef struct { char name[40]; int nfields; HField fields[HLSL_MAX_FIELDS]; } HStruct;
typedef struct { char name[40]; int index; } HSampler;
typedef struct {
    char name[40];
    int width;
    int reg;
    /* 0.16.15: HLSL matrix uniforms (float4x4 etc.) span one constant
     * register per row or column and need matrix packing in the CTAB. */
    int rows;
    int cols;
    int row_major;
    int array_count;
    int has_def;
    float def[4];
    int elem_def_count;
    float elem_def[HLSL_MAX_ARRAY][4];
} HGlobal;
typedef struct {
    char name[40];
    int is_struct;
    char type_name[40];
    int width;
    char sem[32];
    int is_sampler;
    int is_uniform;
} HParam;
typedef struct {
    char name[40];
    char profile[16];
    int ret_width;
    int ret_struct;
    char ret_sem[32];
    int body_start;
    int body_end;
    int nparams;
    HParam params[HLSL_MAX_PARAMS];
} HFunc;
typedef struct {
    char name[40];
    int width;
    int reg;
    int nregs;
    int regs[HLSL_MAX_ARRAY];
    int array_count;
    int is_struct;
    int struct_idx;
    int field_reg[HLSL_MAX_FIELDS];
    int is_const;
    float const_val;
} HLocal;
typedef struct {
    char key[80];
    char base[16];
    int width;
    /* 0.16.58: only inputs the shader body reads get a dcl token, like
     * D3DXCompileShader's own dead-input removal. Unused input struct
     * fields must not add to the material's geometry requirement. */
    int used;
    char dcl[48];
} HAccess;
typedef struct {
    int reg_type;
    int reg_num;
    char dcl[48];
} HInput;
typedef struct {
    char base[24];
    char swz[5]; /* component letters x/y/z/w, always 4 chars */
    int width;
    int neg;
} HVal;
typedef struct {
    HTok *toks;
    int ntoks;
    int pos;
    int cur_line;
    int fn_body_end;
    int in_loop;
    int scope_floor;
    HMacro macros[HLSL_MAX_MACROS];
    int nmacros;
    HStruct structs[HLSL_MAX_STRUCTS];
    int nstructs;
    HSampler samplers[HLSL_MAX_SAMPLERS];
    int nsamplers;
    HGlobal globals[HLSL_MAX_GLOBALS];
    int nglobals;
    HFunc funcs[HLSL_MAX_FUNCS];
    int nfuncs;
    HLocal vars[HLSL_MAX_VARS];
    int nvars;
    HAccess access[HLSL_MAX_ACCESS];
    int naccess;
    HInput inputs[HLSL_MAX_INPUTS];
    int ninputs;
    int next_tex;
    int next_col;
    unsigned int temp_mask;
    unsigned int persist_mask;
    unsigned int const_mask;
    unsigned int def_used;
    int literal_slot[HLSL_MAX_CONSTS];
    float def_val[HLSL_MAX_CONSTS][4];
    char dcls[2048];
    int dcls_used;
    char defs[4096];
    int defs_used;
    char ins[HLSL_ASM_CAP];
    int ins_used;
    int saw_return;
    int is_vertex;
    int next_in;
    int cur_ret_struct;
    char cur_ret_sem[32];
    int failed;
    char err[256];
} HlslCtx;

static int h_fail(HlslCtx *h, const char *fmt, ...) {
    if (h->failed) return 0;
    h->failed = 1;
    int line = h->cur_line;
    if (h->toks && h->pos >= 0 && h->pos < h->ntoks) line = h->toks[h->pos].line;
    char msg[200];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);
    snprintf(h->err, sizeof(h->err), "hlsl error line %d: %s", line, msg);
    return 0;
}
static void h_buf_append(HlslCtx *h, char *buf, int *used, int cap, const char *fmt, ...) {
    if (h->failed || *used >= cap - 1) return;
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf + *used, (size_t)(cap - *used), fmt, ap);
    va_end(ap);
    if (n < 0) { (void)h_fail(h, "log buffer error"); return; }
    if (*used + n >= cap) {
        *used = cap - 1;
        (void)h_fail(h, "shader assembly output too long");
        return;
    }
    *used += n;
}
static void h_emit(HlslCtx *h, const char *fmt, ...) {
    if (h->failed || h->ins_used >= HLSL_ASM_CAP - 1) return;
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(h->ins + h->ins_used, (size_t)(HLSL_ASM_CAP - h->ins_used), fmt, ap);
    va_end(ap);
    if (n < 0) { (void)h_fail(h, "instruction buffer error"); return; }
    if (h->ins_used + n >= HLSL_ASM_CAP) {
        h->ins_used = HLSL_ASM_CAP - 1;
        (void)h_fail(h, "shader body too long");
        return;
    }
    h->ins_used += n;
}
static const HTok *h_at(HlslCtx *h, int off) {
    int i = h->pos + off;
    return (i >= 0 && i < h->ntoks) ? &h->toks[i] : NULL;
}
static int h_word(const HTok *t, const char *s) {
    return t && t->kind == 1 && strcasecmp(t->text, s) == 0;
}
static int h_punct(const HTok *t, const char *s) {
    return t && t->kind == 2 && strcmp(t->text, s) == 0;
}
static int h_accept_word(HlslCtx *h, const char *s) {
    if (h_word(h_at(h, 0), s)) { h->pos++; return 1; }
    return 0;
}
static int h_accept_punct(HlslCtx *h, const char *s) {
    if (h_punct(h_at(h, 0), s)) { h->pos++; return 1; }
    return 0;
}
static int h_type_width(const char *t) {
    if (!t) return 0;
    static const char *bases[] = { "float", "half", "fixed", "double", "real", "int", "uint", "bool", "dword", "unsigned", "fpart", NULL };
    int ok = 0;
    for (int i = 0; bases[i]; i++) {
        size_t n = strlen(bases[i]);
        if (strncasecmp(t, bases[i], n) == 0) { ok = 1; break; }
    }
    if (!ok) return 0;
    for (const char *p = t; *p; p++) {
        if (*p == '4') return 4;
        if (*p == '3') return 3;
        if (*p == '2') return 2;
    }
    return 1;
}
static int h_parse_matrix_dims(const char *t, int *rows, int *cols) {
    if (!t) return 0;
    if (strcasecmp(t, "matrix") == 0) { *rows = 4; *cols = 4; return 1; }
    static const char *bases[] = { "float", "half", "fixed", "double", "real", "int", "uint", "bool", NULL };
    const char *rest = NULL;
    for (int i = 0; bases[i]; i++) {
        size_t n = strlen(bases[i]);
        if (strncasecmp(t, bases[i], n) == 0) { rest = t + n; break; }
    }
    if (!rest || !isdigit((unsigned char)rest[0])) return 0;
    int r = (int)(rest[0] - '0');
    if (rest[1] != 'x' && rest[1] != 'X') return 0;
    if (!isdigit((unsigned char)rest[2]) || rest[3] != '\0') return 0;
    int c = (int)(rest[2] - '0');
    if (r < 1 || r > 4 || c < 1 || c > 4) return 0;
    *rows = r; *cols = c;
    return 1;
}

static int h_is_qualifier(const char *t) {
    static const char *q[] = { "const", "static", "uniform", "extern", "inline", "volatile",
                               "shared", "row_major", "column_major", "in", "out", "inout",
                               "precise", "lowp", "mediump", "highp", NULL };
    for (int i = 0; q[i]; i++) if (strcasecmp(t, q[i]) == 0) return 1;
    return 0;
}
static void h_skip_qualifiers(HlslCtx *h) {
    while (h_at(h, 0) && h_at(h, 0)->kind == 1 && h_is_qualifier(h_at(h, 0)->text)) h->pos++;
}
static int h_find_struct(HlslCtx *h, const char *name) {
    for (int i = 0; i < h->nstructs; i++) if (strcasecmp(h->structs[i].name, name) == 0) return i;
    return -1;
}
static int h_find_sampler(HlslCtx *h, const char *name) {
    for (int i = 0; i < h->nsamplers; i++) if (strcasecmp(h->samplers[i].name, name) == 0) return h->samplers[i].index;
    return -1;
}
static int h_find_local(HlslCtx *h, const char *name) {
    for (int i = 0; i < h->nvars; i++) if (strcasecmp(h->vars[i].name, name) == 0) return i;
    return -1;
}
static HGlobal *h_find_global(HlslCtx *h, const char *name) {
    for (int i = 0; i < h->nglobals; i++) if (strcasecmp(h->globals[i].name, name) == 0) return &h->globals[i];
    return NULL;
}
static int h_access_lookup(HlslCtx *h, const char *key, HVal *out) {
    for (int i = 0; i < h->naccess; i++) {
        if (strcasecmp(h->access[i].key, key) == 0) {
            h->access[i].used = 1;
            snprintf(out->base, sizeof(out->base), "%s", h->access[i].base);
            strcpy(out->swz, "xyzw");
            out->width = h->access[i].width > 0 ? h->access[i].width : 1;
            return 1;
        }
    }
    return 0;
}

/* ---- Preprocessor and tokenizer ----------------------------------------- */

static int h_tokenize(const char *s, size_t n, int start_line, int *out_line,
                      HMacro *macros, int nmacros, int depth,
                      HTok *toks, int *ntoks, int cap) {
    int line = start_line;
    size_t i = 0;
    while (i < n) {
        unsigned char c = (unsigned char)s[i];
        if (c == '\n') { line++; i++; continue; }
        if (c == ' ' || c == '\t' || c == '\r') { i++; continue; }
        if (c == '/') {
            if (i + 1 < n && s[i + 1] == '/') { while (i < n && s[i] != '\n') i++; continue; }
            if (i + 1 < n && s[i + 1] == '*') { i += 2; while (i + 1 < n && !(s[i] == '*' && s[i + 1] == '/')) { if (s[i] == '\n') line++; i++; } if (i + 1 < n) i += 2; continue; }
        }
        if (c == '#') { while (i < n && s[i] != '\n') i++; continue; }
        if (c == '"') {
            i++;
            char buf[64]; int k = 0;
            while (i < n && s[i] != '"' && s[i] != '\n') { if (k < 63) buf[k++] = s[i]; i++; }
            if (i < n && s[i] == '"') i++;
            buf[k] = '\0';
            if (*ntoks < cap) { HTok *t = &toks[(*ntoks)++]; snprintf(t->text, sizeof(t->text), "\"%s\"", buf); t->kind = 1; t->line = line; }
            continue;
        }
        if (isalpha(c) || c == '_') {
            char word[64]; int k = 0;
            while (i < n && (isalnum((unsigned char)s[i]) || s[i] == '_')) {
                if (k < 63) word[k++] = s[i];
                i++;
            }
            word[k] = '\0';
            int expanded = 0;
            if (depth < 4) {
                for (int m = 0; m < nmacros; m++) {
                    if (strcmp(macros[m].name, word) == 0 && macros[m].value[0]) {
                        (void)h_tokenize(macros[m].value, strlen(macros[m].value), line, &line,
                                         macros, nmacros, depth + 1, toks, ntoks, cap);
                        expanded = 1;
                        break;
                    }
                }
            }
            if (!expanded) {
                if (*ntoks >= cap) return 0;
                HTok *t = &toks[(*ntoks)++];
                snprintf(t->text, sizeof(t->text), "%s", word);
                t->kind = 1;
                t->line = line;
            }
            continue;
        }
        if (isdigit(c) || (c == '.' && i + 1 < n && isdigit((unsigned char)s[i + 1]))) {
            char num[64]; int k = 0;
            int seen_dot = 0;
            while (i < n) {
                char d = s[i];
                if (isdigit((unsigned char)d) || d == 'f' || d == 'F' || d == 'h' || d == 'H' ||
                    d == 'l' || d == 'L' || d == 'u' || d == 'U') {
                    if (k < 63) num[k++] = d;
                    i++;
                } else if (d == '.' && !seen_dot) {
                    seen_dot = 1;
                    if (k < 63) num[k++] = d;
                    i++;
                } else if ((d == 'e' || d == 'E') && i + 1 < n) {
                    if (k < 63) num[k++] = d;
                    i++;
                    if (i < n && (s[i] == '+' || s[i] == '-')) { if (k < 63) num[k++] = s[i]; i++; }
                } else {
                    break;
                }
            }
            num[k] = '\0';
            if (*ntoks >= cap) return 0;
            HTok *t = &toks[(*ntoks)++];
            snprintf(t->text, sizeof(t->text), "%s", num);
            t->kind = 1;
            t->line = line;
            continue;
        }
        static const char *ops2[] = { "==", "!=", "<=", ">=", "&&", "||", "+=", "-=", "*=", "/=", "++", "--", NULL };
        int matched = 0;
        for (int o = 0; ops2[o]; o++) {
            if (i + 1 < n && s[i] == ops2[o][0] && s[i + 1] == ops2[o][1]) {
                if (*ntoks >= cap) return 0;
                HTok *t = &toks[(*ntoks)++];
                t->text[0] = s[i]; t->text[1] = s[i + 1]; t->text[2] = '\0';
                t->kind = 2;
                t->line = line;
                i += 2;
                matched = 1;
                break;
            }
        }
        if (matched) continue;
        if (*ntoks >= cap) return 0;
        HTok *t = &toks[(*ntoks)++];
        t->text[0] = (char)c; t->text[1] = '\0';
        t->kind = 2;
        t->line = line;
        i++;
    }
    if (out_line) *out_line = line;
    return 1;
}

static int h_macro_defined(HlslCtx *h, const char *name, size_t len) {
    for (int i = 0; i < h->nmacros; i++) {
        if (strlen(h->macros[i].name) == len && strncasecmp(h->macros[i].name, name, len) == 0) return 1;
    }
    return 0;
}

static int h_preprocess_and_lex(HlslCtx *h, const char *src, uint32_t len) {
    char *nc = (char *)malloc((size_t)len + 1u);
    if (!nc) return h_fail(h, "out of memory");
    uint32_t o = 0u;
    int in_line = 0, in_block = 0;
    for (uint32_t i = 0u; i < len; i++) {
        char c = src[i];
        char nx = (i + 1u < len) ? src[i + 1u] : '\0';
        /* Backslash-newline joins preprocessor lines (#define bodies). */
        if (c == '\\' && nx == '\n') { nc[o++] = ' '; i++; continue; }
        if (c == '\\' && nx == '\r' && i + 2u < len && src[i + 2u] == '\n') {
            nc[o++] = ' '; i += 2u; continue;
        }
        if (in_line) {
            if (c == '\n') { in_line = 0; nc[o++] = '\n'; } else nc[o++] = ' ';
        } else if (in_block) {
            if (c == '*' && nx == '/') { in_block = 0; nc[o++] = ' '; nc[o++] = ' '; i++; }
            else if (c == '\n') nc[o++] = '\n';
            else nc[o++] = ' ';
        } else if (c == '/' && nx == '/') {
            in_line = 1; nc[o++] = ' '; nc[o++] = ' '; i++;
        } else if (c == '/' && nx == '*') {
            in_block = 1; nc[o++] = ' '; nc[o++] = ' '; i++;
        } else {
            nc[o++] = c;
        }
    }
    nc[o] = '\0';
    char *cl = (char *)malloc((size_t)o + 2u);
    if (!cl) { free(nc); return h_fail(h, "out of memory"); }
    uint32_t co = 0u;
    uint32_t p = 0u;
    int active = 1;
    struct { int parent; int taken; } cstack[16];
    int csp = 0;
    while (p < o) {
        uint32_t ls = p;
        while (p < o && nc[p] != '\n') p++;
        uint32_t le = p;
        int had_nl = 0;
        if (p < o && nc[p] == '\n') { p++; had_nl = 1; }
        uint32_t q = ls;
        while (q < le && (nc[q] == ' ' || nc[q] == '\t' || nc[q] == '\r')) q++;
        if (q < le && nc[q] == '#') {
            q++;
            while (q < le && (nc[q] == ' ' || nc[q] == '\t')) q++;
            uint32_t ds = q;
            while (q < le && (isalpha((unsigned char)nc[q]) || nc[q] == '_')) q++;
            size_t dl = (size_t)(q - ds);
            if (dl == 6u && strncasecmp(nc + ds, "define", 6) == 0) {
                if (active) {
                    while (q < le && (nc[q] == ' ' || nc[q] == '\t')) q++;
                    uint32_t ns = q;
                    if (q < le && (isalpha((unsigned char)nc[q]) || nc[q] == '_')) {
                        while (q < le && (isalnum((unsigned char)nc[q]) || nc[q] == '_')) q++;
                        uint32_t ne = q;
                        int func_like = (q < le && nc[q] == '(');
                        while (q < le && (nc[q] == ' ' || nc[q] == '\t')) q++;
                        uint32_t vs = q;
                        while (q < le && nc[q] != '\r' && nc[q] != '\n') q++;
                        uint32_t ve = q;
                        while (ve > vs && (nc[ve - 1] == ' ' || nc[ve - 1] == '\t')) ve--;
                        if (!func_like && h->nmacros < HLSL_MAX_MACROS && ne - ns < 32u) {
                            HMacro *m = &h->macros[h->nmacros++];
                            memcpy(m->name, nc + ns, ne - ns);
                            m->name[ne - ns] = '\0';
                            size_t vl = ve > vs ? (size_t)(ve - vs) : 0u;
                            if (vl > sizeof(m->value) - 1u) vl = sizeof(m->value) - 1u;
                            memcpy(m->value, nc + vs, vl);
                            m->value[vl] = '\0';
                        }
                    }
                }
            } else if (dl == 5u && strncasecmp(nc + ds, "undef", 5) == 0) {
                if (active) {
                    while (q < le && (nc[q] == ' ' || nc[q] == '\t')) q++;
                    uint32_t ns = q;
                    while (q < le && (isalnum((unsigned char)nc[q]) || nc[q] == '_')) q++;
                    for (int i = 0; i < h->nmacros; i++) {
                        if (strlen(h->macros[i].name) == (size_t)(q - ns) &&
                            strncasecmp(h->macros[i].name, nc + ns, (size_t)(q - ns)) == 0) {
                            memmove(&h->macros[i], &h->macros[i + 1],
                                    (size_t)(h->nmacros - i - 1) * sizeof(HMacro));
                            h->nmacros--;
                            break;
                        }
                    }
                }
            } else if ((dl == 5u && strncasecmp(nc + ds, "ifdef", 5) == 0) ||
                       (dl == 6u && strncasecmp(nc + ds, "ifndef", 6) == 0)) {
                int is_ifndef = (dl == 6u);
                while (q < le && (nc[q] == ' ' || nc[q] == '\t')) q++;
                uint32_t ns = q;
                while (q < le && (isalnum((unsigned char)nc[q]) || nc[q] == '_')) q++;
                int raw = ns < q ? h_macro_defined(h, nc + ns, (size_t)(q - ns)) : 0;
                if (is_ifndef) raw = !raw;
                int parent = active;
                int branch = parent && raw;
                if (csp < 16) { cstack[csp].parent = parent; cstack[csp].taken = branch; csp++; }
                active = branch;
            } else if (dl == 2u && strncasecmp(nc + ds, "if", 2) == 0) {
                while (q < le && (nc[q] == ' ' || nc[q] == '\t')) q++;
                int raw = 0;
                if (q < le) {
                    if (nc[q] == '0') raw = 0;
                    else if (nc[q] == '1') raw = 1;
                    else if (strncasecmp(nc + q, "defined", 7) == 0 || (size_t)(le - q) > 7) {
                        uint32_t r = q;
                        if (r + 7u <= le && strncasecmp(nc + r, "defined", 7) == 0) {
                            r += 7u;
                            while (r < le && (nc[r] == ' ' || nc[r] == '(')) r++;
                            uint32_t ns = r;
                            while (r < le && (isalnum((unsigned char)nc[r]) || nc[r] == '_')) r++;
                            raw = h_macro_defined(h, nc + ns, (size_t)(r - ns));
                        }
                    }
                }
                int parent = active;
                int branch = parent && raw;
                if (csp < 16) { cstack[csp].parent = parent; cstack[csp].taken = branch; csp++; }
                active = branch;
            } else if (dl == 4u && strncasecmp(nc + ds, "else", 4) == 0) {
                if (csp > 0) {
                    int parent = cstack[csp - 1].parent;
                    int taken = cstack[csp - 1].taken;
                    int branch = parent && !taken;
                    cstack[csp - 1].taken = taken || branch;
                    active = branch;
                }
            } else if (dl == 5u && strncasecmp(nc + ds, "endif", 5) == 0) {
                if (csp > 0) { csp--; active = cstack[csp].parent; }
            }
            if (had_nl) cl[co++] = '\n';
        } else {
            if (active) {
                memcpy(cl + co, nc + ls, (size_t)(le - ls));
                co += le - ls;
            }
            if (had_nl) cl[co++] = '\n';
        }
    }
    cl[co] = '\0';
    free(nc);
    h->toks = (HTok *)calloc(HLSL_MAX_TOKENS, sizeof(HTok));
    if (!h->toks) { free(cl); return h_fail(h, "out of memory"); }
    int line_out = 1;
    if (!h_tokenize(cl, co, 1, &line_out, h->macros, h->nmacros, 0,
                    h->toks, &h->ntoks, HLSL_MAX_TOKENS)) {
        free(cl);
        return h_fail(h, "too many tokens (shader too large)");
    }
    free(cl);
    h->cur_line = 1;
    return 1;
}

/* ---- Constant expression evaluator -------------------------------------- */

static int h_const_expr(HTok *toks, int *p, int end, float out[4], int *out_w);

static float h_parse_num(const char *s) {
    char buf[64];
    size_t k = 0u;
    for (; s[k] && k < sizeof(buf) - 1u; k++) {
        if (s[k] == 'f' || s[k] == 'F' || s[k] == 'h' || s[k] == 'H') break;
        buf[k] = s[k];
    }
    buf[k] = '\0';
    return (float)strtod(buf, NULL);
}

static int h_const_primary(HTok *toks, int *p, int end, float out[4], int *out_w) {
    int i = *p;
    if (i >= end) return 0;
    HTok *t = &toks[i];
    if (h_punct(t, "-") || h_punct(t, "+")) {
        int neg = h_punct(t, "-");
        (*p)++;
        float v[4]; int w = 0;
        if (!h_const_primary(toks, p, end, v, &w)) return 0;
        for (int k = 0; k < 4; k++) out[k] = neg ? -v[k] : v[k];
        *out_w = w;
        return 1;
    }
    if (h_punct(t, "(")) {
        (*p)++;
        if (!h_const_expr(toks, p, end, out, out_w)) return 0;
        if (*p >= end) return 0;
        (*p)++;
        return 1;
    }
    if (t->kind == 1 && t->text[0] >= '0' && t->text[0] <= '9') {
        float v = h_parse_num(t->text);
        for (int k = 0; k < 4; k++) out[k] = v;
        *out_w = 1;
        (*p)++;
        return 1;
    }
    if (t->kind == 1 && h_type_width(t->text) > 0 && i + 1 < end && h_punct(&toks[i + 1], "(")) {
        int tw = h_type_width(t->text);
        (*p) += 2;
        float vals[4] = { 0, 0, 0, 0 };
        int comp = 0;
        if (*p < end && h_punct(&toks[*p], ")")) { (*p)++; }
        else {
            for (;;) {
                float a[4]; int aw = 0;
                if (!h_const_expr(toks, p, end, a, &aw)) return 0;
                int take = aw > 0 ? aw : 1;
                for (int k = 0; k < take && comp < 4; k++) vals[comp++] = a[k < aw ? k : 0];
                if (*p < end && h_punct(&toks[*p], ",")) { (*p)++; continue; }
                break;
            }
            if (*p >= end || !h_punct(&toks[*p], ")")) return 0;
            (*p)++;
        }
        for (int k = 0; k < 4; k++) out[k] = k < comp ? vals[k] : (comp > 0 ? vals[comp - 1] : 0.0f);
        *out_w = comp < tw ? comp : tw;
        if (*out_w < 1) *out_w = 1;
        return 1;
    }
    return 0;
}

static int h_const_mul(HTok *toks, int *p, int end, float out[4], int *out_w) {
    if (!h_const_primary(toks, p, end, out, out_w)) return 0;
    while (*p < end && (h_punct(&toks[*p], "*") || h_punct(&toks[*p], "/"))) {
        char op = toks[*p].text[0];
        (*p)++;
        float b[4]; int bw = 0;
        if (!h_const_primary(toks, p, end, b, &bw)) return 0;
        for (int k = 0; k < 4; k++) {
            float x = k < *out_w ? out[k] : out[0];
            float y = k < bw ? b[k] : b[0];
            out[k] = op == '*' ? x * y : (y != 0.0f ? x / y : 0.0f);
        }
        if (bw > *out_w) *out_w = bw;
    }
    return 1;
}

static int h_const_expr(HTok *toks, int *p, int end, float out[4], int *out_w) {
    if (!h_const_mul(toks, p, end, out, out_w)) return 0;
    while (*p < end && (h_punct(&toks[*p], "+") || h_punct(&toks[*p], "-"))) {
        char op = toks[*p].text[0];
        (*p)++;
        float b[4]; int bw = 0;
        if (!h_const_mul(toks, p, end, b, &bw)) return 0;
        for (int k = 0; k < 4; k++) {
            float x = k < *out_w ? out[k] : out[0];
            float y = k < bw ? b[k] : b[0];
            out[k] = op == '+' ? x + y : x - y;
        }
        if (bw > *out_w) *out_w = bw;
    }
    return 1;
}

/* Scalar constant evaluator for non-constant contexts (loop bounds and
 * initializers that may name const locals). */
static int h_eval_const_add(HlslCtx *h, int *p, int end, float *out);
static int h_eval_const_atom(HlslCtx *h, int *p, int end, float *out) {
    int i = *p;
    if (i >= end) return 0;
    if (h_punct(&h->toks[i], "-") || h_punct(&h->toks[i], "+")) {
        int neg = h_punct(&h->toks[i], "-");
        (*p)++;
        float v = 0.0f;
        if (!h_eval_const_atom(h, p, end, &v)) return 0;
        *out = neg ? -v : v;
        return 1;
    }
    if (h_punct(&h->toks[i], "(")) {
        (*p)++;
        if (!h_eval_const_add(h, p, end, out)) return 0;
        if (*p >= end || !h_punct(&h->toks[*p], ")")) return 0;
        (*p)++;
        return 1;
    }
    if (h->toks[i].kind == 1 && h->toks[i].text[0] >= '0' && h->toks[i].text[0] <= '9') {
        *out = h_parse_num(h->toks[i].text);
        (*p)++;
        return 1;
    }
    if (h_word(&h->toks[i], "true")) { *out = 1.0f; (*p)++; return 1; }
    if (h_word(&h->toks[i], "false")) { *out = 0.0f; (*p)++; return 1; }
    if (h->toks[i].kind == 1) {
        int li = h_find_local(h, h->toks[i].text);
        if (li >= 0 && h->vars[li].is_const) {
            *out = h->vars[li].const_val;
            (*p)++;
            return 1;
        }
        HGlobal *g = h_find_global(h, h->toks[i].text);
        if (g && g->has_def && g->array_count == 0) {
            int comp = 0;
            int j = i + 1;
            if (j + 1 < end && h_punct(&h->toks[j], ".") && h->toks[j + 1].kind == 1) {
                const char *sw = h->toks[j + 1].text;
                int c = -1;
                if (sw[0] == 'x' || sw[0] == 'X' || sw[0] == 'r' || sw[0] == 'R') c = 0;
                else if (sw[0] == 'y' || sw[0] == 'Y' || sw[0] == 'g' || sw[0] == 'G') c = 1;
                else if (sw[0] == 'z' || sw[0] == 'Z' || sw[0] == 'b' || sw[0] == 'B') c = 2;
                else if (sw[0] == 'w' || sw[0] == 'W' || sw[0] == 'a' || sw[0] == 'A') c = 3;
                if (c >= 0) { comp = c; j += 2; }
            }
            int width = g->width > 0 ? g->width : 1;
            if (comp >= width) comp = width - 1;
            *out = g->def[comp];
            *p = j;
            return 1;
        }
    }
    return 0;
}
static int h_eval_const_mul(HlslCtx *h, int *p, int end, float *out) {
    if (!h_eval_const_atom(h, p, end, out)) return 0;
    while (*p < end && (h_punct(&h->toks[*p], "*") || h_punct(&h->toks[*p], "/"))) {
        int is_mul = h_punct(&h->toks[*p], "*");
        (*p)++;
        float b = 0.0f;
        if (!h_eval_const_atom(h, p, end, &b)) return 0;
        *out = is_mul ? (*out * b) : (b != 0.0f ? *out / b : 0.0f);
    }
    return 1;
}
static int h_eval_const_add(HlslCtx *h, int *p, int end, float *out) {
    if (!h_eval_const_mul(h, p, end, out)) return 0;
    while (*p < end && (h_punct(&h->toks[*p], "+") || h_punct(&h->toks[*p], "-"))) {
        int is_add = h_punct(&h->toks[*p], "+");
        (*p)++;
        float b = 0.0f;
        if (!h_eval_const_mul(h, p, end, &b)) return 0;
        *out = is_add ? (*out + b) : (*out - b);
    }
    return 1;
}
static int h_eval_const_cmp(HlslCtx *h, int *p, int end, float *out) {
    if (!h_eval_const_add(h, p, end, out)) return 0;
    if (*p < end && h->toks[*p].kind == 2) {
        const char *op = h->toks[*p].text;
        int cmp = -1;
        if (strcmp(op, "<") == 0) cmp = 0;
        else if (strcmp(op, "<=") == 0) cmp = 1;
        else if (strcmp(op, ">") == 0) cmp = 2;
        else if (strcmp(op, ">=") == 0) cmp = 3;
        else if (strcmp(op, "==") == 0) cmp = 4;
        else if (strcmp(op, "!=") == 0) cmp = 5;
        if (cmp >= 0) {
            (*p)++;
            float b = 0.0f;
            if (!h_eval_const_add(h, p, end, &b)) return 0;
            float x = *out;
            int r = 0;
            if (cmp == 0) r = x < b;
            else if (cmp == 1) r = x <= b;
            else if (cmp == 2) r = x > b;
            else if (cmp == 3) r = x >= b;
            else if (cmp == 4) r = x == b;
            else r = x != b;
            *out = r ? 1.0f : 0.0f;
        }
    }
    return 1;
}
static int h_const_brace_list(HTok *toks, int start, int end,
                              float out[HLSL_MAX_ARRAY][4], int *out_count) {
    int p = start;
    *out_count = 0;
    if (p >= end || !h_punct(&toks[p], "{")) return 0;
    p++;
    while (p < end && !h_punct(&toks[p], "}")) {
        if (*out_count >= HLSL_MAX_ARRAY) return 0;
        float vals[4] = { 0, 0, 0, 0 };
        int w = 0;
        if (!h_const_expr(toks, &p, end, vals, &w)) return 0;
        int take = w > 0 ? w : 1;
        for (int k = 0; k < 4; k++) out[*out_count][k] = k < take ? vals[k] : vals[take - 1];
        (*out_count)++;
        if (p < end && h_punct(&toks[p], ",")) { p++; continue; }
        break;
    }
    if (p >= end || !h_punct(&toks[p], "}")) return 0;
    return 1;
}

/* ---- Top-level HLSL parser ---------------------------------------------- */

static int h_parse_const_index(HlslCtx *h, int *out);

/* Struct field arrays (float2 TcSamples[4] : TEXCOORD0) become one field per
 * element with consecutive semantic indices, the way D3DX presents them. */
static void h_field_sem_expand(const char *base, int add, char *out, size_t cap) {
    if (!base || !base[0]) { if (cap) out[0] = '\0'; return; }
    size_t n = strlen(base);
    size_t digits = 0u;
    while (digits < n && isdigit((unsigned char)base[n - digits - 1u])) digits++;
    if (digits == 0u) {
        snprintf(out, cap, "%s%d", base, add);
        return;
    }
    int val = atoi(base + n - digits) + add;
    size_t prefix = n - digits;
    if (prefix >= cap) prefix = cap - 1u;
    memcpy(out, base, prefix);
    snprintf(out + prefix, cap - prefix, "%d", val);
}

/* Resolves a struct field reference at h->pos, after the field name has been
 * consumed, including an optional [index] on an array field. */
static int h_struct_field_parse_ref(HlslCtx *h, HStruct *st, const char *fname, int *out_field) {
    int first = -1;
    for (int f = 0; f < st->nfields; f++) {
        if (strcasecmp(st->fields[f].name, fname) == 0) { first = f; break; }
    }
    if (first < 0) return h_fail(h, "unknown field '%s'", fname);
    int is_array = st->fields[first].array_count > 1;
    if (h_accept_punct(h, "[")) {
        int idx = 0;
        if (!h_parse_const_index(h, &idx)) return 0;
        if (!is_array) {
            if (idx != 0) return h_fail(h, "field '%s' is not an array", fname);
            *out_field = first;
            return 1;
        }
        if (idx < 0 || idx >= st->fields[first].array_count)
            return h_fail(h, "field array index out of range");
        for (int f = first; f < st->nfields; f++) {
            if (strcasecmp(st->fields[f].name, fname) == 0 && st->fields[f].elem == idx) {
                *out_field = f;
                return 1;
            }
        }
        return h_fail(h, "field array element missing");
    }
    if (is_array) return h_fail(h, "array field '%s' needs an index", fname);
    *out_field = first;
    return 1;
}

static int h_parse_struct(HlslCtx *h) {
    h->pos++; /* struct */
    const HTok *nt = h_at(h, 0);
    if (!nt || nt->kind != 1) return h_fail(h, "struct needs a name");
    if (h->nstructs >= HLSL_MAX_STRUCTS) return h_fail(h, "too many structs");
    HStruct *st = &h->structs[h->nstructs++];
    memset(st, 0, sizeof(*st));
    snprintf(st->name, sizeof(st->name), "%s", nt->text);
    h->pos++;
    if (!h_accept_punct(h, "{")) return h_fail(h, "expected '{' after struct name");
    while (h_at(h, 0) && !h_punct(h_at(h, 0), "}")) {
        if (h_accept_punct(h, ";")) continue;
        h_skip_qualifiers(h);
        const HTok *tt = h_at(h, 0);
        if (!tt || tt->kind != 1) return h_fail(h, "expected a field type in struct");
        int width = h_type_width(tt->text);
        if (width == 0) return h_fail(h, "unknown struct field type '%s'", tt->text);
        h->pos++;
        const HTok *fn = h_at(h, 0);
        if (!fn || fn->kind != 1) return h_fail(h, "expected a field name in struct");
        char fname[40];
        snprintf(fname, sizeof(fname), "%s", fn->text);
        h->pos++;
        int array_count = 1;
        if (h_accept_punct(h, "[")) {
            const HTok *an = h_at(h, 0);
            if (!an || an->kind != 1) return h_fail(h, "expected a struct field array size");
            int n = atoi(an->text);
            h->pos++;
            while (h_at(h, 0) && !h_punct(h_at(h, 0), "]")) h->pos++;
            if (!h_accept_punct(h, "]")) return h_fail(h, "expected ']' after struct field array size");
            if (n <= 0 || n > HLSL_MAX_ARRAY) return h_fail(h, "bad struct field array size");
            array_count = n;
        }
        char sem[32] = "";
        if (h_accept_punct(h, ":")) {
            const HTok *sm = h_at(h, 0);
            if (!sm || sm->kind != 1) return h_fail(h, "expected a semantic after ':'");
            snprintf(sem, sizeof(sem), "%s", sm->text);
            h->pos++;
        }
        if (st->nfields + array_count > HLSL_MAX_FIELDS) return h_fail(h, "too many struct fields");
        for (int e = 0; e < array_count; e++) {
            HField *f = &st->fields[st->nfields++];
            memset(f, 0, sizeof(*f));
            snprintf(f->name, sizeof(f->name), "%s", fname);
            f->width = width;
            f->array_count = array_count;
            f->elem = e;
            if (array_count > 1 || (sem[0] && !isdigit((unsigned char)sem[strlen(sem) - 1])))
                h_field_sem_expand(sem, array_count > 1 ? e : 0, f->sem, sizeof(f->sem));
            else
                snprintf(f->sem, sizeof(f->sem), "%s", sem);
        }
        if (!h_accept_punct(h, ";") && !h_punct(h_at(h, 0), "}"))
            return h_fail(h, "expected ';' after struct field '%s'", fname);
    }
    if (!h_accept_punct(h, "}")) return h_fail(h, "missing '}' in struct");
    h_accept_punct(h, ";");
    return 1;
}
static int h_add_sampler(HlslCtx *h, const char *name, int index) {
    if (h->nsamplers >= HLSL_MAX_SAMPLERS) return h_fail(h, "too many samplers");
    if (index < 0) {
        for (int cand = 0; cand < 16; cand++) {
            int used = 0;
            for (int i = 0; i < h->nsamplers; i++) if (h->samplers[i].index == cand) used = 1;
            if (!used) { index = cand; break; }
        }
    }
    if (index < 0 || index > 15) return h_fail(h, "bad sampler register");
    HSampler *s = &h->samplers[h->nsamplers++];
    snprintf(s->name, sizeof(s->name), "%s", name);
    s->index = index;
    return 1;
}
static int h_parse_sampler_decl(HlslCtx *h, int is_sampler) {
    h->pos++; /* keyword */
    const HTok *nt = h_at(h, 0);
    if (!nt || nt->kind != 1) return h_fail(h, "sampler/texture needs a name");
    char name[40];
    snprintf(name, sizeof(name), "%s", nt->text);
    h->pos++;
    int index = -1;
    while (h_at(h, 0) && !h_punct(h_at(h, 0), ";")) {
        if (h_accept_punct(h, ":")) {
            h_accept_word(h, "register");
            if (h_accept_punct(h, "(")) {
                const HTok *rt = h_at(h, 0);
                if (rt && rt->kind == 1 && (rt->text[0] == 's' || rt->text[0] == 'S')) index = atoi(rt->text + 1);
                int depth = 1;
                while (h_at(h, 0) && depth > 0) {
                    if (h_punct(h_at(h, 0), "(")) depth++;
                    else if (h_punct(h_at(h, 0), ")")) depth--;
                    h->pos++;
                }
            }
        } else if (h_accept_punct(h, "=")) {
            int depth = 0;
            while (h_at(h, 0)) {
                if (h_punct(h_at(h, 0), "{") || h_punct(h_at(h, 0), "(")) depth++;
                else if (h_punct(h_at(h, 0), "}") || h_punct(h_at(h, 0), ")")) { if (depth > 0) depth--; }
                else if (depth == 0 && h_punct(h_at(h, 0), ";")) break;
                h->pos++;
            }
        } else {
            h->pos++;
        }
    }
    h_accept_punct(h, ";");
    if (is_sampler) return h_add_sampler(h, name, index);
    return 1;
}
static int h_add_global_const(HlslCtx *h, const char *name, int width, int rows, int cols,
                              int row_major, int reg, int has_def, const float def[4]) {
    if (h->nglobals >= HLSL_MAX_GLOBALS) return h_fail(h, "too many global variables");
    HGlobal *g = &h->globals[h->nglobals];
    memset(g, 0, sizeof(*g));
    snprintf(g->name, sizeof(g->name), "%s", name);
    g->width = width;
    g->rows = rows > 1 ? rows : 1;
    g->cols = cols > 1 ? cols : (width > 1 ? width : 1);
    g->row_major = row_major ? 1 : 0;
    g->reg = reg;
    int need = 1;
    if (g->rows > 1 && g->cols > 1) need = g->row_major ? g->rows : g->cols;
    if (g->reg < 0) {
        for (int cand = 0; cand + need <= HLSL_MAX_CONSTS; cand++) {
            int free = 1;
            for (int k = 0; k < need; k++) if (h->const_mask & (1u << (cand + k))) { free = 0; break; }
            if (free) { g->reg = cand; break; }
        }
    }
    if (g->reg < 0 || g->reg + need > HLSL_MAX_CONSTS) return h_fail(h, "too many constant registers");
    for (int k = 0; k < need; k++) {
        if (h->const_mask & (1u << (g->reg + k))) return h_fail(h, "constant register c%d already used", g->reg + k);
    }
    for (int k = 0; k < need; k++) h->const_mask |= 1u << (g->reg + k);
    if (has_def) {
        g->has_def = 1;
        for (int k = 0; k < 4; k++) g->def[k] = def[k];
    }
    h->nglobals++;
    return 1;
}
static void h_parse_register_binding(HlslCtx *h, int *reg_out) {
    *reg_out = -1;
    h_accept_word(h, "register");
    if (h_accept_punct(h, "(")) {
        const HTok *rt = h_at(h, 0);
        if (rt && rt->kind == 1 && (rt->text[0] == 'c' || rt->text[0] == 'C' ||
                                    rt->text[0] == 's' || rt->text[0] == 'S'))
            *reg_out = atoi(rt->text + 1);
        int depth = 1;
        while (h_at(h, 0) && depth > 0) {
            if (h_punct(h_at(h, 0), "(")) depth++;
            else if (h_punct(h_at(h, 0), ")")) depth--;
            h->pos++;
        }
    }
}
static int h_parse_function(HlslCtx *h, int ret_width, int ret_struct, const char *fname, const char *profile) {
    if (h->nfuncs >= HLSL_MAX_FUNCS) return h_fail(h, "too many functions");
    HFunc *fn = &h->funcs[h->nfuncs];
    memset(fn, 0, sizeof(*fn));
    snprintf(fn->name, sizeof(fn->name), "%s", fname);
    if (profile && profile[0]) snprintf(fn->profile, sizeof(fn->profile), "%s", profile);
    fn->ret_width = ret_width;
    fn->ret_struct = ret_struct;
    if (!h_accept_punct(h, "(")) return h_fail(h, "expected '(' after function name");
    if (!h_punct(h_at(h, 0), ")")) {
        for (;;) {
            int saw_uniform = 0;
            int param_row_major = 0;
            while (h_at(h, 0) && h_at(h, 0)->kind == 1 && h_is_qualifier(h_at(h, 0)->text)) {
                if (h_word(h_at(h, 0), "uniform")) saw_uniform = 1;
                if (h_word(h_at(h, 0), "row_major")) param_row_major = 1;
                if (h_word(h_at(h, 0), "column_major")) param_row_major = 0;
                h->pos++;
            }
            const HTok *tt = h_at(h, 0);
            if (!tt || tt->kind != 1) return h_fail(h, "expected a parameter type");
            char tname[40];
            snprintf(tname, sizeof(tname), "%s", tt->text);
            h->pos++;
            if (fn->nparams >= HLSL_MAX_PARAMS) return h_fail(h, "too many parameters");
            HParam *p = &fn->params[fn->nparams++];
            memset(p, 0, sizeof(*p));
            if (strncasecmp(tname, "sampler", 7) == 0) {
                const HTok *sn = h_at(h, 0);
                if (!sn || sn->kind != 1) return h_fail(h, "expected sampler parameter name");
                snprintf(p->type_name, sizeof(p->type_name), "%s", sn->text);
                h->pos++;
                int index = -1;
                if (h_accept_punct(h, ":")) h_parse_register_binding(h, &index);
                if (h_accept_punct(h, "=")) {
                    int depth = 0;
                    while (h_at(h, 0)) {
                        if (h_punct(h_at(h, 0), "(")) depth++;
                        else if (h_punct(h_at(h, 0), ")")) { if (depth > 0) depth--; }
                        else if (depth == 0 && (h_punct(h_at(h, 0), ",") || h_punct(h_at(h, 0), ")"))) break;
                        h->pos++;
                    }
                }
                if (!h_add_sampler(h, p->type_name, index)) return 0;
                p->width = 0;
                p->is_sampler = 1;
                snprintf(p->sem, sizeof(p->sem), "%s", "sampler");
            } else {
                int sidx = h_find_struct(h, tname);
                int width = h_type_width(tname);
                int mrows = 0, mcols = 0;
                int is_matrix = h_parse_matrix_dims(tname, &mrows, &mcols);
                if (sidx < 0 && width == 0) return h_fail(h, "unknown parameter type '%s'", tname);
                const HTok *pn = h_at(h, 0);
                char pname[40] = "";
                if (pn && pn->kind == 1) {
                    snprintf(pname, sizeof(pname), "%s", pn->text);
                    h->pos++;
                }
                if (h_accept_punct(h, "[")) { while (h_at(h, 0) && !h_punct(h_at(h, 0), "]")) h->pos++; h_accept_punct(h, "]"); }
                int reg = -1;
                char sem[32] = "";
                int has_def = 0;
                float def[4] = { 0, 0, 0, 0 };
                if (h_accept_punct(h, ":")) {
                    if (h_word(h_at(h, 0), "register")) {
                        h_parse_register_binding(h, &reg);
                    } else if (h_at(h, 0) && h_at(h, 0)->kind == 1) {
                        snprintf(sem, sizeof(sem), "%s", h_at(h, 0)->text);
                        h->pos++;
                    }
                }
                if (h_accept_punct(h, "=")) {
                    float vals[4] = { 0, 0, 0, 0 };
                    int w = 0;
                    if (!h_const_expr(h->toks, &h->pos, h->ntoks, vals, &w))
                        return h_fail(h, "parameter default must be a constant expression");
                    has_def = 1;
                    for (int k = 0; k < 4; k++) def[k] = k < w ? vals[k] : vals[w > 0 ? w - 1 : 0];
                }
                if (sidx >= 0) {
                    p->is_struct = 1;
                    p->width = 0;
                    snprintf(p->type_name, sizeof(p->type_name), "%s", pname);
                    snprintf(p->sem, sizeof(p->sem), "%s", tname);
                } else if (saw_uniform || reg >= 0 || has_def) {
                    float d4[4];
                    for (int k = 0; k < 4; k++) d4[k] = def[k];
                    if (!h_add_global_const(h, pname, is_matrix ? mcols : width,
                                            is_matrix ? mrows : 1, is_matrix ? mcols : (width > 1 ? width : 1),
                                            is_matrix ? param_row_major : 0, reg, has_def, d4)) return 0;
                    p->is_uniform = 1;
                    p->width = is_matrix ? mcols : width;
                    snprintf(p->type_name, sizeof(p->type_name), "%s", pname);
                    snprintf(p->sem, sizeof(p->sem), "%s", "uniform");
                } else {
                    p->width = width;
                    snprintf(p->type_name, sizeof(p->type_name), "%s", pname);
                    snprintf(p->sem, sizeof(p->sem), "%s", sem);
                }
            }
            if (h_accept_punct(h, ",")) continue;
            break;
        }
    }
    if (!h_accept_punct(h, ")")) return h_fail(h, "expected ')' after parameters");
    if (h_accept_punct(h, ":")) {
        if (h_at(h, 0) && h_at(h, 0)->kind == 1) {
            snprintf(fn->ret_sem, sizeof(fn->ret_sem), "%s", h_at(h, 0)->text);
            h->pos++;
        }
    }
    if (h_accept_punct(h, ";")) return 1; /* prototype */
    if (!h_accept_punct(h, "{")) return h_fail(h, "expected function body");
    fn->body_start = h->pos;
    int depth = 1;
    while (h_at(h, 0) && depth > 0) {
        if (h_punct(h_at(h, 0), "{")) depth++;
        else if (h_punct(h_at(h, 0), "}")) { depth--; if (depth == 0) break; }
        h->pos++;
    }
    if (!h_at(h, 0)) return h_fail(h, "missing '}' at end of function '%s'", fname);
    fn->body_end = h->pos;
    h->pos++; /* '}' */
    h->nfuncs++;
    return 1;
}
static int h_parse_global_decl(HlslCtx *h, int width, int mrows, int mcols, int row_major,
                               const char *first_name) {
    char name[40];
    snprintf(name, sizeof(name), "%s", first_name);
    for (;;) {
        if (h->nglobals >= HLSL_MAX_GLOBALS) return h_fail(h, "too many global variables");
        HGlobal *g = &h->globals[h->nglobals];
        memset(g, 0, sizeof(*g));
        snprintf(g->name, sizeof(g->name), "%s", name);
        g->width = width;
        g->rows = mrows > 1 ? mrows : 1;
        g->cols = mcols > 1 ? mcols : (width > 1 ? width : 1);
        g->row_major = row_major ? 1 : 0;
        g->reg = -1;
        if (h_accept_punct(h, "[")) {
            const HTok *an = h_at(h, 0);
            if (an && an->kind == 1) { g->array_count = atoi(an->text); h->pos++; }
            while (h_at(h, 0) && !h_punct(h_at(h, 0), "]")) h->pos++;
            h_accept_punct(h, "]");
            if (g->array_count <= 0 || g->array_count > HLSL_MAX_ARRAY)
                return h_fail(h, "bad global array size");
        }
        if (h_accept_punct(h, ":")) {
            if (h_word(h_at(h, 0), "register")) {
                h_parse_register_binding(h, &g->reg);
            } else if (h_at(h, 0) && h_at(h, 0)->kind == 1) {
                h->pos++;
            }
        }
        if (h_accept_punct(h, "=")) {
            int start = h->pos;
            int depth = 0;
            while (h_at(h, 0)) {
                if (h_punct(h_at(h, 0), "(") || h_punct(h_at(h, 0), "{") || h_punct(h_at(h, 0), "[")) depth++;
                else if (h_punct(h_at(h, 0), ")") || h_punct(h_at(h, 0), "}") || h_punct(h_at(h, 0), "]")) { if (depth > 0) depth--; }
                else if (depth == 0 && (h_punct(h_at(h, 0), ",") || h_punct(h_at(h, 0), ";"))) break;
                h->pos++;
            }
            int end = h->pos;
            if (g->array_count > 0) {
                if (start < end && h_punct(&h->toks[start], "{")) {
                    if (!h_const_brace_list(h->toks, start, end, g->elem_def, &g->elem_def_count))
                        return h_fail(h, "bad constant array initializer");
                } else {
                    int p2 = start;
                    float vals[4] = { 0, 0, 0, 0 };
                    int w = 0;
                    if (!h_const_expr(h->toks, &p2, end, vals, &w))
                        return h_fail(h, "constant array initializer must be constant");
                    g->elem_def_count = g->array_count;
                    for (int e = 0; e < g->array_count; e++)
                        for (int k = 0; k < 4; k++) g->elem_def[e][k] = k < w ? vals[k] : vals[w > 0 ? w - 1 : 0];
                }
            } else {
                int p2 = start;
                float vals[4] = { 0, 0, 0, 0 };
                int w = 0;
                if (!h_const_expr(h->toks, &p2, end, vals, &w))
                    return h_fail(h, "constant initializer must be constant");
                g->has_def = 1;
                for (int k = 0; k < 4; k++) g->def[k] = k < w ? vals[k] : vals[w > 0 ? w - 1 : 0];
            }
        }
        int regs_per = (g->rows > 1 && g->cols > 1) ? (g->row_major ? g->rows : g->cols) : 1;
        if (regs_per < 1) regs_per = 1;
        int need = (g->array_count > 0 ? g->array_count : 1) * regs_per;
        /* Common.Vhlsl binds lighting constants to c251..c255; keep our
         * compact constant file and let the CTAB report the register used. */
        if (g->reg >= HLSL_MAX_CONSTS) g->reg = -1;
        if (g->reg >= 0) {
            /* Explicit register bindings reserve their slots now; auto
             * globals get a free slot after all declarations are parsed so an
             * include's unbound constants never collide with the shader's
             * own register(cN) declarations. */
            if (g->reg + need > HLSL_MAX_CONSTS) g->reg = -1;
            else {
                for (int k = 0; k < need; k++) {
                    if (h->const_mask & (1u << (g->reg + k)))
                        return h_fail(h, "constant register c%d already used", g->reg + k);
                }
                for (int k = 0; k < need; k++) h->const_mask |= 1u << (g->reg + k);
            }
        }
        h->nglobals++;
        if (h_accept_punct(h, ",")) {
            const HTok *nn = h_at(h, 0);
            if (!nn || nn->kind != 1) return h_fail(h, "expected variable name");
            snprintf(name, sizeof(name), "%s", nn->text);
            h->pos++;
            continue;
        }
        if (!h_accept_punct(h, ";")) return h_fail(h, "expected ';' after declaration");
        return 1;
    }
}
static int h_assign_global_regs(HlslCtx *h) {
    for (int i = 0; i < h->nglobals; i++) {
        HGlobal *g = &h->globals[i];
        if (g->reg >= 0) continue;
        int regs_per = (g->rows > 1 && g->cols > 1) ? (g->row_major ? g->rows : g->cols) : 1;
        if (regs_per < 1) regs_per = 1;
        int need = (g->array_count > 0 ? g->array_count : 1) * regs_per;
        int found = -1;
        for (int s = 0; s + need <= HLSL_MAX_CONSTS; s++) {
            int free = 1;
            for (int k = 0; k < need; k++) if (h->const_mask & (1u << (s + k))) { free = 0; break; }
            if (free) { found = s; break; }
        }
        if (found < 0) return h_fail(h, "too many constant registers");
        g->reg = found;
        for (int k = 0; k < need; k++) h->const_mask |= 1u << (found + k);
    }
    return 1;
}
static int h_is_profile_word(const char *t) {
    if (!t || strlen(t) < 4) return 0;
    if (strncasecmp(t, "ps_", 3) != 0 && strncasecmp(t, "ps.", 3) != 0 &&
        strncasecmp(t, "vs_", 3) != 0 && strncasecmp(t, "vs.", 3) != 0) return 0;
    return t[3] >= '1' && t[3] <= '3';
}
static int h_parse_top(HlslCtx *h) {
    char pending_profile[16] = "";
    while (h_at(h, 0) && !h->failed) {
        if (h_accept_punct(h, ";")) continue;
        int top_row_major = 0;
        while (h_at(h, 0) && h_at(h, 0)->kind == 1 && h_is_qualifier(h_at(h, 0)->text)) {
            if (h_word(h_at(h, 0), "row_major")) top_row_major = 1;
            else if (h_word(h_at(h, 0), "column_major")) top_row_major = 0;
            h->pos++;
        }
        const HTok *tt = h_at(h, 0);
        if (!tt) break;
        if (h_word(tt, "struct")) { if (!h_parse_struct(h)) return 0; continue; }
        if (h_word(tt, "cbuffer") || h_word(tt, "tbuffer")) {
            h->pos++;
            while (h_at(h, 0) && !h_punct(h_at(h, 0), "{")) h->pos++;
            if (h_accept_punct(h, "{")) {
                int depth = 1;
                while (h_at(h, 0) && depth > 0) {
                    if (h_punct(h_at(h, 0), "{")) depth++;
                    else if (h_punct(h_at(h, 0), "}")) depth--;
                    h->pos++;
                }
            }
            continue;
        }
        if (tt->kind == 1 && h_is_profile_word(tt->text)) {
            snprintf(pending_profile, sizeof(pending_profile), "%s", tt->text);
            h->pos++;
            continue;
        }
        if (h_at(h, 0) && h_at(h, 0)->kind == 1 &&
            (strncasecmp(h_at(h, 0)->text, "sampler", 7) == 0 || strncasecmp(h_at(h, 0)->text, "texture", 7) == 0)) {
            int is_sampler = strncasecmp(h_at(h, 0)->text, "sampler", 7) == 0;
            if (!h_parse_sampler_decl(h, is_sampler)) return 0;
            continue;
        }
        if (tt->kind != 1) return h_fail(h, "unexpected token '%s' at top level", tt->text);
        char type_name[40];
        snprintf(type_name, sizeof(type_name), "%s", tt->text);
        int width = h_type_width(type_name);
        int mrows = 0, mcols = 0;
        int is_matrix = h_parse_matrix_dims(type_name, &mrows, &mcols);
        if (is_matrix) width = mcols;
        if (width == 0 && strcasecmp(type_name, "void") != 0) {
            if (h_find_struct(h, type_name) >= 0) width = 4;
            else return h_fail(h, "unsupported type '%s'", type_name);
        }
        h->pos++;
        const HTok *nt = h_at(h, 0);
        if (!nt || nt->kind != 1) return h_fail(h, "expected a name after type '%s'", type_name);
        char name[40];
        snprintf(name, sizeof(name), "%s", nt->text);
        h->pos++;
        int ret_struct = -1;
        if (h_type_width(type_name) == 0) ret_struct = h_find_struct(h, type_name);
        if (h_punct(h_at(h, 0), "(")) {
            if (!h_parse_function(h, width, ret_struct, name, pending_profile)) return 0;
            pending_profile[0] = '\0';
        } else {
            if (width == 0) return h_fail(h, "void variable '%s'", name);
            if (!h_parse_global_decl(h, width, mrows, mcols, top_row_major, name)) return 0;
            pending_profile[0] = '\0';
        }
    }
    return !h->failed;
}

/* ---- Expression and statement compiler ---------------------------------- */

static const char *h_val_src(const HVal *v, char *out, size_t cap) {
    char body[96];
    if (strcmp(v->swz, "xyzw") == 0) snprintf(body, sizeof(body), "%s", v->base);
    else snprintf(body, sizeof(body), "%s.%s", v->base, v->swz);
    if (v->neg) snprintf(out, cap, "-%s", body);
    else snprintf(out, cap, "%s", body);
    return out;
}
static void h_val_src_width(const HVal *v, int target, char *out, size_t cap) {
    int w = target > 0 ? target : 1;
    char sw[5];
    if (v->width <= 1 || w <= 1) {
        char c = v->swz[0] ? v->swz[0] : 'x';
        sw[0] = sw[1] = sw[2] = sw[3] = c;
    } else {
        for (int i = 0; i < 4; i++) {
            if (i < w) {
                int si = i < v->width ? i : v->width - 1;
                sw[i] = v->swz[si] ? v->swz[si] : 'x';
            } else {
                sw[i] = sw[w - 1];
            }
        }
    }
    sw[4] = '\0';
    char body[96];
    if (strcmp(sw, "xyzw") == 0) snprintf(body, sizeof(body), "%s", v->base);
    else snprintf(body, sizeof(body), "%s.%s", v->base, sw);
    if (v->neg) snprintf(out, cap, "-%s", body);
    else snprintf(out, cap, "%s", body);
}
/* HLSL binary operation width: a scalar broadcasts to the other operand, while
 * two vectors truncate to the shorter one (dot(float3, float4) is a dp3). */
static int h_bin_width(const HVal *a, const HVal *b) {
    if (a->width <= 1) return b->width > 1 ? b->width : 1;
    if (b->width <= 1) return a->width > 1 ? a->width : 1;
    return a->width < b->width ? a->width : b->width;
}
/* Width of a multi-argument vector operation (lerp/clamp/select): scalars
 * broadcast, vectors truncate to the shortest non-scalar width. */
static int h_vec_width(const HVal *a, const HVal *b, const HVal *c) {
    int w = 0;
    const HVal *args[3] = { a, b, c };
    for (int i = 0; i < 3; i++) {
        if (!args[i] || args[i]->width <= 1) continue;
        if (w == 0 || args[i]->width < w) w = args[i]->width;
    }
    return w > 0 ? w : 1;
}
static int h_alloc_temp(HlslCtx *h, int persistent) {
    for (int i = 0; i < 16; i++) {
        if (!(h->temp_mask & (1u << i))) {
            h->temp_mask |= 1u << i;
            if (persistent) h->persist_mask |= 1u << i;
            return i;
        }
    }
    (void)h_fail(h, "out of ps_2_0 temp registers");
    return -1;
}
static int h_const_slot(HlslCtx *h, float v0, float v1, float v2, float v3, int literal) {
    float vals[4] = { v0, v1, v2, v3 };
    if (literal) {
        for (int i = 0; i < HLSL_MAX_CONSTS; i++) {
            if (h->literal_slot[i] && memcmp(h->def_val[i], vals, sizeof(vals)) == 0) return i;
        }
    }
    int slot = -1;
    for (int i = 0; i < HLSL_MAX_CONSTS; i++) {
        if (!(h->const_mask & (1u << i))) { slot = i; break; }
    }
    if (slot < 0) {
        (void)h_fail(h, "out of ps_2_0 constant registers");
        return -1;
    }
    h->const_mask |= 1u << slot;
    h->def_used |= 1u << slot;
    memcpy(h->def_val[slot], vals, sizeof(vals));
    if (literal) h->literal_slot[slot] = 1;
    h_buf_append(h, h->defs, &h->defs_used, (int)sizeof(h->defs),
                 "def c%d, %.9g, %.9g, %.9g, %.9g\n", slot, vals[0], vals[1], vals[2], vals[3]);
    return slot;
}
static int h_const_scalar(HlslCtx *h, float v) {
    return h_const_slot(h, v, v, v, v, 1);
}
static int h_apply_swz(HlslCtx *h, HVal *v, const char *word) {
    int len = (int)strlen(word);
    if (len < 1 || len > 4) return h_fail(h, "bad swizzle '.%s'", word);
    char ns[5];
    for (int i = 0; i < 4; i++) {
        char c = i < len ? word[i] : word[len - 1];
        int idx = -1;
        switch (tolower((unsigned char)c)) {
            case 'x': case 'r': idx = 0; break;
            case 'y': case 'g': idx = 1; break;
            case 'z': case 'b': idx = 2; break;
            case 'w': case 'a': idx = 3; break;
            default: break;
        }
        if (idx < 0) return h_fail(h, "bad swizzle '.%s'", word);
        ns[i] = v->swz[idx];
    }
    memcpy(v->swz, ns, 4);
    v->swz[4] = '\0';
    v->width = len;
    return 1;
}
static int h_parse_expr(HlslCtx *h, HVal *out);
static int h_vs_output_reg(const char *sem, char *name, size_t cap);
static int h_make_ctor(HlslCtx *h, int target, HVal *args, int nargs, HVal *out) {
    int dst = h_alloc_temp(h, 0);
    if (dst < 0) return 0;
    char dreg[8];
    snprintf(dreg, sizeof(dreg), "r%d", dst);
    int comp = 0;
    if (nargs == 1 && target > 1 && args[0].width == 1) {
        char ch = args[0].swz[0];
        for (int k = 0; k < target && k < 4; k++) {
            h_emit(h, "mov %s.%c, %s%s.%c\n", dreg, "xyzw"[k],
                   args[0].neg ? "-" : "", args[0].base, ch);
        }
        comp = target;
    } else {
        for (int i = 0; i < nargs; i++) {
            int take = args[i].width;
            if (take < 1) take = 1;
            if (take > target - comp) take = target - comp;
            for (int k = 0; k < take; k++) {
                int si = k < args[i].width ? k : args[i].width - 1;
                char srcch = args[i].swz[si < 0 ? 0 : si];
                h_emit(h, "mov %s.%c, %s%s.%c\n", dreg, "xyzw"[comp],
                       args[i].neg ? "-" : "", args[i].base, srcch);
                comp++;
            }
        }
    }
    if (comp < target) {
        int z = h_const_scalar(h, 0.0f);
        if (z < 0) return 0;
        while (comp < target) {
            h_emit(h, "mov %s.%c, c%d.x\n", dreg, "xyzw"[comp], z);
            comp++;
        }
    }
    snprintf(out->base, sizeof(out->base), "%s", dreg);
    strcpy(out->swz, "xyzw");
    out->width = target;
    out->neg = 0;
    return 1;
}
static int h_emit_bin(HlslCtx *h, char op, const HVal *a, const HVal *b, HVal *out) {
    int dst = h_alloc_temp(h, 0);
    if (dst < 0) return 0;
    int width = h_bin_width(a, b);
    char sa[96], sb[96], dreg[8];
    h_val_src_width(a, width, sa, sizeof(sa));
    h_val_src_width(b, width, sb, sizeof(sb));
    snprintf(dreg, sizeof(dreg), "r%d", dst);
    if (op == '+') h_emit(h, "add %s, %s, %s\n", dreg, sa, sb);
    else if (op == '-') h_emit(h, "sub %s, %s, %s\n", dreg, sa, sb);
    else if (op == '*') h_emit(h, "mul %s, %s, %s\n", dreg, sa, sb);
    else {
        int t = h_alloc_temp(h, 0);
        if (t < 0) return 0;
        char treg[8];
        snprintf(treg, sizeof(treg), "r%d", t);
        h_emit(h, "rcp %s, %s\n", treg, sb);
        h_emit(h, "mul %s, %s, %s\n", dreg, sa, treg);
    }
    snprintf(out->base, sizeof(out->base), "%s", dreg);
    strcpy(out->swz, "xyzw");
    out->width = width;
    out->neg = 0;
    return 1;
}
static int h_emit_dot(HlslCtx *h, const HVal *a, const HVal *b, HVal *out) {
    int w = h_bin_width(a, b);
    if (w <= 1) return h_emit_bin(h, '*', a, b, out);
    int dst = h_alloc_temp(h, 0);
    if (dst < 0) return 0;
    char sa[96], sb[96], dreg[8];
    h_val_src_width(a, w, sa, sizeof(sa));
    h_val_src_width(b, w, sb, sizeof(sb));
    snprintf(dreg, sizeof(dreg), "r%d", dst);
    if (w == 2) {
        int t = h_alloc_temp(h, 0);
        if (t < 0) return 0;
        char treg[8];
        snprintf(treg, sizeof(treg), "r%d", t);
        h_emit(h, "mul %s, %s, %s\n", treg, sa, sb);
        h_emit(h, "add %s.x, %s, %s.yyyy\n", dreg, treg, treg);
    } else if (w == 3) {
        h_emit(h, "dp3 %s.x, %s, %s\n", dreg, sa, sb);
    } else {
        h_emit(h, "dp4 %s.x, %s, %s\n", dreg, sa, sb);
    }
    snprintf(out->base, sizeof(out->base), "%s", dreg);
    strcpy(out->swz, "xxxx");
    out->width = 1;
    out->neg = 0;
    return 1;
}
static const HGlobal *h_val_matrix(HlslCtx *h, const HVal *v) {
    if (!h || !v || v->base[0] != 'c' || v->base[1] == '\0') return NULL;
    char *end = NULL;
    long rn = strtol(v->base + 1, &end, 10);
    if (!end || *end != '\0') return NULL;
    for (int i = 0; i < h->nglobals; i++) {
        const HGlobal *g = &h->globals[i];
        if (g->rows > 1 && g->cols > 1 && g->reg == (int)rn) return g;
    }
    return NULL;
}

static void h_val_comp_src(const HVal *v, int idx, char *out, size_t cap) {
    int w = v->width > 1 ? v->width : 1;
    int i = idx < w ? idx : w - 1;
    char c = (i >= 0 && i < 4 && v->swz[i]) ? v->swz[i] : 'x';
    snprintf(out, cap, "%s%s.%c", v->neg ? "-" : "", v->base, c);
}

static void h_mat_elem_src(const HVal *m, const HGlobal *g, int row, int col,
                           char *out, size_t cap) {
    int off, comp;
    if (g->row_major) { off = row; comp = col; }
    else { off = col; comp = row; }
    char pfx = m->base[0] ? m->base[0] : 'c';
    int base = atoi(m->base + 1);
    snprintf(out, cap, "%c%d.%c", pfx, base + off, "xyzw"[comp & 3]);
}

/* HLSL mul(matrix, vector): result_i = dot(row_i, v). Column-major matrices
 * store one column per constant register (D3DX9 default). */
static int h_emit_mat_vec(HlslCtx *h, const HVal *a, const HGlobal *mg, const HVal *v, HVal *out) {
    int rows = mg->rows, cols = mg->cols;
    if (rows > 4) rows = 4;
    if (cols > 4) cols = 4;
    int dst = h_alloc_temp(h, 0);
    if (dst < 0) return 0;
    int tmp = h_alloc_temp(h, 0);
    if (tmp < 0) return 0;
    char dreg[8], treg[8];
    snprintf(dreg, sizeof(dreg), "r%d", dst);
    snprintf(treg, sizeof(treg), "r%d", tmp);
    for (int i = 0; i < rows; i++) {
        int first = 1;
        for (int k = 0; k < cols; k++) {
            char ms[48], vs[96];
            h_mat_elem_src(a, mg, i, k, ms, sizeof(ms));
            h_val_comp_src(v, k, vs, sizeof(vs));
            if (first) {
                h_emit(h, "mul %s.%c, %s, %s\n", dreg, "xyzw"[i], ms, vs);
                first = 0;
            } else {
                h_emit(h, "mul %s.x, %s, %s\n", treg, ms, vs);
                h_emit(h, "add %s.%c, %s.%c, %s.x\n", dreg, "xyzw"[i], dreg, "xyzw"[i], treg);
            }
        }
    }
    h->temp_mask &= ~(1u << tmp);
    snprintf(out->base, sizeof(out->base), "%s", dreg);
    strcpy(out->swz, "xyzw");
    out->width = rows;
    out->neg = 0;
    return 1;
}

/* HLSL mul(vector, matrix): result_j = dot(v, column_j). */
static int h_emit_vec_mat(HlslCtx *h, const HVal *v, const HVal *b, const HGlobal *mg, HVal *out) {
    int rows = mg->rows, cols = mg->cols;
    if (rows > 4) rows = 4;
    if (cols > 4) cols = 4;
    int dst = h_alloc_temp(h, 0);
    if (dst < 0) return 0;
    int tmp = h_alloc_temp(h, 0);
    if (tmp < 0) return 0;
    char dreg[8], treg[8];
    snprintf(dreg, sizeof(dreg), "r%d", dst);
    snprintf(treg, sizeof(treg), "r%d", tmp);
    /* HLSL treats a float3 vector as a row with w = 0, so a 4-row matrix's
     * translation row only contributes for float4 vectors (or scalars). */
    int terms = rows;
    if (v->width > 1 && v->width < terms) terms = v->width;
    for (int j = 0; j < cols; j++) {
        int first = 1;
        for (int k = 0; k < terms; k++) {
            char ms[48], vs[96];
            h_mat_elem_src(b, mg, k, j, ms, sizeof(ms));
            h_val_comp_src(v, k, vs, sizeof(vs));
            if (first) {
                h_emit(h, "mul %s.%c, %s, %s\n", dreg, "xyzw"[j], vs, ms);
                first = 0;
            } else {
                h_emit(h, "mul %s.x, %s, %s\n", treg, vs, ms);
                h_emit(h, "add %s.%c, %s.%c, %s.x\n", dreg, "xyzw"[j], dreg, "xyzw"[j], treg);
            }
        }
    }
    h->temp_mask &= ~(1u << tmp);
    snprintf(out->base, sizeof(out->base), "%s", dreg);
    strcpy(out->swz, "xyzw");
    out->width = cols;
    out->neg = 0;
    return 1;
}

static int h_parse_call(HlslCtx *h, const char *name, HVal *out) {
    /* current token is '(' */
    h->pos++;
    int is_tex = (strcasecmp(name, "tex2D") == 0 || strcasecmp(name, "tex2Dlod") == 0);
    int is_proj = (strcasecmp(name, "tex2Dproj") == 0);
    if (is_tex || is_proj) {
        const HTok *st = h_at(h, 0);
        if (!st || st->kind != 1) return h_fail(h, "%s needs a sampler name", is_proj ? "tex2Dproj" : "tex2D");
        int sindex = h_find_sampler(h, st->text);
        if (sindex < 0) return h_fail(h, "unknown sampler '%s'", st->text);
        h->pos++;
        if (!h_accept_punct(h, ",")) return h_fail(h, "%s needs two arguments", is_proj ? "tex2Dproj" : "tex2D");
        HVal uv;
        if (!h_parse_expr(h, &uv)) return 0;
        if (!h_accept_punct(h, ")")) return h_fail(h, "expected ')' after texture lookup");
        int dst = h_alloc_temp(h, 0);
        if (dst < 0) return 0;
        char dreg[8], suv[96];
        snprintf(dreg, sizeof(dreg), "r%d", dst);
        int tw = is_proj ? 4 : (uv.width > 1 ? uv.width : 1);
        h_val_src_width(&uv, tw, suv, sizeof(suv));
        h_emit(h, "%s %s, %s, s%d\n", is_proj ? "texldp" : "texld", dreg, suv, sindex);
        snprintf(out->base, sizeof(out->base), "%s", dreg);
        strcpy(out->swz, "xyzw");
        out->width = 4;
        out->neg = 0;
        return 1;
    }
    HVal args[8];
    int n = 0;
    if (!h_punct(h_at(h, 0), ")")) {
        for (;;) {
            if (n >= 8) return h_fail(h, "too many arguments to %s", name);
            if (!h_parse_expr(h, &args[n])) return 0;
            n++;
            if (h_accept_punct(h, ",")) continue;
            break;
        }
    }
    if (!h_accept_punct(h, ")")) return h_fail(h, "expected ')' after %s", name);
    if (strcasecmp(name, "dot") == 0 && n == 2) return h_emit_dot(h, &args[0], &args[1], out);
    if (strcasecmp(name, "mul") == 0 && n == 2) {
        const HGlobal *ma = h_val_matrix(h, &args[0]);
        const HGlobal *mb = h_val_matrix(h, &args[1]);
        if (ma && !mb) return h_emit_mat_vec(h, &args[0], ma, &args[1], out);
        if (!ma && mb) return h_emit_vec_mat(h, &args[0], &args[1], mb, out);
        if (!ma && !mb && (args[0].width > 1 || args[1].width > 1))
            return h_emit_dot(h, &args[0], &args[1], out);
        return h_emit_bin(h, '*', &args[0], &args[1], out);
    }
    if ((strcasecmp(name, "add") == 0 || strcasecmp(name, "sub") == 0) && n == 2)
        return h_emit_bin(h, name[0] == 'a' ? '+' : '-', &args[0], &args[1], out);
    if (strcasecmp(name, "mad") == 0 && n == 3) {
        HVal t;
        if (!h_emit_bin(h, '*', &args[0], &args[1], &t)) return 0;
        return h_emit_bin(h, '+', &t, &args[2], out);
    }
    if (strcasecmp(name, "normalize") == 0 && n == 1) {
        HVal d;
        if (!h_emit_dot(h, &args[0], &args[0], &d)) return 0;
        int dst = h_alloc_temp(h, 0), t = h_alloc_temp(h, 0);
        if (dst < 0 || t < 0) return 0;
        char dreg[8], treg[8], sd[96], sv[96], sr[96];
        snprintf(dreg, sizeof(dreg), "r%d", dst);
        snprintf(treg, sizeof(treg), "r%d", t);
        h_val_src_width(&d, 1, sd, sizeof(sd));
        int w = args[0].width > 1 ? args[0].width : 1;
        h_val_src_width(&args[0], w, sv, sizeof(sv));
        h_emit(h, "rsq %s.x, %s\n", treg, sd);
        HVal rv;
        snprintf(rv.base, sizeof(rv.base), "%s", treg);
        strcpy(rv.swz, "xxxx");
        rv.width = 1;
        rv.neg = 0;
        h_val_src_width(&rv, w, sr, sizeof(sr));
        h_emit(h, "mul %s, %s, %s\n", dreg, sv, sr);
        snprintf(out->base, sizeof(out->base), "%s", dreg);
        strcpy(out->swz, "xyzw");
        out->width = args[0].width;
        out->neg = 0;
        return 1;
    }
    if (strcasecmp(name, "length") == 0 && n == 1) {
        HVal d;
        if (!h_emit_dot(h, &args[0], &args[0], &d)) return 0;
        int dst = h_alloc_temp(h, 0), t = h_alloc_temp(h, 0);
        if (dst < 0 || t < 0) return 0;
        char dreg[8], treg[8], sd[96];
        snprintf(dreg, sizeof(dreg), "r%d", dst);
        snprintf(treg, sizeof(treg), "r%d", t);
        h_val_src_width(&d, 1, sd, sizeof(sd));
        h_emit(h, "rsq %s.x, %s\n", treg, sd);
        h_emit(h, "rcp %s.x, %s.x\n", dreg, treg);
        snprintf(out->base, sizeof(out->base), "%s", dreg);
        strcpy(out->swz, "xxxx");
        out->width = 1;
        out->neg = 0;
        return 1;
    }
    if (strcasecmp(name, "saturate") == 0 && n == 1) {
        int dst = h_alloc_temp(h, 0);
        if (dst < 0) return 0;
        char dreg[8], s0[96];
        snprintf(dreg, sizeof(dreg), "r%d", dst);
        int w = args[0].width > 1 ? args[0].width : 1;
        h_val_src_width(&args[0], w, s0, sizeof(s0));
        h_emit(h, "mov_sat %s, %s\n", dreg, s0);
        snprintf(out->base, sizeof(out->base), "%s", dreg);
        strcpy(out->swz, "xyzw");
        out->width = args[0].width;
        out->neg = 0;
        return 1;
    }
    if (strcasecmp(name, "lerp") == 0 && n == 3) {
        int dst = h_alloc_temp(h, 0);
        if (dst < 0) return 0;
        int w = h_vec_width(&args[0], &args[1], &args[2]);
        char dreg[8], sa[96], sb[96], st[96];
        snprintf(dreg, sizeof(dreg), "r%d", dst);
        h_val_src_width(&args[0], w, sa, sizeof(sa));
        h_val_src_width(&args[1], w, sb, sizeof(sb));
        h_val_src_width(&args[2], w, st, sizeof(st));
        h_emit(h, "sub %s, %s, %s\n", dreg, sb, sa);
        h_emit(h, "mad %s, %s, %s, %s\n", dreg, dreg, st, sa);
        snprintf(out->base, sizeof(out->base), "%s", dreg);
        strcpy(out->swz, "xyzw");
        out->width = w;
        out->neg = 0;
        return 1;
    }
    if ((strcasecmp(name, "min") == 0 || strcasecmp(name, "max") == 0) && n == 2) {
        int dst = h_alloc_temp(h, 0);
        if (dst < 0) return 0;
        int w = h_bin_width(&args[0], &args[1]);
        char dreg[8], sa[96], sb[96];
        snprintf(dreg, sizeof(dreg), "r%d", dst);
        h_val_src_width(&args[0], w, sa, sizeof(sa));
        h_val_src_width(&args[1], w, sb, sizeof(sb));
        h_emit(h, "%s %s, %s, %s\n", strcasecmp(name, "min") == 0 ? "min" : "max", dreg, sa, sb);
        snprintf(out->base, sizeof(out->base), "%s", dreg);
        strcpy(out->swz, "xyzw");
        out->width = w;
        out->neg = 0;
        return 1;
    }
    if ((strcasecmp(name, "abs") == 0 || strcasecmp(name, "frac") == 0 ||
         strcasecmp(name, "rcp") == 0 || strcasecmp(name, "rsqrt") == 0 ||
         strcasecmp(name, "sqrt") == 0) && n == 1) {
        int dst = h_alloc_temp(h, 0);
        if (dst < 0) return 0;
        char dreg[8], sa[96];
        snprintf(dreg, sizeof(dreg), "r%d", dst);
        int w = args[0].width > 1 ? args[0].width : 1;
        h_val_src_width(&args[0], w, sa, sizeof(sa));
        if (strcasecmp(name, "abs") == 0) h_emit(h, "abs %s, %s\n", dreg, sa);
        else if (strcasecmp(name, "frac") == 0) h_emit(h, "frc %s, %s\n", dreg, sa);
        else if (strcasecmp(name, "rcp") == 0) { h_emit(h, "rcp %s.x, %s\n", dreg, sa); strcpy(out->swz, "xxxx"); out->width = 1; snprintf(out->base, sizeof(out->base), "%s", dreg); out->neg = 0; return 1; }
        else if (strcasecmp(name, "rsqrt") == 0) { h_emit(h, "rsq %s.x, %s\n", dreg, sa); strcpy(out->swz, "xxxx"); out->width = 1; snprintf(out->base, sizeof(out->base), "%s", dreg); out->neg = 0; return 1; }
        else {
            int t = h_alloc_temp(h, 0);
            if (t < 0) return 0;
            char treg[8];
            snprintf(treg, sizeof(treg), "r%d", t);
            h_emit(h, "rsq %s.x, %s\n", treg, sa);
            h_emit(h, "rcp %s.x, %s.x\n", dreg, treg);
            strcpy(out->swz, "xxxx");
            out->width = 1;
            snprintf(out->base, sizeof(out->base), "%s", dreg);
            out->neg = 0;
            return 1;
        }
        snprintf(out->base, sizeof(out->base), "%s", dreg);
        strcpy(out->swz, "xyzw");
        out->width = args[0].width;
        out->neg = 0;
        return 1;
    }
    if (strcasecmp(name, "pow") == 0 && n == 2) {
        int dst = h_alloc_temp(h, 0), t = h_alloc_temp(h, 0);
        if (dst < 0 || t < 0) return 0;
        int w = h_bin_width(&args[0], &args[1]);
        char dreg[8], treg[8], sa[96], sb[96];
        snprintf(dreg, sizeof(dreg), "r%d", dst);
        snprintf(treg, sizeof(treg), "r%d", t);
        h_val_src_width(&args[0], w, sa, sizeof(sa));
        h_val_src_width(&args[1], w, sb, sizeof(sb));
        h_emit(h, "log %s, %s\n", treg, sa);
        h_emit(h, "mul %s, %s, %s\n", treg, treg, sb);
        h_emit(h, "exp %s, %s\n", dreg, treg);
        snprintf(out->base, sizeof(out->base), "%s", dreg);
        strcpy(out->swz, "xyzw");
        out->width = w;
        out->neg = 0;
        return 1;
    }
    if (strcasecmp(name, "clamp") == 0 && n == 3) {
        int dst = h_alloc_temp(h, 0), t = h_alloc_temp(h, 0);
        if (dst < 0 || t < 0) return 0;
        int w = h_vec_width(&args[0], &args[1], &args[2]);
        char dreg[8], treg[8], sx[96], sl[96], sh[96];
        snprintf(dreg, sizeof(dreg), "r%d", dst);
        snprintf(treg, sizeof(treg), "r%d", t);
        h_val_src_width(&args[0], w, sx, sizeof(sx));
        h_val_src_width(&args[1], w, sl, sizeof(sl));
        h_val_src_width(&args[2], w, sh, sizeof(sh));
        h_emit(h, "max %s, %s, %s\n", treg, sx, sl);
        h_emit(h, "min %s, %s, %s\n", dreg, treg, sh);
        snprintf(out->base, sizeof(out->base), "%s", dreg);
        strcpy(out->swz, "xyzw");
        out->width = w;
        out->neg = 0;
        return 1;
    }
    if (strcasecmp(name, "reflect") == 0 && n == 2) {
        HVal d, t, two, res;
        if (!h_emit_dot(h, &args[1], &args[0], &d)) return 0;
        int c2 = h_const_scalar(h, 2.0f);
        if (c2 < 0) return 0;
        memset(&two, 0, sizeof(two));
        snprintf(two.base, sizeof(two.base), "c%d", c2);
        strcpy(two.swz, "xxxx");
        two.width = 1;
        if (!h_emit_bin(h, '*', &args[1], &d, &t)) return 0;
        if (!h_emit_bin(h, '*', &t, &two, &t)) return 0;
        if (!h_emit_bin(h, '-', &args[0], &t, &res)) return 0;
        *out = res;
        return 1;
    }
    if (strcasecmp(name, "LightAD_Dir1") == 0 && n == 1) {
        /* Common.Vhlsl: saturate(GbxLightAmbient + GbxLightDirRgb0 *
         * max(0, dot(Normal, -GbxLightDirDir0))). */
        HGlobal *amb = h_find_global(h, "GbxLightAmbient");
        if (!amb) amb = h_find_global(h, "GbxV2LightAmbient");
        HGlobal *rgb = h_find_global(h, "GbxLightDirRgb0");
        if (!rgb) rgb = h_find_global(h, "GbxV2LightDirRgb0");
        HGlobal *dir = h_find_global(h, "GbxLightDirDir0");
        if (!dir) dir = h_find_global(h, "GbxV2LightDirDir0");
        if (!amb || !rgb || !dir)
            return h_fail(h, "LightAD_Dir1 needs the Common.Vhlsl lighting constants");
        HVal ambv, rgbv, dirv, ndir, dotv, maxv, prod, sum;
        memset(&ambv, 0, sizeof(ambv));
        memset(&rgbv, 0, sizeof(rgbv));
        memset(&dirv, 0, sizeof(dirv));
        snprintf(ambv.base, sizeof(ambv.base), "c%d", amb->reg);
        snprintf(rgbv.base, sizeof(rgbv.base), "c%d", rgb->reg);
        snprintf(dirv.base, sizeof(dirv.base), "c%d", dir->reg);
        strcpy(ambv.swz, "xyzw"); strcpy(rgbv.swz, "xyzw"); strcpy(dirv.swz, "xyzw");
        ambv.width = 4; rgbv.width = 4; dirv.width = 4;
        ambv.neg = rgbv.neg = dirv.neg = 0;
        ndir = dirv;
        ndir.neg = 1;
        if (!h_emit_dot(h, &args[0], &ndir, &dotv)) return 0;
        int c0 = h_const_scalar(h, 0.0f);
        if (c0 < 0) return 0;
        HVal zero;
        memset(&zero, 0, sizeof(zero));
        snprintf(zero.base, sizeof(zero.base), "c%d", c0);
        strcpy(zero.swz, "xxxx");
        zero.width = 1;
        int m = h_alloc_temp(h, 0);
        if (m < 0) return 0;
        char mreg[8], sd[96], sz[96];
        snprintf(mreg, sizeof(mreg), "r%d", m);
        h_val_src_width(&dotv, 1, sd, sizeof(sd));
        h_val_src_width(&zero, 1, sz, sizeof(sz));
        h_emit(h, "max %s, %s, %s\n", mreg, sd, sz);
        memset(&maxv, 0, sizeof(maxv));
        snprintf(maxv.base, sizeof(maxv.base), "%s", mreg);
        strcpy(maxv.swz, "xxxx");
        maxv.width = 1;
        if (!h_emit_bin(h, '*', &rgbv, &maxv, &prod)) return 0;
        if (!h_emit_bin(h, '+', &ambv, &prod, &sum)) return 0;
        int dst = h_alloc_temp(h, 0);
        if (dst < 0) return 0;
        char dreg[8], ssum[96];
        snprintf(dreg, sizeof(dreg), "r%d", dst);
        h_val_src_width(&sum, 4, ssum, sizeof(ssum));
        h_emit(h, "mov_sat %s, %s\n", dreg, ssum);
        memset(out, 0, sizeof(*out));
        snprintf(out->base, sizeof(out->base), "%s", dreg);
        strcpy(out->swz, "xyzw");
        out->width = 3;
        out->neg = 0;
        return 1;
    }
    if (strcasecmp(name, "GetFogInvIntens") == 0 && n >= 1) {
        int c1 = h_const_scalar(h, 1.0f);
        if (c1 < 0) return 0;
        HVal one, res;
        memset(&one, 0, sizeof(one));
        snprintf(one.base, sizeof(one.base), "c%d", c1);
        strcpy(one.swz, "xxxx");
        one.width = 1;
        if (!h_emit_bin(h, '-', &one, &args[0], &res)) return 0;
        *out = res;
        return 1;
    }
    if (strcasecmp(name, "GbxSampler") == 0 && n >= 1) {
        *out = args[0];
        return 1;
    }
    return h_fail(h, "unsupported HLSL function '%s'", name);
}
static int h_parse_const_index(HlslCtx *h, int *out) {
    int start = h->pos;
    int depth = 0;
    int end = start;
    while (end < h->ntoks) {
        if (h_punct(&h->toks[end], "[")) depth++;
        else if (h_punct(&h->toks[end], "]")) {
            if (depth == 0) break;
            depth--;
        }
        end++;
    }
    if (end >= h->ntoks) return h_fail(h, "missing ']' after index");
    int p = start;
    float v = 0.0f;
    if (!h_eval_const_add(h, &p, end, &v) || p != end)
        return h_fail(h, "array index must be a constant expression");
    h->pos = end;
    if (!h_accept_punct(h, "]")) return h_fail(h, "expected ']'");
    *out = (int)v;
    return 1;
}
static int h_emit_cmp(HlslCtx *h, const char *op, const HVal *a, const HVal *b, HVal *out) {
    int width = h_bin_width(a, b);
    int t = h_alloc_temp(h, 0);
    if (t < 0) return 0;
    char sa[96], sb[96], treg[8];
    h_val_src_width(a, width, sa, sizeof(sa));
    h_val_src_width(b, width, sb, sizeof(sb));
    snprintf(treg, sizeof(treg), "r%d", t);
    h_emit(h, "sub %s, %s, %s\n", treg, sa, sb);
    int dst = h_alloc_temp(h, 0);
    if (dst < 0) return 0;
    char dreg[8];
    snprintf(dreg, sizeof(dreg), "r%d", dst);
    int c0 = h_const_scalar(h, 0.0f);
    int c1 = h_const_scalar(h, 1.0f);
    if (c0 < 0 || c1 < 0) return 0;
    if (strcmp(op, ">") == 0) h_emit(h, "cmp %s, -%s, c%d, c%d\n", dreg, treg, c0, c1);
    else if (strcmp(op, "<") == 0) h_emit(h, "cmp %s, %s, c%d, c%d\n", dreg, treg, c0, c1);
    else if (strcmp(op, ">=") == 0) h_emit(h, "cmp %s, %s, c%d, c%d\n", dreg, treg, c1, c0);
    else if (strcmp(op, "<=") == 0) h_emit(h, "cmp %s, -%s, c%d, c%d\n", dreg, treg, c1, c0);
    else {
        int u = h_alloc_temp(h, 0);
        if (u < 0) return 0;
        char ureg[8];
        snprintf(ureg, sizeof(ureg), "r%d", u);
        h_emit(h, "abs %s, %s\n", ureg, treg);
        if (strcmp(op, "==") == 0) h_emit(h, "cmp %s, -%s, c%d, c%d\n", dreg, ureg, c1, c0);
        else h_emit(h, "cmp %s, -%s, c%d, c%d\n", dreg, ureg, c0, c1);
    }
    snprintf(out->base, sizeof(out->base), "%s", dreg);
    strcpy(out->swz, "xyzw");
    out->width = width;
    out->neg = 0;
    return 1;
}
static int h_emit_select(HlslCtx *h, const HVal *cond, const HVal *a, const HVal *b, HVal *out) {
    int width = h_vec_width(cond, a, b);
    int t = h_alloc_temp(h, 0);
    int dst = h_alloc_temp(h, 0);
    if (t < 0 || dst < 0) return 0;
    char sc[96], sa[96], sb[96], treg[8], dreg[8];
    h_val_src_width(cond, width, sc, sizeof(sc));
    h_val_src_width(a, width, sa, sizeof(sa));
    h_val_src_width(b, width, sb, sizeof(sb));
    snprintf(treg, sizeof(treg), "r%d", t);
    snprintf(dreg, sizeof(dreg), "r%d", dst);
    h_emit(h, "abs %s, %s\n", treg, sc);
    h_emit(h, "cmp %s, -%s, %s, %s\n", dreg, treg, sb, sa);
    snprintf(out->base, sizeof(out->base), "%s", dreg);
    strcpy(out->swz, "xyzw");
    out->width = width;
    out->neg = 0;
    return 1;
}
static int h_parse_primary(HlslCtx *h, HVal *out) {
    memset(out, 0, sizeof(*out));
    const HTok *t = h_at(h, 0);
    if (!t) return h_fail(h, "unexpected end of shader");
    if (h_punct(t, "(")) {
        h->pos++;
        if (!h_parse_expr(h, out)) return 0;
        if (!h_accept_punct(h, ")")) return h_fail(h, "expected ')'");
        return 1;
    }
    if (t->kind == 1 && (isdigit((unsigned char)t->text[0]) || (t->text[0] == '.' && isdigit((unsigned char)t->text[1])))) {
        float v = h_parse_num(t->text);
        int c = h_const_scalar(h, v);
        if (c < 0) return 0;
        h->pos++;
        snprintf(out->base, sizeof(out->base), "c%d", c);
        strcpy(out->swz, "xyzw");
        out->width = 1;
        out->neg = 0;
        return 1;
    }
    if (t->kind != 1) return h_fail(h, "unexpected token '%s'", t->text);
    char word[40];
    snprintf(word, sizeof(word), "%s", t->text);
    h->pos++;
    if (h_punct(h_at(h, 0), "(")) {
        int tw = h_type_width(word);
        if (tw > 0) {
            h->pos++; /* '(' */
            HVal args[8];
            int n = 0;
            if (!h_punct(h_at(h, 0), ")")) {
                for (;;) {
                    if (n >= 8) return h_fail(h, "too many constructor arguments");
                    if (!h_parse_expr(h, &args[n])) return 0;
                    n++;
                    if (h_accept_punct(h, ",")) continue;
                    break;
                }
            }
            if (!h_accept_punct(h, ")")) return h_fail(h, "expected ')' after %s constructor", word);
            return h_make_ctor(h, tw, args, n, out);
        }
        return h_parse_call(h, word, out);
    }
    /* struct/local field access and struct parameter fields */
    if (h_punct(h_at(h, 0), ".") && h_at(h, 1) && h_at(h, 1)->kind == 1) {
        int li = h_find_local(h, word);
        if (li >= 0 && h->vars[li].is_struct) {
            const char *fname = h_at(h, 1)->text;
            HStruct *st = &h->structs[h->vars[li].struct_idx];
            h->pos += 2;
            int fidx = -1;
            if (!h_struct_field_parse_ref(h, st, fname, &fidx)) return 0;
            snprintf(out->base, sizeof(out->base), "r%d", h->vars[li].field_reg[fidx]);
            strcpy(out->swz, "xyzw");
            out->width = st->fields[fidx].width;
            out->neg = 0;
            return 1;
        }
        char key[80];
        snprintf(key, sizeof(key), "%s.%s", word, h_at(h, 1)->text);
        if (h_access_lookup(h, key, out)) {
            h->pos += 2;
            out->neg = 0;
            return 1;
        }
        if (h_punct(h_at(h, 2), "[") && h_at(h, 3) && h_at(h, 3)->kind == 1 &&
            isdigit((unsigned char)h_at(h, 3)->text[0]) && h_punct(h_at(h, 4), "]")) {
            char key2[112];
            snprintf(key2, sizeof(key2), "%s[%s]", key, h_at(h, 3)->text);
            if (h_access_lookup(h, key2, out)) {
                h->pos += 5;
                out->neg = 0;
                return 1;
            }
        }
    }
    int li = h_find_local(h, word);
    if (li >= 0) {
        HLocal *lv = &h->vars[li];
        if (lv->is_struct) {
            if (lv->struct_idx >= 0 && h->structs[lv->struct_idx].nfields > 0) {
                snprintf(out->base, sizeof(out->base), "r%d", lv->field_reg[0]);
                strcpy(out->swz, "xyzw");
                out->width = h->structs[lv->struct_idx].fields[0].width;
                out->neg = 0;
                return 1;
            }
            return h_fail(h, "struct local '%s' has no fields", word);
        }
        if (lv->is_const) {
            int c = h_const_scalar(h, lv->const_val);
            if (c < 0) return 0;
            snprintf(out->base, sizeof(out->base), "c%d", c);
            strcpy(out->swz, "xyzw");
            out->width = lv->width;
            out->neg = 0;
            return 1;
        }
        if (lv->array_count > 0) {
            if (!h_punct(h_at(h, 0), "[")) return h_fail(h, "array '%s' needs an index", word);
            h->pos++;
            int idx = 0;
            if (!h_parse_const_index(h, &idx)) return 0;
            if (idx < 0 || idx >= lv->array_count) return h_fail(h, "array index out of range");
            snprintf(out->base, sizeof(out->base), "r%d", lv->regs[idx] >= 0 ? lv->regs[idx] : lv->reg);
            strcpy(out->swz, "xyzw");
            out->width = lv->width;
            out->neg = 0;
            return 1;
        }
        snprintf(out->base, sizeof(out->base), "r%d", lv->reg);
        strcpy(out->swz, "xyzw");
        out->width = lv->width;
        out->neg = 0;
        return 1;
    }
    HGlobal *g = h_find_global(h, word);
    if (g) {
        int idx = 0;
        if (h_punct(h_at(h, 0), "[")) {
            h->pos++;
            if (!h_parse_const_index(h, &idx)) return 0;
            if (g->array_count > 0 && (idx < 0 || idx >= g->array_count))
                return h_fail(h, "constant array index out of range");
        } else if (g->array_count > 0) {
            return h_fail(h, "global array '%s' needs an index", word);
        }
        snprintf(out->base, sizeof(out->base), "c%d", g->reg + idx);
        strcpy(out->swz, "xyzw");
        out->width = g->width;
        out->neg = 0;
        return 1;
    }
    if (strcasecmp(word, "true") == 0 || strcasecmp(word, "false") == 0) {
        int c = h_const_scalar(h, strcasecmp(word, "true") == 0 ? 1.0f : 0.0f);
        if (c < 0) return 0;
        snprintf(out->base, sizeof(out->base), "c%d", c);
        strcpy(out->swz, "xyzw");
        out->width = 1;
        out->neg = 0;
        return 1;
    }
    return h_fail(h, "unknown identifier '%s'", word);
}
static int h_parse_postfix(HlslCtx *h, HVal *v) {
    while (h_punct(h_at(h, 0), ".") && h_at(h, 1) && h_at(h, 1)->kind == 1) {
        const HTok *wt = h_at(h, 1);
        char w[40];
        snprintf(w, sizeof(w), "%s", wt->text);
        h->pos += 2;
        if (!h_apply_swz(h, v, w)) return 0;
    }
    return 1;
}
static int h_parse_unary(HlslCtx *h, HVal *out) {
    if (h_punct(h_at(h, 0), "-") || h_punct(h_at(h, 0), "+")) {
        int neg = h_punct(h_at(h, 0), "-");
        h->pos++;
        HVal v;
        if (!h_parse_unary(h, &v)) return 0;
        if (neg) v.neg = !v.neg;
        *out = v;
        return 1;
    }
    /* C-style cast: (float4)expr or (PS_OUTPUT)0 */
    if (h_punct(h_at(h, 0), "(") && h_at(h, 1) && h_at(h, 1)->kind == 1 &&
        h_at(h, 2) && h_punct(h_at(h, 2), ")")) {
        const char *tn = h_at(h, 1)->text;
        int tw = h_type_width(tn);
        if (tw == 0) {
            int si = h_find_struct(h, tn);
            if (si >= 0) {
                int total = 0;
                for (int f = 0; f < h->structs[si].nfields; f++) total += h->structs[si].fields[f].width;
                tw = total > 4 ? 4 : total;
                if (tw < 1) tw = 1;
            }
        }
        if (tw > 0) {
            h->pos += 3;
            HVal v;
            if (!h_parse_unary(h, &v)) return 0;
            if (v.width <= 1 || tw == 1) {
                char c = v.swz[0] ? v.swz[0] : 'x';
                v.swz[0] = v.swz[1] = v.swz[2] = v.swz[3] = c;
                v.swz[4] = '\0';
            } else if (tw > v.width) {
                char last = v.swz[v.width - 1];
                for (int i = v.width; i < 4; i++) v.swz[i] = last;
            }
            v.width = tw;
            *out = v;
            return 1;
        }
    }
    if (!h_parse_primary(h, out)) return 0;
    if (!h_parse_postfix(h, out)) return 0;
    return 1;
}
static int h_parse_mul(HlslCtx *h, HVal *out) {
    if (!h_parse_unary(h, out)) return 0;
    while (h_punct(h_at(h, 0), "*") || h_punct(h_at(h, 0), "/")) {
        char op = h_at(h, 0)->text[0];
        h->pos++;
        HVal b;
        if (!h_parse_unary(h, &b)) return 0;
        HVal r;
        if (!h_emit_bin(h, op, out, &b, &r)) return 0;
        *out = r;
    }
    return 1;
}
static int h_parse_add(HlslCtx *h, HVal *out) {
    if (!h_parse_mul(h, out)) return 0;
    while (h_punct(h_at(h, 0), "+") || h_punct(h_at(h, 0), "-")) {
        char op = h_at(h, 0)->text[0];
        h->pos++;
        HVal b;
        if (!h_parse_mul(h, &b)) return 0;
        HVal r;
        if (!h_emit_bin(h, op, out, &b, &r)) return 0;
        *out = r;
    }
    return 1;
}
static const char *h_cmp_token_op(const HTok *t) {
    if (!t || t->kind != 2) return NULL;
    if (strcmp(t->text, "==") == 0 || strcmp(t->text, "!=") == 0 ||
        strcmp(t->text, "<") == 0 || strcmp(t->text, ">") == 0 ||
        strcmp(t->text, "<=") == 0 || strcmp(t->text, ">=") == 0)
        return t->text;
    return NULL;
}
static int h_parse_compare(HlslCtx *h, HVal *out) {
    if (!h_parse_add(h, out)) return 0;
    for (;;) {
        const char *op = h_cmp_token_op(h_at(h, 0));
        if (!op) break;
        h->pos++;
        HVal b;
        if (!h_parse_add(h, &b)) return 0;
        HVal r;
        if (!h_emit_cmp(h, op, out, &b, &r)) return 0;
        *out = r;
    }
    return 1;
}
static int h_parse_ternary(HlslCtx *h, HVal *out);
static int h_parse_ternary(HlslCtx *h, HVal *out) {
    HVal cond;
    if (!h_parse_compare(h, &cond)) return 0;
    if (h_accept_punct(h, "?")) {
        HVal a, b;
        if (!h_parse_expr(h, &a)) return 0;
        if (!h_accept_punct(h, ":")) return h_fail(h, "expected ':' in conditional expression");
        if (!h_parse_ternary(h, &b)) return 0;
        HVal r;
        if (!h_emit_select(h, &cond, &a, &b, &r)) return 0;
        *out = r;
        return 1;
    }
    *out = cond;
    return 1;
}
static int h_parse_expr(HlslCtx *h, HVal *out) {
    return h_parse_ternary(h, out);
}

static int h_parse_statement(HlslCtx *h);
static void h_free_temp_reg(HlslCtx *h, int r) {
    if (r < 0 || r >= 32) return;
    h->temp_mask &= ~(1u << r);
    h->persist_mask &= ~(1u << r);
}
static void h_free_local_regs(HlslCtx *h, HLocal *lv) {
    if (lv->is_struct) {
        if (lv->struct_idx >= 0 && lv->struct_idx < h->nstructs) {
            for (int f = 0; f < h->structs[lv->struct_idx].nfields; f++)
                h_free_temp_reg(h, lv->field_reg[f]);
        }
    } else if (lv->array_count > 0) {
        for (int i = 0; i < lv->nregs && i < HLSL_MAX_ARRAY; i++) h_free_temp_reg(h, lv->regs[i]);
    } else if (!lv->is_const) {
        h_free_temp_reg(h, lv->reg);
    }
}
static void h_restore_scope(HlslCtx *h, int nvars, unsigned int persist, unsigned int temp) {
    for (int i = nvars; i < h->nvars; i++) h_free_local_regs(h, &h->vars[i]);
    h->nvars = nvars;
    h->persist_mask = persist;
    h->temp_mask = temp;
}
static void h_release_dead_locals(HlslCtx *h) {
    if (h->in_loop > 0) return;
    int floor = h->scope_floor;
    if (floor < 0) floor = 0;
    if (floor > h->nvars) floor = h->nvars;
    for (int i = h->nvars - 1; i >= floor; i--) {
        HLocal *lv = &h->vars[i];
        int used = 0;
        for (int t = h->pos; t < h->fn_body_end && t < h->ntoks; t++) {
            if (h->toks[t].kind == 1 && strcasecmp(h->toks[t].text, lv->name) == 0) {
                used = 1;
                break;
            }
        }
        if (!used) {
            h_free_local_regs(h, lv);
            for (int j = i; j + 1 < h->nvars; j++) h->vars[j] = h->vars[j + 1];
            h->nvars--;
        }
    }
}
static int h_parse_block(HlslCtx *h) {
    if (!h_accept_punct(h, "{")) return h_fail(h, "expected '{'");
    int saved_nvars = h->nvars;
    unsigned int saved_persist = h->persist_mask;
    int saved_floor = h->scope_floor;
    h->scope_floor = saved_nvars;
    while (h_at(h, 0) && !h_punct(h_at(h, 0), "}")) {
        if (!h_parse_statement(h)) return 0;
        h->temp_mask = h->persist_mask;
        h_release_dead_locals(h);
    }
    if (!h_accept_punct(h, "}")) return h_fail(h, "missing '}'");
    h_restore_scope(h, saved_nvars, saved_persist, saved_persist);
    h->scope_floor = saved_floor;
    return 1;
}
static int h_parse_decl_struct(HlslCtx *h, int struct_idx) {
    const HTok *nt = h_at(h, 0);
    if (!nt || nt->kind != 1) return h_fail(h, "expected a variable name");
    char name[40];
    snprintf(name, sizeof(name), "%s", nt->text);
    h->pos++;
    if (h->nvars >= HLSL_MAX_VARS) return h_fail(h, "too many local variables");
    if (struct_idx < 0 || struct_idx >= h->nstructs) return h_fail(h, "unknown struct type");
    HStruct *st = &h->structs[struct_idx];
    HLocal *lv = &h->vars[h->nvars];
    memset(lv, 0, sizeof(*lv));
    snprintf(lv->name, sizeof(lv->name), "%s", name);
    lv->is_struct = 1;
    lv->struct_idx = struct_idx;
    lv->reg = -1;
    lv->width = 0;
    for (int f = 0; f < st->nfields; f++) {
        int r = h_alloc_temp(h, 1);
        if (r < 0) return 0;
        lv->field_reg[f] = r;
        lv->width += st->fields[f].width;
    }
    h->nvars++;
    if (h_accept_punct(h, "=")) {
        HVal v;
        if (!h_parse_expr(h, &v)) return 0;
        int offset = 0;
        for (int f = 0; f < st->nfields; f++) {
            int fw = st->fields[f].width;
            if (fw < 1) fw = 1;
            char src[96];
            if (offset == 0) {
                h_val_src_width(&v, fw, src, sizeof(src));
            } else {
                HVal slice;
                snprintf(slice.base, sizeof(slice.base), "%s", v.base);
                slice.neg = v.neg;
                slice.width = fw;
                for (int k = 0; k < 4; k++) {
                    int idx = offset + (k < fw ? k : fw - 1);
                    int si = idx < v.width ? idx : v.width - 1;
                    slice.swz[k] = v.swz[si] ? v.swz[si] : 'x';
                }
                slice.swz[4] = '\0';
                h_val_src_width(&slice, fw, src, sizeof(src));
            }
            h_emit(h, "mov r%d, %s\n", lv->field_reg[f], src);
            offset += fw;
        }
    }
    if (!h_accept_punct(h, ";")) return h_fail(h, "expected ';' after declaration");
    return 1;
}
static int h_parse_decl(HlslCtx *h, int width, int is_const) {
    if (width <= 0) return h_fail(h, "bad local variable type");
    for (;;) {
        const HTok *nt = h_at(h, 0);
        if (!nt || nt->kind != 1) return h_fail(h, "expected a variable name");
        char name[40];
        snprintf(name, sizeof(name), "%s", nt->text);
        h->pos++;
        if (h_accept_punct(h, "[")) {
            const HTok *an = h_at(h, 0);
            if (!an || an->kind != 1) return h_fail(h, "expected an array size");
            int count = atoi(an->text);
            h->pos++;
            while (h_at(h, 0) && !h_punct(h_at(h, 0), "]")) h->pos++;
            if (!h_accept_punct(h, "]")) return h_fail(h, "expected ']'");
            if (count <= 0 || count > HLSL_MAX_ARRAY) return h_fail(h, "bad local array size");
            if (is_const) return h_fail(h, "const local arrays are not supported");
            if (h->nvars >= HLSL_MAX_VARS) return h_fail(h, "too many local variables");
            HLocal *lv = &h->vars[h->nvars];
            memset(lv, 0, sizeof(*lv));
            snprintf(lv->name, sizeof(lv->name), "%s", name);
            lv->width = width;
            lv->array_count = count;
            lv->nregs = count;
            lv->reg = -1;
            for (int k = 0; k < count; k++) {
                int r = h_alloc_temp(h, 1);
                if (r < 0) return 0;
                lv->regs[k] = r;
                if (k == 0) lv->reg = r;
            }
            h->nvars++;
            if (h_accept_punct(h, "=")) {
                if (h_punct(h_at(h, 0), "{")) {
                    h->pos++;
                    int elem = 0;
                    while (h_at(h, 0) && !h_punct(h_at(h, 0), "}")) {
                        HVal v;
                        if (!h_parse_expr(h, &v)) return 0;
                        if (elem < count) {
                            char src[96];
                            h_val_src_width(&v, width, src, sizeof(src));
                            h_emit(h, "mov r%d, %s\n", lv->regs[elem], src);
                        }
                        elem++;
                        h->temp_mask = h->persist_mask;
                        if (h_accept_punct(h, ",")) continue;
                        break;
                    }
                    if (!h_accept_punct(h, "}")) return h_fail(h, "expected '}' after array initializer");
                    if (elem > count) return h_fail(h, "too many array initializer values");
                } else {
                    int copied = 0;
                    const HTok *st = h_at(h, 0);
                    if (st && st->kind == 1) {
                        HGlobal *g = h_find_global(h, st->text);
                        int sli = h_find_local(h, st->text);
                        if (g && g->array_count > 0) {
                            h->pos++;
                            if (g->array_count != count) return h_fail(h, "array sizes do not match");
                            for (int k = 0; k < count; k++)
                                h_emit(h, "mov r%d, c%d\n", lv->regs[k], g->reg + k);
                            copied = 1;
                        } else if (sli >= 0 && h->vars[sli].array_count > 0) {
                            h->pos++;
                            if (h->vars[sli].array_count != count) return h_fail(h, "array sizes do not match");
                            for (int k = 0; k < count; k++)
                                h_emit(h, "mov r%d, r%d\n", lv->regs[k], h->vars[sli].regs[k]);
                            copied = 1;
                        }
                    }
                    if (!copied) {
                        HVal v;
                        if (!h_parse_expr(h, &v)) return 0;
                        char src[96];
                        h_val_src_width(&v, width, src, sizeof(src));
                        for (int k = 0; k < count; k++) h_emit(h, "mov r%d, %s\n", lv->regs[k], src);
                    }
                }
            }
        } else if (is_const) {
            if (!h_accept_punct(h, "=")) return h_fail(h, "const local needs an initializer");
            float val = 0.0f;
            int p = h->pos;
            if (!h_eval_const_cmp(h, &p, h->ntoks, &val))
                return h_fail(h, "const local initializer must be constant");
            h->pos = p;
            if (h->nvars >= HLSL_MAX_VARS) return h_fail(h, "too many local variables");
            HLocal *lv = &h->vars[h->nvars];
            memset(lv, 0, sizeof(*lv));
            snprintf(lv->name, sizeof(lv->name), "%s", name);
            lv->width = width;
            lv->reg = -1;
            lv->is_const = 1;
            lv->const_val = val;
            h->nvars++;
        } else {
            int reg = h_alloc_temp(h, 1);
            if (reg < 0) return 0;
            if (h->nvars >= HLSL_MAX_VARS) return h_fail(h, "too many local variables");
            HLocal *lv = &h->vars[h->nvars];
            memset(lv, 0, sizeof(*lv));
            snprintf(lv->name, sizeof(lv->name), "%s", name);
            lv->width = width;
            lv->reg = reg;
            lv->regs[0] = reg;
            lv->nregs = 1;
            h->nvars++;
            if (h_accept_punct(h, "=")) {
                HVal v;
                if (!h_parse_expr(h, &v)) return 0;
                char src[96];
                h_val_src_width(&v, width, src, sizeof(src));
                h_emit(h, "mov r%d, %s\n", reg, src);
            }
        }
        if (h_accept_punct(h, ",")) continue;
        if (h_accept_punct(h, ";")) return 1;
        return h_fail(h, "expected ';' after declaration");
    }
}
static int h_parse_if(HlslCtx *h) {
    h->pos++; /* if */
    if (!h_accept_punct(h, "(")) return h_fail(h, "expected '(' after if");
    HVal cond;
    if (!h_parse_expr(h, &cond)) return 0;
    if (!h_accept_punct(h, ")")) return h_fail(h, "expected ')' after if condition");
    char cs[96];
    h_val_src_width(&cond, 1, cs, sizeof(cs));
    int cz = h_const_scalar(h, 0.0f);
    if (cz < 0) return 0;
    h_emit(h, "if_ne %s, c%d\n", cs, cz);
    h->temp_mask = h->persist_mask;
    if (!h_parse_statement(h)) return 0;
    if (h_word(h_at(h, 0), "else")) {
        h->pos++;
        h_emit(h, "else\n");
        h->temp_mask = h->persist_mask;
        if (!h_parse_statement(h)) return 0;
    } else {
        h_emit(h, "else\n");
    }
    h_emit(h, "endif\n");
    h->temp_mask = h->persist_mask;
    return 1;
}
static int h_parse_for(HlslCtx *h) {
    h->pos++; /* for */
    if (!h_accept_punct(h, "(")) return h_fail(h, "expected '(' after for");
    while (h_at(h, 0) && h_at(h, 0)->kind == 1 && h_is_qualifier(h_at(h, 0)->text)) h->pos++;
    const HTok *tt = h_at(h, 0);
    if (!tt || tt->kind != 1 || h_type_width(tt->text) <= 0) return h_fail(h, "for loop needs a typed counter");
    h->pos++;
    const HTok *nn = h_at(h, 0);
    if (!nn || nn->kind != 1) return h_fail(h, "for loop needs a counter name");
    char vname[40];
    snprintf(vname, sizeof(vname), "%s", nn->text);
    h->pos++;
    if (!h_accept_punct(h, "=")) return h_fail(h, "for loop counter needs a start value");
    float init_val = 0.0f;
    int p = h->pos;
    if (!h_eval_const_add(h, &p, h->ntoks, &init_val))
        return h_fail(h, "for loop start must be constant");
    h->pos = p;
    if (!h_accept_punct(h, ";")) return h_fail(h, "expected ';' in for loop");
    int cond_start = h->pos;
    int cond_end = cond_start;
    while (cond_end < h->ntoks && !h_punct(&h->toks[cond_end], ";")) cond_end++;
    if (cond_end >= h->ntoks) return h_fail(h, "missing ';' in for loop condition");
    h->pos = cond_end;
    h_accept_punct(h, ";");
    int step_start = h->pos;
    int step_end = step_start;
    while (step_end < h->ntoks && !h_punct(&h->toks[step_end], ")")) step_end++;
    if (step_end >= h->ntoks) return h_fail(h, "missing ')' in for loop");
    float delta = 0.0f;
    int step_ok = 0;
    int sl = step_end - step_start;
    if (sl == 2 && h_word(&h->toks[step_start], vname) && h_punct(&h->toks[step_start + 1], "++")) {
        delta = 1.0f;
        step_ok = 1;
    } else if (sl == 2 && h_punct(&h->toks[step_start], "++") && h_word(&h->toks[step_start + 1], vname)) {
        delta = 1.0f;
        step_ok = 1;
    } else if (sl == 2 && h_word(&h->toks[step_start], vname) && h_punct(&h->toks[step_start + 1], "--")) {
        delta = -1.0f;
        step_ok = 1;
    } else if (sl >= 3 && h_word(&h->toks[step_start], vname) &&
               (h_punct(&h->toks[step_start + 1], "+=") || h_punct(&h->toks[step_start + 1], "-="))) {
        float dv = 0.0f;
        int sp = step_start + 2;
        if (h_eval_const_add(h, &sp, step_end, &dv) && sp == step_end) {
            delta = h_punct(&h->toks[step_start + 1], "-=") ? -dv : dv;
            step_ok = 1;
        }
    }
    if (!step_ok) return h_fail(h, "for loop step must be i++ or i += N");
    h->pos = step_end;
    if (!h_accept_punct(h, ")")) return h_fail(h, "expected ')' after for loop");
    int nvars_before = h->nvars;
    unsigned int persist_before = h->persist_mask;
    if (h->nvars >= HLSL_MAX_VARS) return h_fail(h, "too many local variables");
    HLocal *lv = &h->vars[h->nvars];
    memset(lv, 0, sizeof(*lv));
    snprintf(lv->name, sizeof(lv->name), "%s", vname);
    lv->width = h_type_width(tt->text);
    lv->reg = -1;
    lv->is_const = 1;
    lv->const_val = init_val;
    int loop_idx = h->nvars;
    h->nvars++;
    int iters = 0;
    float vals[64];
    float cur = init_val;
    for (int guard = 0; guard < 64; guard++) {
        h->vars[loop_idx].const_val = cur;
        int cp = cond_start;
        float cv = 0.0f;
        if (!h_eval_const_cmp(h, &cp, cond_end, &cv) || cp != cond_end)
            return h_fail(h, "for loop condition must be a constant expression");
        if (cv == 0.0f) break;
        vals[iters++] = cur;
        cur += delta;
    }
    int body_start = h->pos;
    int iter_nvars = h->nvars;
    unsigned int iter_persist = h->persist_mask;
    h->in_loop++;
    int body_end = -1;
    for (int it = 0; it < iters; it++) {
        h_restore_scope(h, iter_nvars, iter_persist, iter_persist);
        h->vars[loop_idx].const_val = vals[it];
        h->pos = body_start;
        if (!h_parse_statement(h)) { h->in_loop--; return 0; }
        body_end = h->pos;
    }
    h->in_loop--;
    if (iters == 0) {
        int depth = 0;
        int bp = body_start;
        if (bp < h->ntoks && h_punct(&h->toks[bp], "{")) {
            depth = 1;
            bp++;
            while (bp < h->ntoks && depth > 0) {
                if (h_punct(&h->toks[bp], "{")) depth++;
                else if (h_punct(&h->toks[bp], "}")) depth--;
                bp++;
            }
            body_end = bp;
        } else {
            while (bp < h->ntoks && !h_punct(&h->toks[bp], ";")) bp++;
            body_end = bp + 1 < h->ntoks ? bp + 1 : bp;
        }
        h->pos = body_end;
    } else {
        h->pos = body_end;
    }
    h_restore_scope(h, nvars_before, persist_before, persist_before);
    h->temp_mask = h->persist_mask;
    h_release_dead_locals(h);
    return 1;
}
static int h_parse_statement(HlslCtx *h) {
    const HTok *t = h_at(h, 0);
    if (!t) return h_fail(h, "unexpected end of function body");
    if (h_accept_punct(h, ";")) return 1;
    if (h_punct(t, "{")) return h_parse_block(h);
    if (h_word(t, "return")) {
        h->pos++;
        if (h->is_vertex) {
            if (h_accept_punct(h, ";")) return h_fail(h, "vertex shader return needs a value");
            const HTok *rv = h_at(h, 0);
            int li = -1;
            if (rv && rv->kind == 1 && h_punct(h_at(h, 1), ";"))
                li = h_find_local(h, rv->text);
            if (li >= 0 && h->vars[li].is_struct) {
                HLocal *lv = &h->vars[li];
                if (lv->struct_idx < 0 || lv->struct_idx >= h->nstructs)
                    return h_fail(h, "bad vertex return struct");
                HStruct *st = &h->structs[lv->struct_idx];
                h->pos += 2; /* name ; */
                for (int f = 0; f < st->nfields; f++) {
                    char oname[16];
                    if (!h_vs_output_reg(st->fields[f].sem, oname, sizeof(oname)))
                        return h_fail(h, "unsupported vertex output semantic '%s'",
                                      st->fields[f].sem[0] ? st->fields[f].sem : "(none)");
                    h_emit(h, "mov %s, r%d\n", oname, lv->field_reg[f]);
                }
                h->saw_return = 1;
                return 1;
            }
            HVal v;
            if (!h_parse_expr(h, &v)) return 0;
            if (!h_accept_punct(h, ";")) return h_fail(h, "expected ';' after return");
            const char *rsem = h->cur_ret_sem[0] ? h->cur_ret_sem : NULL;
            if (h->cur_ret_struct >= 0 && h->cur_ret_struct < h->nstructs) {
                HStruct *st = &h->structs[h->cur_ret_struct];
                if (st->nfields > 0) rsem = st->fields[0].sem;
            }
            if (!rsem) rsem = "POSITION";
            char oname[16];
            if (!h_vs_output_reg(rsem, oname, sizeof(oname)))
                return h_fail(h, "unsupported vertex return semantic '%s'", rsem);
            char sv[96];
            h_val_src_width(&v, 4, sv, sizeof(sv));
            h_emit(h, "mov %s, %s\n", oname, sv);
            h->saw_return = 1;
            return 1;
        }
        if (h_accept_punct(h, ";")) return h_fail(h, "pixel shader return needs a value");
        HVal v;
        if (!h_parse_expr(h, &v)) return 0;
        if (!h_accept_punct(h, ";")) return h_fail(h, "expected ';' after return");
        char sv[96];
        h_val_src_width(&v, 4, sv, sizeof(sv));
        h_emit(h, "mov oC0, %s\n", sv);
        h->saw_return = 1;
        return 1;
    }
    if (h_word(t, "if")) return h_parse_if(h);
    if (h_word(t, "for")) return h_parse_for(h);
    if (h_word(t, "clip")) {
        h->pos++;
        if (!h_accept_punct(h, "(")) return h_fail(h, "expected '(' after clip");
        HVal v;
        if (!h_parse_expr(h, &v)) return 0;
        if (!h_accept_punct(h, ")")) return h_fail(h, "expected ')' after clip");
        if (!h_accept_punct(h, ";")) return h_fail(h, "expected ';' after clip");
        char src[96];
        h_val_src_width(&v, v.width > 1 ? v.width : 1, src, sizeof(src));
        h_emit(h, "texkill %s\n", src);
        return 1;
    }
    /* declaration: optional qualifiers, then a scalar/vector or struct type and a name */
    int p0 = h->pos;
    int is_const = 0;
    while (h_at(h, 0) && h_at(h, 0)->kind == 1 && h_is_qualifier(h_at(h, 0)->text)) {
        if (h_word(h_at(h, 0), "const")) is_const = 1;
        h->pos++;
    }
    const HTok *tt = h_at(h, 0);
    if (tt && tt->kind == 1) {
        int struct_idx = h_find_struct(h, tt->text);
        int width = h_type_width(tt->text);
        if ((struct_idx >= 0 || width > 0) && h_at(h, 1) && h_at(h, 1)->kind == 1) {
            h->pos++;
            if (struct_idx >= 0) return h_parse_decl_struct(h, struct_idx);
            return h_parse_decl(h, width, is_const);
        }
    }
    h->pos = p0;
    if (t->kind == 1 && (h_word(t, "while") || h_word(t, "discard") || h_word(t, "do") || h_word(t, "switch")))
        return h_fail(h, "unsupported statement '%s'", t->text);
    if (t->kind != 1) return h_fail(h, "unexpected token '%s' in statement", t->text);
    /* assignment: name[.field|.swz] op= expr */
    char name[40];
    snprintf(name, sizeof(name), "%s", t->text);
    h->pos++;
    int dest_reg = -1;
    int dest_width = 1;
    char dest_suffix[8] = "";
    int li = h_find_local(h, name);
    if (li < 0) return h_fail(h, "assignment to unknown variable '%s'", name);
    HLocal *lv = &h->vars[li];
    if (lv->is_struct) {
        if (!h_accept_punct(h, ".")) return h_fail(h, "expected a field name after '%s'", name);
        const HTok *ft = h_at(h, 0);
        if (!ft || ft->kind != 1) return h_fail(h, "expected a field name after '%s'", name);
        char fname[40];
        snprintf(fname, sizeof(fname), "%s", ft->text);
        h->pos++;
        HStruct *st = &h->structs[lv->struct_idx];
        int found = -1;
        if (!h_struct_field_parse_ref(h, st, fname, &found)) return 0;
        dest_reg = lv->field_reg[found];
        dest_width = st->fields[found].width;
        if (h_accept_punct(h, ".")) {
            const HTok *sw = h_at(h, 0);
            if (!sw || sw->kind != 1) return h_fail(h, "expected a swizzle after '.'");
            snprintf(dest_suffix, sizeof(dest_suffix), ".%s", sw->text);
            h->pos++;
        }
    } else if (lv->array_count > 0) {
        if (!h_accept_punct(h, "[")) return h_fail(h, "array '%s' needs an index", name);
        int idx = 0;
        if (!h_parse_const_index(h, &idx)) return 0;
        if (idx < 0 || idx >= lv->array_count) return h_fail(h, "array index out of range");
        dest_reg = lv->regs[idx];
        dest_width = lv->width;
    } else {
        dest_reg = lv->reg;
        dest_width = lv->width;
        if (h_punct(h_at(h, 0), ".") && h_at(h, 1) && h_at(h, 1)->kind == 1) {
            snprintf(dest_suffix, sizeof(dest_suffix), ".%s", h_at(h, 1)->text);
            h->pos += 2;
        }
    }
    char op = 0;
    if (h_accept_punct(h, "=")) op = '=';
    else if (h_accept_punct(h, "+=")) op = '+';
    else if (h_accept_punct(h, "-=")) op = '-';
    else if (h_accept_punct(h, "*=")) op = '*';
    else if (h_accept_punct(h, "/=")) op = '/';
    else return h_fail(h, "unsupported statement starting with '%s'", name);
    HVal rhs;
    if (!h_parse_expr(h, &rhs)) return 0;
    if (!h_accept_punct(h, ";")) return h_fail(h, "expected ';' after assignment");
    int eff_width = dest_width;
    if (dest_suffix[0]) eff_width = (int)strlen(dest_suffix + 1);
    if (eff_width < 1) eff_width = 1;
    char dest[64];
    snprintf(dest, sizeof(dest), "r%d%s", dest_reg, dest_suffix);
    if (op == '=') {
        char src[96];
        h_val_src_width(&rhs, eff_width, src, sizeof(src));
        h_emit(h, "mov %s, %s\n", dest, src);
    } else {
        HVal cur;
        snprintf(cur.base, sizeof(cur.base), "r%d", dest_reg);
        strcpy(cur.swz, "xyzw");
        cur.width = dest_width;
        cur.neg = 0;
        if (dest_suffix[0]) {
            if (!h_apply_swz(h, &cur, dest_suffix + 1)) return 0;
        }
        int opw = eff_width;
        char cs[96], rs[96];
        h_val_src_width(&cur, opw, cs, sizeof(cs));
        h_val_src_width(&rhs, opw, rs, sizeof(rs));
        if (op == '+') h_emit(h, "add %s, %s, %s\n", dest, cs, rs);
        else if (op == '-') h_emit(h, "sub %s, %s, %s\n", dest, cs, rs);
        else if (op == '*') h_emit(h, "mul %s, %s, %s\n", dest, cs, rs);
        else {
            int t = h_alloc_temp(h, 0);
            if (t < 0) return 0;
            char treg[8];
            snprintf(treg, sizeof(treg), "r%d", t);
            h_emit(h, "rcp %s, %s\n", treg, rs);
            h_emit(h, "mul %s, %s, %s\n", dest, cs, treg);
        }
    }
    return 1;
}

/* 0.16.3: D3DXSHADER_CONSTANTTABLE (CTAB) comment for compiled HLSL.
 * Real d3dx9 writes a CTAB comment right after the version token. The game
 * and D3DXGetShaderSamplers / ID3DXConstantTable read sampler names, register
 * bindings and defaults from it. */
#define D3DX_CTAB_MAX_ENTRIES 64
#define D3DX_CTAB_CREATOR "TMNF-Native HLSL compiler"
typedef struct {
    char name[48];
    uint16_t regset;
    uint16_t regindex;
    uint16_t regcount;
    uint16_t cls;
    uint16_t type;
    uint16_t rows;
    uint16_t cols;
    uint16_t elements;
    uint16_t struct_members;
    float def[HLSL_MAX_ARRAY * 4];
    int def_count;
} D3dxCtabBuild;

static void ctab_put16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8);
}
static void ctab_put32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}
static uint32_t ctab_align4(uint32_t n) { return (n + 3u) & ~3u; }
static int ctab_append_str(uint8_t *buf, uint32_t cap, uint32_t *off, const char *s) {
    size_t len = s ? strlen(s) : 0u;
    uint32_t total = ctab_align4((uint32_t)len + 1u);
    if (*off > cap || total > cap - *off) return 0;
    memset(buf + *off, 0, total);
    if (len) memcpy(buf + *off, s, len);
    *off += total;
    return 1;
}
static uint32_t ctab_f32_bits(float f) {
    uint32_t b;
    memcpy(&b, &f, 4u);
    return b;
}

/* Builds the CTAB payload bytes for an HLSL compile. Returns 1 and a malloc'd
 * buffer in *out_buf with *out_len bytes (padded to a DWORD). */
static int hlsl_build_ctab(const HlslCtx *h, const char *target, uint32_t version,
                           uint8_t **out_buf, uint32_t *out_len) {
    D3dxCtabBuild *ent = (D3dxCtabBuild *)calloc(D3DX_CTAB_MAX_ENTRIES, sizeof(*ent));
    if (!ent) return 0;
    int n = 0;
    for (int i = 0; i < h->nsamplers && n < D3DX_CTAB_MAX_ENTRIES; i++) {
        D3dxCtabBuild *e = &ent[n++];
        snprintf(e->name, sizeof(e->name), "%s", h->samplers[i].name);
        e->regset = 3u; /* D3DXRS_SAMPLER */
        e->regindex = (uint16_t)h->samplers[i].index;
        e->regcount = 1u;
        e->cls = 4u;  /* D3DXPC_OBJECT */
        e->type = 12u; /* D3DXPT_SAMPLER2D */
        e->rows = 1u; e->cols = 1u; e->elements = 1u;
    }
    for (int i = 0; i < h->nglobals && n < D3DX_CTAB_MAX_ENTRIES; i++) {
        const HGlobal *g = &h->globals[i];
        D3dxCtabBuild *e = &ent[n++];
        snprintf(e->name, sizeof(e->name), "%s", g->name);
        e->regset = 2u; /* D3DXRS_FLOAT4 */
        e->regindex = (uint16_t)(g->reg < 0 ? 0 : g->reg);
        int elements = g->array_count > 0 ? g->array_count : 1;
        if (elements > HLSL_MAX_ARRAY) elements = HLSL_MAX_ARRAY;
        e->type = 3u; /* D3DXPT_FLOAT */
        e->elements = (uint16_t)elements;
        e->def_count = 0;
        if (g->rows > 1 && g->cols > 1) {
            int regs_per = g->row_major ? g->rows : g->cols;
            e->cls = g->row_major ? 2u : 3u; /* D3DXPC_MATRIX_ROWS / MATRIX_COLUMNS */
            e->rows = (uint16_t)g->rows;
            e->cols = (uint16_t)g->cols;
            e->regcount = (uint16_t)(elements * (regs_per < 1 ? 1 : regs_per));
            continue;
        }
        int cols = g->width > 0 ? g->width : 1;
        if (cols > 4) cols = 4;
        e->regcount = (uint16_t)elements;
        e->cls = (cols == 1) ? 0u : 1u; /* SCALAR / VECTOR */
        e->rows = 1u;
        e->cols = (uint16_t)cols;
        if (elements > 1) {
            if (g->elem_def_count > 0) {
                for (int el = 0; el < elements; el++) {
                    for (int k = 0; k < cols; k++) {
                        e->def[e->def_count++] = (el < HLSL_MAX_ARRAY) ? g->elem_def[el][k] : 0.0f;
                    }
                }
            }
        } else if (g->has_def) {
            for (int k = 0; k < cols; k++) e->def[e->def_count++] = g->def[k];
        }
    }
    for (int i = 1; i < n; i++) {
        D3dxCtabBuild tmp = ent[i];
        int j = i - 1;
        while (j >= 0 && strcmp(ent[j].name, tmp.name) > 0) {
            ent[j + 1] = ent[j];
            j--;
        }
        ent[j + 1] = tmp;
    }
    const uint32_t cap = 16384u;
    uint8_t *buf = (uint8_t *)calloc(1u, cap);
    if (!buf) { free(ent); return 0; }
    uint32_t off = 28u + (uint32_t)n * 20u;
    uint32_t name_off[D3DX_CTAB_MAX_ENTRIES], type_off[D3DX_CTAB_MAX_ENTRIES];
    uint32_t def_off[D3DX_CTAB_MAX_ENTRIES];
    int ok = 1;
    for (int i = 0; i < n && ok; i++) {
        name_off[i] = off;
        if (!ctab_append_str(buf, cap, &off, ent[i].name)) { ok = 0; break; }
        type_off[i] = off;
        if (off > cap || 16u > cap - off) { ok = 0; break; }
        ctab_put16(buf + off + 0u, ent[i].cls);
        ctab_put16(buf + off + 2u, ent[i].type);
        ctab_put16(buf + off + 4u, ent[i].rows);
        ctab_put16(buf + off + 6u, ent[i].cols);
        ctab_put16(buf + off + 8u, ent[i].elements);
        ctab_put16(buf + off + 10u, ent[i].struct_members);
        ctab_put32(buf + off + 12u, 0u);
        off += 16u;
        if (ent[i].def_count > 0) {
            def_off[i] = off;
            uint32_t dbytes = (uint32_t)ent[i].def_count * 4u;
            if (off > cap || dbytes > cap - off) { ok = 0; break; }
            for (int k = 0; k < ent[i].def_count; k++) {
                ctab_put32(buf + off + (uint32_t)k * 4u, ctab_f32_bits(ent[i].def[k]));
            }
            off += dbytes;
        } else {
            def_off[i] = 0u;
        }
    }
    uint32_t target_off = 0u, creator_off = 0u;
    if (ok) {
        target_off = off;
        if (!ctab_append_str(buf, cap, &off, target)) ok = 0;
    }
    if (ok) {
        creator_off = off;
        if (!ctab_append_str(buf, cap, &off, D3DX_CTAB_CREATOR)) ok = 0;
    }
    if (ok) {
        uint32_t aligned = ctab_align4(off);
        if (aligned <= cap) off = aligned;
        ctab_put32(buf + 0u, 28u);
        ctab_put32(buf + 4u, creator_off);
        ctab_put32(buf + 8u, version);
        ctab_put32(buf + 12u, (uint32_t)n);
        ctab_put32(buf + 16u, 28u);
        ctab_put32(buf + 20u, 0u);
        ctab_put32(buf + 24u, target_off);
        for (int i = 0; i < n; i++) {
            uint8_t *info = buf + 28u + (uint32_t)i * 20u;
            ctab_put32(info + 0u, name_off[i]);
            ctab_put16(info + 4u, ent[i].regset);
            ctab_put16(info + 6u, ent[i].regindex);
            ctab_put16(info + 8u, ent[i].regcount);
            ctab_put16(info + 10u, 0u);
            ctab_put32(info + 12u, type_off[i]);
            ctab_put32(info + 16u, def_off[i]);
        }
    }
    free(ent);
    if (!ok) { free(buf); return 0; }
    *out_buf = buf;
    *out_len = off;
    return 1;
}

/* Inserts a comment (FourCC + payload) right after the version token. */
static int hlsl_insert_ctab(uint32_t *tokens, uint32_t token_cap, uint32_t *io_count,
                            const uint8_t *buf, uint32_t len) {
    uint32_t words = (len + 3u) / 4u;
    uint32_t size = 1u + words; /* DWORDs following the comment token */
    if (size > 0x7FFFu) return 0;
    uint32_t insert = 1u + size;
    if (*io_count < 2u || *io_count + insert > token_cap) return 0;
    memmove(tokens + 1u + insert, tokens + 1u,
            (size_t)(*io_count - 1u) * sizeof(uint32_t));
    tokens[1] = 0xFFFEu | (size << 16);
    tokens[2] = 0x42415443u; /* 'CTAB' */
    for (uint32_t w = 0u; w < words; w++) {
        uint32_t v = 0u;
        for (uint32_t k = 0u; k < 4u; k++) {
            uint32_t idx = w * 4u + k;
            if (idx < len) v |= (uint32_t)buf[idx] << (k * 8u);
        }
        tokens[3u + w] = v;
    }
    *io_count += insert;
    return 1;
}

/* 0.16.59: marks constant registers whose DEF came from a named HLSL uniform
 * default. D3D9 loads those from the runtime constant file, so the shader
 * translator must not fold the default into a literal. */
static int hlsl_insert_rtm1(uint32_t *tokens, uint32_t token_cap, uint32_t *io_count,
                            uint32_t mask) {
    if (!mask) return 1;
    uint32_t size = 2u; /* FourCC + mask */
    uint32_t insert = 1u + size;
    if (*io_count < 2u || *io_count + insert > token_cap) return 0;
    memmove(tokens + 1u + insert, tokens + 1u,
            (size_t)(*io_count - 1u) * sizeof(uint32_t));
    tokens[1] = 0xFFFEu | (size << 16);
    tokens[2] = 0x314D5452u; /* 'RTM1' */
    tokens[3] = mask;
    *io_count += insert;
    return 1;
}

/* ---- Entry point: HLSL -> ps_2_0 tokens --------------------------------- */

static int h_semantic_index(const char *sem, const char *prefix, int *next) {
    size_t pl = strlen(prefix);
    if (strncasecmp(sem, prefix, pl) != 0) return -1;
    const char *p = sem + pl;
    while (*p == '_') p++;
    if (isdigit((unsigned char)*p)) {
        int n = atoi(p);
        if (n >= *next) *next = n + 1;
        return n;
    }
    return (*next)++;
}
static int h_sem_prefix_idx(const char *norm, const char *prefix, int *idx_out) {
    size_t pl = strlen(prefix);
    if (strncasecmp(norm, prefix, pl) != 0) return 0;
    const char *p = norm + pl;
    while (*p == '_') p++;
    int idx = 0;
    if (isdigit((unsigned char)*p)) idx = atoi(p);
    if (idx_out) *idx_out = idx;
    return 1;
}
static void h_sem_lower(const char *sem, char *norm, size_t cap) {
    size_t k = 0u;
    for (; sem && sem[k] && k < cap - 1u; k++)
        norm[k] = (char)tolower((unsigned char)sem[k]);
    norm[k] = '\0';
}
static int h_map_vs_semantic(HlslCtx *h, const char *sem, int width, const char *key) {
    if (!sem || !sem[0]) return h_fail(h, "input '%s' has no semantic", key);
    char norm[32];
    h_sem_lower(sem, norm, sizeof(norm));
    int idx = 0;
    const char *dclname = NULL;
    if (h_sem_prefix_idx(norm, "positiont", &idx)) dclname = "positiont";
    else if (h_sem_prefix_idx(norm, "position", &idx)) dclname = "position";
    else if (h_sem_prefix_idx(norm, "texcoord", &idx)) dclname = "texcoord";
    else if (h_sem_prefix_idx(norm, "color", &idx)) dclname = "color";
    else if (h_sem_prefix_idx(norm, "normal", &idx)) dclname = "normal";
    else if (h_sem_prefix_idx(norm, "binormal", &idx)) dclname = "binormal";
    else if (h_sem_prefix_idx(norm, "tangent", &idx)) dclname = "tangent";
    else if (h_sem_prefix_idx(norm, "blendweight", &idx)) dclname = "blendweight";
    else if (h_sem_prefix_idx(norm, "blendindices", &idx)) dclname = "blendindices";
    else if (h_sem_prefix_idx(norm, "psize", &idx)) dclname = "psize";
    else if (h_sem_prefix_idx(norm, "fog", &idx)) dclname = "fog";
    else if (h_sem_prefix_idx(norm, "tessellatefactor", &idx)) dclname = "tessellatefactor";
    else return h_fail(h, "unsupported vertex input semantic '%s'", sem);
    if (h->next_in >= 16) return h_fail(h, "too many vertex inputs");
    int reg = h->next_in++;
    char base[16], dcl[48];
    snprintf(base, sizeof(base), "v%d", reg);
    if (idx > 0) snprintf(dcl, sizeof(dcl), "dcl_%s%d v%d\n", dclname, idx, reg);
    else snprintf(dcl, sizeof(dcl), "dcl_%s v%d\n", dclname, reg);
    if (h->naccess >= HLSL_MAX_ACCESS) return h_fail(h, "too many shader inputs");
    HAccess *ac = &h->access[h->naccess++];
    memset(ac, 0, sizeof(*ac));
    snprintf(ac->key, sizeof(ac->key), "%s", key);
    snprintf(ac->base, sizeof(ac->base), "%s", base);
    ac->width = width > 0 ? width : 1;
    snprintf(ac->dcl, sizeof(ac->dcl), "%s", dcl);
    return 1;
}
static int h_vs_output_reg(const char *sem, char *name, size_t cap) {
    if (!sem || !sem[0]) return 0;
    char norm[32];
    h_sem_lower(sem, norm, sizeof(norm));
    int idx = 0;
    if (h_sem_prefix_idx(norm, "positiont", &idx) || h_sem_prefix_idx(norm, "position", &idx)) {
        snprintf(name, cap, "oPos");
        return 1;
    }
    if (h_sem_prefix_idx(norm, "texcoord", &idx)) {
        if (idx < 0 || idx > 7) return 0;
        snprintf(name, cap, "oT%d", idx);
        return 1;
    }
    if (h_sem_prefix_idx(norm, "color", &idx)) {
        if (idx < 0 || idx > 1) return 0;
        snprintf(name, cap, "oD%d", idx);
        return 1;
    }
    if (h_sem_prefix_idx(norm, "fog", &idx)) { snprintf(name, cap, "oFog"); return 1; }
    if (h_sem_prefix_idx(norm, "psize", &idx)) { snprintf(name, cap, "oPts"); return 1; }
    if (h_sem_prefix_idx(norm, "depth", &idx)) { snprintf(name, cap, "oDepth"); return 1; }
    return 0;
}
static int h_map_semantic(HlslCtx *h, const char *sem, int width, const char *key) {
    if (h->is_vertex) return h_map_vs_semantic(h, sem, width, key);
    if (!sem || !sem[0]) return h_fail(h, "input '%s' has no semantic", key);
    char norm[32];
    size_t k = 0;
    for (; sem[k] && k < sizeof(norm) - 1; k++) norm[k] = (char)tolower((unsigned char)sem[k]);
    norm[k] = '\0';
    int idx;
    char base[16], dcl[48];
    base[0] = '\0';
    dcl[0] = '\0';
    if ((idx = h_semantic_index(norm, "texcoord", &h->next_tex)) >= 0) {
        if (idx > 7) return h_fail(h, "TEXCOORD%d is not a ps_2_0 input", idx);
        snprintf(base, sizeof(base), "t%d", idx);
        snprintf(dcl, sizeof(dcl), "dcl_texcoord%d t%d\n", idx, idx);
    } else if ((idx = h_semantic_index(norm, "color", &h->next_col)) >= 0) {
        if (idx > 1) return h_fail(h, "COLOR%d is not a ps_2_0 input", idx);
        snprintf(base, sizeof(base), "v%d", idx);
        snprintf(dcl, sizeof(dcl), "dcl_color%d v%d\n", idx, idx);
    } else if (strstr(norm, "position") || strcmp(norm, "vpos") == 0) {
        snprintf(base, sizeof(base), "vPos");
        snprintf(dcl, sizeof(dcl), "dcl_position0 vPos\n");
    } else if (strstr(norm, "fog")) {
        snprintf(base, sizeof(base), "t%d", h->next_tex < 8 ? h->next_tex++ : 7);
        snprintf(dcl, sizeof(dcl), "dcl_texcoord0 %s\n", base);
    } else {
        return h_fail(h, "unsupported input semantic '%s'", sem);
    }
    if (h->naccess >= HLSL_MAX_ACCESS) return h_fail(h, "too many shader inputs");
    HAccess *ac = &h->access[h->naccess++];
    memset(ac, 0, sizeof(*ac));
    snprintf(ac->key, sizeof(ac->key), "%s", key);
    snprintf(ac->base, sizeof(ac->base), "%s", base);
    ac->width = width > 0 ? width : 1;
    snprintf(ac->dcl, sizeof(ac->dcl), "%s", dcl);
    return 1;
}
static int h_build_inputs(HlslCtx *h, HFunc *fn) {
    for (int i = 0; i < fn->nparams; i++) {
        HParam *p = &fn->params[i];
        if (p->is_sampler || p->is_uniform) continue;
        if (strncasecmp(p->type_name, "sampler", 7) == 0 || strcasecmp(p->sem, "sampler") == 0) continue;
        if (p->is_struct) {
            int si = h_find_struct(h, p->sem);
            if (si < 0) return h_fail(h, "unknown input struct '%s'", p->sem);
            HStruct *st = &h->structs[si];
            for (int f = 0; f < st->nfields; f++) {
                if (!p->type_name[0]) continue;
                char key[96];
                if (st->fields[f].array_count > 1)
                    snprintf(key, sizeof(key), "%s.%s[%d]", p->type_name, st->fields[f].name, st->fields[f].elem);
                else
                    snprintf(key, sizeof(key), "%s.%s", p->type_name, st->fields[f].name);
                if (!h_map_semantic(h, st->fields[f].sem, st->fields[f].width, key)) return 0;
            }
        } else {
            if (!p->type_name[0]) continue;
            if (!h_map_semantic(h, p->sem, p->width, p->type_name)) return 0;
        }
    }
    return 1;
}
static int hlsl_compile_to_tokens(const char *src, uint32_t len, const char *fn_name,
                                  const char *profile, uint32_t *tokens, uint32_t token_cap,
                                  uint32_t *out_count, char *log, size_t log_cap) {
    if (log && log_cap) log[0] = '\0';
    if (out_count) *out_count = 0u;
    const char *prof = (profile && profile[0]) ? profile : "ps_2_0";
    int is_pixel = 0;
    if (strncasecmp(prof, "ps", 2) == 0) is_pixel = 1;
    else if (strncasecmp(prof, "vs", 2) == 0) is_pixel = 0;
    else {
        if (log && log_cap) snprintf(log, log_cap, "hlsl error: unsupported profile '%s'", prof);
        return 0;
    }
    if (prof[2] != '_' && prof[2] != '.') {
        if (log && log_cap) snprintf(log, log_cap, "hlsl error: unsupported profile '%s'", prof);
        return 0;
    }
    int major = atoi(prof + 3);
    if (major != 2 && !(major == 1 && !is_pixel)) {
        if (log && log_cap) snprintf(log, log_cap, "hlsl error: only ps_2_0/vs_2_0/vs_1_1 HLSL is supported (profile %s)", prof);
        return 0;
    }
    HlslCtx h;
    memset(&h, 0, sizeof(h));
    h.is_vertex = !is_pixel;
    if (!h_preprocess_and_lex(&h, src, len)) {
        if (log && log_cap) snprintf(log, log_cap, "%s", h.err[0] ? h.err : "hlsl lex error");
        free(h.toks);
        return 0;
    }
    if (!h_parse_top(&h)) {
        if (log && log_cap) snprintf(log, log_cap, "%s", h.err[0] ? h.err : "hlsl parse error");
        free(h.toks);
        return 0;
    }
    if (!h_assign_global_regs(&h)) {
        if (log && log_cap) snprintf(log, log_cap, "%s", h.err[0] ? h.err : "hlsl constant register error");
        free(h.toks);
        return 0;
    }
    int fi = -1;
    int best_score = -1;
    const char *want_fn = (fn_name && fn_name[0]) ? fn_name : "main";
    for (int i = 0; i < h.nfuncs; i++) {
        if (strcasecmp(h.funcs[i].name, want_fn) != 0) continue;
        int score = 0;
        if (!h.funcs[i].profile[0]) score = 2;
        else if (strcasecmp(h.funcs[i].profile, prof) == 0) score = 3;
        else if (is_pixel && strncasecmp(h.funcs[i].profile, "ps_2_a", 6) == 0 &&
                 strncasecmp(prof, "ps_2_0", 6) == 0) score = 1;
        else if (is_pixel && strncasecmp(h.funcs[i].profile, "ps", 2) == 0) score = 1;
        else if (!is_pixel && strncasecmp(h.funcs[i].profile, "vs", 2) == 0) score = 1;
        if (score > best_score) { best_score = score; fi = i; }
    }
    if (fi < 0) {
        for (int i = 0; i < h.nfuncs; i++) if (strcasecmp(h.funcs[i].name, "main") == 0) { fi = i; break; }
    }
    if (fi < 0 && h.nfuncs > 0) fi = h.nfuncs - 1;
    if (fi < 0) {
        if (log && log_cap) snprintf(log, log_cap, "hlsl error: no entry function '%s'", want_fn);
        free(h.toks);
        return 0;
    }
    HFunc *fn = &h.funcs[fi];
    /* A small wrapper like psMain(v) { return Main(v); } compiles Main. */
    for (int depth = 0; depth < 4; depth++) {
        int b = fn->body_start;
        int e = fn->body_end;
        if (e - b == 6 && h.toks[b].kind == 1 && strcasecmp(h.toks[b].text, "return") == 0 &&
            h.toks[b + 1].kind == 1 && h_punct(&h.toks[b + 2], "(") &&
            h.toks[b + 3].kind == 1 && h_punct(&h.toks[b + 4], ")") &&
            h_punct(&h.toks[b + 5], ";")) {
            int next_fi = -1;
            for (int i = 0; i < h.nfuncs; i++) {
                if (i == fi) continue;
                if (strcasecmp(h.funcs[i].name, h.toks[b + 1].text) != 0) continue;
                if (h.funcs[i].nparams != fn->nparams) continue;
                if (h.funcs[i].nparams > 0) {
                    HParam *cp = &fn->params[0];
                    HParam *tp = &h.funcs[i].params[0];
                    if (strcasecmp(cp->type_name, h.toks[b + 3].text) != 0) continue;
                    if (cp->is_struct != tp->is_struct) continue;
                    if (cp->is_struct) {
                        if (strcasecmp(cp->sem, tp->sem) != 0) continue;
                    } else if (cp->width != tp->width) continue;
                }
                next_fi = i;
                if (strcasecmp(h.funcs[i].profile, prof) == 0 || !h.funcs[i].profile[0]) break;
            }
            if (next_fi < 0) break;
            fi = next_fi;
            fn = &h.funcs[fi];
            continue;
        }
        break;
    }
    h.pos = fn->body_start;
    h.fn_body_end = fn->body_end;
    h.cur_ret_struct = fn->ret_struct;
    snprintf(h.cur_ret_sem, sizeof(h.cur_ret_sem), "%s", fn->ret_sem);
    /* Map parameters and samplers into input registers and dcl tokens. */
    if (!h_build_inputs(&h, fn)) goto fail;
    if (is_pixel) {
        for (int i = 0; i < h.nsamplers; i++) {
            char line[32];
            snprintf(line, sizeof(line), "dcl_2d s%d\n", h.samplers[i].index);
            if (!strstr(h.dcls, line)) h_buf_append(&h, h.dcls, &h.dcls_used, (int)sizeof(h.dcls), "%s", line);
        }
    }
    /* Constant globals with known values get a def at their register. */
    for (int i = 0; i < h.nglobals; i++) {
        HGlobal *g = &h.globals[i];
        if (g->array_count > 0) {
            for (int e = 0; e < g->elem_def_count && e < g->array_count; e++) {
                int r = g->reg + e;
                if (r < 0 || r >= HLSL_MAX_CONSTS) continue;
                h.def_used |= 1u << r;
                memcpy(h.def_val[r], g->elem_def[e], sizeof(g->elem_def[e]));
                h_buf_append(&h, h.defs, &h.defs_used, (int)sizeof(h.defs),
                             "def c%d, %.9g, %.9g, %.9g, %.9g\n",
                             r, g->elem_def[e][0], g->elem_def[e][1],
                             g->elem_def[e][2], g->elem_def[e][3]);
            }
        } else if (g->has_def) {
            h.def_used |= 1u << g->reg;
            memcpy(h.def_val[g->reg], g->def, sizeof(g->def));
            h_buf_append(&h, h.defs, &h.defs_used, (int)sizeof(h.defs),
                         "def c%d, %.9g, %.9g, %.9g, %.9g\n",
                         g->reg, g->def[0], g->def[1], g->def[2], g->def[3]);
        }
    }
    h.temp_mask = 0u;
    h.persist_mask = 0u;
    h.nvars = 0;
    h.saw_return = 0;
    h.in_loop = 0;
    while (h.pos < fn->body_end && !h.failed) {
        int before = h.pos;
        if (!h_parse_statement(&h)) break;
        if (h.pos <= before) { (void)h_fail(&h, "compiler made no progress"); break; }
        h.temp_mask = h.persist_mask; /* free expression temporaries per statement */
        h_release_dead_locals(&h);
    }
    if (!h.failed && h.pos != fn->body_end)
        (void)h_fail(&h, "stopped before the end of the function body");
    if (!h.failed && !h.saw_return) (void)h_fail(&h, "function has no return");
    if (h.failed) goto fail;
    {
        const size_t asm_cap = HLSL_ASM_CAP + 8192u;
        char *asm_text = (char *)malloc(asm_cap);
        if (!asm_text) {
            if (log && log_cap) snprintf(log, log_cap, "hlsl error: out of memory");
            free(h.toks);
            return 0;
        }
        const char *verline;
        if (is_pixel) verline = (prof[2] == '.') ? "ps.2.0" : "ps_2_0";
        else if (major == 1) verline = (prof[2] == '.') ? "vs.1.1" : "vs_1_1";
        else verline = (prof[2] == '.') ? "vs.2.0" : "vs_2_0";
        char used_dcls[4096];
        int used_dcls_len = 0;
        used_dcls[0] = '\0';
        for (int i = 0; i < h.naccess; i++) {
            const HAccess *ac = &h.access[i];
            if (!ac->used || !ac->dcl[0]) continue;
            if (strstr(used_dcls, ac->dcl)) continue;
            int n = snprintf(used_dcls + used_dcls_len,
                             sizeof(used_dcls) - (size_t)used_dcls_len, "%s", ac->dcl);
            if (n < 0 || (size_t)used_dcls_len + (size_t)n >= sizeof(used_dcls)) break;
            used_dcls_len += n;
        }
        int asm_len = snprintf(asm_text, asm_cap, "%s\n%s%s%s%s",
                               verline,
                               used_dcls, h.dcls, h.defs, h.ins);
        if (asm_len < 0 || (size_t)asm_len >= asm_cap) {
            free(asm_text);
            if (log && log_cap) snprintf(log, log_cap, "hlsl error: generated assembly too long");
            free(h.toks);
            return 0;
        }
        char elog[256];
        elog[0] = '\0';
        int ok = tmnf_d3dx_assemble_shader(asm_text, (uint32_t)asm_len,
                                           tokens, token_cap, out_count, elog, sizeof(elog));
        free(asm_text);
        if (!ok) {
            if (log && log_cap) snprintf(log, log_cap, "hlsl asm error: %s", elog[0] ? elog : "assembly failed");
            free(h.toks);
            return 0;
        }
        uint8_t *ctab = NULL;
        uint32_t ctab_len = 0u;
        const char *ctab_target = is_pixel ? "ps_2_0" : (major == 1 ? "vs_1_1" : "vs_2_0");
        if (!hlsl_build_ctab(&h, ctab_target, tokens[0], &ctab, &ctab_len) ||
            !hlsl_insert_ctab(tokens, token_cap, out_count, ctab, ctab_len)) {
            free(ctab);
            if (log && log_cap) snprintf(log, log_cap, "hlsl error: constant table too large");
            free(h.toks);
            return 0;
        }
        free(ctab);
        uint32_t runtime_mask = 0u;
        for (int gi = 0; gi < h.nglobals; gi++) {
            const HGlobal *g = &h.globals[gi];
            if (g->array_count > 0) {
                for (int e = 0; e < g->elem_def_count && e < g->array_count; e++) {
                    int r = g->reg + e;
                    if (r >= 0 && r < 32) runtime_mask |= 1u << (uint32_t)r;
                }
            } else if (g->has_def && g->reg >= 0 && g->reg < 32) {
                runtime_mask |= 1u << (uint32_t)g->reg;
            }
        }
        if (runtime_mask && !hlsl_insert_rtm1(tokens, token_cap, out_count, runtime_mask)) {
            if (log && log_cap) snprintf(log, log_cap, "hlsl error: constant table too large");
            free(h.toks);
            return 0;
        }
        if (log && log_cap) {
            size_t used = (size_t)snprintf(log, log_cap, "hlsl compiled %s (%d tokens)",
                                           prof, out_count ? (int)*out_count : 0);
            for (int gi = 0; gi < h.nglobals && used + 48u < log_cap; gi++) {
                const HGlobal *g = &h.globals[gi];
                if (g->rows > 1 && g->cols > 1) {
                    used += (size_t)snprintf(log + used, log_cap - used, " %s=c%d[%dx%d%s]",
                                             g->name, g->reg, g->rows, g->cols,
                                             g->row_major ? "rm" : "cm");
                } else {
                    used += (size_t)snprintf(log + used, log_cap - used, " %s=c%d",
                                             g->name, g->reg);
                }
            }
        }
        free(h.toks);
        return 1;
    }
fail:
    if (log && log_cap) snprintf(log, log_cap, "%s", h.err[0] ? h.err : "hlsl compile error");
    free(h.toks);
    return 0;
}

int tmnf_d3dx_compile_hlsl_to_tokens(const char *src, uint32_t len,
                                     const char *fn_name, const char *profile,
                                     uint32_t *tokens, uint32_t token_cap,
                                     uint32_t *out_count, char *log, size_t log_cap) {
    return hlsl_compile_to_tokens(src, len, fn_name, profile, tokens, token_cap,
                                  out_count, log, log_cap);
}

/* ==========================================================================
 * 0.15.8 follow-up: real implementations for the rest of the d3dx9_30.dll
 * imports (shader introspection, matrix math, image info, texture/surface
 * load and save, constant table).
 * ========================================================================== */

#define D3DX_HR_OK                 0x00000000u
#define D3DX_HR_E_FAIL             0x80004005u
#define D3DX_HR_E_OUTOFMEMORY      0x8007000Eu
#define D3DX_HR_D3DERR_INVALIDCALL 0x8876086Cu
#define D3DX_HR_D3DXERR_INVALIDDATA 0x88760B59u
#define D3DX_FMT_A8R8G8B8          21u
#define D3DX_FMT_X8R8G8B8          22u
#define D3DX_FMT_DXT1              0x31545844u
#define D3DX_FMT_DXT3              0x33545844u
#define D3DX_FMT_DXT5              0x35545844u
/* 0.16.19: D3DX_DEFAULT and D3DX_DEFAULT_NONPOW2 (d3dx9tex.h). Games pass
 * them for Width/Height/MipLevels/Format/Pool of D3DXCreateTextureFromFile*;
 * 0xFFFFFFFF used to be taken as a literal texture size (8192 clamp), so the
 * menu background TGA creation failed with D3DERR_INVALIDCALL. */
#define D3DX_DEFAULT_DIM           0xFFFFFFFFu
#define D3DX_DEFAULT_NONPOW2_DIM   0xFFFFFFFEu

static int d3dx_is_default_u32(uint32_t v) {
    return v == 0u || v == D3DX_DEFAULT_DIM || v == D3DX_DEFAULT_NONPOW2_DIM;
}

static uint32_t d3dx_dim_or_default(uint32_t v, uint32_t fallback) {
    return d3dx_is_default_u32(v) ? fallback : v;
}

static uint32_t d3dx_levels_or_full(uint32_t v, uint32_t w, uint32_t h) {
    if (!d3dx_is_default_u32(v)) return v > 16u ? 16u : v;
    uint32_t levels = 1u;
    uint32_t m = w > h ? w : h;
    while (m > 1u && levels < 16u) { m >>= 1; levels++; }
    return levels;
}

static uint32_t d3dx_rd32le(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static uint16_t d3dx_rd16le(const uint8_t *p) {
    return (uint16_t)(p[0] | ((uint16_t)p[1] << 8));
}
static uint16_t d3dx_rd16be(const uint8_t *p) {
    return (uint16_t)(((uint16_t)p[0] << 8) | p[1]);
}
static uint32_t d3dx_rd32be(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}
static void d3dx_wr16be(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v;
}
static void d3dx_wr32be(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v;
}
static void d3dx_wr32le(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}

/* ---- Guest memory helpers ------------------------------------------------ */

static int d3dx_guest_ok(uint32_t addr, uint32_t len) {
    return g_tmnf_guest_base && addr < g_tmnf_guest_size &&
           len <= g_tmnf_guest_size - addr;
}
static uint8_t d3dx_gr8(uint32_t a) {
    return d3dx_guest_ok(a, 1u) ? g_tmnf_guest_base[a] : 0u;
}
static uint16_t d3dx_gr16(uint32_t a) {
    if (!d3dx_guest_ok(a, 2u)) return 0u;
    return (uint16_t)(d3dx_gr8(a) | ((uint16_t)d3dx_gr8(a + 1u) << 8));
}
static uint32_t d3dx_gr32(uint32_t a) {
    if (!d3dx_guest_ok(a, 4u)) return 0u;
    const uint8_t *p = g_tmnf_guest_base + a;
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static void d3dx_gw8(uint32_t a, uint8_t v) { if (d3dx_guest_ok(a, 1u)) g_tmnf_guest_base[a] = v; }
static void d3dx_gw16(uint32_t a, uint16_t v) {
    if (!d3dx_guest_ok(a, 2u)) return;
    uint8_t *p = g_tmnf_guest_base + a;
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8);
}
static void d3dx_gw32(uint32_t a, uint32_t v) {
    /* 0.16.44: one bounds check for the dword instead of four byte checks;
     * D3DXMatrixTranslation writes 16 dwords per call, dozens of times per frame. */
    if (!d3dx_guest_ok(a, 4u)) return;
    uint8_t *p = g_tmnf_guest_base + a;
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}
static float d3dx_grf32(uint32_t a) {
    uint32_t b = d3dx_gr32(a);
    float f;
    memcpy(&f, &b, 4u);
    return f;
}
static void d3dx_gwf32(uint32_t a, float v) {
    uint32_t b;
    memcpy(&b, &v, 4u);
    d3dx_gw32(a, b);
}
static int d3dx_guest_cstr(uint32_t addr, char *out, size_t cap) {
    if (!out || cap == 0u) return 0;
    for (size_t i = 0u; i < cap; i++) {
        uint8_t c = d3dx_gr8(addr + (uint32_t)i);
        out[i] = (char)c;
        if (c == 0u) return 1;
    }
    out[cap - 1u] = '\0';
    return 1;
}
static int d3dx_guest_wstr(uint32_t addr, char *out, size_t cap) {
    if (!out || cap == 0u) return 0;
    for (size_t i = 0u; i < cap; i++) {
        uint16_t c = d3dx_gr16(addr + (uint32_t)i * 2u);
        out[i] = (char)(c < 0x80u ? c : '?');
        if (c == 0u) return 1;
    }
    out[cap - 1u] = '\0';
    return 1;
}

static void d3dx_log_append(char *log, size_t cap, const char *fmt, ...) {
    if (!log || cap == 0u) return;
    size_t used = strlen(log);
    if (used >= cap - 1u) return;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(log + used, cap - used, fmt, ap);
    va_end(ap);
}

/* Re-entrant D3D9 call from a d3dx9 handler. Uses a small scratch area below
 * the handler's guest stack pointer for the arguments and return address. */
static uint32_t g_d3dx_scratch = 0u;
static uint32_t d3dx_d3d9_call(uint32_t obj, uint32_t slot, const uint32_t *args, int nargs) {
    if (!obj || !g_d3dx_scratch) return 0xFFFFFFFFu;
    uint32_t sp = (g_d3dx_scratch + 0x100u) & ~0xFu;
    if (!d3dx_guest_ok(sp, (uint32_t)(nargs + 4) * 4u)) return 0xFFFFFFFFu;
    d3dx_gw32(sp, 0x00001000u);
    d3dx_gw32(sp + 4u, obj);
    for (int i = 0; i < nargs; i++) d3dx_gw32(sp + 8u + (uint32_t)i * 4u, args ? args[i] : 0u);
    CpuState c;
    memset(&c, 0, sizeof(c));
    c.gpr[REG_ESP] = sp;
    if (!tmnf_d3d9_dispatch_hle(&c, (uint8_t)(0x80u + slot))) return 0xFFFFFFFFu;
    return c.gpr[REG_EAX];
}

/* ---- Shader token introspection ------------------------------------------ */

static int d3dx_tokens_from_guest(uint32_t ptr, uint32_t *out, uint32_t cap, uint32_t *count) {
    if (!ptr) return 0;
    uint32_t i = 0u;
    while (i < cap) {
        if (!d3dx_guest_ok(ptr + i * 4u, 4u)) return 0;
        uint32_t tok = d3dx_gr32(ptr + i * 4u);
        if ((tok & 0xFFFFu) == 0xFFFEu) {
            uint32_t n = (tok >> 16) & 0x7FFFu;
            if (n == 0u || n > cap - 1u - i) return 0;
            out[i++] = tok;
            for (uint32_t k = 0u; k < n; k++, i++) {
                if (!d3dx_guest_ok(ptr + i * 4u, 4u)) return 0;
                out[i] = d3dx_gr32(ptr + i * 4u);
            }
            continue;
        }
        out[i] = tok;
        if (tok == 0x0000FFFFu) { *count = i + 1u; return 1; }
        i++;
    }
    return 0;
}

static int d3dx_semantic_has(const TmnfD3dxSemantic *out, uint32_t n, uint32_t usage, uint32_t idx) {
    for (uint32_t i = 0u; i < n; i++) {
        if (out[i].usage == usage && out[i].usage_index == idx) return 1;
    }
    return 0;
}

static int d3dx_semantics_common(const uint32_t *tokens, uint32_t count, int output,
                                 TmnfD3dxSemantic *out, uint32_t *out_count) {
    if (!tokens || count == 0u || !out_count) return 0;
    TmnfD3dxSemantic tmp[64];
    uint32_t n = 0u;
    uint32_t ver = tokens[0];
    int is_ps = ((ver & 0xFFFF0000u) == 0xFFFF0000u);
    uint32_t i = 1u;
    while (i < count) {
        uint32_t tok = tokens[i];
        if (tok == 0x0000FFFFu) break;
        if ((tok & 0xFFFFu) == 0xFFFEu) {
            uint32_t n = (tok >> 16) & 0x7FFFu;
            if (n == 0u) break;
            i += 1u + n;
            continue;
        }
        uint32_t op = tok & 0xFFFFu;
        uint32_t np = (tok >> 24) & 0xFu;
        if (op == 31u && np >= 2u && i + 2u < count) {
            uint32_t decl = tokens[i + 1u];
            uint32_t reg = tokens[i + 2u];
            uint32_t tex_type = (decl >> 27) & 0x1Fu;
            uint32_t reg_type = ((reg >> 28) & 7u) | ((reg >> 8) & 0x18u);
            uint32_t reg_num = reg & 0x7FFu;
            uint32_t usage = decl & 0x1Fu;
            uint32_t uidx = (decl >> 16) & 0xFu;
            if (!output) {
                if (tex_type == 0u) {
                    int is_input_reg = (reg_type == 1u) || (reg_type == 0u && is_ps) ||
                                       (reg_type == 3u && is_ps) || (reg_type == 2u && is_ps);
                    if (is_input_reg && n < 64u &&
                        !d3dx_semantic_has(tmp, n, usage, uidx)) {
                        tmp[n].usage = usage; tmp[n].usage_index = uidx; n++;
                    }
                }
            } else {
                int is_out_reg = (reg_type == 4u || reg_type == 5u || reg_type == 6u ||
                                  reg_type == 8u || reg_type == 9u);
                if (tex_type == 0u && is_out_reg && n < 64u &&
                    !d3dx_semantic_has(tmp, n, usage, uidx)) {
                    tmp[n].usage = usage; tmp[n].usage_index = uidx; n++;
                }
            }
            (void)reg_num;
        } else if (op != 31u && op != 47u && op != 48u && op != 81u && np >= 1u && i + 1u < count) {
            if (output) {
                uint32_t dst = tokens[i + 1u];
                uint32_t reg_type = ((dst >> 28) & 7u) | ((dst >> 8) & 0x18u);
                uint32_t reg_num = dst & 0x7FFu;
                uint32_t usage = 0xFFFFFFFFu, uidx = 0u;
                if (reg_type == 4u) {
                    if (reg_num == 0u) { usage = 0u; uidx = 0u; }       /* POSITION */
                    else if (reg_num == 1u) { usage = 11u; uidx = 0u; }  /* FOG */
                    else if (reg_num == 2u) { usage = 4u; uidx = 0u; }   /* PSIZE */
                } else if (reg_type == 5u) { usage = 10u; uidx = reg_num; }   /* COLOR */
                else if (reg_type == 6u) { usage = 5u; uidx = reg_num; }      /* TEXCOORD */
                else if (reg_type == 8u) { usage = 10u; uidx = reg_num; }     /* COLOR */
                else if (reg_type == 9u) { usage = 12u; uidx = 0u; }         /* DEPTH */
                if (usage != 0xFFFFFFFFu && n < 64u && !d3dx_semantic_has(tmp, n, usage, uidx)) {
                    tmp[n].usage = usage; tmp[n].usage_index = uidx; n++;
                }
            }
        }
        i += 1u + np;
    }
    if (out) {
        uint32_t max = *out_count;
        uint32_t copy = n < max ? n : max;
        for (uint32_t k = 0u; k < copy; k++) out[k] = tmp[k];
    }
    *out_count = n;
    return 1;
}

int tmnf_d3dx_shader_input_semantics(const uint32_t *tokens, uint32_t token_count,
                                     TmnfD3dxSemantic *out, uint32_t *out_count) {
    return d3dx_semantics_common(tokens, token_count, 0, out, out_count);
}
int tmnf_d3dx_shader_output_semantics(const uint32_t *tokens, uint32_t token_count,
                                      TmnfD3dxSemantic *out, uint32_t *out_count) {
    return d3dx_semantics_common(tokens, token_count, 1, out, out_count);
}

int tmnf_d3dx_shader_samplers(const uint32_t *tokens, uint32_t token_count,
                              int *out_regs, uint32_t *out_count) {
    if (!tokens || token_count == 0u || !out_count) return 0;
    int tmp[32];
    uint32_t n = 0u;
    uint32_t i = 1u;
    while (i < token_count) {
        uint32_t tok = tokens[i];
        if (tok == 0x0000FFFFu) break;
        if ((tok & 0xFFFFu) == 0xFFFEu) {
            uint32_t n = (tok >> 16) & 0x7FFFu;
            if (n == 0u) break;
            i += 1u + n;
            continue;
        }
        uint32_t op = tok & 0xFFFFu;
        uint32_t np = (tok >> 24) & 0xFu;
        if (op == 31u && np >= 2u && i + 2u < token_count) {
            uint32_t decl = tokens[i + 1u];
            uint32_t reg = tokens[i + 2u];
            uint32_t tex_type = (decl >> 27) & 0x1Fu;
            uint32_t reg_type = ((reg >> 28) & 7u) | ((reg >> 8) & 0x18u);
            uint32_t reg_num = reg & 0x7FFu;
            if (tex_type != 0u || reg_type == 10u) {
                int dup = 0;
                for (uint32_t k = 0u; k < n; k++) if (tmp[k] == (int)reg_num) dup = 1;
                if (!dup && n < 32u) tmp[n++] = (int)reg_num;
            }
        }
        i += 1u + np;
    }
    if (out_regs) for (uint32_t k = 0u; k < n; k++) out_regs[k] = tmp[k];
    *out_count = n;
    return 1;
}

int tmnf_d3dx_shader_constant_count(const uint32_t *tokens, uint32_t token_count) {
    if (!tokens || token_count == 0u) return 0;
    int count = 0;
    uint32_t i = 1u;
    while (i < token_count) {
        uint32_t tok = tokens[i];
        if (tok == 0x0000FFFFu) break;
        if ((tok & 0xFFFFu) == 0xFFFEu) {
            uint32_t n = (tok >> 16) & 0x7FFFu;
            if (n == 0u) break;
            i += 1u + n;
            continue;
        }
        uint32_t op = tok & 0xFFFFu;
        uint32_t np = (tok >> 24) & 0xFu;
        if (op == 81u || op == 48u || op == 47u) count++;
        i += 1u + np;
    }
    return count;
}

/* ---- CTAB (D3DXSHADER_CONSTANTTABLE) parsing ---------------------------- */

#define D3DX_CTAB_MAX_CONST 64
#define D3DX_CTAB_FOURCC 0x42415443u /* 'CTAB' */

typedef struct {
    uint16_t regset;
    uint16_t regindex;
    uint16_t regcount;
    uint16_t cls;
    uint16_t type;
    uint16_t rows;
    uint16_t cols;
    uint16_t elements;
    uint16_t struct_members;
    uint32_t struct_member_info;
    uint32_t bytes;
    uint32_t name_ptr;
    uint32_t default_ptr;
    char name[48];
} D3DXConstEntry;

typedef struct {
    int valid;
    uint32_t creator_off;
    uint32_t creator_ptr;
    uint32_t version;
    uint32_t nconst;
    uint32_t target_off;
    D3DXConstEntry entries[D3DX_CTAB_MAX_CONST];
} D3DXCtab;

static int d3dx_ctab_string_ok(uint32_t data_ptr, uint32_t size, uint32_t off) {
    if (off >= size) return 0;
    for (uint32_t i = off; i < size; i++) {
        if (!d3dx_guest_ok(data_ptr + i, 1u)) return 0;
        if (d3dx_gr8(data_ptr + i) == 0u) return 1;
    }
    return 0;
}

static int d3dx_ctab_parse(uint32_t data_ptr, uint32_t size, D3DXCtab *out) {
    memset(out, 0, sizeof(*out));
    if (!data_ptr || size < 28u || !d3dx_guest_ok(data_ptr, size)) return 0;
    uint32_t hdr_size = d3dx_gr32(data_ptr + 0u);
    uint32_t creator_off = d3dx_gr32(data_ptr + 4u);
    uint32_t version = d3dx_gr32(data_ptr + 8u);
    uint32_t nconst = d3dx_gr32(data_ptr + 12u);
    uint32_t info_off = d3dx_gr32(data_ptr + 16u);
    uint32_t target_off = d3dx_gr32(data_ptr + 24u);
    if (hdr_size < 28u || nconst > D3DX_CTAB_MAX_CONST) return 0;
    if (info_off < 28u || info_off > size || nconst * 20u > size - info_off) return 0;
    if (!d3dx_ctab_string_ok(data_ptr, size, creator_off)) return 0;
    if (!d3dx_ctab_string_ok(data_ptr, size, target_off)) return 0;
    out->creator_off = creator_off;
    out->creator_ptr = data_ptr + creator_off;
    out->version = version;
    out->nconst = nconst;
    out->target_off = target_off;
    for (uint32_t i = 0u; i < nconst; i++) {
        uint32_t info = data_ptr + info_off + i * 20u;
        uint32_t name_off = d3dx_gr32(info + 0u);
        uint32_t type_off = d3dx_gr32(info + 12u);
        uint32_t def_off = d3dx_gr32(info + 16u);
        if (!d3dx_ctab_string_ok(data_ptr, size, name_off)) return 0;
        if (type_off > size || size - type_off < 16u) return 0;
        if (def_off != 0u && def_off >= size) return 0;
        D3DXConstEntry *e = &out->entries[i];
        e->regset = d3dx_gr16(info + 4u);
        e->regindex = d3dx_gr16(info + 6u);
        e->regcount = d3dx_gr16(info + 8u);
        uint32_t tp = data_ptr + type_off;
        e->cls = d3dx_gr16(tp + 0u);
        e->type = d3dx_gr16(tp + 2u);
        e->rows = d3dx_gr16(tp + 4u);
        e->cols = d3dx_gr16(tp + 6u);
        e->elements = d3dx_gr16(tp + 8u);
        e->struct_members = d3dx_gr16(tp + 10u);
        e->struct_member_info = d3dx_gr32(tp + 12u);
        if (e->rows == 0u) e->rows = 1u;
        if (e->cols == 0u) e->cols = 1u;
        if (e->elements == 0u) e->elements = 1u;
        uint64_t bytes64 = (e->cls == 4u) ? 4ull
                         : (uint64_t)e->rows * e->cols * e->elements * 4ull;
        if (bytes64 > 0xFFFFu) bytes64 = 0xFFFFu;
        e->bytes = (uint32_t)bytes64;
        e->name_ptr = data_ptr + name_off;
        e->default_ptr = def_off ? data_ptr + def_off : 0u;
        d3dx_guest_cstr(e->name_ptr, e->name, sizeof(e->name));
    }
    out->valid = 1;
    return 1;
}

static int d3dx_tokens_find_ctab(const uint32_t *tokens, uint32_t count,
                                 uint32_t *out_index, uint32_t *out_size) {
    if (!tokens || count < 2u) return 0;
    uint32_t i = 1u;
    while (i < count) {
        uint32_t tok = tokens[i];
        if (tok == 0x0000FFFFu) break;
        if ((tok & 0xFFFFu) == 0xFFFEu) {
            uint32_t n = (tok >> 16) & 0x7FFFu;
            if (n == 0u || i + 1u + n > count) break;
            if (tokens[i + 1u] == D3DX_CTAB_FOURCC) {
                if (out_index) *out_index = i;
                if (out_size) *out_size = (n - 1u) * 4u;
                return 1;
            }
            i += 1u + n;
            continue;
        }
        uint32_t np = (tok >> 24) & 0xFu;
        i += 1u + np;
    }
    return 0;
}

/* ---- Matrix and plane math ---------------------------------------------- */

void tmnf_d3dx_matrix_transpose(const float in[16], float out[16]) {
    float t[16];
    for (int r = 0; r < 4; r++)
        for (int c = 0; c < 4; c++) t[c * 4 + r] = in[r * 4 + c];
    memcpy(out, t, sizeof(t));
}

void tmnf_d3dx_matrix_translation(float x, float y, float z, float out[16]) {
    memset(out, 0, 16u * sizeof(float));
    out[0] = out[5] = out[10] = out[15] = 1.0f;
    out[12] = x; out[13] = y; out[14] = z;
}

int tmnf_d3dx_matrix_inverse(const float in[16], float out[16], float *determinant) {
    float m[16];
    memcpy(m, in, sizeof(m));
    float inv[16];
    inv[0] = m[5] * m[10] * m[15] - m[5] * m[11] * m[14] - m[9] * m[6] * m[15] +
             m[9] * m[7] * m[14] + m[13] * m[6] * m[11] - m[13] * m[7] * m[10];
    inv[4] = -m[4] * m[10] * m[15] + m[4] * m[11] * m[14] + m[8] * m[6] * m[15] -
             m[8] * m[7] * m[14] - m[12] * m[6] * m[11] + m[12] * m[7] * m[10];
    inv[8] = m[4] * m[9] * m[15] - m[4] * m[11] * m[13] - m[8] * m[5] * m[15] +
             m[8] * m[7] * m[13] + m[12] * m[5] * m[11] - m[12] * m[7] * m[9];
    inv[12] = -m[4] * m[9] * m[14] + m[4] * m[10] * m[13] + m[8] * m[5] * m[14] -
              m[8] * m[6] * m[13] - m[12] * m[5] * m[10] + m[12] * m[6] * m[9];
    inv[1] = -m[1] * m[10] * m[15] + m[1] * m[11] * m[14] + m[9] * m[2] * m[15] -
             m[9] * m[3] * m[14] - m[13] * m[2] * m[11] + m[13] * m[3] * m[10];
    inv[5] = m[0] * m[10] * m[15] - m[0] * m[11] * m[14] - m[8] * m[2] * m[15] +
             m[8] * m[3] * m[14] + m[12] * m[2] * m[11] - m[12] * m[3] * m[10];
    inv[9] = -m[0] * m[9] * m[15] + m[0] * m[11] * m[13] + m[8] * m[1] * m[15] -
             m[8] * m[3] * m[13] - m[12] * m[1] * m[11] + m[12] * m[3] * m[9];
    inv[13] = m[0] * m[9] * m[14] - m[0] * m[10] * m[13] - m[8] * m[1] * m[14] +
              m[8] * m[2] * m[13] + m[12] * m[1] * m[10] - m[12] * m[2] * m[9];
    inv[2] = m[1] * m[6] * m[15] - m[1] * m[7] * m[14] - m[5] * m[2] * m[15] +
             m[5] * m[3] * m[14] + m[13] * m[2] * m[7] - m[13] * m[3] * m[6];
    inv[6] = -m[0] * m[6] * m[15] + m[0] * m[7] * m[14] + m[4] * m[2] * m[15] -
             m[4] * m[3] * m[14] - m[12] * m[2] * m[7] + m[12] * m[3] * m[6];
    inv[10] = m[0] * m[5] * m[15] - m[0] * m[7] * m[13] - m[4] * m[1] * m[15] +
              m[4] * m[3] * m[13] + m[12] * m[1] * m[7] - m[12] * m[3] * m[5];
    inv[14] = -m[0] * m[5] * m[14] + m[0] * m[6] * m[13] + m[4] * m[1] * m[14] -
              m[4] * m[2] * m[13] - m[12] * m[1] * m[6] + m[12] * m[2] * m[5];
    inv[3] = -m[1] * m[6] * m[11] + m[1] * m[7] * m[10] + m[5] * m[2] * m[11] -
             m[5] * m[3] * m[10] - m[9] * m[2] * m[7] + m[9] * m[3] * m[6];
    inv[7] = m[0] * m[6] * m[11] - m[0] * m[7] * m[10] - m[4] * m[2] * m[11] +
             m[4] * m[3] * m[10] + m[8] * m[2] * m[7] - m[8] * m[3] * m[6];
    inv[11] = -m[0] * m[5] * m[11] + m[0] * m[7] * m[9] + m[4] * m[1] * m[11] -
              m[4] * m[3] * m[9] - m[8] * m[1] * m[7] + m[8] * m[3] * m[5];
    inv[15] = m[0] * m[5] * m[10] - m[0] * m[6] * m[9] - m[4] * m[1] * m[10] +
              m[4] * m[2] * m[9] + m[8] * m[1] * m[6] - m[8] * m[2] * m[5];
    float det = m[0] * inv[0] + m[1] * inv[4] + m[2] * inv[8] + m[3] * inv[12];
    if (determinant) *determinant = det;
    if (fabsf(det) < 1e-30f) return 0;
    float idet = 1.0f / det;
    for (int i = 0; i < 16; i++) inv[i] *= idet;
    memcpy(out, inv, sizeof(inv));
    return 1;
}

void tmnf_d3dx_plane_transform(const float plane[4], const float matrix[16], float out[4]) {
    float a = plane[0], b = plane[1], c = plane[2], d = plane[3];
    float r[4];
    r[0] = a * matrix[0] + b * matrix[4] + c * matrix[8] + d * matrix[12];
    r[1] = a * matrix[1] + b * matrix[5] + c * matrix[9] + d * matrix[13];
    r[2] = a * matrix[2] + b * matrix[6] + c * matrix[10] + d * matrix[14];
    r[3] = a * matrix[3] + b * matrix[7] + c * matrix[11] + d * matrix[15];
    memcpy(out, r, sizeof(r));
}

/* ---- Image header parsing ----------------------------------------------- */

static int d3dx_png_info(const uint8_t *d, uint32_t n, TmnfD3dxImageInfo *info) {
    if (n < 33u) return 0;
    static const uint8_t sig[8] = { 0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A };
    if (memcmp(d, sig, 8u) != 0) return 0;
    if (memcmp(d + 12u, "IHDR", 4u) != 0) return 0;
    uint32_t w = d3dx_rd32be(d + 16u), h = d3dx_rd32be(d + 20u);
    if (w == 0u || h == 0u || w > 16384u || h > 16384u) return 0;
    info->width = w; info->height = h; info->depth = 1u; info->mip_levels = 1u;
    info->format = D3DX_FMT_A8R8G8B8;
    info->resource_type = 3u;
    info->file_format = 2u; /* D3DXIMAGE_FILEFORMAT_PNG */
    return 1;
}

static int d3dx_jpg_info(const uint8_t *d, uint32_t n, TmnfD3dxImageInfo *info) {
    if (n < 4u || d[0] != 0xFFu || d[1] != 0xD8u) return 0;
    uint32_t pos = 2u;
    while (pos + 3u < n) {
        if (d[pos] != 0xFFu) { pos++; continue; }
        while (pos < n && d[pos] == 0xFFu) pos++;
        if (pos >= n) break;
        uint8_t marker = d[pos++];
        if (marker == 0x00u || marker == 0x01u || (marker >= 0xD0u && marker <= 0xD9u)) continue;
        if (pos + 2u > n) break;
        uint16_t len = d3dx_rd16be(d + pos);
        if (len < 2u || pos + len > n) break;
        if ((marker >= 0xC0u && marker <= 0xC3u) || (marker >= 0xC5u && marker <= 0xC7u) ||
            (marker >= 0xC9u && marker <= 0xCBu) || (marker >= 0xCDu && marker <= 0xCFu)) {
            if (len < 7u) return 0;
            uint32_t h = d3dx_rd16be(d + pos + 3u);
            uint32_t w = d3dx_rd16be(d + pos + 5u);
            if (w == 0u || h == 0u || w > 16384u || h > 16384u) return 0;
            info->width = w; info->height = h; info->depth = 1u; info->mip_levels = 1u;
            info->format = D3DX_FMT_A8R8G8B8;
            info->resource_type = 3u;
            info->file_format = 1u; /* D3DXIMAGE_FILEFORMAT_JPG */
            return 1;
        }
        if (marker == 0xDAu) break;
        pos += len;
    }
    return 0;
}

static int d3dx_bmp_info(const uint8_t *d, uint32_t n, TmnfD3dxImageInfo *info) {
    if (n < 54u || d[0] != 'B' || d[1] != 'M') return 0;
    uint32_t off = d3dx_rd32le(d + 10u);
    uint32_t dib = d3dx_rd32le(d + 14u);
    if (dib < 40u) return 0;
    int32_t w = (int32_t)d3dx_rd32le(d + 18u);
    int32_t h = (int32_t)d3dx_rd32le(d + 22u);
    uint16_t planes = d3dx_rd16le(d + 26u);
    uint16_t bpp = d3dx_rd16le(d + 28u);
    if (w <= 0 || h == 0 || planes != 1u || w > 16384 || h > 16384 || h < -16384) return 0;
    if (bpp != 8u && bpp != 24u && bpp != 32u) return 0;
    if (off >= n) return 0;
    info->width = (uint32_t)w;
    info->height = (uint32_t)(h < 0 ? -h : h);
    info->depth = 1u; info->mip_levels = 1u;
    info->format = D3DX_FMT_A8R8G8B8;
    info->resource_type = 3u;
    info->file_format = 0u; /* D3DXIMAGE_FILEFORMAT_BMP */
    return 1;
}

static int d3dx_dds_info(const uint8_t *d, uint32_t n, TmnfD3dxImageInfo *info) {
    if (n < 128u || memcmp(d, "DDS ", 4u) != 0) return 0;
    if (d3dx_rd32le(d + 4u) != 124u || d3dx_rd32le(d + 76u) != 32u) return 0;
    uint32_t h = d3dx_rd32le(d + 12u), w = d3dx_rd32le(d + 16u);
    uint32_t mips = d3dx_rd32le(d + 28u);
    uint32_t fourcc = d3dx_rd32le(d + 84u);
    uint32_t bits = d3dx_rd32le(d + 88u);
    uint32_t rmask = d3dx_rd32le(d + 92u), gmask = d3dx_rd32le(d + 96u);
    uint32_t bmask = d3dx_rd32le(d + 100u), amask = d3dx_rd32le(d + 104u);
    if (w == 0u || h == 0u || w > 16384u || h > 16384u) return 0;
    uint32_t fmt = 0u;
    if (fourcc == D3DX_FMT_DXT1 || fourcc == D3DX_FMT_DXT3 || fourcc == D3DX_FMT_DXT5 ||
        fourcc == 0x32545844u || fourcc == 0x34545844u) {
        fmt = fourcc;
    } else if (fourcc == 0u) {
        if (bits == 32u) {
            if (rmask == 0x00FF0000u && gmask == 0x0000FF00u && bmask == 0x000000FFu) {
                fmt = (amask == 0xFF000000u) ? D3DX_FMT_A8R8G8B8 : D3DX_FMT_X8R8G8B8;
            } else if (rmask == 0x000000FFu && gmask == 0x0000FF00u && bmask == 0x00FF0000u) {
                fmt = (amask == 0xFF000000u) ? 32u : 33u; /* A8B8G8R8 / X8B8G8R8 */
            } else {
                fmt = D3DX_FMT_A8R8G8B8;
            }
        } else if (bits == 24u) {
            fmt = 20u;
        } else if (bits == 16u) {
            fmt = 23u;
        } else {
            return 0;
        }
    } else {
        return 0;
    }
    info->width = w; info->height = h; info->depth = 1u;
    info->mip_levels = mips ? mips : 1u;
    info->format = fmt;
    info->resource_type = 3u;
    info->file_format = 3u; /* D3DXIMAGE_FILEFORMAT_DDS */
    return 1;
}

/* 0.16.8: TGA (Truevision) support. The game's menu background is
 * BackgroundLocalDayTime.tga; without a TGA decoder D3DXCreateTextureFromFileExA
 * returned D3DXERR_INVALIDDATA and the background quad kept a stale texture. */
typedef struct {
    uint32_t id_len;
    uint32_t cmap_type;
    uint32_t image_type;
    uint32_t cmap_first;
    uint32_t cmap_len;
    uint32_t cmap_entry_bits;
    uint32_t width;
    uint32_t height;
    uint32_t pixel_bits;
    uint32_t descriptor;
    uint32_t cmap_off;
    uint32_t data_off;
    int is_rle;
    int is_gray;
    int is_cmap;
} D3dxTgaHeader;

static int d3dx_tga_parse(const uint8_t *d, uint32_t n, D3dxTgaHeader *h) {
    if (!d || n < 18u || !h) return 0;
    memset(h, 0, sizeof(*h));
    h->id_len = d[0];
    h->cmap_type = d[1];
    h->image_type = d[2];
    h->cmap_first = d3dx_rd16le(d + 3u);
    h->cmap_len = d3dx_rd16le(d + 5u);
    h->cmap_entry_bits = d[7];
    h->width = d3dx_rd16le(d + 12u);
    h->height = d3dx_rd16le(d + 14u);
    h->pixel_bits = d[16];
    h->descriptor = d[17];
    if (h->cmap_type > 1u) return 0;
    if (h->image_type != 1u && h->image_type != 2u && h->image_type != 3u &&
        h->image_type != 9u && h->image_type != 10u && h->image_type != 11u) return 0;
    h->is_cmap = (h->image_type == 1u || h->image_type == 9u);
    h->is_gray = (h->image_type == 3u || h->image_type == 11u);
    h->is_rle = (h->image_type >= 9u);
    if (h->width == 0u || h->height == 0u || h->width > 8192u || h->height > 8192u) return 0;
    if ((uint64_t)h->width * (uint64_t)h->height > 64ULL * 1024ULL * 1024ULL) return 0;
    if (h->pixel_bits != 8u && h->pixel_bits != 15u && h->pixel_bits != 16u &&
        h->pixel_bits != 24u && h->pixel_bits != 32u) return 0;
    if (h->is_gray) {
        if (h->pixel_bits != 8u || h->cmap_type != 0u) return 0;
    } else if (!h->is_cmap && h->pixel_bits == 8u) {
        return 0;
    }
    if (h->is_cmap) {
        if (h->cmap_type != 1u || h->cmap_len == 0u) return 0;
        if (h->pixel_bits != 8u && h->pixel_bits != 16u) return 0;
        if (h->cmap_entry_bits != 15u && h->cmap_entry_bits != 16u &&
            h->cmap_entry_bits != 24u && h->cmap_entry_bits != 32u) return 0;
    }
    uint64_t cmap_bytes = 0u;
    if (h->cmap_type == 1u && h->cmap_len > 0u) {
        if (h->cmap_entry_bits != 15u && h->cmap_entry_bits != 16u &&
            h->cmap_entry_bits != 24u && h->cmap_entry_bits != 32u) return 0;
        cmap_bytes = (uint64_t)h->cmap_len * ((h->cmap_entry_bits + 7u) / 8u);
    }
    uint64_t cmap_off = 18u + (uint64_t)h->id_len;
    uint64_t data_off = cmap_off + cmap_bytes;
    if (data_off > (uint64_t)n) return 0;
    h->cmap_off = (uint32_t)cmap_off;
    h->data_off = (uint32_t)data_off;
    uint32_t bpp = (h->pixel_bits + 7u) / 8u;
    if (h->is_rle) {
        if (data_off >= (uint64_t)n) return 0;
    } else {
        uint64_t need = data_off + (uint64_t)h->width * (uint64_t)h->height * bpp;
        if (need > (uint64_t)n) return 0;
    }
    return 1;
}

static int d3dx_tga_info(const uint8_t *d, uint32_t n, TmnfD3dxImageInfo *info) {
    D3dxTgaHeader h;
    if (!d3dx_tga_parse(d, n, &h)) return 0;
    int has_alpha = (h.pixel_bits == 32u && (h.descriptor & 0x0Fu) != 0u) ||
                    (h.pixel_bits == 16u && (h.descriptor & 0x01u) != 0u) ||
                    (h.is_cmap && h.cmap_entry_bits == 32u && (h.descriptor & 0x0Fu) != 0u);
    info->width = h.width;
    info->height = h.height;
    info->depth = 1u;
    info->mip_levels = 1u;
    info->format = has_alpha ? D3DX_FMT_A8R8G8B8 : D3DX_FMT_X8R8G8B8;
    info->resource_type = 3u;
    info->file_format = 6u; /* D3DXIMAGE_FILEFORMAT_TGA */
    return 1;
}

int tmnf_d3dx_get_image_info(const void *data, uint32_t size, TmnfD3dxImageInfo *info) {
    if (!data || size < 4u || !info) return 0;
    const uint8_t *d = (const uint8_t *)data;
    memset(info, 0, sizeof(*info));
    if (d3dx_png_info(d, size, info)) return 1;
    if (d3dx_bmp_info(d, size, info)) return 1;
    if (d3dx_jpg_info(d, size, info)) return 1;
    if (d3dx_dds_info(d, size, info)) return 1;
    if (d3dx_tga_info(d, size, info)) return 1;
    return 0;
}

/* ---- Decoders ----------------------------------------------------------- */

static int d3dx_decode_bmp(const uint8_t *d, uint32_t n, uint8_t **rgba_out,
                           uint32_t *w_out, uint32_t *h_out) {
    TmnfD3dxImageInfo info;
    if (!d3dx_bmp_info(d, n, &info)) return 0;
    uint32_t w = info.width, h = info.height;
    uint32_t off = d3dx_rd32le(d + 10u);
    uint32_t dib = d3dx_rd32le(d + 14u);
    int32_t sh = (int32_t)d3dx_rd32le(d + 22u);
    int topdown = (sh < 0);
    uint16_t bpp = d3dx_rd16le(d + 28u);
    uint32_t comp = d3dx_rd32le(d + 30u);
    if (comp != 0u && comp != 3u) return 0;
    if ((uint64_t)w * h > 64ULL * 1024ULL * 1024ULL) return 0;
    uint32_t stride = ((w * bpp + 31u) / 32u) * 4u;
    if ((uint64_t)off + (uint64_t)stride * h > n) return 0;
    const uint8_t *palette = NULL;
    uint32_t pal_count = 0u;
    if (bpp <= 8u) {
        uint32_t used = d3dx_rd32le(d + 46u);
        if (used == 0u || used > 256u) used = 1u << bpp;
        if ((uint64_t)dib > (uint64_t)n - 14u) return 0;
        palette = d + 14u + dib;
        pal_count = used;
        if ((uint64_t)(palette - d) + (uint64_t)pal_count * 4u > n) return 0;
    }
    uint8_t *out = (uint8_t *)malloc((size_t)w * h * 4u);
    if (!out) return 0;
    for (uint32_t y = 0u; y < h; y++) {
        uint32_t sy = topdown ? y : (h - 1u - y);
        const uint8_t *row = d + off + (size_t)sy * stride;
        uint8_t *dst = out + (size_t)y * w * 4u;
        for (uint32_t x = 0u; x < w; x++) {
            uint8_t r = 0, g = 0, b = 0, a = 255;
            if (bpp == 24u) {
                b = row[x * 3u + 0u]; g = row[x * 3u + 1u]; r = row[x * 3u + 2u];
            } else if (bpp == 32u) {
                b = row[x * 4u + 0u]; g = row[x * 4u + 1u]; r = row[x * 4u + 2u]; a = row[x * 4u + 3u];
            } else {
                uint32_t idx = row[x];
                if (palette && idx < pal_count) {
                    b = palette[idx * 4u + 0u]; g = palette[idx * 4u + 1u];
                    r = palette[idx * 4u + 2u]; a = 255;
                } else {
                    r = g = b = row[x];
                }
            }
            dst[x * 4u + 0u] = r; dst[x * 4u + 1u] = g;
            dst[x * 4u + 2u] = b; dst[x * 4u + 3u] = a;
        }
    }
    *rgba_out = out; *w_out = w; *h_out = h;
    return 1;
}

static int d3dx_decode_png(const uint8_t *d, uint32_t n, uint8_t **rgba_out,
                           uint32_t *w_out, uint32_t *h_out) {
    TmnfD3dxImageInfo info;
    if (!d3dx_png_info(d, n, &info)) return 0;
    uint32_t w = info.width, h = info.height;
    uint8_t bitdepth = d[24], colortype = d[25], interlace = d[28];
    if (bitdepth != 8u || interlace != 0u) return 0;
    int channels = 0;
    if (colortype == 0u) channels = 1;
    else if (colortype == 2u) channels = 3;
    else if (colortype == 3u) channels = 1;
    else if (colortype == 4u) channels = 2;
    else if (colortype == 6u) channels = 4;
    else return 0;
    uint8_t palette[256 * 3];
    int have_palette = 0;
    memset(palette, 0, sizeof(palette));
    if ((uint64_t)w * h > 64ULL * 1024ULL * 1024ULL) return 0;
    uint8_t *idat = NULL;
    size_t idat_len = 0u, idat_cap = 0u;
    uint32_t pos = 8u;
    int saw_iend = 0;
    while ((uint64_t)pos + 12u <= (uint64_t)n) {
        uint32_t len = d3dx_rd32be(d + pos);
        const uint8_t *type = d + pos + 4u;
        if ((uint64_t)pos + 12u + len > (uint64_t)n) break;
        const uint8_t *data = d + pos + 8u;
        if (memcmp(type, "IHDR", 4u) == 0 && len >= 13u) {
            bitdepth = data[8]; colortype = data[9]; interlace = data[12];
            if (bitdepth != 8u || interlace != 0u) { free(idat); return 0; }
            if (colortype == 0u) channels = 1; else if (colortype == 2u) channels = 3;
            else if (colortype == 3u) channels = 1; else if (colortype == 4u) channels = 2;
            else if (colortype == 6u) channels = 4; else { free(idat); return 0; }
        } else if (memcmp(type, "PLTE", 4u) == 0 && len >= 3u && len <= sizeof(palette)) {
            memcpy(palette, data, len);
            have_palette = 1;
        } else if (memcmp(type, "IDAT", 4u) == 0) {
            if (idat_len + len > idat_cap) {
                size_t nc = idat_cap ? idat_cap : 4096u;
                while (nc < idat_len + len) nc *= 2u;
                uint8_t *ni = (uint8_t *)realloc(idat, nc);
                if (!ni) { free(idat); return 0; }
                idat = ni; idat_cap = nc;
            }
            memcpy(idat + idat_len, data, len);
            idat_len += len;
        } else if (memcmp(type, "IEND", 4u) == 0) {
            saw_iend = 1;
            break;
        }
        pos += 12u + len;
    }
    (void)saw_iend;
    if (!idat || idat_len == 0u || colortype == 3u && !have_palette) { free(idat); return 0; }
    uint32_t rowbytes = w * (uint32_t)channels;
    size_t raw_size = (size_t)(rowbytes + 1u) * h;
    uint8_t *raw = (uint8_t *)malloc(raw_size);
    if (!raw) { free(idat); return 0; }
    uLongf dest_len = (uLongf)raw_size;
    int zr = uncompress(raw, &dest_len, idat, (uLong)idat_len);
    free(idat);
    if (zr != Z_OK || dest_len < raw_size) { free(raw); return 0; }
    uint32_t bpp = (uint32_t)channels;
    uint8_t *cur = (uint8_t *)calloc((size_t)h * rowbytes, 1u);
    if (!cur) { free(raw); return 0; }
    for (uint32_t y = 0u; y < h; y++) {
        uint8_t filt = raw[(size_t)y * (rowbytes + 1u)];
        const uint8_t *src = raw + (size_t)y * (rowbytes + 1u) + 1u;
        uint8_t *dst = cur + (size_t)y * rowbytes;
        const uint8_t *prev = y ? cur + (size_t)(y - 1u) * rowbytes : NULL;
        for (uint32_t i = 0u; i < rowbytes; i++) {
            int a = i >= bpp ? dst[i - bpp] : 0;
            int b = prev ? prev[i] : 0;
            int c = (prev && i >= bpp) ? prev[i - bpp] : 0;
            int v = src[i];
            if (filt == 1u) v += a;
            else if (filt == 2u) v += b;
            else if (filt == 3u) v += (a + b) >> 1;
            else if (filt == 4u) {
                int p = a + b - c;
                int pa = abs(p - a), pb = abs(p - b), pc = abs(p - c);
                int pr = (pa <= pb && pa <= pc) ? a : (pb <= pc ? b : c);
                v += pr;
            }
            dst[i] = (uint8_t)v;
        }
    }
    free(raw);
    if ((uint64_t)w * h > 64ULL * 1024ULL * 1024ULL) { free(cur); return 0; }
    uint8_t *out = (uint8_t *)malloc((size_t)w * h * 4u);
    if (!out) { free(cur); return 0; }
    for (uint32_t y = 0u; y < h; y++) {
        const uint8_t *src = cur + (size_t)y * rowbytes;
        uint8_t *dst = out + (size_t)y * w * 4u;
        for (uint32_t x = 0u; x < w; x++) {
            uint8_t r = 0, g = 0, b = 0, a = 255;
            if (colortype == 0u) { r = g = b = src[x]; }
            else if (colortype == 2u) { r = src[x * 3u]; g = src[x * 3u + 1u]; b = src[x * 3u + 2u]; }
            else if (colortype == 3u) {
                uint32_t idx = src[x];
                r = palette[idx * 3u]; g = palette[idx * 3u + 1u]; b = palette[idx * 3u + 2u];
            } else if (colortype == 4u) { r = g = b = src[x * 2u]; a = src[x * 2u + 1u]; }
            else { r = src[x * 4u]; g = src[x * 4u + 1u]; b = src[x * 4u + 2u]; a = src[x * 4u + 3u]; }
            dst[x * 4u + 0u] = r; dst[x * 4u + 1u] = g;
            dst[x * 4u + 2u] = b; dst[x * 4u + 3u] = a;
        }
    }
    free(cur);
    *rgba_out = out; *w_out = w; *h_out = h;
    return 1;
}

/* Baseline JPEG (SOF0/SOF1, 8-bit, Huffman, one scan). */
#define D3DX_JZIG 64
static const uint8_t kD3dxJpegZigzag[64] = {
    0, 1, 8, 16, 9, 2, 3, 10, 17, 24, 32, 25, 18, 11, 4, 5,
    12, 19, 26, 33, 40, 48, 41, 34, 27, 20, 13, 6, 7, 14, 21, 28,
    35, 42, 49, 56, 57, 50, 43, 36, 29, 22, 15, 23, 30, 37, 44, 51,
    58, 59, 52, 45, 38, 31, 39, 46, 53, 60, 61, 54, 47, 55, 62, 63
};

typedef struct {
    int count[17];
    int mincode[17];
    int maxcode[17];
    int valptr[17];
    uint8_t hval[256];
    int valid;
} D3dxJpegHuff;

typedef struct {
    const uint8_t *p, *end;
    uint32_t buf;
    int bits;
    int hit_marker;
} D3dxJpegBits;

typedef struct {
    int id, h, v, tq, td, ta;
    int pred;
    uint8_t *plane;
    int stride, pw, ph;
} D3dxJpegComp;

static void d3dx_jpeg_huff_build(D3dxJpegHuff *h, const uint8_t bits[16],
                                 const uint8_t *vals, int nvals) {
    memset(h, 0, sizeof(*h));
    int code = 0, k = 0;
    for (int len = 1; len <= 16; len++) {
        h->count[len] = bits[len - 1];
        h->valptr[len] = k;
        if (h->count[len] > 0) {
            h->mincode[len] = code;
            h->maxcode[len] = code + h->count[len] - 1;
        } else {
            h->mincode[len] = 0;
            h->maxcode[len] = -1;
        }
        /* 0.16.39: canonical Huffman codes are left-shifted at every length;
         * without the shift the first block's DC decode failed. */
        code = (code + h->count[len]) << 1;
        k += h->count[len];
    }
    if (nvals > 256) nvals = 256;
    memcpy(h->hval, vals, (size_t)nvals);
    h->valid = 1;
}

static void d3dx_jpeg_fill(D3dxJpegBits *b) {
    while (b->bits <= 24 && b->p < b->end && !b->hit_marker) {
        uint8_t c = *b->p++;
        if (c == 0xFFu) {
            if (b->p < b->end && *b->p == 0x00u) {
                b->p++;
            } else {
                b->p--;
                b->hit_marker = 1;
                break;
            }
        }
        b->buf = (b->buf << 8) | c;
        b->bits += 8;
    }
}
static int d3dx_jpeg_bit(D3dxJpegBits *b) {
    if (b->bits == 0) d3dx_jpeg_fill(b);
    if (b->bits == 0) return -1;
    b->bits--;
    return (int)((b->buf >> b->bits) & 1u);
}
static int d3dx_jpeg_bits(D3dxJpegBits *b, int n) {
    int v = 0;
    for (int i = 0; i < n; i++) {
        int bit = d3dx_jpeg_bit(b);
        if (bit < 0) return -1;
        v = (v << 1) | bit;
    }
    return v;
}
static int d3dx_jpeg_huff_decode(D3dxJpegBits *b, const D3dxJpegHuff *h) {
    int code = 0;
    for (int len = 1; len <= 16; len++) {
        int bit = d3dx_jpeg_bit(b);
        if (bit < 0) return -1;
        code = (code << 1) | bit;
        if (h->count[len] && code >= h->mincode[len] && code <= h->maxcode[len]) {
            int idx = h->valptr[len] + code - h->mincode[len];
            return idx >= 0 && idx < 256 ? h->hval[idx] : -1;
        }
    }
    return -1;
}
static int d3dx_jpeg_extend(int v, int s) {
    if (s == 0) return 0;
    if (v < (1 << (s - 1))) v -= (1 << s) - 1;
    return v;
}

static void d3dx_jpeg_idct(const float *coef, uint8_t *plane, int plane_stride,
                           int plane_w, int plane_h, int px, int py) {
    static int inited = 0;
    static float ct[8][8];
    if (!inited) {
        for (int u = 0; u < 8; u++)
            for (int x = 0; x < 8; x++)
                ct[u][x] = cosf((float)((2 * x + 1) * u) * 3.14159265358979323846f / 16.0f);
        inited = 1;
    }
    float tmp[64];
    for (int v = 0; v < 8; v++) {
        for (int x = 0; x < 8; x++) {
            float sum = 0.0f;
            for (int u = 0; u < 8; u++) {
                float cu = u == 0 ? 0.70710678f : 1.0f;
                sum += cu * coef[v * 8 + u] * ct[u][x];
            }
            tmp[v * 8 + x] = sum;
        }
    }
    for (int y = 0; y < 8; y++) {
        int yy = py + y;
        if (yy >= plane_h) continue;
        uint8_t *row = plane + (size_t)yy * plane_stride;
        for (int x = 0; x < 8; x++) {
            int xx = px + x;
            if (xx >= plane_w) continue;
            float sum = 0.0f;
            for (int v = 0; v < 8; v++) {
                float cv = v == 0 ? 0.70710678f : 1.0f;
                sum += cv * tmp[v * 8 + x] * ct[v][y];
            }
            int val = (int)lrintf(sum * 0.25f + 128.0f);
            if (val < 0) val = 0;
            if (val > 255) val = 255;
            row[xx] = (uint8_t)val;
        }
    }
}

static int d3dx_jpeg_decode_block(D3dxJpegBits *b, const D3dxJpegHuff *dc,
                                  const D3dxJpegHuff *ac, const int *qt,
                                  D3dxJpegComp *comp, float coef[64]) {
    memset(coef, 0, 64u * sizeof(float));
    int s = d3dx_jpeg_huff_decode(b, dc);
    if (s < 0) return 0;
    int diff = 0;
    if (s > 0) {
        if (s > 15) return 0;
        int v = d3dx_jpeg_bits(b, s);
        if (v < 0) return 0;
        diff = d3dx_jpeg_extend(v, s);
    }
    comp->pred += diff;
    coef[0] = (float)comp->pred * (float)qt[0];
    int k = 1;
    while (k < 64) {
        int rs = d3dx_jpeg_huff_decode(b, ac);
        if (rs < 0) return 0;
        int run = (rs >> 4) & 15;
        int size = rs & 15;
        if (size == 0) {
            if (run == 15) { k += 16; continue; }
            break;
        }
        k += run;
        if (k >= 64) break;
        int v = d3dx_jpeg_bits(b, size);
        if (v < 0) return 0;
        int val = d3dx_jpeg_extend(v, size);
        coef[kD3dxJpegZigzag[k]] = (float)val * (float)qt[kD3dxJpegZigzag[k]];
        k++;
    }
    return 1;
}

static int d3dx_decode_jpg(const uint8_t *d, uint32_t n, uint8_t **rgba_out,
                           uint32_t *w_out, uint32_t *h_out) {
    TmnfD3dxImageInfo info;
    if (!d3dx_jpg_info(d, n, &info)) return 0;
    uint32_t w = info.width, h = info.height;
    int qt_nat[4][64];
    int qt_ok[4];
    memset(qt_ok, 0, sizeof(qt_ok));
    D3dxJpegHuff dc_tab[4], ac_tab[4];
    memset(dc_tab, 0, sizeof(dc_tab));
    memset(ac_tab, 0, sizeof(ac_tab));
    D3dxJpegComp comps[4];
    memset(comps, 0, sizeof(comps));
    int ncomp = 0, max_h = 1, max_v = 1;
    int restart_interval = 0;
    const uint8_t *scan_start = NULL;
    int scan_len_checked = 0;
    (void)scan_len_checked;
    uint32_t pos = 2u;
    while (pos + 3u < n) {
        if (d[pos] != 0xFFu) { pos++; continue; }
        while (pos < n && d[pos] == 0xFFu) pos++;
        if (pos >= n) break;
        uint8_t marker = d[pos++];
        if (marker == 0x00u || marker == 0x01u || (marker >= 0xD0u && marker <= 0xD9u)) {
            if (marker == 0xD9u) break;
            continue;
        }
        if (pos + 2u > n) break;
        uint16_t len = d3dx_rd16be(d + pos);
        if (len < 2u || pos + len > n) break;
        const uint8_t *seg = d + pos + 2u;
        uint32_t slen = (uint32_t)len - 2u;
        if (marker == 0xDDu) {
            if (slen >= 2u) restart_interval = (int)d3dx_rd16be(seg);
        } else if (marker == 0xDBu) {
            uint32_t q = 0u;
            while (q < slen) {
                uint8_t pq = seg[q++];
                int prec = pq >> 4;
                int id = pq & 15;
                if (id > 3 || q + (prec ? 128u : 64u) > slen) return 0;
                for (int k = 0; k < 64; k++) {
                    int val = prec ? (int)d3dx_rd16be(seg + q + (uint32_t)k * 2u) : (int)seg[q + (uint32_t)k];
                    qt_nat[id][kD3dxJpegZigzag[k]] = val;
                }
                q += prec ? 128u : 64u;
                qt_ok[id] = 1;
            }
        } else if (marker == 0xC4u) {
            uint32_t q = 0u;
            while (q + 17u <= slen) {
                uint8_t tc_th = seg[q++];
                int tc = tc_th >> 4;
                int th = tc_th & 15;
                uint8_t bits[16];
                memcpy(bits, seg + q, 16u);
                q += 16u;
                int total = 0;
                for (int i = 0; i < 16; i++) total += bits[i];
                if (q + (uint32_t)total > slen || th > 3) return 0;
                if (tc == 0) d3dx_jpeg_huff_build(&dc_tab[th], bits, seg + q, total);
                else d3dx_jpeg_huff_build(&ac_tab[th], bits, seg + q, total);
                q += (uint32_t)total;
            }
        } else if ((marker >= 0xC0u && marker <= 0xC3u) || marker == 0xC5u || marker == 0xC6u ||
                   marker == 0xC7u || marker == 0xC9u || marker == 0xCAu || marker == 0xCBu) {
            if (marker != 0xC0u && marker != 0xC1u) return 0; /* baseline only */
            if (slen < 6u) return 0;
            int prec = seg[0];
            int nc = seg[5];
            if (prec != 8 || nc < 1 || nc > 4 || slen < 6u + (uint32_t)nc * 3u) return 0;
            ncomp = nc;
            max_h = max_v = 1;
            for (int c = 0; c < nc; c++) {
                const uint8_t *cp = seg + 6u + c * 3u;
                comps[c].id = cp[0];
                comps[c].h = cp[1] >> 4;
                comps[c].v = cp[1] & 15;
                comps[c].tq = cp[2];
                if (comps[c].h < 1 || comps[c].v < 1 || comps[c].h > 4 || comps[c].v > 4 ||
                    comps[c].tq > 3 || !qt_ok[comps[c].tq]) return 0;
                if (comps[c].h > max_h) max_h = comps[c].h;
                if (comps[c].v > max_v) max_v = comps[c].v;
            }
        } else if (marker == 0xDAu) {
            if (ncomp == 0 || slen < 1u) return 0;
            int ns = seg[0];
            if (ns != ncomp || slen < 1u + (uint32_t)ns * 2u + 3u) return 0;
            for (int s = 0; s < ns; s++) {
                int cid = seg[1u + s * 2u];
                int tdta = seg[2u + s * 2u];
                int found = -1;
                for (int c = 0; c < ncomp; c++) if (comps[c].id == cid) { found = c; break; }
                if (found < 0) return 0;
                comps[found].td = tdta >> 4;
                comps[found].ta = tdta & 15;
                if (comps[found].td > 3 || comps[found].ta > 3 ||
                    !dc_tab[comps[found].td].valid || !ac_tab[comps[found].ta].valid) return 0;
            }
            scan_start = d + pos + len;
            pos += len;
            break;
        }
        pos += len;
    }
    if (!scan_start || scan_start >= d + n || ncomp == 0) return 0;
    uint32_t mcu_w = (uint32_t)max_h * 8u, mcu_h = (uint32_t)max_v * 8u;
    uint32_t mcu_cols = (w + mcu_w - 1u) / mcu_w;
    uint32_t mcu_rows = (h + mcu_h - 1u) / mcu_h;
    if ((uint64_t)w * h > 64ULL * 1024ULL * 1024ULL) return 0;
    for (int c = 0; c < ncomp; c++) {
        comps[c].stride = (int)(mcu_cols * (uint32_t)comps[c].h * 8u);
        comps[c].pw = comps[c].stride;
        comps[c].ph = (int)(mcu_rows * (uint32_t)comps[c].v * 8u);
        comps[c].plane = (uint8_t *)calloc((size_t)comps[c].stride * (size_t)comps[c].ph, 1u);
        if (!comps[c].plane) {
            for (int k = 0; k < c; k++) free(comps[k].plane);
            return 0;
        }
    }
    D3dxJpegBits br;
    memset(&br, 0, sizeof(br));
    br.p = scan_start;
    br.end = d + n;
    int ok = 1;
    uint32_t mcu_index = 0u;
    uint32_t total_mcus = mcu_cols * mcu_rows;
    for (uint32_t my = 0u; my < mcu_rows && ok; my++) {
        for (uint32_t mx = 0u; mx < mcu_cols && ok; mx++) {
            for (int c = 0; c < ncomp && ok; c++) {
                D3dxJpegComp *cc = &comps[c];
                for (int by = 0; by < cc->v && ok; by++) {
                    for (int bx = 0; bx < cc->h && ok; bx++) {
                        float coef[64];
                        if (!d3dx_jpeg_decode_block(&br, &dc_tab[cc->td], &ac_tab[cc->ta],
                                                    qt_nat[cc->tq], cc, coef)) {
                            ok = 0;
                            break;
                        }
                        int px = (int)((mx * (uint32_t)cc->h + (uint32_t)bx) * 8u);
                        int py = (int)((my * (uint32_t)cc->v + (uint32_t)by) * 8u);
                        d3dx_jpeg_idct(coef, cc->plane, cc->stride, cc->pw, cc->ph, px, py);
                    }
                }
            }
            mcu_index++;
            if (restart_interval > 0 && (mcu_index % (uint32_t)restart_interval) == 0u &&
                mcu_index < total_mcus) {
                br.buf = 0u; br.bits = 0; br.hit_marker = 0;
                while (br.p + 1u < br.end) {
                    if (br.p[0] == 0xFFu && br.p[1] >= 0xD0u && br.p[1] <= 0xD7u) {
                        br.p += 2u;
                        break;
                    }
                    br.p++;
                }
                for (int c = 0; c < ncomp; c++) comps[c].pred = 0;
            }
        }
    }
    if (!ok) {
        for (int c = 0; c < ncomp; c++) free(comps[c].plane);
        return 0;
    }
    uint8_t *out = (uint8_t *)malloc((size_t)w * h * 4u);
    if (!out) {
        for (int c = 0; c < ncomp; c++) free(comps[c].plane);
        return 0;
    }
    for (uint32_t y = 0u; y < h; y++) {
        uint8_t *dst = out + (size_t)y * w * 4u;
        for (uint32_t x = 0u; x < w; x++) {
            if (ncomp == 1) {
                int sx = (int)((x * (uint32_t)comps[0].h) / (uint32_t)max_h);
                int sy = (int)((y * (uint32_t)comps[0].v) / (uint32_t)max_v);
                uint8_t g = comps[0].plane[(size_t)sy * comps[0].stride + sx];
                dst[x * 4u + 0u] = g; dst[x * 4u + 1u] = g;
                dst[x * 4u + 2u] = g; dst[x * 4u + 3u] = 255u;
            } else if (ncomp >= 3) {
                int sx0 = (int)((x * (uint32_t)comps[0].h) / (uint32_t)max_h);
                int sy0 = (int)((y * (uint32_t)comps[0].v) / (uint32_t)max_v);
                int sx1 = (int)((x * (uint32_t)comps[1].h) / (uint32_t)max_h);
                int sy1 = (int)((y * (uint32_t)comps[1].v) / (uint32_t)max_v);
                int sx2 = (int)((x * (uint32_t)comps[2].h) / (uint32_t)max_h);
                int sy2 = (int)((y * (uint32_t)comps[2].v) / (uint32_t)max_v);
                float yv = comps[0].plane[(size_t)sy0 * comps[0].stride + sx0];
                float cb = comps[1].plane[(size_t)sy1 * comps[1].stride + sx1] - 128.0f;
                float cr = comps[2].plane[(size_t)sy2 * comps[2].stride + sx2] - 128.0f;
                int r = (int)lrintf(yv + 1.402f * cr);
                int g = (int)lrintf(yv - 0.344136f * cb - 0.714136f * cr);
                int b = (int)lrintf(yv + 1.772f * cb);
                if (r < 0) r = 0; if (r > 255) r = 255;
                if (g < 0) g = 0; if (g > 255) g = 255;
                if (b < 0) b = 0; if (b > 255) b = 255;
                dst[x * 4u + 0u] = (uint8_t)r; dst[x * 4u + 1u] = (uint8_t)g;
                dst[x * 4u + 2u] = (uint8_t)b; dst[x * 4u + 3u] = 255u;
            } else {
                dst[x * 4u + 0u] = 0; dst[x * 4u + 1u] = 0;
                dst[x * 4u + 2u] = 0; dst[x * 4u + 3u] = 255u;
            }
        }
    }
    for (int c = 0; c < ncomp; c++) free(comps[c].plane);
    *rgba_out = out; *w_out = w; *h_out = h;
    return 1;
}

/* ---- DDS / DXT decode --------------------------------------------------- */

static void d3dx_rgb565(uint16_t c, uint8_t *r, uint8_t *g, uint8_t *b) {
    uint32_t rr = (c >> 11) & 0x1Fu;
    uint32_t gg = (c >> 5) & 0x3Fu;
    uint32_t bb = c & 0x1Fu;
    *r = (uint8_t)((rr * 255u) / 31u);
    *g = (uint8_t)((gg * 255u) / 63u);
    *b = (uint8_t)((bb * 255u) / 31u);
}

static void d3dx_dxt_color(const uint8_t *blk, int dxt1, uint8_t out[16][4]) {
    uint16_t c0 = d3dx_rd16le(blk), c1 = d3dx_rd16le(blk + 2u);
    uint8_t r0, g0, b0, r1, g1, b1;
    d3dx_rgb565(c0, &r0, &g0, &b0);
    d3dx_rgb565(c1, &r1, &g1, &b1);
    uint8_t pal[4][4];
    pal[0][0] = r0; pal[0][1] = g0; pal[0][2] = b0; pal[0][3] = 255;
    pal[1][0] = r1; pal[1][1] = g1; pal[1][2] = b1; pal[1][3] = 255;
    if (!dxt1 || c0 > c1) {
        pal[2][0] = (uint8_t)((2u * r0 + r1) / 3u);
        pal[2][1] = (uint8_t)((2u * g0 + g1) / 3u);
        pal[2][2] = (uint8_t)((2u * b0 + b1) / 3u);
        pal[2][3] = 255;
        pal[3][0] = (uint8_t)((r0 + 2u * r1) / 3u);
        pal[3][1] = (uint8_t)((g0 + 2u * g1) / 3u);
        pal[3][2] = (uint8_t)((b0 + 2u * b1) / 3u);
        pal[3][3] = 255;
    } else {
        pal[2][0] = (uint8_t)((r0 + r1) / 2u);
        pal[2][1] = (uint8_t)((g0 + g1) / 2u);
        pal[2][2] = (uint8_t)((b0 + b1) / 2u);
        pal[2][3] = 255;
        pal[3][0] = 0; pal[3][1] = 0; pal[3][2] = 0; pal[3][3] = 0;
    }
    uint32_t bits = d3dx_rd32le(blk + 4u);
    for (int i = 0; i < 16; i++) {
        int idx = (int)((bits >> (i * 2)) & 3u);
        memcpy(out[i], pal[idx], 4u);
    }
}

static void d3dx_dxt3_alpha(const uint8_t *blk, uint8_t out[16][4]) {
    uint64_t bits = 0;
    for (int i = 0; i < 8; i++) bits |= ((uint64_t)blk[i]) << (i * 8);
    for (int i = 0; i < 16; i++) out[i][3] = (uint8_t)(((bits >> (i * 4)) & 0xFu) * 17u);
}

static void d3dx_dxt5_alpha(const uint8_t *blk, uint8_t out[16][4]) {
    uint8_t a0 = blk[0], a1 = blk[1];
    uint8_t pal[8];
    pal[0] = a0; pal[1] = a1;
    if (a0 > a1) {
        for (int i = 1; i <= 6; i++) pal[i + 1] = (uint8_t)(((7 - i) * a0 + i * a1) / 7);
    } else {
        for (int i = 1; i <= 4; i++) pal[i + 1] = (uint8_t)(((5 - i) * a0 + i * a1) / 5);
        pal[6] = 0; pal[7] = 255;
    }
    uint64_t bits = 0;
    for (int i = 0; i < 6; i++) bits |= ((uint64_t)blk[2 + i]) << (i * 8);
    for (int i = 0; i < 16; i++) out[i][3] = pal[(bits >> (i * 3)) & 7u];
}

static int d3dx_decode_dxt(const uint8_t *src, uint32_t src_size, uint32_t w, uint32_t h,
                           uint32_t fmt, uint8_t *rgba) {
    uint32_t bw = (w + 3u) >> 2, bh = (h + 3u) >> 2;
    int block = (fmt == D3DX_FMT_DXT1) ? 8 : 16;
    if ((uint64_t)bw * bh * (uint32_t)block > src_size) return 0;
    for (uint32_t by = 0u; by < bh; by++) {
        for (uint32_t bx = 0u; bx < bw; bx++) {
            const uint8_t *blk = src + ((size_t)by * bw + bx) * (size_t)block;
            uint8_t px[16][4];
            if (fmt == D3DX_FMT_DXT1) {
                d3dx_dxt_color(blk, 1, px);
            } else {
                d3dx_dxt_color(blk + 8u, 0, px);
                if (fmt == D3DX_FMT_DXT3 || fmt == 0x32545844u) d3dx_dxt3_alpha(blk, px);
                else d3dx_dxt5_alpha(blk, px);
            }
            for (int i = 0; i < 16; i++) {
                uint32_t x = bx * 4u + (uint32_t)(i & 3);
                uint32_t y = by * 4u + (uint32_t)(i >> 2);
                if (x >= w || y >= h) continue;
                memcpy(rgba + ((size_t)y * w + x) * 4u, px[i], 4u);
            }
        }
    }
    return 1;
}

static uint32_t d3dx_dds_level_bytes(uint32_t w, uint32_t h, uint32_t fmt) {
    if (w == 0u) w = 1u;
    if (h == 0u) h = 1u;
    if (fmt == D3DX_FMT_DXT1) return ((w + 3u) >> 2) * ((h + 3u) >> 2) * 8u;
    if (fmt == D3DX_FMT_DXT3 || fmt == D3DX_FMT_DXT5 ||
        fmt == 0x32545844u || fmt == 0x34545844u) {
        return ((w + 3u) >> 2) * ((h + 3u) >> 2) * 16u;
    }
    uint32_t bpp = (fmt == 20u) ? 3u : ((fmt == 23u) ? 2u : 4u);
    return ((w * bpp + 3u) & ~3u) * h;
}

/* Decodes one face/mip level of a DDS image (cubemaps store all mip levels of
 * each face contiguously, then the next face). */
static int d3dx_decode_dds_face(const uint8_t *d, uint32_t n, uint32_t face,
                                uint32_t level, uint8_t **rgba_out,
                                uint32_t *w_out, uint32_t *h_out) {
    TmnfD3dxImageInfo info;
    if (!d3dx_dds_info(d, n, &info)) return 0;
    uint32_t full_w = info.width, full_h = info.height;
    uint32_t mips = info.mip_levels ? info.mip_levels : 1u;
    if (mips > 16u) mips = 16u;
    uint32_t caps2 = d3dx_rd32le(d + 112u);
    int is_cube = (caps2 & 0x200u) != 0u;
    if (!is_cube) face = 0u;
    else if (face > 5u) face = 0u;
    if (level >= mips) level = 0u;
    uint64_t face_size = 0u;
    for (uint32_t m = 0u; m < mips; m++) {
        uint32_t mw = full_w >> m; if (mw == 0u) mw = 1u;
        uint32_t mh = full_h >> m; if (mh == 0u) mh = 1u;
        face_size += (uint64_t)d3dx_dds_level_bytes(mw, mh, info.format);
    }
    uint64_t off = 128u;
    if (is_cube) off += (uint64_t)face * face_size;
    for (uint32_t m = 0u; m < level; m++) {
        uint32_t mw = full_w >> m; if (mw == 0u) mw = 1u;
        uint32_t mh = full_h >> m; if (mh == 0u) mh = 1u;
        off += (uint64_t)d3dx_dds_level_bytes(mw, mh, info.format);
    }
    if (off >= (uint64_t)n) return 0;
    uint32_t w = full_w >> level; if (w == 0u) w = 1u;
    uint32_t h = full_h >> level; if (h == 0u) h = 1u;
    if ((uint64_t)w * h > 64ULL * 1024ULL * 1024ULL) return 0;
    const uint8_t *src = d + (uint32_t)off;
    uint32_t src_size = n - (uint32_t)off;
    uint8_t *out = (uint8_t *)malloc((size_t)w * h * 4u);
    if (!out) return 0;
    uint32_t rmask = d3dx_rd32le(d + 92u), gmask = d3dx_rd32le(d + 96u);
    uint32_t bmask = d3dx_rd32le(d + 100u), amask = d3dx_rd32le(d + 104u);
    int ok = 1;
    if (info.format == D3DX_FMT_DXT1 || info.format == D3DX_FMT_DXT3 || info.format == D3DX_FMT_DXT5 ||
        info.format == 0x32545844u || info.format == 0x34545844u) {
        ok = d3dx_decode_dxt(src, src_size, w, h, info.format, out);
    } else if (info.format == 20u) {
        uint32_t stride = ((w * 3u + 3u) & ~3u);
        if ((uint64_t)stride * h > src_size) ok = 0;
        else for (uint32_t y = 0u; y < h; y++) {
            const uint8_t *row = src + (size_t)y * stride;
            uint8_t *dst = out + (size_t)y * w * 4u;
            for (uint32_t x = 0u; x < w; x++) {
                dst[x * 4u + 0u] = row[x * 3u + 2u];
                dst[x * 4u + 1u] = row[x * 3u + 1u];
                dst[x * 4u + 2u] = row[x * 3u + 0u];
                dst[x * 4u + 3u] = 255u;
            }
        }
    } else if (info.format == 23u) {
        uint32_t stride = ((w * 2u + 3u) & ~3u);
        if ((uint64_t)stride * h > src_size) ok = 0;
        else for (uint32_t y = 0u; y < h; y++) {
            const uint8_t *row = src + (size_t)y * stride;
            uint8_t *dst = out + (size_t)y * w * 4u;
            for (uint32_t x = 0u; x < w; x++) {
                uint16_t v = d3dx_rd16le(row + x * 2u);
                uint32_t rr = (v >> 11) & 0x1Fu, gg = (v >> 5) & 0x3Fu, bb = v & 0x1Fu;
                dst[x * 4u + 0u] = (uint8_t)((rr * 255u) / 31u);
                dst[x * 4u + 1u] = (uint8_t)((gg * 255u) / 63u);
                dst[x * 4u + 2u] = (uint8_t)((bb * 255u) / 31u);
                dst[x * 4u + 3u] = 255u;
            }
        }
    } else {
        uint32_t stride = w * 4u;
        if ((uint64_t)stride * h > src_size) ok = 0;
        int rshift = 0, gshift = 0, bshift = 0, ashift = 0;
        while (rshift < 32 && ((rmask >> rshift) & 1u) == 0u) rshift++;
        while (gshift < 32 && ((gmask >> gshift) & 1u) == 0u) gshift++;
        while (bshift < 32 && ((bmask >> bshift) & 1u) == 0u) bshift++;
        while (ashift < 32 && ((amask >> ashift) & 1u) == 0u) ashift++;
        int rbits = 0, gbits = 0, bbits = 0, abits = 0;
        while (rshift + rbits < 32 && ((rmask >> (rshift + rbits)) & 1u)) rbits++;
        while (gshift + gbits < 32 && ((gmask >> (gshift + gbits)) & 1u)) gbits++;
        while (bshift + bbits < 32 && ((bmask >> (bshift + bbits)) & 1u)) bbits++;
        while (ashift + abits < 32 && ((amask >> (ashift + abits)) & 1u)) abits++;
        if (rbits == 0) { rshift = 16; rbits = 8; rmask = 0x00FF0000u; }
        if (gbits == 0) { gshift = 8; gbits = 8; gmask = 0x0000FF00u; }
        if (bbits == 0) { bshift = 0; bbits = 8; bmask = 0x000000FFu; }
        if (ok) for (uint32_t y = 0u; y < h; y++) {
            const uint8_t *row = src + (size_t)y * w * 4u;
            uint8_t *dst = out + (size_t)y * w * 4u;
            for (uint32_t x = 0u; x < w; x++) {
                uint32_t v = d3dx_rd32le(row + x * 4u);
                uint32_t r = (v & rmask) >> rshift;
                uint32_t g = (v & gmask) >> gshift;
                uint32_t b = (v & bmask) >> bshift;
                uint32_t a = abits ? ((v & amask) >> ashift) : 255u;
                if (rbits > 0 && rbits < 8) r = (r * 255u) / ((1u << rbits) - 1u);
                if (gbits > 0 && gbits < 8) g = (g * 255u) / ((1u << gbits) - 1u);
                if (bbits > 0 && bbits < 8) b = (b * 255u) / ((1u << bbits) - 1u);
                if (abits > 0 && abits < 8) a = (a * 255u) / ((1u << abits) - 1u);
                dst[x * 4u + 0u] = (uint8_t)r; dst[x * 4u + 1u] = (uint8_t)g;
                dst[x * 4u + 2u] = (uint8_t)b; dst[x * 4u + 3u] = (uint8_t)a;
            }
        }
    }
    if (!ok) { free(out); return 0; }
    *rgba_out = out; *w_out = w; *h_out = h;
    return 1;
}

static void d3dx_tga_color_to_rgba(const uint8_t *p, uint32_t bits, uint32_t alpha_bits,
                                   uint8_t out[4]) {
    if (bits == 32u) {
        out[0] = p[2]; out[1] = p[1]; out[2] = p[0];
        out[3] = alpha_bits ? p[3] : 255u;
    } else if (bits == 24u) {
        out[0] = p[2]; out[1] = p[1]; out[2] = p[0]; out[3] = 255u;
    } else if (bits == 16u || bits == 15u) {
        uint32_t v = (uint32_t)p[0] | ((uint32_t)p[1] << 8);
        uint32_t b = v & 0x1Fu, g = (v >> 5) & 0x1Fu, r = (v >> 10) & 0x1Fu;
        out[0] = (uint8_t)((r * 255u) / 31u);
        out[1] = (uint8_t)((g * 255u) / 31u);
        out[2] = (uint8_t)((b * 255u) / 31u);
        out[3] = (bits == 16u && alpha_bits == 1u) ? (((v >> 15) & 1u) ? 255u : 0u) : 255u;
    } else {
        out[0] = p[0]; out[1] = p[0]; out[2] = p[0]; out[3] = 255u;
    }
}

static int d3dx_tga_decode_one(const uint8_t *p, const D3dxTgaHeader *h,
                               const uint8_t *pal, uint32_t pal_entry_bytes,
                               uint8_t out[4]) {
    uint32_t alpha_bits = h->descriptor & 0x0Fu;
    if (h->is_cmap) {
        uint32_t idx = (h->pixel_bits == 16u) ? (uint32_t)d3dx_rd16le(p) : p[0];
        if (idx < h->cmap_first || idx - h->cmap_first >= h->cmap_len) return 0;
        const uint8_t *pe = pal + (size_t)(idx - h->cmap_first) * pal_entry_bytes;
        uint32_t pe_alpha = (h->cmap_entry_bits == 32u && alpha_bits != 0u) ? 8u : 0u;
        d3dx_tga_color_to_rgba(pe, h->cmap_entry_bits, pe_alpha, out);
    } else if (h->is_gray) {
        d3dx_tga_color_to_rgba(p, 8u, 0u, out);
    } else {
        d3dx_tga_color_to_rgba(p, h->pixel_bits, alpha_bits, out);
    }
    return 1;
}

static void d3dx_tga_store(uint8_t *out, const D3dxTgaHeader *h, uint32_t pos,
                           const uint8_t rgba[4]) {
    uint32_t x = pos % h->width;
    uint32_t y = pos / h->width;
    uint32_t dx = (h->descriptor & 0x10u) ? (h->width - 1u - x) : x;
    uint32_t dy = (h->descriptor & 0x20u) ? y : (h->height - 1u - y);
    memcpy(out + ((size_t)dy * h->width + dx) * 4u, rgba, 4u);
}

static int d3dx_decode_tga(const uint8_t *d, uint32_t n, uint8_t **rgba_out,
                           uint32_t *w_out, uint32_t *h_out) {
    D3dxTgaHeader h;
    if (!d3dx_tga_parse(d, n, &h)) return 0;
    uint32_t bpp = (h.pixel_bits + 7u) / 8u;
    uint32_t pal_entry_bytes = (h.cmap_entry_bits + 7u) / 8u;
    const uint8_t *pal = (h.cmap_type == 1u && h.cmap_len > 0u) ? (d + h.cmap_off) : NULL;
    uint64_t total = (uint64_t)h.width * (uint64_t)h.height;
    uint8_t *out = (uint8_t *)malloc((size_t)total * 4u);
    if (!out) return 0;
    uint8_t pix[4];
    if (!h.is_rle) {
        for (uint64_t i = 0u; i < total; i++) {
            const uint8_t *p = d + h.data_off + (size_t)i * bpp;
            if (pal) {
                if (!d3dx_tga_decode_one(p, &h, pal, pal_entry_bytes, pix)) { free(out); return 0; }
            } else if (!d3dx_tga_decode_one(p, &h, NULL, pal_entry_bytes, pix)) {
                free(out); return 0;
            }
            d3dx_tga_store(out, &h, (uint32_t)i, pix);
        }
    } else {
        uint32_t off = h.data_off;
        uint64_t pos = 0u;
        while (pos < total) {
            if (off >= n) { free(out); return 0; }
            uint8_t pkt = d[off++];
            uint32_t count = (uint32_t)(pkt & 0x7Fu) + 1u;
            if (pos + count > total) { free(out); return 0; }
            if (pkt & 0x80u) {
                if ((uint64_t)off + bpp > (uint64_t)n) { free(out); return 0; }
                const uint8_t *p = d + off;
                off += bpp;
                if (!d3dx_tga_decode_one(p, &h, pal, pal_entry_bytes, pix)) { free(out); return 0; }
                for (uint32_t k = 0u; k < count; k++) d3dx_tga_store(out, &h, (uint32_t)pos++, pix);
            } else {
                if ((uint64_t)off + (uint64_t)count * bpp > (uint64_t)n) { free(out); return 0; }
                for (uint32_t k = 0u; k < count; k++) {
                    const uint8_t *p = d + off;
                    off += bpp;
                    if (!d3dx_tga_decode_one(p, &h, pal, pal_entry_bytes, pix)) { free(out); return 0; }
                    d3dx_tga_store(out, &h, (uint32_t)pos++, pix);
                }
            }
        }
    }
    *rgba_out = out;
    *w_out = h.width;
    *h_out = h.height;
    return 1;
}

int tmnf_d3dx_decode_image(const void *data, uint32_t size, uint8_t **rgba,
                           uint32_t *width, uint32_t *height) {
    if (!data || size < 4u || !rgba || !width || !height) return 0;
    const uint8_t *d = (const uint8_t *)data;
    if (d3dx_png_info(d, size, &(TmnfD3dxImageInfo){0})) return d3dx_decode_png(d, size, rgba, width, height);
    if (d3dx_bmp_info(d, size, &(TmnfD3dxImageInfo){0})) return d3dx_decode_bmp(d, size, rgba, width, height);
    if (d3dx_jpg_info(d, size, &(TmnfD3dxImageInfo){0})) return d3dx_decode_jpg(d, size, rgba, width, height);
    if (d3dx_dds_info(d, size, &(TmnfD3dxImageInfo){0})) return d3dx_decode_dds_face(d, size, 0u, 0u, rgba, width, height);
    if (d3dx_tga_info(d, size, &(TmnfD3dxImageInfo){0})) return d3dx_decode_tga(d, size, rgba, width, height);
    return 0;
}

/* Decodes an image file for a destination surface: for DDS cubemaps and mip
 * chains the face/level comes from the surface's cube container and mip
 * level, so each face gets its own pixels instead of face 0 of level 0. */
static int d3dx_decode_image_for_surface(uint32_t surf, const void *data, uint32_t size,
                                         uint8_t **rgba, uint32_t *width, uint32_t *height) {
    if (!data || size < 4u) return 0;
    const uint8_t *d = (const uint8_t *)data;
    if (d3dx_dds_info(d, size, &(TmnfD3dxImageInfo){0})) {
        uint32_t face = 0u, level = 0u;
        (void)tmnf_d3d9_get_surface_cube_info(surf, &face, &level);
        return d3dx_decode_dds_face(d, size, face, level, rgba, width, height);
    }
    return tmnf_d3dx_decode_image(data, size, rgba, width, height);
}

/* ---- Image encoders ----------------------------------------------------- */

static int d3dx_encode_png(const uint8_t *rgba, uint32_t w, uint32_t h,
                           uint8_t **out, uint32_t *out_size) {
    size_t raw_size = (size_t)(w * 4u + 1u) * h;
    uint8_t *raw = (uint8_t *)malloc(raw_size);
    if (!raw) return 0;
    for (uint32_t y = 0u; y < h; y++) {
        raw[(size_t)y * (w * 4u + 1u)] = 0;
        memcpy(raw + (size_t)y * (w * 4u + 1u) + 1u,
               rgba + (size_t)y * w * 4u, (size_t)w * 4u);
    }
    uLongf comp_cap = compressBound((uLong)raw_size);
    uint8_t *comp = (uint8_t *)malloc(comp_cap);
    if (!comp) { free(raw); return 0; }
    if (compress2(comp, &comp_cap, raw, (uLong)raw_size, Z_DEFAULT_COMPRESSION) != Z_OK) {
        free(raw); free(comp); return 0;
    }
    free(raw);
    size_t total = 8u + 25u + 12u + (size_t)comp_cap + 12u;
    uint8_t *png = (uint8_t *)malloc(total);
    if (!png) { free(comp); return 0; }
    static const uint8_t sig[8] = { 0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A };
    memcpy(png, sig, 8u);
    size_t pos = 8u;
    d3dx_wr32be(png + pos, 13u); pos += 4u;
    memcpy(png + pos, "IHDR", 4u); pos += 4u;
    d3dx_wr32be(png + pos, w); d3dx_wr32be(png + pos + 4u, h);
    png[pos + 8u] = 8u; png[pos + 9u] = 6u; png[pos + 10u] = 0u;
    png[pos + 11u] = 0u; png[pos + 12u] = 0u; pos += 13u;
    d3dx_wr32be(png + pos, (uint32_t)crc32(0L, png + pos - 17u, 17u)); pos += 4u;
    d3dx_wr32be(png + pos, (uint32_t)comp_cap); pos += 4u;
    memcpy(png + pos, "IDAT", 4u); pos += 4u;
    memcpy(png + pos, comp, (size_t)comp_cap);
    d3dx_wr32be(png + pos + (size_t)comp_cap, (uint32_t)crc32(0L, png + pos - 4u, (uInt)comp_cap + 4u));
    pos += (size_t)comp_cap + 4u;
    d3dx_wr32be(png + pos, 0u); pos += 4u;
    memcpy(png + pos, "IEND", 4u); pos += 4u;
    d3dx_wr32be(png + pos, (uint32_t)crc32(0L, png + pos - 4u, 4u)); pos += 4u;
    free(comp);
    *out = png; *out_size = (uint32_t)pos;
    return 1;
}

static int d3dx_encode_bmp(const uint8_t *rgba, uint32_t w, uint32_t h,
                           uint8_t **out, uint32_t *out_size) {
    uint32_t stride = ((w * 3u + 3u) / 4u) * 4u;
    size_t total = 54u + (size_t)stride * h;
    uint8_t *bmp = (uint8_t *)calloc(1u, total);
    if (!bmp) return 0;
    bmp[0] = 'B'; bmp[1] = 'M';
    d3dx_wr32le(bmp + 2u, (uint32_t)total);
    d3dx_wr32le(bmp + 10u, 54u);
    d3dx_wr32le(bmp + 14u, 40u);
    d3dx_wr32le(bmp + 18u, w);
    d3dx_wr32le(bmp + 22u, h);
    bmp[26] = 1; bmp[27] = 0;
    bmp[28] = 24; bmp[29] = 0;
    d3dx_wr32le(bmp + 34u, (uint32_t)(stride * h));
    for (uint32_t y = 0u; y < h; y++) {
        const uint8_t *src = rgba + (size_t)(h - 1u - y) * w * 4u;
        uint8_t *dst = bmp + 54u + (size_t)y * stride;
        for (uint32_t x = 0u; x < w; x++) {
            dst[x * 3u + 0u] = src[x * 4u + 2u];
            dst[x * 3u + 1u] = src[x * 4u + 1u];
            dst[x * 3u + 2u] = src[x * 4u + 0u];
        }
    }
    *out = bmp; *out_size = (uint32_t)total;
    return 1;
}

static int d3dx_encode_dds(const uint8_t *rgba, uint32_t w, uint32_t h,
                           uint8_t **out, uint32_t *out_size) {
    size_t total = 128u + (size_t)w * h * 4u;
    uint8_t *dds = (uint8_t *)calloc(1u, total);
    if (!dds) return 0;
    memcpy(dds, "DDS ", 4u);
    d3dx_wr32le(dds + 4u, 124u);
    d3dx_wr32le(dds + 8u, 0x000A1007u);
    d3dx_wr32le(dds + 12u, h);
    d3dx_wr32le(dds + 16u, w);
    d3dx_wr32le(dds + 20u, w * 4u);
    d3dx_wr32le(dds + 28u, 1u);
    d3dx_wr32le(dds + 76u, 32u);
    d3dx_wr32le(dds + 80u, 0x41u);
    d3dx_wr32le(dds + 84u, 0u);
    d3dx_wr32le(dds + 88u, 32u);
    d3dx_wr32le(dds + 92u, 0x00FF0000u);
    d3dx_wr32le(dds + 96u, 0x0000FF00u);
    d3dx_wr32le(dds + 100u, 0x000000FFu);
    d3dx_wr32le(dds + 104u, 0xFF000000u);
    d3dx_wr32le(dds + 108u, 0x1000u);
    uint8_t *dst = dds + 128u;
    for (uint32_t i = 0u; i < w * h; i++) {
        dst[i * 4u + 0u] = rgba[i * 4u + 2u];
        dst[i * 4u + 1u] = rgba[i * 4u + 1u];
        dst[i * 4u + 2u] = rgba[i * 4u + 0u];
        dst[i * 4u + 3u] = rgba[i * 4u + 3u];
    }
    *out = dds; *out_size = (uint32_t)total;
    return 1;
}

int tmnf_d3dx_encode_image(const uint8_t *rgba, uint32_t width, uint32_t height,
                           uint32_t file_format, uint8_t **out, uint32_t *out_size) {
    if (!rgba || width == 0u || height == 0u || !out || !out_size) return 0;
    if ((uint64_t)width * height > 64ULL * 1024ULL * 1024ULL) return 0;
    *out = NULL; *out_size = 0u;
    if (file_format == 0u) return d3dx_encode_bmp(rgba, width, height, out, out_size);
    if (file_format == 2u) return d3dx_encode_png(rgba, width, height, out, out_size);
    if (file_format == 3u) return d3dx_encode_dds(rgba, width, height, out, out_size);
    return 0;
}

/* ---- Surface pixel conversion and blitting ------------------------------ */

static uint32_t d3dx_fmt_bpp(uint32_t fmt) {
    switch (fmt) {
        case 20u: return 3u;
        case 23u: case 24u: case 25u: case 26u: case 51u: case 60u: case 61u: case 70u:
        case 81u: case 111u: case 117u: return 2u;
        case 28u: case 50u: return 1u;
        case D3DX_FMT_DXT1: return 0u;
        case D3DX_FMT_DXT3: case D3DX_FMT_DXT5: return 0u;
        case 0x32545844u: case 0x34545844u: case 0x32495441u: return 0u;
        default: return 4u;
    }
}

static int d3dx_fmt_is_block(uint32_t fmt) {
    return fmt == D3DX_FMT_DXT1 || fmt == D3DX_FMT_DXT3 || fmt == D3DX_FMT_DXT5 ||
           fmt == 0x32545844u || fmt == 0x34545844u || fmt == 0x32495441u;
}

static void d3dx_decode_ati2_pixels(const uint8_t *src, uint32_t pitch, uint32_t w, uint32_t h,
                                    uint8_t *rgba) {
    uint32_t bw = (w + 3u) >> 2, bh = (h + 3u) >> 2;
    for (uint32_t by = 0u; by < bh; by++) {
        const uint8_t *row = src + (size_t)by * pitch;
        for (uint32_t bx = 0u; bx < bw; bx++) {
            const uint8_t *blk = row + (size_t)bx * 16u;
            uint8_t palx[8], paly[8];
            uint32_t ix[16], iy[16];
            uint8_t a0 = blk[0], a1 = blk[1];
            palx[0] = a0; palx[1] = a1;
            if (a0 > a1) {
                for (int i = 1; i <= 6; i++) palx[i + 1] = (uint8_t)(((7 - i) * a0 + i * a1) / 7);
            } else {
                for (int i = 1; i <= 4; i++) palx[i + 1] = (uint8_t)(((5 - i) * a0 + i * a1) / 5);
                palx[6] = 0; palx[7] = 255;
            }
            uint32_t xlo = (uint32_t)blk[2] | ((uint32_t)blk[3] << 8) | ((uint32_t)blk[4] << 16);
            uint32_t xhi = (uint32_t)blk[5] | ((uint32_t)blk[6] << 8) | ((uint32_t)blk[7] << 16);
            uint8_t b0 = blk[8], b1 = blk[9];
            paly[0] = b0; paly[1] = b1;
            if (b0 > b1) {
                for (int i = 1; i <= 6; i++) paly[i + 1] = (uint8_t)(((7 - i) * b0 + i * b1) / 7);
            } else {
                for (int i = 1; i <= 4; i++) paly[i + 1] = (uint8_t)(((5 - i) * b0 + i * b1) / 5);
                paly[6] = 0; paly[7] = 255;
            }
            uint32_t ylo = (uint32_t)blk[10] | ((uint32_t)blk[11] << 8) | ((uint32_t)blk[12] << 16);
            uint32_t yhi = (uint32_t)blk[13] | ((uint32_t)blk[14] << 8) | ((uint32_t)blk[15] << 16);
            for (int i = 0; i < 16; i++) {
                ix[i] = (i < 8) ? ((xlo >> (i * 3)) & 7u) : ((xhi >> ((i - 8) * 3)) & 7u);
                iy[i] = (i < 8) ? ((ylo >> (i * 3)) & 7u) : ((yhi >> ((i - 8) * 3)) & 7u);
            }
            for (uint32_t py = 0u; py < 4u; py++) {
                uint32_t y = by * 4u + py;
                if (y >= h) break;
                for (uint32_t px = 0u; px < 4u; px++) {
                    uint32_t x = bx * 4u + px;
                    if (x >= w) break;
                    int k = (int)(py * 4u + px);
                    uint8_t u = palx[ix[k]], v = paly[iy[k]];
                    float nx = (float)u / 127.5f - 1.0f;
                    float ny = (float)v / 127.5f - 1.0f;
                    float nz2 = 1.0f - nx * nx - ny * ny;
                    float nz = nz2 > 0.0f ? sqrtf(nz2) : 0.0f;
                    uint8_t *d = rgba + ((size_t)y * w + x) * 4u;
                    d[0] = u; d[1] = v;
                    d[2] = (uint8_t)((nz * 0.5f + 0.5f) * 255.0f + 0.5f);
                    d[3] = 255u;
                }
            }
        }
    }
}

static int d3dx_decode_pixels(const uint8_t *src, uint32_t pitch, uint32_t w, uint32_t h,
                              uint32_t fmt, const uint8_t *pal, uint8_t *rgba) {
    if (!src || !rgba || w == 0u || h == 0u) return 0;
    if (d3dx_fmt_is_block(fmt)) {
        if (fmt == 0x32495441u) {
            uint32_t bpr = ((w + 3u) >> 2) * 16u;
            if (pitch < bpr) pitch = bpr;
            d3dx_decode_ati2_pixels(src, pitch, w, h, rgba);
            return 1;
        }
        uint32_t m = (fmt == D3DX_FMT_DXT1) ? D3DX_FMT_DXT1 :
                     (fmt == D3DX_FMT_DXT3 || fmt == 0x32545844u) ? D3DX_FMT_DXT3 : D3DX_FMT_DXT5;
        uint32_t bs = (m == D3DX_FMT_DXT1) ? 8u : 16u;
        uint32_t bw = (w + 3u) >> 2, bh = (h + 3u) >> 2;
        uint32_t bpr = bw * bs;
        if (pitch < bpr) pitch = bpr;
        for (uint32_t by = 0u; by < bh; by++) {
            const uint8_t *row = src + (size_t)by * pitch;
            for (uint32_t bx = 0u; bx < bw; bx++) {
                const uint8_t *blk = row + (size_t)bx * bs;
                uint8_t px[16][4];
                if (m == D3DX_FMT_DXT1) {
                    d3dx_dxt_color(blk, 1, px);
                } else {
                    d3dx_dxt_color(blk + 8u, 0, px);
                    if (m == D3DX_FMT_DXT3) d3dx_dxt3_alpha(blk, px);
                    else d3dx_dxt5_alpha(blk, px);
                }
                for (int i = 0; i < 16; i++) {
                    uint32_t x = bx * 4u + (uint32_t)(i & 3);
                    uint32_t y = by * 4u + (uint32_t)(i >> 2);
                    if (x >= w || y >= h) continue;
                    memcpy(rgba + ((size_t)y * w + x) * 4u, px[i], 4u);
                }
            }
        }
        return 1;
    }
    uint32_t bpp = d3dx_fmt_bpp(fmt);
    if (bpp == 0u) bpp = 4u;
    for (uint32_t y = 0u; y < h; y++) {
        const uint8_t *row = src + (size_t)y * pitch;
        uint8_t *dst = rgba + (size_t)y * w * 4u;
        for (uint32_t x = 0u; x < w; x++) {
            uint8_t r = 0, g = 0, b = 0, a = 255;
            if (fmt == 20u) {
                b = row[x * 3u + 0u]; g = row[x * 3u + 1u]; r = row[x * 3u + 2u];
            } else if (fmt == 21u || fmt == 22u) {
                b = row[x * 4u + 0u]; g = row[x * 4u + 1u]; r = row[x * 4u + 2u];
                a = (fmt == 22u) ? 255u : row[x * 4u + 3u];
            } else if (fmt == 32u || fmt == 33u) {
                r = row[x * 4u + 0u]; g = row[x * 4u + 1u]; b = row[x * 4u + 2u];
                a = (fmt == 33u) ? 255u : row[x * 4u + 3u];
            } else if (fmt == 23u) {
                uint16_t v = d3dx_rd16le(row + x * 2u);
                uint32_t rr = (v >> 11) & 0x1Fu, gg = (v >> 5) & 0x3Fu, bb = v & 0x1Fu;
                r = (uint8_t)((rr * 255u) / 31u);
                g = (uint8_t)((gg * 255u) / 63u);
                b = (uint8_t)((bb * 255u) / 31u);
            } else if (fmt == 24u || fmt == 25u || fmt == 26u || fmt == 51u) {
                uint16_t v = d3dx_rd16le(row + x * 2u);
                if (fmt == 26u) {
                    a = (uint8_t)(((v >> 12) & 0xFu) * 17u);
                    r = (uint8_t)(((v >> 8) & 0xFu) * 17u);
                    g = (uint8_t)(((v >> 4) & 0xFu) * 17u);
                    b = (uint8_t)((v & 0xFu) * 17u);
                } else if (fmt == 51u) {
                    uint8_t l = row[x * 2u];
                    r = g = b = l;
                    a = row[x * 2u + 1u];
                } else {
                    uint32_t rr = (v >> 10) & 0x1Fu, gg = (v >> 5) & 0x1Fu, bb = v & 0x1Fu;
                    r = (uint8_t)((rr * 255u) / 31u);
                    g = (uint8_t)((gg * 255u) / 31u);
                    b = (uint8_t)((bb * 255u) / 31u);
                    if (fmt == 25u) a = ((v >> 15) & 1u) ? 255u : 0u;
                }
            } else if (fmt == 28u) {
                r = g = b = 255u; a = row[x];
            } else if (fmt == 50u) {
                uint8_t l = row[x];
                r = g = b = l; a = 255u;
            } else if (fmt == 81u) {
                uint8_t l = row[x * 2u + 1u];
                r = g = b = l; a = 255u;
            } else if ((fmt == 41u || fmt == 42u) && pal) {
                uint32_t idx = row[x];
                b = pal[idx * 4u + 0u]; g = pal[idx * 4u + 1u];
                r = pal[idx * 4u + 2u]; a = pal[idx * 4u + 3u];
            } else if (fmt == 31u || fmt == 35u) {
                uint32_t v = (uint32_t)row[x * 4u] | ((uint32_t)row[x * 4u + 1u] << 8) |
                             ((uint32_t)row[x * 4u + 2u] << 16) | ((uint32_t)row[x * 4u + 3u] << 24);
                uint8_t c0 = (uint8_t)(((v & 0x3FFu) * 255u) / 1023u);
                uint8_t c1 = (uint8_t)((((v >> 10) & 0x3FFu) * 255u) / 1023u);
                uint8_t c2 = (uint8_t)((((v >> 20) & 0x3FFu) * 255u) / 1023u);
                a = (uint8_t)(((v >> 30) & 3u) * 85u);
                if (fmt == 31u) { r = c0; g = c1; b = c2; }
                else { r = c2; g = c1; b = c0; }
            } else if (fmt == 34u) {
                r = row[x * 4u + 1u]; g = row[x * 4u + 3u]; b = 0u; a = 255u;
            } else if (fmt == 60u || fmt == 117u) {
                int u = (int)(int8_t)row[x * 2u] + 128;
                int v = (int)(int8_t)row[x * 2u + 1u] + 128;
                r = (uint8_t)(u < 0 ? 0 : (u > 255 ? 255 : u));
                g = (uint8_t)(v < 0 ? 0 : (v > 255 ? 255 : v));
                b = 255u; a = 255u;
            } else if (fmt == 62u) {
                int u = (int)(int8_t)row[x * 4u + 0u] + 128;
                int v = (int)(int8_t)row[x * 4u + 1u] + 128;
                r = (uint8_t)(u < 0 ? 0 : (u > 255 ? 255 : u));
                g = (uint8_t)(v < 0 ? 0 : (v > 255 ? 255 : v));
                b = row[x * 4u + 2u]; a = 255u;
            } else if (fmt == 63u) {
                for (int k = 0; k < 4; k++) {
                    int v = (int)(int8_t)row[x * 4u + (uint32_t)k] + 128;
                    uint8_t cv = (uint8_t)(v < 0 ? 0 : (v > 255 ? 255 : v));
                    if (k == 0) r = cv; else if (k == 1) g = cv;
                    else if (k == 2) b = cv; else a = cv;
                }
            } else if (fmt == 64u) {
                int16_t u = (int16_t)d3dx_rd16le(row + x * 4u);
                int16_t v = (int16_t)d3dx_rd16le(row + x * 4u + 2u);
                int ru = (int)(u / 256) + 128, rv = (int)(v / 256) + 128;
                r = (uint8_t)(ru < 0 ? 0 : (ru > 255 ? 255 : ru));
                g = (uint8_t)(rv < 0 ? 0 : (rv > 255 ? 255 : rv));
                b = 255u; a = 255u;
            } else if (fmt == 75u || fmt == 77u) {
                uint8_t d = row[x * 4u + 2u];
                r = g = b = d; a = 255u;
            } else {
                b = row[x * bpp + 0u]; g = row[x * bpp + 1u];
                r = row[x * bpp + 2u];
                a = (bpp == 4u) ? row[x * bpp + 3u] : 255u;
            }
            dst[x * 4u + 0u] = r; dst[x * 4u + 1u] = g;
            dst[x * 4u + 2u] = b; dst[x * 4u + 3u] = a;
        }
    }
    return 1;
}

static void d3dx_scale_rgba(const uint8_t *src, uint32_t sw, uint32_t sh,
                            uint8_t *dst, uint32_t dw, uint32_t dh) {
    for (uint32_t y = 0u; y < dh; y++) {
        uint32_t sy = (uint32_t)(((uint64_t)y * sh) / dh);
        if (sy >= sh) sy = sh - 1u;
        for (uint32_t x = 0u; x < dw; x++) {
            uint32_t sx = (uint32_t)(((uint64_t)x * sw) / dw);
            if (sx >= sw) sx = sw - 1u;
            memcpy(dst + ((size_t)y * dw + x) * 4u,
                   src + ((size_t)sy * sw + sx) * 4u, 4u);
        }
    }
}

static uint32_t d3dx_scratch_ptr(void) {
    return g_d3dx_scratch;
}

static int d3dx_surface_desc(uint32_t surf, uint32_t *fmt, uint32_t *w, uint32_t *h) {
    if (!surf) return 0;
    uint32_t desc_ptr = d3dx_scratch_ptr();
    uint32_t args[4] = { desc_ptr, 0u, 0u, 0u };
    if (d3dx_d3d9_call(surf, 12u, args, 1) != 0u) return 0;
    uint32_t f = d3dx_gr32(desc_ptr + 0u);
    uint32_t dw = d3dx_gr32(desc_ptr + 24u);
    uint32_t dh = d3dx_gr32(desc_ptr + 28u);
    if (dw == 0u || dh == 0u) return 0;
    if (fmt) *fmt = f;
    if (w) *w = dw;
    if (h) *h = dh;
    return 1;
}

static int d3dx_read_surface(uint32_t surf, uint8_t **rgba_out, uint32_t *w_out, uint32_t *h_out) {
    if (!surf || !rgba_out) return 0;
    const uint8_t *ov = NULL;
    uint32_t ow = 0u, oh = 0u;
    if (tmnf_d3d9_surface_rgba_override(surf, &ov, &ow, &oh) && ov && ow > 0u && oh > 0u &&
        (uint64_t)ow * oh <= 64ULL * 1024ULL * 1024ULL) {
        size_t bytes = (size_t)ow * oh * 4u;
        uint8_t *copy = (uint8_t *)malloc(bytes);
        if (!copy) return 0;
        memcpy(copy, ov, bytes);
        *rgba_out = copy;
        *w_out = ow;
        *h_out = oh;
        return 1;
    }
    uint32_t base = d3dx_scratch_ptr();
    uint32_t desc_ptr = base + 0x00u;
    uint32_t locked_ptr = base + 0x20u;
    uint32_t args[4];
    memset(args, 0, sizeof(args));
    args[0] = desc_ptr;
    if (d3dx_d3d9_call(surf, 12u, args, 1) != 0u) return 0;
    uint32_t fmt = d3dx_gr32(desc_ptr + 0u);
    uint32_t w = d3dx_gr32(desc_ptr + 24u);
    uint32_t h = d3dx_gr32(desc_ptr + 28u);
    if (w == 0u || h == 0u || (uint64_t)w * h > 64ULL * 1024ULL * 1024ULL) return 0;
    memset(args, 0, sizeof(args));
    args[0] = locked_ptr;
    uint32_t hr = d3dx_d3d9_call(surf, 13u, args, 3);
    if (hr != 0u) return 0;
    uint32_t pitch = d3dx_gr32(locked_ptr + 0u);
    uint32_t bits = d3dx_gr32(locked_ptr + 4u);
    uint8_t *rgba = (uint8_t *)malloc((size_t)w * h * 4u);
    int ok = 0;
    uint32_t rows = h;
    uint64_t row_min;
    if (d3dx_fmt_is_block(fmt)) {
        rows = (h + 3u) >> 2;
        row_min = (uint64_t)((w + 3u) >> 2) * ((fmt == D3DX_FMT_DXT1) ? 8u : 16u);
    } else {
        uint32_t bpp = d3dx_fmt_bpp(fmt);
        if (bpp == 0u) bpp = 4u;
        row_min = (uint64_t)w * bpp;
    }
    uint32_t eff_pitch = pitch;
    int pitch_ok = 1;
    if ((uint64_t)eff_pitch < row_min) {
        if (row_min > 0xFFFFFFFFull) pitch_ok = 0;
        else eff_pitch = (uint32_t)row_min;
    }
    uint64_t need = (rows > 1u ? (uint64_t)(rows - 1u) * (uint64_t)eff_pitch : 0ull) + row_min;
    if (rgba && bits && pitch_ok && g_tmnf_guest_base && bits < g_tmnf_guest_size &&
        need <= (uint64_t)g_tmnf_guest_size - bits) {
        ok = d3dx_decode_pixels(g_tmnf_guest_base + bits, eff_pitch, w, h, fmt, NULL, rgba);
    }
    memset(args, 0, sizeof(args));
    args[0] = 0u;
    (void)d3dx_d3d9_call(surf, 14u, args, 0);
    if (!ok) { free(rgba); return 0; }
    *rgba_out = rgba; *w_out = w; *h_out = h;
    return 1;
}

/* 0.16.11: D3DXLoadSurface* stores the full destination surface as an RGBA
 * override in D3D9 (and its owning texture) instead of writing uncompressed
 * pixels into possibly-compressed texture memory. The source rectangle is
 * resampled into the destination rectangle (bilinear), and a non-zero
 * ColorKey makes matching RGB pixels transparent. */
static uint32_t d3dx_surface_store_rect(uint32_t surf, const uint8_t *src, uint32_t sw, uint32_t sh,
                                        int32_t sl, int32_t st, int32_t sr, int32_t sb,
                                        uint32_t dst_rect_guest, uint32_t color_key,
                                        char *log, size_t log_cap, const char *who) {
    if (!surf || !src || sw == 0u || sh == 0u) return D3DX_HR_D3DERR_INVALIDCALL;
    uint32_t fmt = 0u, dw = 0u, dh = 0u;
    if (!d3dx_surface_desc(surf, &fmt, &dw, &dh)) return D3DX_HR_D3DERR_INVALIDCALL;
    if ((uint64_t)dw * dh > 64ULL * 1024ULL * 1024ULL) return D3DX_HR_D3DERR_INVALIDCALL;
    int32_t dl = 0, dt = 0, dr = (int32_t)dw, db = (int32_t)dh;
    if (dst_rect_guest) {
        dl = (int32_t)d3dx_gr32(dst_rect_guest + 0u);
        dt = (int32_t)d3dx_gr32(dst_rect_guest + 4u);
        dr = (int32_t)d3dx_gr32(dst_rect_guest + 8u);
        db = (int32_t)d3dx_gr32(dst_rect_guest + 12u);
    }
    if (dl < 0) dl = 0;
    if (dt < 0) dt = 0;
    if (dr > (int32_t)dw) dr = (int32_t)dw;
    if (db > (int32_t)dh) db = (int32_t)dh;
    if (dr <= dl || db <= dt) return D3DX_HR_D3DERR_INVALIDCALL;
    if (sl < 0) sl = 0;
    if (st < 0) st = 0;
    if (sr > (int32_t)sw) sr = (int32_t)sw;
    if (sb > (int32_t)sh) sb = (int32_t)sh;
    if (sr <= sl || sb <= st) { sl = 0; st = 0; sr = (int32_t)sw; sb = (int32_t)sh; }
    int swi = sr - sl, shi = sb - st;
    int dwi = dr - dl, dhi = db - dt;
    if (swi <= 0 || shi <= 0 || dwi <= 0 || dhi <= 0) return D3DX_HR_D3DERR_INVALIDCALL;
    uint8_t *full = (uint8_t *)calloc((size_t)dw * dh, 4u);
    if (!full) return D3DX_HR_E_OUTOFMEMORY;
    int full_dst = (dl == 0 && dt == 0 && dr == (int32_t)dw && db == (int32_t)dh);
    if (!full_dst) {
        uint8_t *cur = NULL;
        uint32_t cw = 0u, ch = 0u;
        if (d3dx_read_surface(surf, &cur, &cw, &ch)) {
            if (cur && cw == dw && ch == dh) memcpy(full, cur, (size_t)dw * dh * 4u);
            free(cur);
        }
    }
    uint8_t kr = (uint8_t)((color_key >> 16) & 0xFFu);
    uint8_t kg = (uint8_t)((color_key >> 8) & 0xFFu);
    uint8_t kb = (uint8_t)(color_key & 0xFFu);
    for (int y = 0; y < dhi; y++) {
        float fy = ((float)y + 0.5f) * (float)shi / (float)dhi - 0.5f;
        int iy = (int)floorf(fy);
        float ty = fy - (float)iy;
        if (iy < 0) { iy = 0; ty = 0.0f; }
        if (iy >= shi - 1) { iy = shi - 1; ty = 0.0f; }
        int iy1 = iy + 1;
        if (iy1 >= shi) { iy1 = shi - 1; ty = 0.0f; }
        const uint8_t *row0 = src + ((size_t)(st + iy) * sw + (size_t)sl) * 4u;
        const uint8_t *row1 = src + ((size_t)(st + iy1) * sw + (size_t)sl) * 4u;
        uint8_t *drow = full + ((size_t)(dt + y) * dw + (size_t)dl) * 4u;
        for (int x = 0; x < dwi; x++) {
            float fx = ((float)x + 0.5f) * (float)swi / (float)dwi - 0.5f;
            int ix = (int)floorf(fx);
            float tx = fx - (float)ix;
            if (ix < 0) { ix = 0; tx = 0.0f; }
            if (ix >= swi - 1) { ix = swi - 1; tx = 0.0f; }
            int ix1 = ix + 1;
            if (ix1 >= swi) { ix1 = swi - 1; tx = 0.0f; }
            const uint8_t *p00 = row0 + (size_t)ix * 4u;
            const uint8_t *p10 = row0 + (size_t)ix1 * 4u;
            const uint8_t *p01 = row1 + (size_t)ix * 4u;
            const uint8_t *p11 = row1 + (size_t)ix1 * 4u;
            float w00 = (1.0f - tx) * (1.0f - ty);
            float w10 = tx * (1.0f - ty);
            float w01 = (1.0f - tx) * ty;
            float w11 = tx * ty;
            uint8_t *d = drow + (size_t)x * 4u;
            for (int k = 0; k < 4; k++) {
                float v = (float)p00[k] * w00 + (float)p10[k] * w10 +
                          (float)p01[k] * w01 + (float)p11[k] * w11;
                d[k] = (uint8_t)(v + 0.5f);
            }
            if (color_key && d[0] == kr && d[1] == kg && d[2] == kb) d[3] = 0u;
        }
    }
    int stored = tmnf_d3d9_set_surface_rgba(surf, full, dw, dh);
    free(full);
    if (!stored) return D3DX_HR_E_OUTOFMEMORY;
    if (log && log_cap) {
        d3dx_log_append(log, log_cap, " %ux%u -> surface 0x%08X (%dx%d fmt=%u)",
                        sw, sh, surf, dw, dh, fmt);
    }
    (void)who;
    return D3DX_HR_OK;
}

static uint32_t d3dx_surface_blit(uint32_t surf, const uint8_t *rgba, uint32_t sw, uint32_t sh,
                                  uint32_t dst_rect_guest, uint32_t src_rect_guest,
                                  char *log, size_t log_cap, const char *who) {
    int32_t sl = 0, st = 0, sr = (int32_t)sw, sb = (int32_t)sh;
    if (src_rect_guest) {
        sl = (int32_t)d3dx_gr32(src_rect_guest + 0u);
        st = (int32_t)d3dx_gr32(src_rect_guest + 4u);
        sr = (int32_t)d3dx_gr32(src_rect_guest + 8u);
        sb = (int32_t)d3dx_gr32(src_rect_guest + 12u);
    }
    return d3dx_surface_store_rect(surf, rgba, sw, sh, sl, st, sr, sb,
                                   dst_rect_guest, 0u, log, log_cap, who);
}

static uint32_t d3dx_texture_get_surface(uint32_t tex, uint32_t *out_surf) {
    if (!tex || !out_surf) return D3DX_HR_D3DERR_INVALIDCALL;
    uint32_t pp = d3dx_scratch_ptr() + 0x50u;
    d3dx_gw32(pp, 0u);
    uint32_t args[2] = { 0u, pp };
    uint32_t hr = d3dx_d3d9_call(tex, 18u, args, 2);
    if (hr != 0u) return hr;
    *out_surf = d3dx_gr32(pp);
    return *out_surf ? D3DX_HR_OK : D3DX_HR_D3DERR_INVALIDCALL;
}

static uint32_t d3dx_create_texture_from_rgba(uint32_t device, const uint8_t *rgba,
                                              uint32_t iw, uint32_t ih,
                                              uint32_t req_w, uint32_t req_h,
                                              uint32_t levels, uint32_t usage,
                                              uint32_t format, uint32_t pool,
                                              uint32_t pp_texture, char *log, size_t log_cap) {
    if (!device || !rgba || iw == 0u || ih == 0u) return D3DX_HR_D3DERR_INVALIDCALL;
    uint32_t tw = d3dx_dim_or_default(req_w, iw);
    uint32_t th = d3dx_dim_or_default(req_h, ih);
    if (tw == 0u || th == 0u || tw > 8192u || th > 8192u) {
        if (log && log_cap) {
            d3dx_log_append(log, log_cap, " bad size req=(0x%08X,0x%08X) src=%ux%u -> D3DERR_INVALIDCALL",
                            req_w, req_h, iw, ih);
        }
        return D3DX_HR_D3DERR_INVALIDCALL;
    }
    uint32_t fmt = (format == D3DX_FMT_X8R8G8B8) ? D3DX_FMT_X8R8G8B8 : D3DX_FMT_A8R8G8B8;
    uint32_t levels_out = d3dx_levels_or_full(levels, tw, th);
    if (d3dx_is_default_u32(pool)) pool = 1u; /* D3DPOOL_MANAGED */
    levels = levels_out;
    if (levels == 0u) levels = 1u;
    if (levels > 16u) levels = 16u;
    uint8_t *scaled = NULL;
    const uint8_t *pixels = rgba;
    if (tw != iw || th != ih) {
        scaled = (uint8_t *)malloc((size_t)tw * th * 4u);
        if (!scaled) return D3DX_HR_E_OUTOFMEMORY;
        d3dx_scale_rgba(rgba, iw, ih, scaled, tw, th);
        pixels = scaled;
    }
    uint32_t base = d3dx_scratch_ptr();
    uint32_t pp = base + 0x50u;
    d3dx_gw32(pp, 0u);
    uint32_t args[8];
    memset(args, 0, sizeof(args));
    args[0] = tw; args[1] = th; args[2] = levels; args[3] = usage;
    args[4] = fmt; args[5] = pool; args[6] = pp; args[7] = 0u;
    uint32_t hr = d3dx_d3d9_call(device, 23u, args, 8);
    uint32_t tex = d3dx_gr32(pp);
    if (hr != 0u || !tex) {
        free(scaled);
        return hr != 0u ? hr : D3DX_HR_E_OUTOFMEMORY;
    }
    uint32_t locked_ptr = base + 0x20u;
    memset(args, 0, sizeof(args));
    args[0] = 0u; args[1] = locked_ptr;
    hr = d3dx_d3d9_call(tex, 19u, args, 4);
    if (hr != 0u) {
        if (log && log_cap) d3dx_log_append(log, log_cap, " LockRect(level 0) failed hr=0x%08X", hr);
        free(scaled);
        return hr;
    }
    uint32_t pitch = d3dx_gr32(locked_ptr + 0u);
    uint32_t bits = d3dx_gr32(locked_ptr + 4u);
    uint64_t need = (uint64_t)pitch * (uint64_t)th;
    int ok = bits && pitch >= tw * 4u && g_tmnf_guest_base &&
             bits < g_tmnf_guest_size && need <= (uint64_t)g_tmnf_guest_size - bits;
    if (ok) {
        for (uint32_t y = 0u; y < th; y++) {
            const uint8_t *src = pixels + (size_t)y * tw * 4u;
            uint8_t *dst = g_tmnf_guest_base + bits + (size_t)y * pitch;
            for (uint32_t x = 0u; x < tw; x++) {
                dst[x * 4u + 0u] = src[x * 4u + 2u];
                dst[x * 4u + 1u] = src[x * 4u + 1u];
                dst[x * 4u + 2u] = src[x * 4u + 0u];
                dst[x * 4u + 3u] = (fmt == D3DX_FMT_X8R8G8B8) ? 255u : src[x * 4u + 3u];
            }
        }
    }
    memset(args, 0, sizeof(args));
    args[0] = 0u;
    (void)d3dx_d3d9_call(tex, 20u, args, 1);
    free(scaled);
    if (!ok) return D3DX_HR_D3DERR_INVALIDCALL;
    if (pp_texture) d3dx_gw32(pp_texture, tex);
    if (log && log_cap) {
        d3dx_log_append(log, log_cap, " %ux%u -> texture 0x%08X (fmt=%u levels=%u)",
                        tw, th, tex, fmt, levels);
    }
    return D3DX_HR_OK;
}

/* ---- ID3DXConstantTable object ------------------------------------------ */

/* 0.16.3: the old constant table was a set of pure x86 stubs. GetDesc wrote
 * its desc into 'this' (destroying the vtable), QueryInterface never wrote
 * *ppv, and every lookup returned NULL/S_OK without filling anything, so the
 * game read an uninitialised D3DXCONSTANT_DESC and faulted scanning its Name
 * (a small garbage pointer). The object now runs its methods in the host via
 * HLE ids 0x80..0x9A (tmnf_d3dx_dispatch_hle, called from TMNFCore) and reads
 * the CTAB comment in the shader bytecode. */
#define D3DX_CT_MAGIC 0x43544D54u
#define D3DX_CT_MAX_TABLES 64
#define D3DX_CT_SLOTS 27

typedef struct {
    int used;
    int refs;
    uint32_t obj;
    uint32_t buf_ptr;
    uint32_t buf_size;
    uint32_t version;
    uint32_t constants;
    uint32_t creator_ptr;
    int has_ctab;
    D3DXCtab ctab;
    uint32_t elem_handles[D3DX_CTAB_MAX_CONST][8];
    int elem_handle_count[D3DX_CTAB_MAX_CONST];
} D3DXConstTable;
static D3DXConstTable g_d3dx_ct[D3DX_CT_MAX_TABLES];

void tmnf_d3dx_reset_state(void) {
    memset(g_d3dx_ct, 0, sizeof(g_d3dx_ct));
}

static D3DXConstTable *d3dx_ct_lookup(uint32_t obj) {
    if (!obj) return NULL;
    for (int i = 0; i < D3DX_CT_MAX_TABLES; i++) {
        if (g_d3dx_ct[i].used && g_d3dx_ct[i].obj == obj) return &g_d3dx_ct[i];
    }
    return NULL;
}

static uint32_t d3dx_hle_arg(CpuState *c, int i) {
    return d3dx_gr32(c->gpr[REG_ESP] + 8u + (uint32_t)i * 4u);
}
static void d3dx_hle_ret(CpuState *c, uint32_t nargs, uint32_t eax) {
    uint32_t esp = c->gpr[REG_ESP];
    uint32_t ret = d3dx_gr32(esp);
    c->gpr[REG_EAX] = eax;
    c->gpr[REG_ESP] = esp + (nargs + 2u) * 4u;
    c->eip = ret;
}

static int d3dx_ct_is_ps(const D3DXConstTable *t) {
    return (t->version >> 16) == 0xFFFFu;
}

static uint32_t d3dx_ct_up_regs(D3DXConstTable *t, uint32_t regset, uint32_t device,
                                uint32_t start, uint32_t data_ptr, uint32_t nregs) {
    if (!device || nregs == 0u) return D3DX_HR_D3DERR_INVALIDCALL;
    int is_ps = d3dx_ct_is_ps(t);
    uint32_t a[3] = { start, data_ptr, nregs };
    uint32_t hr;
    if (regset == 2u) hr = d3dx_d3d9_call(device, is_ps ? 109u : 94u, a, 3);
    else if (regset == 1u) hr = d3dx_d3d9_call(device, is_ps ? 111u : 96u, a, 3);
    else hr = d3dx_d3d9_call(device, is_ps ? 113u : 98u, a, 3);
    if (hr == 0u) return D3DX_HR_OK;
    return hr == 0xFFFFFFFFu ? D3DX_HR_D3DERR_INVALIDCALL
                             : ((hr & 0x80000000u) ? hr : D3DX_HR_OK);
}

static uint32_t d3dx_ct_scratch_zero(uint32_t nregs) {
    uint32_t tmp = g_d3dx_scratch + 0x80u;
    if (!d3dx_guest_ok(tmp, 128u) || nregs > 8u) return 0u;
    for (uint32_t i = 0u; i < nregs * 16u; i++) d3dx_gw8(tmp + i, 0u);
    return tmp;
}

static uint32_t d3dx_ct_coerce(uint32_t regset, int kind, uint32_t bits) {
    /* kind: 0 bool, 1 int, 2 float. FLOAT4 stores raw bits for int/float;
     * bool values become float 1.0/0.0. INT4 keeps raw bits; BOOL converts
     * to 0/1. */
    if (regset == 2u) {
        if (kind == 0) return bits ? 0x3F800000u : 0u;
        return bits;
    }
    if (regset == 1u) {
        if (kind == 0) return bits ? 1u : 0u;
        return bits;
    }
    return bits ? 1u : 0u;
}

static uint32_t d3dx_ct_upload_float_data(D3DXConstTable *t, uint32_t device,
                                          uint32_t start, uint32_t data_ptr,
                                          uint32_t elements, uint32_t cols) {
    if (!device || elements == 0u) return D3DX_HR_D3DERR_INVALIDCALL;
    if (cols == 0u || cols > 4u) cols = 4u;
    if (cols == 4u) {
        if (!d3dx_guest_ok(data_ptr, elements * 16u)) return D3DX_HR_D3DERR_INVALIDCALL;
        return d3dx_ct_up_regs(t, 2u, device, start, data_ptr, elements);
    }
    if (elements > 8u) elements = 8u;
    uint32_t tmp = d3dx_ct_scratch_zero(elements);
    if (!tmp) return D3DX_HR_D3DERR_INVALIDCALL;
    for (uint32_t el = 0u; el < elements; el++) {
        for (uint32_t c = 0u; c < cols; c++) {
            d3dx_gw32(tmp + el * 16u + c * 4u,
                      d3dx_gr32(data_ptr + (el * cols + c) * 4u));
        }
    }
    return d3dx_ct_up_regs(t, 2u, device, start, tmp, elements);
}

static uint32_t d3dx_create_constant_table(const uint32_t *tokens, uint32_t count, uint32_t pp_table) {
    if (!tokens || count == 0u || !pp_table) return D3DX_HR_D3DERR_INVALIDCALL;
    D3DXCtab parsed;
    memset(&parsed, 0, sizeof(parsed));
    uint32_t ctab_i = 0u, ctab_size = 0u;
    int have_ctab_tok = d3dx_tokens_find_ctab(tokens, count, &ctab_i, &ctab_size);
    uint32_t buf = 0u, buf_size = 0u, version = tokens[0], constants = 0u, creator_ptr = 0u;
    int has_ctab = 0;
    if (have_ctab_tok && ctab_size >= 28u) {
        uint32_t gbuf = tmnf_win32_heap_alloc(ctab_size, 1);
        if (!gbuf) return D3DX_HR_E_OUTOFMEMORY;
        uint32_t dwords = (ctab_size + 3u) / 4u;
        for (uint32_t w = 0u; w < dwords; w++) {
            d3dx_gw32(gbuf + w * 4u, tokens[ctab_i + 2u + w]);
        }
        if (d3dx_ctab_parse(gbuf, ctab_size, &parsed)) {
            has_ctab = 1;
            buf = gbuf;
            buf_size = ctab_size;
            version = tokens[0];
            constants = parsed.nconst;
            creator_ptr = parsed.creator_ptr;
        }
    }
    if (!has_ctab) {
        buf_size = count * 4u;
        buf = tmnf_win32_heap_alloc(buf_size, 0);
        if (!buf) return D3DX_HR_E_OUTOFMEMORY;
        for (uint32_t i = 0u; i < count; i++) d3dx_gw32(buf + i * 4u, tokens[i]);
        version = tokens[0];
        constants = (uint32_t)tmnf_d3dx_shader_constant_count(tokens, count);
        size_t clen = strlen(D3DX_CTAB_CREATOR) + 1u;
        creator_ptr = tmnf_win32_heap_alloc((uint32_t)clen, 1);
        if (!creator_ptr) return D3DX_HR_E_OUTOFMEMORY;
        for (size_t k = 0u; k < clen; k++)
            d3dx_gw8(creator_ptr + (uint32_t)k, (uint8_t)D3DX_CTAB_CREATOR[k]);
    }
    uint32_t code = tmnf_win32_heap_alloc(D3DX_CT_SLOTS * 8u, 1);
    uint32_t vtbl = tmnf_win32_heap_alloc(D3DX_CT_SLOTS * 4u, 1);
    uint32_t obj = tmnf_win32_heap_alloc(32u, 1);
    if (!code || !vtbl || !obj) return D3DX_HR_E_OUTOFMEMORY;
    for (uint32_t slot = 0u; slot < D3DX_CT_SLOTS; slot++) {
        uint32_t stub = code + slot * 8u;
        d3dx_gw8(stub + 0u, 0x0Fu);
        d3dx_gw8(stub + 1u, 0x3Fu);
        d3dx_gw8(stub + 2u, (uint8_t)(0x80u + slot));
        d3dx_gw8(stub + 3u, 0xC3u);
        d3dx_gw32(stub + 4u, 0u);
        d3dx_gw32(vtbl + slot * 4u, stub);
    }
    d3dx_gw32(obj + 0u, vtbl);
    d3dx_gw32(obj + 4u, D3DX_CT_MAGIC);
    d3dx_gw32(obj + 8u, 0u);
    d3dx_gw32(obj + 12u, buf);
    d3dx_gw32(obj + 16u, buf_size);
    d3dx_gw32(obj + 20u, version);
    d3dx_gw32(obj + 24u, constants);
    d3dx_gw32(obj + 28u, creator_ptr);
    int idx = -1;
    for (int i = 0; i < D3DX_CT_MAX_TABLES; i++) if (!g_d3dx_ct[i].used) { idx = i; break; }
    if (idx < 0) {
        for (int i = 0; i < D3DX_CT_MAX_TABLES; i++) if (g_d3dx_ct[i].refs <= 0) { idx = i; break; }
    }
    if (idx < 0) idx = 0;
    D3DXConstTable *t = &g_d3dx_ct[idx];
    memset(t, 0, sizeof(*t));
    t->used = 1;
    t->refs = 1;
    t->obj = obj;
    t->buf_ptr = buf;
    t->buf_size = buf_size;
    t->version = version;
    t->constants = constants;
    t->creator_ptr = creator_ptr;
    t->has_ctab = has_ctab;
    if (has_ctab) {
        t->ctab = parsed;
        for (uint32_t i = 0u; i < parsed.nconst; i++) {
            D3DXConstEntry *e = &t->ctab.entries[i];
            if (e->elements > 1u && e->elements <= 8u) {
                for (uint32_t el = 0u; el < e->elements; el++) {
                    char hname[64];
                    snprintf(hname, sizeof(hname), "%s[%u]", e->name, el);
                    uint32_t len = (uint32_t)strlen(hname) + 1u;
                    uint32_t hp = tmnf_win32_heap_alloc(len, 1);
                    if (!hp) break;
                    for (uint32_t k = 0u; k < len; k++) d3dx_gw8(hp + k, (uint8_t)hname[k]);
                    t->elem_handles[i][el] = hp;
                    t->elem_handle_count[i] = (int)el + 1;
                }
            }
        }
    }
    d3dx_gw32(pp_table, obj);
    return D3DX_HR_OK;
}

static int d3dx_ct_resolve(D3DXConstTable *t, uint32_t handle, int *out_i, int *out_elem) {
    *out_elem = -1;
    if (!handle || !t->has_ctab) return 0;
    for (uint32_t i = 0u; i < t->ctab.nconst; i++) {
        D3DXConstEntry *e = &t->ctab.entries[i];
        if (handle == e->name_ptr) { *out_i = (int)i; return 1; }
        for (int el = 0; el < t->elem_handle_count[i]; el++) {
            if (handle == t->elem_handles[i][el]) { *out_i = (int)i; *out_elem = el; return 1; }
        }
    }
    char h[64];
    if (!d3dx_guest_cstr(handle, h, sizeof(h)) || !h[0]) return 0;
    for (uint32_t i = 0u; i < t->ctab.nconst; i++) {
        if (strcmp(t->ctab.entries[i].name, h) == 0) { *out_i = (int)i; return 1; }
    }
    char *br = strchr(h, '[');
    if (!br) return 0;
    *br = '\0';
    char *end = NULL;
    unsigned long idx = strtoul(br + 1, &end, 10);
    if (!end || *end != ']' || end[1] != '\0') return 0;
    for (uint32_t i = 0u; i < t->ctab.nconst; i++) {
        if (strcmp(t->ctab.entries[i].name, h) == 0 &&
            t->ctab.entries[i].elements > 1u && idx < t->ctab.entries[i].elements) {
            *out_i = (int)i; *out_elem = (int)idx; return 1;
        }
    }
    return 0;
}

static uint32_t d3dx_ct_handle_element(D3DXConstTable *t, int idx, uint32_t index) {
    if (idx < 0 || idx >= (int)t->ctab.nconst) return 0u;
    const D3DXConstEntry *e = &t->ctab.entries[idx];
    if (e->elements <= 1u || index >= e->elements) return 0u;
    if (index < (uint32_t)t->elem_handle_count[idx] && t->elem_handles[idx][index])
        return t->elem_handles[idx][index];
    return e->name_ptr;
}

int tmnf_d3dx_dispatch_hle(void *cpu, uint8_t id) {
    if (!g_tmnf_guest_base || !cpu) return 0;
    CpuState *c = (CpuState *)cpu;
    uint32_t esp = c->gpr[REG_ESP];
    uint32_t thisp = d3dx_gr32(esp + 4u);
    if (d3dx_gr32(thisp + 4u) != D3DX_CT_MAGIC) return 0;
    uint32_t slot = (uint32_t)id - 0x80u;
    if (slot >= D3DX_CT_SLOTS) return 0;
    static const uint8_t nargs_tbl[D3DX_CT_SLOTS] = {
        2, 0, 0, 0, 0, 1, 3, 1, 2, 2, 2, 1, 4, 3, 4, 3, 4, 3, 4, 3, 4, 3, 4, 4, 3, 4, 4
    };
    uint32_t base = (esp > 0x1000u) ? ((esp - 0x400u) & ~0xFu) : (esp & ~0xFu);
    if (!d3dx_guest_ok(base, 0x400u)) base = esp & ~0xFu;
    g_d3dx_scratch = base;
    uint32_t nargs = nargs_tbl[slot];
    D3DXConstTable *t = d3dx_ct_lookup(thisp);
    if (!t) { d3dx_hle_ret(c, nargs, 0u); return 1; }
    uint32_t a0 = d3dx_hle_arg(c, 0), a1 = d3dx_hle_arg(c, 1);
    uint32_t a2 = d3dx_hle_arg(c, 2), a3 = d3dx_hle_arg(c, 3);
    switch (slot) {
        case 0u: { /* QueryInterface */
            if (a1) d3dx_gw32(a1, thisp);
            d3dx_hle_ret(c, 2u, D3DX_HR_OK); return 1;
        }
        case 1u: /* AddRef */
            t->refs++;
            d3dx_hle_ret(c, 0u, (uint32_t)t->refs); return 1;
        case 2u: { /* Release */
            if (t->refs > 0) t->refs--;
            uint32_t r = (uint32_t)t->refs;
            if (t->refs == 0) t->used = 0;
            d3dx_hle_ret(c, 0u, r); return 1;
        }
        case 3u: /* GetBufferPointer */
            d3dx_hle_ret(c, 0u, t->buf_ptr); return 1;
        case 4u: /* GetBufferSize */
            d3dx_hle_ret(c, 0u, t->buf_size); return 1;
        case 5u: { /* GetDesc(pDesc) */
            if (!a0) { d3dx_hle_ret(c, 1u, D3DX_HR_D3DERR_INVALIDCALL); return 1; }
            d3dx_gw32(a0 + 0u, t->creator_ptr);
            d3dx_gw32(a0 + 4u, t->version);
            d3dx_gw32(a0 + 8u, t->constants);
            d3dx_hle_ret(c, 1u, D3DX_HR_OK); return 1;
        }
        case 6u: { /* GetConstantDesc(h, pDesc, pCount) */
            int idx = -1, el = -1;
            if (!a1 || !d3dx_ct_resolve(t, a0, &idx, &el)) {
                d3dx_hle_ret(c, 3u, D3DX_HR_D3DERR_INVALIDCALL); return 1;
            }
            const D3DXConstEntry *e = &t->ctab.entries[idx];
            uint32_t regindex = e->regindex, regcount = e->regcount;
            uint32_t elements = e->elements, bytes = e->bytes, def = e->default_ptr;
            if (el >= 0) {
                regindex = e->regindex + (uint32_t)el;
                regcount = 1u; elements = 1u;
                bytes = (uint32_t)e->cols * 4u;
                if (def) def += (uint32_t)el * (uint32_t)e->cols * 4u;
            }
            d3dx_gw32(a1 + 0u, e->name_ptr);
            d3dx_gw32(a1 + 4u, e->regset);
            d3dx_gw32(a1 + 8u, regindex);
            d3dx_gw32(a1 + 12u, regcount);
            d3dx_gw32(a1 + 16u, e->cls);
            d3dx_gw32(a1 + 20u, e->type);
            d3dx_gw32(a1 + 24u, e->rows);
            d3dx_gw32(a1 + 28u, e->cols);
            d3dx_gw32(a1 + 32u, elements);
            d3dx_gw32(a1 + 36u, e->struct_members);
            d3dx_gw32(a1 + 40u, bytes);
            d3dx_gw32(a1 + 44u, def);
            if (a2) d3dx_gw32(a2, 1u);
            d3dx_hle_ret(c, 3u, D3DX_HR_OK); return 1;
        }
        case 7u: { /* GetSamplerIndex(h) */
            int idx = -1, el = -1;
            uint32_t r = 0xFFFFFFFFu;
            if (d3dx_ct_resolve(t, a0, &idx, &el) && t->ctab.entries[idx].regset == 3u)
                r = t->ctab.entries[idx].regindex;
            d3dx_hle_ret(c, 1u, r); return 1;
        }
        case 8u: { /* GetConstant(h, Index) */
            uint32_t r = 0u;
            if (t->has_ctab) {
                if (!a0) {
                    if (a1 < t->ctab.nconst) r = t->ctab.entries[a1].name_ptr;
                } else {
                    int idx = -1, el = -1;
                    if (d3dx_ct_resolve(t, a0, &idx, &el)) {
                        if (el < 0) {
                            if (t->ctab.entries[idx].elements > 1u)
                                r = d3dx_ct_handle_element(t, idx, a1);
                        } else if (a1 == 0u) {
                            r = a0;
                        }
                    }
                }
            }
            d3dx_hle_ret(c, 2u, r); return 1;
        }
        case 9u: { /* GetConstantByName(hConstant, name) */
            uint32_t r = 0u;
            if (a1 && t->has_ctab) {
                int idx = -1, el = -1;
                if (d3dx_ct_resolve(t, a1, &idx, &el)) {
                    if (el >= 0) {
                        r = (el < t->elem_handle_count[idx] && t->elem_handles[idx][el])
                                ? t->elem_handles[idx][el] : t->ctab.entries[idx].name_ptr;
                    } else {
                        r = t->ctab.entries[idx].name_ptr;
                    }
                }
            }
            d3dx_hle_ret(c, 2u, r); return 1;
        }
        case 10u: { /* GetConstantElement(h, Index) */
            uint32_t r = 0u;
            int idx = -1, el = -1;
            if (a0 && t->has_ctab && d3dx_ct_resolve(t, a0, &idx, &el))
                r = d3dx_ct_handle_element(t, idx, a1);
            d3dx_hle_ret(c, 2u, r); return 1;
        }
        case 11u: { /* SetDefaults(device) */
            uint32_t device = a0;
            if (!device) { d3dx_hle_ret(c, 1u, D3DX_HR_D3DERR_INVALIDCALL); return 1; }
            if (t->has_ctab) {
                for (uint32_t i = 0u; i < t->ctab.nconst; i++) {
                    const D3DXConstEntry *e = &t->ctab.entries[i];
                    if (!e->default_ptr || e->regset != 2u) continue;
                    (void)d3dx_ct_upload_float_data(t, device, e->regindex, e->default_ptr,
                                                    e->elements, e->cols);
                }
            }
            d3dx_hle_ret(c, 1u, D3DX_HR_OK); return 1;
        }
        case 12u: { /* SetValue(device, h, data, data_size) */
            int idx = -1, el = -1;
            if (!a0 || !d3dx_ct_resolve(t, a1, &idx, &el)) {
                d3dx_hle_ret(c, 4u, D3DX_HR_D3DERR_INVALIDCALL); return 1;
            }
            const D3DXConstEntry *e = &t->ctab.entries[idx];
            if (e->regset == 3u) { d3dx_hle_ret(c, 4u, D3DX_HR_OK); return 1; }
            uint32_t start = e->regindex + (el >= 0 ? (uint32_t)el : 0u);
            uint32_t nregs = (a3 + 15u) / 16u;
            if (nregs == 0u) nregs = 1u;
            if (nregs > 8u) nregs = 8u;
            uint32_t tmp = d3dx_ct_scratch_zero(nregs);
            if (!tmp) { d3dx_hle_ret(c, 4u, D3DX_HR_D3DERR_INVALIDCALL); return 1; }
            for (uint32_t i = 0u; i < a3 && i < nregs * 16u; i++)
                d3dx_gw8(tmp + i, d3dx_gr8(a2 + i));
            uint32_t hr = d3dx_ct_up_regs(t, e->regset, a0, start, tmp, nregs);
            d3dx_hle_ret(c, 4u, hr); return 1;
        }
        case 13u: case 15u: case 17u: { /* SetBool / SetInt / SetFloat */
            int idx = -1, el = -1;
            if (!a0 || !d3dx_ct_resolve(t, a1, &idx, &el)) {
                d3dx_hle_ret(c, 3u, D3DX_HR_D3DERR_INVALIDCALL); return 1;
            }
            const D3DXConstEntry *e = &t->ctab.entries[idx];
            if (e->regset == 3u) { d3dx_hle_ret(c, 3u, D3DX_HR_OK); return 1; }
            uint32_t start = e->regindex + (el >= 0 ? (uint32_t)el : 0u);
            int kind = (slot == 13u) ? 0 : (slot == 15u ? 1 : 2);
            uint32_t tmp = d3dx_ct_scratch_zero(1u);
            if (!tmp) { d3dx_hle_ret(c, 3u, D3DX_HR_D3DERR_INVALIDCALL); return 1; }
            d3dx_gw32(tmp, d3dx_ct_coerce(e->regset, kind, a2));
            uint32_t hr = d3dx_ct_up_regs(t, e->regset, a0, start, tmp, 1u);
            d3dx_hle_ret(c, 3u, hr); return 1;
        }
        case 14u: case 16u: case 18u: { /* SetBoolArray / SetIntArray / SetFloatArray */
            int idx = -1, el = -1;
            if (!a0 || !d3dx_ct_resolve(t, a1, &idx, &el)) {
                d3dx_hle_ret(c, 4u, D3DX_HR_D3DERR_INVALIDCALL); return 1;
            }
            const D3DXConstEntry *e = &t->ctab.entries[idx];
            if (e->regset == 3u) { d3dx_hle_ret(c, 4u, D3DX_HR_OK); return 1; }
            uint32_t start = e->regindex + (el >= 0 ? (uint32_t)el : 0u);
            int kind = (slot == 14u) ? 0 : (slot == 16u ? 1 : 2);
            uint32_t count = a3;
            if (el >= 0) count = e->cols;
            if (count == 0u) count = (uint32_t)e->elements * (uint32_t)e->cols;
            uint32_t cols = e->cols;
            uint32_t nregs;
            if (cols <= 1u) nregs = count;
            else nregs = (count + cols - 1u) / cols;
            if (nregs == 0u) nregs = 1u;
            if (nregs > 8u) nregs = 8u;
            uint32_t tmp = d3dx_ct_scratch_zero(nregs);
            if (!tmp) { d3dx_hle_ret(c, 4u, D3DX_HR_D3DERR_INVALIDCALL); return 1; }
            if (e->regset == 2u && cols == 4u && kind == 2u) {
                uint32_t bytes = nregs * 16u;
                for (uint32_t i = 0u; i < bytes; i++) d3dx_gw8(tmp + i, d3dx_gr8(a2 + i));
            } else {
                for (uint32_t r = 0u; r < nregs; r++) {
                    uint32_t comps = cols < 4u ? cols : 4u;
                    for (uint32_t c = 0u; c < comps; c++) {
                        uint32_t src_idx = r * comps + c;
                        uint32_t bits = d3dx_gr32(a2 + src_idx * 4u);
                        d3dx_gw32(tmp + r * 16u + c * 4u, d3dx_ct_coerce(e->regset, kind, bits));
                    }
                }
            }
            uint32_t hr = d3dx_ct_up_regs(t, e->regset, a0, start, tmp, nregs);
            d3dx_hle_ret(c, 4u, hr); return 1;
        }
        case 19u: { /* SetVector(device, h, value) */
            int idx = -1, el = -1;
            if (!a0 || !d3dx_ct_resolve(t, a1, &idx, &el)) {
                d3dx_hle_ret(c, 3u, D3DX_HR_D3DERR_INVALIDCALL); return 1;
            }
            const D3DXConstEntry *e = &t->ctab.entries[idx];
            if (e->regset == 3u) { d3dx_hle_ret(c, 3u, D3DX_HR_OK); return 1; }
            uint32_t start = e->regindex + (el >= 0 ? (uint32_t)el : 0u);
            uint32_t tmp = d3dx_ct_scratch_zero(1u);
            if (!tmp) { d3dx_hle_ret(c, 3u, D3DX_HR_D3DERR_INVALIDCALL); return 1; }
            for (uint32_t k = 0u; k < 4u; k++) {
                uint32_t bits = d3dx_gr32(a2 + k * 4u);
                if (e->regset != 2u) bits = d3dx_ct_coerce(e->regset, 1, bits);
                d3dx_gw32(tmp + k * 4u, bits);
            }
            uint32_t hr = d3dx_ct_up_regs(t, e->regset, a0, start, tmp, 1u);
            d3dx_hle_ret(c, 3u, hr); return 1;
        }
        case 20u: { /* SetVectorArray(device, h, values, count) */
            int idx = -1, el = -1;
            if (!a0 || !d3dx_ct_resolve(t, a1, &idx, &el)) {
                d3dx_hle_ret(c, 4u, D3DX_HR_D3DERR_INVALIDCALL); return 1;
            }
            const D3DXConstEntry *e = &t->ctab.entries[idx];
            if (e->regset == 3u) { d3dx_hle_ret(c, 4u, D3DX_HR_OK); return 1; }
            uint32_t start = e->regindex + (el >= 0 ? (uint32_t)el : 0u);
            uint32_t count = a3;
            if (count == 0u) count = el >= 0 ? 1u : e->elements;
            if (count > 8u) count = 8u;
            uint32_t tmp = d3dx_ct_scratch_zero(count);
            if (!tmp) { d3dx_hle_ret(c, 4u, D3DX_HR_D3DERR_INVALIDCALL); return 1; }
            for (uint32_t r = 0u; r < count; r++) {
                for (uint32_t k = 0u; k < 4u; k++) {
                    uint32_t bits = d3dx_gr32(a2 + (r * 4u + k) * 4u);
                    if (e->regset != 2u) bits = d3dx_ct_coerce(e->regset, 1, bits);
                    d3dx_gw32(tmp + r * 16u + k * 4u, bits);
                }
            }
            uint32_t hr = d3dx_ct_up_regs(t, e->regset, a0, start, tmp, count);
            d3dx_hle_ret(c, 4u, hr); return 1;
        }
        case 21u: case 24u: { /* SetMatrix / SetMatrixTranspose */
            int idx = -1, el = -1;
            if (!a0 || !d3dx_ct_resolve(t, a1, &idx, &el)) {
                d3dx_hle_ret(c, 3u, D3DX_HR_D3DERR_INVALIDCALL); return 1;
            }
            const D3DXConstEntry *e = &t->ctab.entries[idx];
            if (e->regset == 3u) { d3dx_hle_ret(c, 3u, D3DX_HR_OK); return 1; }
            uint32_t start = e->regindex + (el >= 0 ? (uint32_t)el : 0u);
            uint32_t tmp = d3dx_ct_scratch_zero(4u);
            if (!tmp) { d3dx_hle_ret(c, 3u, D3DX_HR_D3DERR_INVALIDCALL); return 1; }
            for (uint32_t r = 0u; r < 4u; r++) {
                for (uint32_t c = 0u; c < 4u; c++) {
                    uint32_t src = (slot == 24u) ? (c * 4u + r) : (r * 4u + c);
                    d3dx_gw32(tmp + (r * 4u + c) * 4u, d3dx_gr32(a2 + src * 4u));
                }
            }
            uint32_t hr = d3dx_ct_up_regs(t, e->regset, a0, start, tmp, 4u);
            d3dx_hle_ret(c, 3u, hr); return 1;
        }
        case 22u: case 25u: { /* SetMatrixArray / SetMatrixTransposeArray */
            int idx = -1, el = -1;
            if (!a0 || !d3dx_ct_resolve(t, a1, &idx, &el)) {
                d3dx_hle_ret(c, 4u, D3DX_HR_D3DERR_INVALIDCALL); return 1;
            }
            const D3DXConstEntry *e = &t->ctab.entries[idx];
            if (e->regset == 3u) { d3dx_hle_ret(c, 4u, D3DX_HR_OK); return 1; }
            uint32_t start = e->regindex + (el >= 0 ? (uint32_t)el : 0u);
            uint32_t count = a3;
            if (count == 0u) count = el >= 0 ? 1u : e->elements;
            if (count > 2u) count = 2u;
            uint32_t tmp = d3dx_ct_scratch_zero(count * 4u);
            if (!tmp) { d3dx_hle_ret(c, 4u, D3DX_HR_D3DERR_INVALIDCALL); return 1; }
            for (uint32_t m = 0u; m < count; m++) {
                for (uint32_t r = 0u; r < 4u; r++) {
                    for (uint32_t c = 0u; c < 4u; c++) {
                        uint32_t src = (slot == 25u) ? (c * 4u + r) : (r * 4u + c);
                        d3dx_gw32(tmp + (m * 16u + r * 4u + c) * 4u,
                                  d3dx_gr32(a2 + (m * 16u + src) * 4u));
                    }
                }
            }
            uint32_t hr = d3dx_ct_up_regs(t, e->regset, a0, start, tmp, count * 4u);
            d3dx_hle_ret(c, 4u, hr); return 1;
        }
        case 23u: case 26u: { /* SetMatrixPointerArray / TransposePointerArray */
            int idx = -1, el = -1;
            if (!a0 || !d3dx_ct_resolve(t, a1, &idx, &el)) {
                d3dx_hle_ret(c, 4u, D3DX_HR_D3DERR_INVALIDCALL); return 1;
            }
            const D3DXConstEntry *e = &t->ctab.entries[idx];
            if (e->regset == 3u) { d3dx_hle_ret(c, 4u, D3DX_HR_OK); return 1; }
            uint32_t start = e->regindex + (el >= 0 ? (uint32_t)el : 0u);
            uint32_t count = a3;
            if (count == 0u) count = el >= 0 ? 1u : e->elements;
            if (count > 2u) count = 2u;
            uint32_t tmp = d3dx_ct_scratch_zero(count * 4u);
            if (!tmp) { d3dx_hle_ret(c, 4u, D3DX_HR_D3DERR_INVALIDCALL); return 1; }
            for (uint32_t m = 0u; m < count; m++) {
                uint32_t mp = d3dx_gr32(a2 + m * 4u);
                for (uint32_t r = 0u; r < 4u; r++) {
                    for (uint32_t c = 0u; c < 4u; c++) {
                        uint32_t src = (slot == 26u) ? (c * 4u + r) : (r * 4u + c);
                        d3dx_gw32(tmp + (m * 16u + r * 4u + c) * 4u,
                                  d3dx_gr32(mp + src * 4u));
                    }
                }
            }
            uint32_t hr = d3dx_ct_up_regs(t, e->regset, a0, start, tmp, count * 4u);
            d3dx_hle_ret(c, 4u, hr); return 1;
        }
        default:
            d3dx_hle_ret(c, nargs, D3DX_HR_OK); return 1;
    }
}

/* ---- Guest dispatch ----------------------------------------------------- */

#define D3DX_ARG(n) ((n) < nargs ? args[(n)] : 0u)

static uint32_t d3dx_guest_load_file(uint32_t path_ptr, int wide, uint8_t **data, uint32_t *size) {
    char path[1024];
    if (wide) d3dx_guest_wstr(path_ptr, path, sizeof(path));
    else d3dx_guest_cstr(path_ptr, path, sizeof(path));
    if (!path[0]) return D3DX_HR_D3DERR_INVALIDCALL;
    if (!tmnf_d3dx_read_file_path(path, data, size)) return D3DX_HR_D3DXERR_INVALIDDATA;
    return D3DX_HR_OK;
}

static const char *d3dx_file_basename(const char *path) {
    if (!path) return "";
    const char *p = path;
    for (const char *q = path; *q; q++) {
        if (*q == '/' || *q == '\\') p = q + 1;
    }
    return p;
}

static void d3dx_guest_name_texture(uint32_t tex, uint32_t path_ptr, int wide) {
    if (!tex || !path_ptr) return;
    char path[1024];
    if (wide) d3dx_guest_wstr(path_ptr, path, sizeof(path));
    else d3dx_guest_cstr(path_ptr, path, sizeof(path));
    if (path[0]) tmnf_d3d9_set_texture_name(tex, d3dx_file_basename(path));
}

static void d3dx_guest_name_surface(uint32_t surf, uint32_t path_ptr, int wide) {
    if (!surf || !path_ptr) return;
    char path[1024];
    if (wide) d3dx_guest_wstr(path_ptr, path, sizeof(path));
    else d3dx_guest_cstr(path_ptr, path, sizeof(path));
    if (path[0]) tmnf_d3d9_set_surface_name(surf, d3dx_file_basename(path));
}

static uint32_t d3dx_guest_shader_semantics(const uint32_t *args, int nargs, int output,
                                            char *log, size_t log_cap) {
    uint32_t toks_guest = D3DX_ARG(0), out_guest = D3DX_ARG(1), count_guest = D3DX_ARG(2);
    /* 0.16.4: pCount is an out parameter in D3DXGetShaderInputSemantics /
     * OutputSemantics; the caller's pSemantics array holds MAXD3DDECLLENGTH
     * entries. The old code read the current *pCount and clamped the write to
     * it. The game reuses its sampler count DWORD here (2 for the first two
     * shaders, 3 for the third), so for a 4-input shader only 3 semantics
     * were written and the game read a garbage 4th entry (the 0x6F646168
     * "hado" strlen fault in the 0.16.3 log). Always write every returned
     * semantic; count_read is kept for the log. */
    uint32_t count_read = count_guest ? d3dx_gr32(count_guest) : 0u;
    if (!toks_guest) {
        if (log && log_cap) {
            d3dx_log_append(log, log_cap, "(shader=0x00000000, semantics=0x%08X, count=0x%08X) -> D3DERR_INVALIDCALL",
                            out_guest, count_guest);
        }
        return D3DX_HR_D3DERR_INVALIDCALL;
    }
    uint32_t tokens[4096];
    uint32_t count = 0u;
    if (!d3dx_tokens_from_guest(toks_guest, tokens, 4096u, &count)) {
        if (log && log_cap) {
            d3dx_log_append(log, log_cap, "(shader=0x%08X, semantics=0x%08X, count=0x%08X) -> D3DXERR_INVALIDDATA (bad shader)",
                            toks_guest, out_guest, count_guest);
        }
        return D3DX_HR_D3DXERR_INVALIDDATA;
    }
    TmnfD3dxSemantic sem[64];
    uint32_t cap = 64u;
    int ok = output ? tmnf_d3dx_shader_output_semantics(tokens, count, out_guest ? sem : NULL, &cap)
                    : tmnf_d3dx_shader_input_semantics(tokens, count, out_guest ? sem : NULL, &cap);
    if (!ok) {
        if (log && log_cap) {
            d3dx_log_append(log, log_cap, "(shader=0x%08X, semantics=0x%08X, count=0x%08X) -> D3DXERR_INVALIDDATA",
                            toks_guest, out_guest, count_guest);
        }
        return D3DX_HR_D3DXERR_INVALIDDATA;
    }
    if (cap > 64u) cap = 64u;
    if (out_guest) {
        for (uint32_t i = 0u; i < cap; i++) {
            d3dx_gw32(out_guest + i * 8u, sem[i].usage);
            d3dx_gw32(out_guest + i * 8u + 4u, sem[i].usage_index);
        }
    }
    if (count_guest) d3dx_gw32(count_guest, cap);
    if (log && log_cap) {
        d3dx_log_append(log, log_cap,
                        "(shader=0x%08X, semantics=0x%08X, count=0x%08X, count_read=%u, count_write=%u, tokens=%u) "
                        "-> S_OK count=%u",
                        toks_guest, out_guest, count_guest, count_read, cap, count, cap);
        for (uint32_t i = 0u; i < cap && i < 8u; i++) {
            d3dx_log_append(log, log_cap, " [%u,%u]", sem[i].usage, sem[i].usage_index);
        }
    }
    return D3DX_HR_OK;
}

static uint32_t d3dx_guest_shader_samplers(const uint32_t *args, int nargs,
                                           char *log, size_t log_cap) {
    uint32_t toks_guest = D3DX_ARG(0), out_guest = D3DX_ARG(1), count_guest = D3DX_ARG(2);
    uint32_t count_read = count_guest ? d3dx_gr32(count_guest) : 0u;
    uint32_t tokens[4096];
    uint32_t count = 0u;
    if (!d3dx_tokens_from_guest(toks_guest, tokens, 4096u, &count)) {
        if (log && log_cap) d3dx_log_append(log, log_cap, "(shader=0x%08X) -> D3DERR_INVALIDCALL (bad shader)", toks_guest);
        return D3DX_HR_D3DERR_INVALIDCALL;
    }
    uint32_t n = 0u;
    uint32_t name_ptrs[16];
    int from_ctab = 0;
    int regs[32];
    uint32_t ci = 0u, ctab_size = 0u;
    if (d3dx_tokens_find_ctab(tokens, count, &ci, &ctab_size)) {
        D3DXCtab *ct = (D3DXCtab *)malloc(sizeof(*ct));
        if (ct) {
            uint32_t data_guest = toks_guest + (ci + 2u) * 4u;
            if (d3dx_ctab_parse(data_guest, ctab_size, ct)) {
                for (uint32_t i = 0u; i < ct->nconst && n < 16u; i++) {
                    if (ct->entries[i].regset == 3u)
                        name_ptrs[n++] = ct->entries[i].name_ptr;
                }
                from_ctab = 1;
            }
            free(ct);
        }
    }
    if (!from_ctab) {
        uint32_t n_dcl = 0u;
        if (!tmnf_d3dx_shader_samplers(tokens, count, regs, &n_dcl))
            return D3DX_HR_D3DXERR_INVALIDDATA;
        n = n_dcl > 16u ? 16u : n_dcl;
    }
    if (out_guest) {
        for (uint32_t i = 0u; i < n; i++) {
            if (from_ctab) {
                d3dx_gw32(out_guest + i * 4u, name_ptrs[i]);
            } else {
                char name[8];
                snprintf(name, sizeof(name), "s%d", regs[i]);
                uint32_t len = (uint32_t)strlen(name) + 1u;
                uint32_t str = tmnf_win32_heap_alloc(len, 1);
                if (str) {
                    for (uint32_t k = 0u; k < len; k++) d3dx_gw8(str + k, (uint8_t)name[k]);
                    d3dx_gw32(out_guest + i * 4u, str);
                } else {
                    d3dx_gw32(out_guest + i * 4u, 0u);
                }
            }
        }
    }
    if (count_guest) d3dx_gw32(count_guest, n);
    if (log && log_cap) {
        d3dx_log_append(log, log_cap,
                        "(shader=0x%08X, samplers=0x%08X, count=0x%08X, count_read=%u, count_write=%u, source=%s) "
                        "-> S_OK samplers=%u names=",
                        toks_guest, out_guest, count_guest, count_read, n,
                        from_ctab ? "ctab" : "dcl_2d", n);
        for (uint32_t i = 0u; i < n && i < 12u; i++) {
            char nm[48];
            nm[0] = '\0';
            if (from_ctab) d3dx_guest_cstr(name_ptrs[i], nm, sizeof(nm));
            else snprintf(nm, sizeof(nm), "s%d", regs[i]);
            d3dx_log_append(log, log_cap, "%s%s", i ? "," : "", nm);
        }
    }
    return D3DX_HR_OK;
}

static uint32_t d3dx_guest_shader_ctable(const uint32_t *args, int nargs,
                                         char *log, size_t log_cap) {
    int base = (nargs >= 3) ? 1 : 0;
    uint32_t toks_guest = D3DX_ARG(0);
    uint32_t pp = D3DX_ARG(base + 1);
    uint32_t tokens[4096];
    uint32_t count = 0u;
    if (!pp) return D3DX_HR_D3DERR_INVALIDCALL;
    if (!d3dx_tokens_from_guest(toks_guest, tokens, 4096u, &count)) {
        if (log && log_cap) d3dx_log_append(log, log_cap, "(shader=0x%08X) -> D3DERR_INVALIDCALL (bad shader)", toks_guest);
        return D3DX_HR_D3DERR_INVALIDCALL;
    }
    uint32_t hr = d3dx_create_constant_table(tokens, count, pp);
    uint32_t obj = d3dx_gr32(pp);
    if (log && log_cap) {
        d3dx_log_append(log, log_cap, "(shader=0x%08X, ppTable=0x%08X) -> %s table=0x%08X version=0x%08X constants=%d",
                        toks_guest, pp, hr == 0u ? "S_OK" : "FAIL", obj,
                        count ? tokens[0] : 0u, tmnf_d3dx_shader_constant_count(tokens, count));
    }
    return hr;
}

static uint32_t d3dx_guest_matrix(const char *name, const uint32_t *args, int nargs,
                                  char *log, size_t log_cap) {
    if (strcmp(name, "D3DXMatrixTranslation") == 0) {
        uint32_t out = D3DX_ARG(0);
        float x, y, z;
        uint32_t bx = D3DX_ARG(1), by = D3DX_ARG(2), bz = D3DX_ARG(3);
        memcpy(&x, &bx, 4u); memcpy(&y, &by, 4u); memcpy(&z, &bz, 4u);
        float m[16];
        tmnf_d3dx_matrix_translation(x, y, z, m);
        if (out) {
            if (d3dx_guest_ok(out, 64u)) {
                /* 0.16.44: one bounds check and one bulk copy for the matrix. */
                memcpy(g_tmnf_guest_base + out, m, sizeof(m));
            } else {
                for (int i = 0; i < 16; i++) d3dx_gwf32(out + (uint32_t)i * 4u, m[i]);
            }
        }
        if (log && log_cap) {
            d3dx_log_append(log, log_cap, "(out=0x%08X, x=%.3f, y=%.3f, z=%.3f) -> 0x%08X", out, x, y, z, out);
        }
        return out;
    }
    if (strcmp(name, "D3DXMatrixTranspose") == 0) {
        uint32_t out = D3DX_ARG(0), in = D3DX_ARG(1);
        float a[16], b[16];
        for (int i = 0; i < 16; i++) a[i] = d3dx_grf32(in + (uint32_t)i * 4u);
        tmnf_d3dx_matrix_transpose(a, b);
        if (out) for (int i = 0; i < 16; i++) d3dx_gwf32(out + (uint32_t)i * 4u, b[i]);
        if (log && log_cap) d3dx_log_append(log, log_cap, "(out=0x%08X, m=0x%08X) -> 0x%08X", out, in, out);
        return out;
    }
    if (strcmp(name, "D3DXMatrixInverse") == 0) {
        uint32_t out = D3DX_ARG(0), detp = D3DX_ARG(1), in = D3DX_ARG(2);
        float a[16], b[16], det = 0.0f;
        for (int i = 0; i < 16; i++) a[i] = d3dx_grf32(in + (uint32_t)i * 4u);
        int ok = tmnf_d3dx_matrix_inverse(a, b, &det);
        if (detp) d3dx_gwf32(detp, det);
        if (ok && out) for (int i = 0; i < 16; i++) d3dx_gwf32(out + (uint32_t)i * 4u, b[i]);
        if (log && log_cap) {
            d3dx_log_append(log, log_cap, "(out=0x%08X, det=0x%08X, m=0x%08X) -> %s det=%.6g",
                            out, detp, in, ok ? "ok" : "singular", det);
        }
        return ok ? out : 0u;
    }
    if (strcmp(name, "D3DXPlaneTransform") == 0) {
        uint32_t out = D3DX_ARG(0), plane = D3DX_ARG(1), mat = D3DX_ARG(2);
        float p[4], m[16], r[4];
        for (int i = 0; i < 4; i++) p[i] = d3dx_grf32(plane + (uint32_t)i * 4u);
        for (int i = 0; i < 16; i++) m[i] = d3dx_grf32(mat + (uint32_t)i * 4u);
        tmnf_d3dx_plane_transform(p, m, r);
        if (out) for (int i = 0; i < 4; i++) d3dx_gwf32(out + (uint32_t)i * 4u, r[i]);
        if (log && log_cap) {
            d3dx_log_append(log, log_cap, "(out=0x%08X, plane=0x%08X, m=0x%08X) -> 0x%08X",
                            out, plane, mat, out);
        }
        return out;
    }
    return D3DX_HR_E_FAIL;
}

static uint32_t d3dx_guest_optimize(const char *name, const uint32_t *args, int nargs,
                                    char *log, size_t log_cap) {
    uint32_t remap = D3DX_ARG(4);
    uint32_t count = (strcmp(name, "D3DXOptimizeFaces") == 0) ? D3DX_ARG(1) : D3DX_ARG(2);
    if (remap && count) {
        for (uint32_t i = 0u; i < count; i++) d3dx_gw32(remap + i * 4u, i);
    }
    if (log && log_cap) {
        d3dx_log_append(log, log_cap, "(count=%u, remap=0x%08X) -> S_OK (identity)", count, remap);
    }
    return D3DX_HR_OK;
}

static void d3dx_write_guest_info(uint32_t info_ptr, const TmnfD3dxImageInfo *info) {
    if (!info_ptr) return;
    d3dx_gw32(info_ptr + 0u, info->width);
    d3dx_gw32(info_ptr + 4u, info->height);
    d3dx_gw32(info_ptr + 8u, info->depth);
    d3dx_gw32(info_ptr + 12u, info->mip_levels);
    d3dx_gw32(info_ptr + 16u, info->format);
    d3dx_gw32(info_ptr + 20u, info->resource_type);
    d3dx_gw32(info_ptr + 24u, info->file_format);
}

static uint32_t d3dx_guest_image_info(uint32_t data_ptr, uint32_t size, uint32_t info_ptr,
                                      char *log, size_t log_cap) {
    if (!data_ptr || size < 4u || !info_ptr) return D3DX_HR_D3DERR_INVALIDCALL;
    if (!d3dx_guest_ok(data_ptr, size)) return D3DX_HR_D3DXERR_INVALIDDATA;
    TmnfD3dxImageInfo info;
    if (!tmnf_d3dx_get_image_info(g_tmnf_guest_base + data_ptr, size, &info)) {
        if (log && log_cap) d3dx_log_append(log, log_cap, "(data=0x%08X, size=%u) -> D3DXERR_INVALIDDATA", data_ptr, size);
        return D3DX_HR_D3DXERR_INVALIDDATA;
    }
    d3dx_write_guest_info(info_ptr, &info);
    if (log && log_cap) {
        d3dx_log_append(log, log_cap, "(data=0x%08X, size=%u) -> S_OK %ux%u fmt=%u filefmt=%u",
                        data_ptr, size, info.width, info.height, info.format, info.file_format);
    }
    return D3DX_HR_OK;
}

static uint32_t d3dx_guest_texture_from_mem(const uint32_t *a, uint32_t device,
                                            uint32_t data_ptr, uint32_t size,
                                            char *log, size_t log_cap) {
    uint32_t req_w = a[3], req_h = a[4], levels = a[5];
    uint32_t usage = a[6], format = a[7], pool = a[8];
    uint32_t pp = a[14];
    if (pp) d3dx_gw32(pp, 0u);
    if (!device || !data_ptr || size < 4u) return D3DX_HR_D3DERR_INVALIDCALL;
    if (!d3dx_guest_ok(data_ptr, size)) return D3DX_HR_D3DXERR_INVALIDDATA;
    uint8_t *rgba = NULL;
    uint32_t iw = 0u, ih = 0u;
    if (!tmnf_d3dx_decode_image(g_tmnf_guest_base + data_ptr, size, &rgba, &iw, &ih)) {
        if (log && log_cap) {
            d3dx_log_append(log, log_cap, "(data=0x%08X, size=%u) -> D3DXERR_INVALIDDATA", data_ptr, size);
        }
        return D3DX_HR_D3DXERR_INVALIDDATA;
    }
    /* 0.16.22: real D3DX fills the caller's D3DXIMAGE_INFO (arg 12); the game
     * may rely on it for the texture size/format. */
    TmnfD3dxImageInfo srcinfo;
    int have_info = tmnf_d3dx_get_image_info(g_tmnf_guest_base + data_ptr, size, &srcinfo);
    uint32_t hr = d3dx_create_texture_from_rgba(device, rgba, iw, ih, req_w, req_h,
                                                levels, usage, format, pool, pp, log, log_cap);
    free(rgba);
    if (hr == 0u && have_info) d3dx_write_guest_info(a[12], &srcinfo);
    if (log && log_cap) d3dx_log_append(log, log_cap, " info=%d", have_info);
    return hr;
}

static uint32_t d3dx_guest_surface_from_rgba(uint32_t surf, const uint8_t *rgba, uint32_t sw, uint32_t sh,
                                             uint32_t dst_rect, uint32_t src_rect,
                                             char *log, size_t log_cap) {
    uint32_t hr = d3dx_surface_blit(surf, rgba, sw, sh, dst_rect, src_rect, log, log_cap, "surface");
    if (log && log_cap) {
        d3dx_log_append(log, log_cap, " -> %s", hr == 0u ? "S_OK" : "D3DERR_INVALIDCALL");
    }
    return hr;
}

static uint32_t d3dx_guest_surface_from_file_mem(const uint32_t *args, int nargs,
                                                 char *log, size_t log_cap) {
    uint32_t surf = D3DX_ARG(0), data_ptr = D3DX_ARG(3), size = D3DX_ARG(4);
    uint32_t dst_rect = D3DX_ARG(2), src_rect = D3DX_ARG(5), color_key = D3DX_ARG(7);
    uint32_t srcinfo_ptr = D3DX_ARG(8);
    if (!surf || !data_ptr || size < 4u) return D3DX_HR_D3DERR_INVALIDCALL;
    if (!d3dx_guest_ok(data_ptr, size)) return D3DX_HR_D3DXERR_INVALIDDATA;
    uint8_t *rgba = NULL;
    uint32_t w = 0u, h = 0u;
    if (!d3dx_decode_image_for_surface(surf, g_tmnf_guest_base + data_ptr, size, &rgba, &w, &h)) {
        if (log && log_cap) {
            d3dx_log_append(log, log_cap, "(surf=0x%08X, data=0x%08X, size=%u) -> D3DXERR_INVALIDDATA",
                            surf, data_ptr, size);
        }
        return D3DX_HR_D3DXERR_INVALIDDATA;
    }
    int32_t sl = 0, st = 0, sr = (int32_t)w, sb = (int32_t)h;
    if (src_rect) {
        sl = (int32_t)d3dx_gr32(src_rect + 0u);
        st = (int32_t)d3dx_gr32(src_rect + 4u);
        sr = (int32_t)d3dx_gr32(src_rect + 8u);
        sb = (int32_t)d3dx_gr32(src_rect + 12u);
    }
    uint32_t hr = d3dx_surface_store_rect(surf, rgba, w, h, sl, st, sr, sb,
                                          dst_rect, color_key, log, log_cap, "surface");
    free(rgba);
    if (hr == 0u) {
        const char *recent = tmnf_win32_last_read_image();
        if (recent && recent[0]) tmnf_d3d9_set_surface_name(surf, recent);
        /* 0.16.39: the real export takes a 9th D3DXIMAGE_INFO* (pSrcInfo) and
         * fills it; our table had 8 args, so the stdcall pop left 4 extra
         * bytes on the game's stack and its next Release() read 0x100. */
        TmnfD3dxImageInfo srcinfo;
        if (srcinfo_ptr && tmnf_d3dx_get_image_info(g_tmnf_guest_base + data_ptr, size, &srcinfo)) {
            d3dx_write_guest_info(srcinfo_ptr, &srcinfo);
        }
    }
    if (log && log_cap) d3dx_log_append(log, log_cap, " -> %s", hr == 0u ? "S_OK" : "D3DERR_INVALIDCALL");
    return hr;
}

static uint32_t d3dx_guest_surface_from_mem(const uint32_t *args, int nargs,
                                            char *log, size_t log_cap) {
    uint32_t surf = D3DX_ARG(0), dst_rect = D3DX_ARG(2);
    uint32_t src_ptr = D3DX_ARG(3), fmt = D3DX_ARG(4), pitch = D3DX_ARG(5);
    uint32_t src_pal = D3DX_ARG(6), src_rect = D3DX_ARG(7), color_key = D3DX_ARG(9);
    if (!surf || !src_ptr || fmt == 0u || pitch == 0u) return D3DX_HR_D3DERR_INVALIDCALL;
    uint32_t dw = 0u, dh = 0u;
    if (!d3dx_surface_desc(surf, NULL, &dw, &dh)) return D3DX_HR_D3DERR_INVALIDCALL;
    uint32_t src_base = src_ptr;
    uint32_t sw = dw, sh = dh;
    if (src_rect) {
        int32_t l = (int32_t)d3dx_gr32(src_rect + 0u), t = (int32_t)d3dx_gr32(src_rect + 4u);
        int32_t r = (int32_t)d3dx_gr32(src_rect + 8u), b = (int32_t)d3dx_gr32(src_rect + 12u);
        if (l < 0) l = 0;
        if (t < 0) t = 0;
        if (r <= l || b <= t) return D3DX_HR_D3DERR_INVALIDCALL;
        sw = (uint32_t)(r - l);
        sh = (uint32_t)(b - t);
        if (!d3dx_fmt_is_block(fmt)) {
            uint32_t bpp = d3dx_fmt_bpp(fmt);
            if (bpp == 0u) bpp = 4u;
            uint64_t off = (uint64_t)(uint32_t)t * pitch + (uint64_t)(uint32_t)l * bpp;
            if (off >= 0x100000000ULL) return D3DX_HR_D3DXERR_INVALIDDATA;
            src_base += (uint32_t)off;
        }
    }
    if (sw == 0u || sh == 0u || (uint64_t)sw * sh > 64ULL * 1024ULL * 1024ULL) return D3DX_HR_D3DERR_INVALIDCALL;
    uint64_t need = 0u;
    if (d3dx_fmt_is_block(fmt)) {
        uint32_t bs = (fmt == D3DX_FMT_DXT1) ? 8u : 16u;
        uint32_t bw = (sw + 3u) >> 2, bh = (sh + 3u) >> 2;
        uint32_t bpr = bw * bs;
        uint32_t eff_pitch = pitch >= bpr ? pitch : bpr;
        need = (uint64_t)(bh - 1u) * eff_pitch + bpr;
    } else {
        uint32_t bpp = d3dx_fmt_bpp(fmt);
        if (bpp == 0u) bpp = 4u;
        need = (uint64_t)pitch * (sh - 1u) + (uint64_t)bpp * sw;
    }
    if (need > 0x100000000ULL || !d3dx_guest_ok(src_base, (uint32_t)need)) return D3DX_HR_D3DXERR_INVALIDDATA;
    uint8_t *rgba = (uint8_t *)malloc((size_t)sw * sh * 4u);
    if (!rgba) return D3DX_HR_E_OUTOFMEMORY;
    const uint8_t *pal = src_pal && d3dx_guest_ok(src_pal, 1024u) ? g_tmnf_guest_base + src_pal : NULL;
    int ok = d3dx_decode_pixels(g_tmnf_guest_base + src_base, pitch, sw, sh, fmt, pal, rgba);
    if (!ok) { free(rgba); return D3DX_HR_D3DXERR_INVALIDDATA; }
    uint32_t hr = d3dx_surface_store_rect(surf, rgba, sw, sh, 0, 0, (int32_t)sw, (int32_t)sh,
                                          dst_rect, color_key, log, log_cap, "surface");
    free(rgba);
    if (hr == 0u) {
        const char *recent = tmnf_win32_last_read_image();
        if (recent && recent[0]) tmnf_d3d9_set_surface_name(surf, recent);
    }
    if (log && log_cap) d3dx_log_append(log, log_cap, " -> %s", hr == 0u ? "S_OK" : "D3DERR_INVALIDCALL");
    return hr;
}

static uint32_t d3dx_guest_surface_from_surface(const uint32_t *args, int nargs,
                                                char *log, size_t log_cap) {
    uint32_t dst = D3DX_ARG(0), dst_rect = D3DX_ARG(2);
    uint32_t src = D3DX_ARG(3), src_rect = D3DX_ARG(5), color_key = D3DX_ARG(7);
    if (!dst || !src) return D3DX_HR_D3DERR_INVALIDCALL;
    uint8_t *rgba = NULL;
    uint32_t w = 0u, h = 0u;
    if (!d3dx_read_surface(src, &rgba, &w, &h)) return D3DX_HR_D3DERR_INVALIDCALL;
    int32_t sl = 0, st = 0, sr = (int32_t)w, sb = (int32_t)h;
    if (src_rect) {
        sl = (int32_t)d3dx_gr32(src_rect + 0u);
        st = (int32_t)d3dx_gr32(src_rect + 4u);
        sr = (int32_t)d3dx_gr32(src_rect + 8u);
        sb = (int32_t)d3dx_gr32(src_rect + 12u);
    }
    uint32_t hr = d3dx_surface_store_rect(dst, rgba, w, h, sl, st, sr, sb,
                                          dst_rect, color_key, log, log_cap, "surface");
    free(rgba);
    if (log && log_cap) d3dx_log_append(log, log_cap, " -> %s", hr == 0u ? "S_OK" : "D3DERR_INVALIDCALL");
    return hr;
}

static uint32_t d3dx_guest_save_surface(uint32_t surf, uint32_t format, uint32_t dst_rect,
                                        uint32_t pp_buf, uint32_t file_ptr, int is_file,
                                        int wide, char *log, size_t log_cap) {
    uint8_t *rgba = NULL;
    uint32_t w = 0u, h = 0u;
    if (!surf) return D3DX_HR_D3DERR_INVALIDCALL;
    if (!d3dx_read_surface(surf, &rgba, &w, &h)) return D3DX_HR_D3DERR_INVALIDCALL;
    if (dst_rect) {
        int32_t l = (int32_t)d3dx_gr32(dst_rect + 0u), t = (int32_t)d3dx_gr32(dst_rect + 4u);
        int32_t r = (int32_t)d3dx_gr32(dst_rect + 8u), b = (int32_t)d3dx_gr32(dst_rect + 12u);
        if (l < 0) l = 0; if (t < 0) t = 0;
        if (r > (int32_t)w) r = (int32_t)w; if (b > (int32_t)h) b = (int32_t)h;
        if (r > l && b > t) {
            uint32_t nw = (uint32_t)(r - l), nh = (uint32_t)(b - t);
            uint8_t *crop = (uint8_t *)malloc((size_t)nw * nh * 4u);
            if (crop) {
                for (uint32_t y = 0u; y < nh; y++)
                    memcpy(crop + (size_t)y * nw * 4u,
                           rgba + ((size_t)(t + (int32_t)y) * w + (size_t)l) * 4u, (size_t)nw * 4u);
                free(rgba); rgba = crop; w = nw; h = nh;
            }
        }
    }
    uint8_t *enc = NULL;
    uint32_t enc_size = 0u;
    int ok = tmnf_d3dx_encode_image(rgba, w, h, format, &enc, &enc_size);
    free(rgba);
    if (!ok) {
        if (log && log_cap) d3dx_log_append(log, log_cap, "(surf=0x%08X, format=%u) -> E_FAIL (unsupported format)", surf, format);
        return D3DX_HR_E_FAIL;
    }
    if (is_file) {
        char path[1024];
        if (wide) d3dx_guest_wstr(file_ptr, path, sizeof(path));
        else d3dx_guest_cstr(file_ptr, path, sizeof(path));
        if (!path[0] || !tmnf_d3dx_write_file_path(path, enc, enc_size)) {
            free(enc);
            if (log && log_cap) d3dx_log_append(log, log_cap, "(file=0x%08X, format=%u) -> E_FAIL (write)", file_ptr, format);
            return D3DX_HR_E_FAIL;
        }
        if (log && log_cap) {
            d3dx_log_append(log, log_cap, "(file=0x%08X, format=%u, %ux%u) -> S_OK %u bytes",
                            file_ptr, format, w, h, enc_size);
        }
    } else {
        uint32_t buf = tmnf_d3d9_d3dx_create_buffer(enc, enc_size);
        if (buf && pp_buf) d3dx_gw32(pp_buf, buf);
        if (log && log_cap) {
            d3dx_log_append(log, log_cap, "(format=%u, %ux%u) -> %s buffer=0x%08X size=%u",
                            format, w, h, buf ? "S_OK" : "E_OUTOFMEMORY", buf, enc_size);
        }
        if (!buf) { free(enc); return D3DX_HR_E_OUTOFMEMORY; }
    }
    free(enc);
    return D3DX_HR_OK;
}

/* ==========================================================================
 * 0.16.0: real D3DXCompileShader, shader helpers, vertex declarators,
 * matrix/vector math, D3DX buffer creation, textures, meshes, effect pool.
 * Every handler pops its exact stdcall arguments and sets its out pointers.
 * ========================================================================== */

static uint32_t d3dx_f32_bits(float f) {
    uint32_t b;
    memcpy(&b, &f, 4u);
    return b;
}
static float d3dx_bits_f32(uint32_t b) {
    float f;
    memcpy(&f, &b, 4u);
    return f;
}
static void d3dx_get_f32s(uint32_t ptr, float *v, int n) {
    for (int i = 0; i < n; i++) v[i] = d3dx_grf32(ptr + (uint32_t)i * 4u);
}
static void d3dx_put_f32s(uint32_t ptr, const float *v, int n) {
    for (int i = 0; i < n; i++) d3dx_gwf32(ptr + (uint32_t)i * 4u, v[i]);
}

/* ---- Shader compile and helpers ----------------------------------------- */

static int d3dx_source_has_version(const char *s, uint32_t len) {
    uint32_t i = 0u;
    while (i < len) {
        char c = s[i];
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') { i++; continue; }
        if (c == ';') { while (i < len && s[i] != '\n') i++; continue; }
        if (c == '/' && i + 1u < len && s[i + 1u] == '/') { while (i < len && s[i] != '\n') i++; continue; }
        break;
    }
    if (i + 4u <= len && (strncasecmp(s + i, "vs", 2u) == 0 || strncasecmp(s + i, "ps", 2u) == 0)) {
        char sep = s[i + 2u];
        if ((sep == '.' || sep == '_') && s[i + 3u] >= '1' && s[i + 3u] <= '3') return 1;
    }
    return 0;
}
static int d3dx_profile_is_version(const char *p) {
    if (!p || !p[0]) return 0;
    if (strncasecmp(p, "vs", 2u) != 0 && strncasecmp(p, "ps", 2u) != 0) return 0;
    if (p[2] != '_' && p[2] != '.') return 0;
    return p[3] >= '1' && p[3] <= '3';
}
static void d3dx_compile_set_error(uint32_t pp_errors, const char *msg) {
    if (!pp_errors) return;
    char ebuf[640];
    int n = snprintf(ebuf, sizeof(ebuf), "%s\n", (msg && msg[0]) ? msg : "shader compile error");
    if (n < 1) n = 1;
    if ((size_t)n >= sizeof(ebuf)) n = (int)sizeof(ebuf) - 1;
    uint32_t obj = tmnf_d3d9_d3dx_create_buffer(ebuf, (uint32_t)n + 1u);
    d3dx_gw32(pp_errors, obj);
}
static int d3dx_sbuf_add(char **buf, size_t *used, size_t *cap, const char *data, size_t n) {
    if (*used + n + 1u > *cap) {
        size_t nc = *cap ? *cap : 512u;
        while (nc < *used + n + 1u) nc *= 2u;
        char *nb = (char *)realloc(*buf, nc);
        if (!nb) return 0;
        *buf = nb;
        *cap = nc;
    }
    if (n) memcpy(*buf + *used, data, n);
    *used += n;
    (*buf)[*used] = '\0';
    return 1;
}

/* Keeps the Common.Vhlsl/Common.Phlsl declarations the shader compiler needs:
 * preprocessor directives (macros, version guards) and const globals. Helper
 * functions and the multi-light arrays are handled by the compiler itself. */
static char *d3dx_filter_include(const char *src, uint32_t len, uint32_t *out_len) {
    char *norm = (char *)malloc((size_t)len + 64u);
    if (!norm) return NULL;
    size_t no = 0u;
    for (uint32_t i = 0u; i < len; i++) {
        char c = src[i];
        if (c == '\\' && i + 1u < len && src[i + 1u] == '\n') {
            norm[no++] = ' ';
            i++;
            continue;
        }
        if (c == '\\' && i + 2u < len && src[i + 1u] == '\r' && src[i + 2u] == '\n') {
            norm[no++] = ' ';
            i += 2u;
            continue;
        }
        norm[no++] = c;
    }
    norm[no] = '\0';
    char *out = NULL;
    size_t used = 0u, cap = 0u, p = 0u;
    while (p < no) {
        size_t ls = p;
        while (p < no && norm[p] != '\n') p++;
        size_t le = p;
        if (p < no) p++;
        size_t q = ls;
        while (q < le && (norm[q] == ' ' || norm[q] == '\t' || norm[q] == '\r')) q++;
        if (q >= le) continue;
        int keep = 0;
        if (norm[q] == '#') keep = 1;
        else if (le - ls >= 5u && strncasecmp(norm + ls, "const", 5u) == 0 &&
                 (le - ls == 5u || isspace((unsigned char)norm[ls + 5u]))) keep = 1;
        if (keep) {
            if (!d3dx_sbuf_add(&out, &used, &cap, norm + ls, le - ls) ||
                !d3dx_sbuf_add(&out, &used, &cap, "\n", 1u)) {
                free(out);
                free(norm);
                return NULL;
            }
        }
    }
    free(norm);
    if (!out) {
        out = (char *)malloc(1u);
        if (!out) return NULL;
        out[0] = '\0';
    }
    *out_len = (uint32_t)used;
    return out;
}

/* Fetches an #include file through the game's ID3DXInclude (pInclude arg of
 * D3DXCompileShader). The handler is a plain stdcall interface: Open(this,
 * IncludeType, name, parent, ppData, pBytes) and Close(this, pData). */
static int d3dx_include_fetch(uint32_t pinclude, const char *name, int system_inc,
                              char **out, uint32_t *out_len) {
    if (!pinclude || !name || !name[0] || !d3dx_guest_ok(pinclude, 4u)) return 0;
    uint32_t vt = d3dx_gr32(pinclude);
    if (!vt || !d3dx_guest_ok(vt, 8u)) return 0;
    uint32_t open_fn = d3dx_gr32(vt), close_fn = d3dx_gr32(vt + 4u);
    if (!open_fn) return 0;
    uint32_t nlen = (uint32_t)strlen(name) + 1u;
    uint32_t scratch = tmnf_win32_heap_alloc(nlen + 32u, 1);
    if (!scratch) return 0;
    memcpy(g_tmnf_guest_base + scratch, name, nlen);
    uint32_t outp = (scratch + nlen + 3u) & ~3u;
    uint32_t args[6] = { pinclude, system_inc ? 1u : 0u, scratch, 0u, outp, outp + 4u };
    uint32_t hr = tmnf_core_call_guest(open_fn, args, 6);
    uint32_t data = d3dx_gr32(outp), bytes = d3dx_gr32(outp + 4u);
    int ok = 0;
    if (hr == 0u && data && bytes > 0u && bytes < (2u * 1024u * 1024u) &&
        d3dx_guest_ok(data, bytes)) {
        char *copy = (char *)malloc((size_t)bytes + 1u);
        if (copy) {
            memcpy(copy, g_tmnf_guest_base + data, bytes);
            copy[bytes] = '\0';
            *out = copy;
            *out_len = bytes;
            ok = 1;
        }
    }
    if (data && close_fn) {
        uint32_t ca[2] = { pinclude, data };
        (void)tmnf_core_call_guest(close_fn, ca, 2);
    }
    tmnf_win32_heap_free(scratch);
    return ok;
}

/* Prepends the D3DXCompileShader pDefines macros and expands #include files
 * through pInclude before HLSL compilation. */
static char *d3dx_build_shader_source(const char *src, uint32_t len,
                                      uint32_t pdefines, uint32_t pinclude,
                                      uint32_t *out_len) {
    char *buf = NULL;
    size_t used = 0u, cap = 0u;
    if (pdefines && d3dx_guest_ok(pdefines, 8u)) {
        for (int i = 0; i < 32; i++) {
            uint32_t np = d3dx_gr32(pdefines + (uint32_t)i * 8u);
            if (!np) break;
            if (!d3dx_guest_ok(np, 1u)) break;
            uint32_t vp = d3dx_gr32(pdefines + (uint32_t)i * 8u + 4u);
            char nm[128], val[512], line[700];
            nm[0] = val[0] = '\0';
            d3dx_guest_cstr(np, nm, sizeof(nm));
            if (vp && d3dx_guest_ok(vp, 1u)) d3dx_guest_cstr(vp, val, sizeof(val));
            if (!nm[0]) continue;
            int n = snprintf(line, sizeof(line), val[0] ? "#define %s %s\n" : "#define %s\n", nm, val);
            if (n > 0 && (size_t)n < sizeof(line) &&
                !d3dx_sbuf_add(&buf, &used, &cap, line, (size_t)n)) {
                free(buf);
                return NULL;
            }
        }
    }
    uint32_t p = 0u;
    while (p < len) {
        uint32_t ls = p;
        while (p < len && src[p] != '\n') p++;
        uint32_t le = p;
        uint32_t line_end = p;
        if (p < len) p++;
        uint32_t q = ls;
        while (q < le && (src[q] == ' ' || src[q] == '\t' || src[q] == '\r')) q++;
        if (q < le && src[q] == '#') {
            uint32_t d = q + 1u;
            while (d < le && (src[d] == ' ' || src[d] == '\t')) d++;
            if (le - d >= 7u && strncasecmp(src + d, "include", 7u) == 0 &&
                (le - d == 7u || isspace((unsigned char)src[d + 7u]))) {
                d += 7u;
                while (d < le && (src[d] == ' ' || src[d] == '\t')) d++;
                if (d < le && (src[d] == '<' || src[d] == '"')) {
                    char close = src[d] == '<' ? '>' : '"';
                    int system_inc = src[d] == '<';
                    d++;
                    uint32_t ns = d;
                    while (d < le && src[d] != close) d++;
                    char fname[160];
                    size_t fl = (size_t)(d > ns ? d - ns : 0u);
                    if (fl >= sizeof(fname)) fl = sizeof(fname) - 1u;
                    memcpy(fname, src + ns, fl);
                    fname[fl] = '\0';
                    char *inc = NULL;
                    uint32_t inc_len = 0u;
                    if (d3dx_include_fetch(pinclude, fname, system_inc, &inc, &inc_len)) {
                        uint32_t filt_len = 0u;
                        char *filt = d3dx_filter_include(inc, inc_len, &filt_len);
                        free(inc);
                        if (filt) {
                            int added = d3dx_sbuf_add(&buf, &used, &cap, filt, filt_len);
                            free(filt);
                            if (!added) {
                                free(buf);
                                return NULL;
                            }
                        }
                    }
                    continue;
                }
            }
        }
        if (!d3dx_sbuf_add(&buf, &used, &cap, src + ls, (size_t)(le - ls)) ||
            (line_end < len && !d3dx_sbuf_add(&buf, &used, &cap, "\n", 1u))) {
            free(buf);
            return NULL;
        }
    }
    if (!buf) {
        buf = (char *)malloc(1u);
        if (!buf) return NULL;
        buf[0] = '\0';
    }
    *out_len = (uint32_t)used;
    return buf;
}

static uint32_t d3dx_guest_shader_compile(const uint32_t *args, int nargs,
                                          char *log, size_t log_cap) {
    uint32_t src_ptr = D3DX_ARG(0), src_len = D3DX_ARG(1);
    uint32_t fn_ptr = D3DX_ARG(4), prof_ptr = D3DX_ARG(5);
    uint32_t flags = D3DX_ARG(6), pp_shader = D3DX_ARG(7);
    uint32_t pp_errors = D3DX_ARG(8), pp_ct = D3DX_ARG(9);
    if (pp_shader) d3dx_gw32(pp_shader, 0u);
    if (pp_errors) d3dx_gw32(pp_errors, 0u);
    if (pp_ct) d3dx_gw32(pp_ct, 0u);
    char profile[64];
    char fn[96];
    profile[0] = '\0';
    fn[0] = '\0';
    if (prof_ptr) d3dx_guest_cstr(prof_ptr, profile, sizeof(profile));
    if (fn_ptr) d3dx_guest_cstr(fn_ptr, fn, sizeof(fn));
    if (!src_ptr || src_len == 0u || src_len > 65535u || !d3dx_guest_ok(src_ptr, src_len)) {
        d3dx_compile_set_error(pp_errors, "D3DXCompileShader: invalid shader source");
        if (log && log_cap) {
            d3dx_log_append(log, log_cap, "(src=0x%08X, len=%u, profile=\"%s\", fn=\"%s\") -> D3DERR_INVALIDCALL",
                            src_ptr, src_len, profile, fn);
        }
        return D3DX_HR_D3DERR_INVALIDCALL;
    }
    char *work = (char *)malloc((size_t)src_len + 160u);
    if (!work) return D3DX_HR_E_OUTOFMEMORY;
    memcpy(work, g_tmnf_guest_base + src_ptr, src_len);
    work[src_len] = '\0';
    uint32_t tokens[D3DX_ASM_MAX_TOKS];
    uint32_t count = 0u;
    char elog[256];
    elog[0] = '\0';
    int has_version = d3dx_source_has_version(work, src_len);
    int is_hlsl = 0;
    if (!has_version) {
        if (strstr(work, "struct") || strstr(work, "sampler") || strstr(work, "tex2D") ||
            strchr(work, '#') || strchr(work, '{') || strstr(work, "return") ||
            strstr(work, "float") || strstr(work, "half"))
            is_hlsl = 1;
    }
    int ok = 0;
    int prepended = 0;
    uint32_t work_len = src_len;
    if (is_hlsl) {
        uint32_t pdefs = D3DX_ARG(2), pinc = D3DX_ARG(3);
        char *expanded = NULL;
        uint32_t expanded_len = 0u;
        if (pdefs || pinc)
            expanded = d3dx_build_shader_source(work, src_len, pdefs, pinc, &expanded_len);
        if (expanded) {
            ok = hlsl_compile_to_tokens(expanded, expanded_len, fn, profile, tokens, D3DX_ASM_MAX_TOKS,
                                        &count, elog, sizeof(elog));
            free(expanded);
        } else {
            ok = hlsl_compile_to_tokens(work, src_len, fn, profile, tokens, D3DX_ASM_MAX_TOKS,
                                        &count, elog, sizeof(elog));
        }
    } else {
        if (!has_version && d3dx_profile_is_version(profile)) {
            char tmp[160];
            int plen = snprintf(tmp, sizeof(tmp), "%s\n", profile);
            if (plen > 0) {
                memmove(work + plen, work, src_len + 1u);
                memcpy(work, tmp, (size_t)plen);
                work_len += (uint32_t)plen;
                prepended = 1;
            }
        }
        ok = tmnf_d3dx_assemble_shader(work, work_len, tokens, D3DX_ASM_MAX_TOKS,
                                       &count, elog, sizeof(elog));
    }
    free(work);
    if (!ok || count == 0u) {
        d3dx_compile_set_error(pp_errors, elog[0] ? elog : "shader compile error");
        if (log && log_cap) {
            d3dx_log_append(log, log_cap,
                            "(src=0x%08X, len=%u, profile=\"%s\", fn=\"%s\", %s) -> D3DERR_INVALIDCALL: %s",
                            src_ptr, src_len, profile, fn, is_hlsl ? "hlsl" : "assembly",
                            elog[0] ? elog : "compile failed");
        }
        return D3DX_HR_D3DERR_INVALIDCALL;
    }
    uint32_t bytes = count * 4u;
    uint32_t version = tokens[0];
    uint32_t buf = tmnf_d3d9_d3dx_create_buffer(tokens, bytes);
    if (!buf) {
        d3dx_compile_set_error(pp_errors, "D3DXCompileShader: out of D3DX buffer memory");
        if (log && log_cap) {
            d3dx_log_append(log, log_cap, "(src=0x%08X, len=%u, profile=\"%s\", fn=\"%s\") -> E_OUTOFMEMORY",
                            src_ptr, src_len, profile, fn);
        }
        return D3DX_HR_E_OUTOFMEMORY;
    }
    if (pp_shader) d3dx_gw32(pp_shader, buf);
    uint32_t table = 0u;
    if (pp_ct) {
        uint32_t chr = d3dx_create_constant_table(tokens, count, pp_ct);
        if (chr != 0u) {
            if (pp_shader) d3dx_gw32(pp_shader, 0u);
            d3dx_compile_set_error(pp_errors, "D3DXCompileShader: constant table failed");
            if (log && log_cap) {
                d3dx_log_append(log, log_cap,
                                "(src=0x%08X, len=%u, profile=\"%s\", fn=\"%s\") -> 0x%08X (constant table)",
                                src_ptr, src_len, profile, fn, chr);
            }
            return chr;
        }
        table = d3dx_gr32(pp_ct);
    }
    if (log && log_cap) {
        d3dx_log_append(log, log_cap,
                        "(src=0x%08X, len=%u, profile=\"%s\", fn=\"%s\", flags=0x%X%s) -> S_OK "
                        "bytes=%u version=0x%08X shader=0x%08X",
                        src_ptr, src_len, profile, fn, flags, prepended ? ", profile prepended" : "",
                        bytes, version, buf);
        if (pp_ct) d3dx_log_append(log, log_cap, " table=0x%08X", table);
        if (is_hlsl && elog[0]) d3dx_log_append(log, log_cap, " %s", elog);
    }
    return D3DX_HR_OK;
}
static uint32_t d3dx_shader_size_at(uint32_t ptr) {
    if (!ptr || !d3dx_guest_ok(ptr, 4u)) return 0u;
    for (uint32_t i = 1u; i < 16384u; i++) {
        if (!d3dx_guest_ok(ptr + i * 4u, 4u)) return 0u;
        uint32_t tok = d3dx_gr32(ptr + i * 4u);
        if (tok == 0x0000FFFFu) return (i + 1u) * 4u;
        if ((tok & 0xFFFFu) == 0xFFFEu) {
            uint32_t n = (tok >> 16) & 0x7FFFu;
            if (n == 0u || n > 8192u) return 0u;
            i += n;
        }
    }
    return 0u;
}
static uint32_t d3dx_guest_find_comment(const uint32_t *args, int nargs,
                                        char *log, size_t log_cap) {
    uint32_t ptr = D3DX_ARG(0), fourcc = D3DX_ARG(1);
    uint32_t pp_data = D3DX_ARG(2), pp_size = D3DX_ARG(3);
    if (pp_data) d3dx_gw32(pp_data, 0u);
    if (pp_size) d3dx_gw32(pp_size, 0u);
    if (!ptr) {
        if (log && log_cap) d3dx_log_append(log, log_cap, "(shader=0x00000000, fourcc=0x%08X) -> D3DERR_INVALIDCALL", fourcc);
        return D3DX_HR_D3DERR_INVALIDCALL;
    }
    uint32_t ver = d3dx_gr32(ptr) >> 16;
    if (ver != 0x4658u && ver != 0x5458u && ver != 0x7FFEu && ver != 0x7FFFu &&
        ver != 0xFFFEu && ver != 0xFFFFu) {
        if (log && log_cap) d3dx_log_append(log, log_cap, "(shader=0x%08X, fourcc=0x%08X) -> D3DXERR_INVALIDDATA", ptr, fourcc);
        return D3DX_HR_D3DXERR_INVALIDDATA;
    }
    for (uint32_t i = 1u; i < 16384u; i++) {
        if (!d3dx_guest_ok(ptr + i * 4u, 4u)) break;
        uint32_t tok = d3dx_gr32(ptr + i * 4u);
        if (tok == 0x0000FFFFu) break;
        if ((tok & 0xFFFFu) == 0xFFFEu) {
            uint32_t n = (tok >> 16) & 0x7FFFu;
            if (n == 0u || n > 8192u) break;
            if (n >= 1u && d3dx_guest_ok(ptr + (i + 1u) * 4u, 4u) &&
                d3dx_gr32(ptr + (i + 1u) * 4u) == fourcc) {
                uint32_t data_ptr = ptr + (i + 2u) * 4u;
                uint32_t csize = (n - 1u) * 4u;
                if (pp_data) d3dx_gw32(pp_data, data_ptr);
                if (pp_size) d3dx_gw32(pp_size, csize);
                if (log && log_cap) {
                    d3dx_log_append(log, log_cap, "(shader=0x%08X, fourcc=0x%08X) -> S_OK data=0x%08X size=%u",
                                    ptr, fourcc, data_ptr, csize);
                }
                return D3DX_HR_OK;
            }
            i += n;
        }
    }
    if (log && log_cap) d3dx_log_append(log, log_cap, "(shader=0x%08X, fourcc=0x%08X) -> S_FALSE", ptr, fourcc);
    return 1u; /* S_FALSE */
}

/* ---- Vertex declarators and FVF ----------------------------------------- */

static uint32_t d3dx_decltype_size(uint32_t type) {
    static const uint8_t sizes[18] = { 4, 8, 12, 16, 4, 4, 4, 8, 4, 4, 8, 4, 8, 4, 4, 4, 8, 0 };
    return type < 18u ? sizes[type] : 0u;
}
static void d3dx_put_decl_elem(uint8_t *e, uint16_t stream, uint16_t offset,
                               uint8_t type, uint8_t method, uint8_t usage, uint8_t uidx) {
    e[0] = (uint8_t)stream; e[1] = (uint8_t)(stream >> 8);
    e[2] = (uint8_t)offset; e[3] = (uint8_t)(offset >> 8);
    e[4] = type; e[5] = method; e[6] = usage; e[7] = uidx;
}
static uint32_t d3dx_fvf_vertex_size(uint32_t fvf) {
    uint32_t sz = 0u;
    uint32_t pos = fvf & 0x400Eu;
    if (pos == 0x4002u) sz += 16u;
    else if (pos == 0x002u) sz += 12u;
    else if (pos == 0x004u) sz += 16u;
    else if (pos >= 0x006u && pos <= 0x00Eu) sz += 12u + ((pos - 0x004u) / 2u) * 4u;
    else return 0u;
    if (fvf & 0x010u) sz += 12u;
    if (fvf & 0x020u) sz += 4u;
    if (fvf & 0x040u) sz += 4u;
    if (fvf & 0x080u) sz += 4u;
    uint32_t nt = (fvf >> 8) & 0xFu;
    if (nt > 8u) return 0u;
    for (uint32_t i = 0u; i < nt; i++) {
        uint32_t fmt = (fvf >> (16u + i * 2u)) & 3u;
        sz += (fmt == 0u) ? 8u : (fmt == 1u) ? 12u : (fmt == 2u) ? 16u : 4u;
    }
    return sz;
}
static int d3dx_build_decl_fvf(uint32_t fvf, uint8_t *decl, uint32_t *count, uint32_t *vsize) {
    memset(decl, 0, 65u * 8u);
    uint32_t n = 0u;
    uint16_t off = 0u;
    uint32_t pos = fvf & 0x400Eu;
    if (pos == 0x4002u) {
        d3dx_put_decl_elem(decl + n * 8u, 0u, off, 3u, 0u, 0u, 0u); n++; off = (uint16_t)(off + 16u);
    } else if (pos == 0x002u) {
        d3dx_put_decl_elem(decl + n * 8u, 0u, off, 2u, 0u, 0u, 0u); n++; off = (uint16_t)(off + 12u);
    } else if (pos == 0x004u) {
        d3dx_put_decl_elem(decl + n * 8u, 0u, off, 3u, 0u, 9u, 0u); n++; off = (uint16_t)(off + 16u);
    } else if (pos >= 0x006u && pos <= 0x00Eu) {
        uint32_t nb = (pos - 0x004u) / 2u;
        d3dx_put_decl_elem(decl + n * 8u, 0u, off, 2u, 0u, 0u, 0u); n++; off = (uint16_t)(off + 12u);
        for (uint32_t i = 0u; i < nb; i++) {
            d3dx_put_decl_elem(decl + n * 8u, 0u, off, 0u, 0u, 1u, (uint8_t)i); n++; off = (uint16_t)(off + 4u);
        }
    } else {
        return 0;
    }
    if (fvf & 0x010u) { d3dx_put_decl_elem(decl + n * 8u, 0u, off, 2u, 0u, 3u, 0u); n++; off = (uint16_t)(off + 12u); }
    if (fvf & 0x020u) { d3dx_put_decl_elem(decl + n * 8u, 0u, off, 0u, 0u, 4u, 0u); n++; off = (uint16_t)(off + 4u); }
    if (fvf & 0x040u) { d3dx_put_decl_elem(decl + n * 8u, 0u, off, 4u, 0u, 10u, 0u); n++; off = (uint16_t)(off + 4u); }
    if (fvf & 0x080u) { d3dx_put_decl_elem(decl + n * 8u, 0u, off, 4u, 0u, 10u, 1u); n++; off = (uint16_t)(off + 4u); }
    uint32_t nt = (fvf >> 8) & 0xFu;
    if (nt > 8u) return 0;
    for (uint32_t i = 0u; i < nt; i++) {
        uint32_t fmt = (fvf >> (16u + i * 2u)) & 3u;
        uint8_t ty = (fmt == 0u) ? 1u : (fmt == 1u) ? 2u : (fmt == 2u) ? 3u : 0u;
        uint16_t sz = (fmt == 0u) ? 8u : (fmt == 1u) ? 12u : (fmt == 2u) ? 16u : 4u;
        d3dx_put_decl_elem(decl + n * 8u, 0u, off, ty, 0u, 5u, (uint8_t)i);
        n++; off = (uint16_t)(off + sz);
    }
    if (count) *count = n;
    if (vsize) *vsize = off;
    if (n < 65u) decl[n * 8u] = 0xFFu;
    return n > 0;
}
static uint32_t d3dx_guest_declarator_from_fvf(const uint32_t *args, int nargs,
                                               char *log, size_t log_cap) {
    uint32_t fvf = D3DX_ARG(0), out = D3DX_ARG(1);
    if (!out || !d3dx_guest_ok(out, 65u * 8u)) {
        if (log && log_cap) d3dx_log_append(log, log_cap, "(fvf=0x%08X) -> D3DERR_INVALIDCALL (bad out)", fvf);
        return D3DX_HR_D3DERR_INVALIDCALL;
    }
    uint8_t decl[65u * 8u];
    uint32_t count = 0u, vsize = 0u;
    if (!d3dx_build_decl_fvf(fvf, decl, &count, &vsize)) {
        memset(decl, 0, sizeof(decl));
        for (uint32_t i = 0u; i < 65u * 8u; i++) d3dx_gw8(out + i, 0u);
        if (log && log_cap) d3dx_log_append(log, log_cap, "(fvf=0x%08X, decl=0x%08X) -> D3DERR_INVALIDCALL", fvf, out);
        return D3DX_HR_D3DERR_INVALIDCALL;
    }
    for (uint32_t i = 0u; i < 65u * 8u; i++) d3dx_gw8(out + i, decl[i]);
    if (log && log_cap) {
        d3dx_log_append(log, log_cap, "(fvf=0x%08X, decl=0x%08X) -> S_OK elements=%u size=%u",
                        fvf, out, count, vsize);
    }
    return D3DX_HR_OK;
}
static uint32_t d3dx_guest_fvf_from_declarator(const uint32_t *args, int nargs,
                                               char *log, size_t log_cap) {
    uint32_t ptr = D3DX_ARG(0), out = D3DX_ARG(1);
    if (out) d3dx_gw32(out, 0u);
    if (!ptr || !out) {
        if (log && log_cap) d3dx_log_append(log, log_cap, "(decl=0x%08X, out=0x%08X) -> D3DERR_INVALIDCALL", ptr, out);
        return D3DX_HR_D3DERR_INVALIDCALL;
    }
    uint32_t fvf = 0u, nt = 0u, blend = 0u, possize = 0u, ended = 0u;
    for (uint32_t i = 0u; i < 65u; i++) {
        uint32_t e = ptr + i * 8u;
        if (!d3dx_guest_ok(e, 8u)) break;
        uint32_t stream = d3dx_gr16(e + 0u);
        uint32_t type = d3dx_gr8(e + 4u), method = d3dx_gr8(e + 5u);
        uint32_t usage = d3dx_gr8(e + 6u), uidx = d3dx_gr8(e + 7u);
        if (stream == 0xFFu) { ended = 1u; break; }
        if (stream != 0u || method != 0u) break;
        if (usage == 0u) {
            if (type == 2u) possize = 0x002u;
            else if (type == 3u) possize = 0x4002u;
            else break;
        } else if (usage == 9u) {
            if (type != 3u) break;
            possize = 0x004u;
        } else if (usage == 3u) {
            if (type != 2u) break;
            fvf |= 0x010u;
        } else if (usage == 4u) {
            if (type != 0u) break;
            fvf |= 0x020u;
        } else if (usage == 10u) {
            if (type != 4u || uidx > 1u) break;
            fvf |= (uidx == 0u) ? 0x040u : 0x080u;
        } else if (usage == 1u) {
            if (type != 0u || uidx != blend) break;
            blend++;
        } else if (usage == 5u) {
            if (uidx != nt || nt >= 8u) break;
            uint32_t fmt;
            if (type == 0u) fmt = 3u;
            else if (type == 1u) fmt = 0u;
            else if (type == 2u) fmt = 1u;
            else if (type == 3u) fmt = 2u;
            else break;
            fvf |= fmt << (16u + uidx * 2u);
            nt++;
        } else {
            break;
        }
    }
    if (!ended || possize == 0u) {
        if (log && log_cap) d3dx_log_append(log, log_cap, "(decl=0x%08X) -> D3DERR_INVALIDCALL", ptr);
        return D3DX_HR_D3DERR_INVALIDCALL;
    }
    if (blend > 0u) {
        if (possize != 0x002u || blend > 5u) {
            if (log && log_cap) d3dx_log_append(log, log_cap, "(decl=0x%08X) -> D3DERR_INVALIDCALL", ptr);
            return D3DX_HR_D3DERR_INVALIDCALL;
        }
        possize = 0x004u + blend * 2u;
    }
    fvf |= possize | (nt << 8);
    d3dx_gw32(out, fvf);
    if (log && log_cap) d3dx_log_append(log, log_cap, "(decl=0x%08X, out=0x%08X) -> S_OK fvf=0x%08X", ptr, out, fvf);
    return D3DX_HR_OK;
}
static uint32_t d3dx_guest_decl_length(const uint32_t *args, int nargs, char *log, size_t log_cap) {
    uint32_t ptr = D3DX_ARG(0);
    uint32_t n = 0u;
    if (ptr) {
        for (uint32_t i = 0u; i < 65u; i++) {
            uint32_t e = ptr + i * 8u;
            if (!d3dx_guest_ok(e, 2u)) break;
            if (d3dx_gr16(e) == 0xFFu) break;
            n++;
        }
    }
    if (log && log_cap) d3dx_log_append(log, log_cap, "(decl=0x%08X) -> %u", ptr, n);
    return n;
}
static uint32_t d3dx_guest_decl_vertex_size(const uint32_t *args, int nargs, char *log, size_t log_cap) {
    uint32_t ptr = D3DX_ARG(0), stream = D3DX_ARG(1);
    uint32_t best = 0u;
    if (ptr) {
        for (uint32_t i = 0u; i < 65u; i++) {
            uint32_t e = ptr + i * 8u;
            if (!d3dx_guest_ok(e, 8u)) break;
            uint32_t st = d3dx_gr16(e + 0u);
            if (st == 0xFFu) break;
            if (st != stream) continue;
            uint32_t off = d3dx_gr16(e + 2u), type = d3dx_gr8(e + 4u);
            uint32_t end = off + d3dx_decltype_size(type);
            if (end > best) best = end;
        }
    }
    if (log && log_cap) d3dx_log_append(log, log_cap, "(decl=0x%08X, stream=%u) -> %u", ptr, stream, best);
    return best;
}
static uint32_t d3dx_guest_fvf_vertex_size(const uint32_t *args, int nargs, char *log, size_t log_cap) {
    uint32_t fvf = D3DX_ARG(0);
    uint32_t size = d3dx_fvf_vertex_size(fvf);
    if (log && log_cap) d3dx_log_append(log, log_cap, "(fvf=0x%08X) -> %u", fvf, size);
    return size;
}

/* ---- Matrix and vector math --------------------------------------------- */

static void d3dx_mat_identity(float *m) {
    memset(m, 0, 16u * sizeof(float));
    m[0] = m[5] = m[10] = m[15] = 1.0f;
}
static void d3dx_mat_mul(const float *a, const float *b, float *o) {
    float t[16];
    for (int r = 0; r < 4; r++) {
        for (int c = 0; c < 4; c++) {
            float sum = 0.0f;
            for (int k = 0; k < 4; k++) sum += a[r * 4 + k] * b[k * 4 + c];
            t[r * 4 + c] = sum;
        }
    }
    memcpy(o, t, sizeof(t));
}
static int d3dx_vec_normalize(float *v, int n) {
    float len2 = 0.0f;
    for (int i = 0; i < n; i++) len2 += v[i] * v[i];
    if (len2 <= 1e-24f) {
        for (int i = 0; i < n; i++) v[i] = 0.0f;
        return 0;
    }
    float inv = 1.0f / sqrtf(len2);
    for (int i = 0; i < n; i++) v[i] *= inv;
    return 1;
}
static uint32_t d3dx_guest_matrix2(const char *name, const uint32_t *args, int nargs,
                                   char *log, size_t log_cap, int *handled) {
    *handled = 1;
    if (strcmp(name, "D3DXMatrixIdentity") == 0) {
        uint32_t out = D3DX_ARG(0);
        float m[16];
        d3dx_mat_identity(m);
        if (out) d3dx_put_f32s(out, m, 16);
        if (log && log_cap) d3dx_log_append(log, log_cap, "(out=0x%08X) -> 0x%08X", out, out);
        return out;
    }
    if (strcmp(name, "D3DXMatrixMultiply") == 0 || strcmp(name, "D3DXMatrixMultiplyTranspose") == 0) {
        int tr = (strcmp(name, "D3DXMatrixMultiplyTranspose") == 0);
        uint32_t out = D3DX_ARG(0), pa = D3DX_ARG(1), pb = D3DX_ARG(2);
        float a[16], b[16], m[16];
        d3dx_get_f32s(pa, a, 16);
        d3dx_get_f32s(pb, b, 16);
        d3dx_mat_mul(a, b, m);
        if (tr) tmnf_d3dx_matrix_transpose(m, m);
        if (out) d3dx_put_f32s(out, m, 16);
        if (log && log_cap) {
            d3dx_log_append(log, log_cap, "(out=0x%08X, a=0x%08X, b=0x%08X) -> 0x%08X", out, pa, pb, out);
        }
        return out;
    }
    if (strcmp(name, "D3DXMatrixScaling") == 0) {
        uint32_t out = D3DX_ARG(0);
        float m[16];
        memset(m, 0, sizeof(m));
        m[0] = d3dx_bits_f32(D3DX_ARG(1));
        m[5] = d3dx_bits_f32(D3DX_ARG(2));
        m[10] = d3dx_bits_f32(D3DX_ARG(3));
        m[15] = 1.0f;
        if (out) d3dx_put_f32s(out, m, 16);
        if (log && log_cap) {
            d3dx_log_append(log, log_cap, "(out=0x%08X, sx=%.3f, sy=%.3f, sz=%.3f) -> 0x%08X",
                            out, m[0], m[5], m[10], out);
        }
        return out;
    }
    if (strcmp(name, "D3DXMatrixRotationX") == 0 || strcmp(name, "D3DXMatrixRotationY") == 0 ||
        strcmp(name, "D3DXMatrixRotationZ") == 0) {
        uint32_t out = D3DX_ARG(0);
        float angle = d3dx_bits_f32(D3DX_ARG(1));
        float c = cosf(angle), s = sinf(angle);
        float m[16];
        d3dx_mat_identity(m);
        if (name[18] == 'X') { m[5] = c; m[6] = s; m[9] = -s; m[10] = c; }
        else if (name[18] == 'Y') { m[0] = c; m[2] = -s; m[8] = s; m[10] = c; }
        else { m[0] = c; m[1] = s; m[4] = -s; m[5] = c; }
        if (out) d3dx_put_f32s(out, m, 16);
        if (log && log_cap) d3dx_log_append(log, log_cap, "(out=0x%08X, angle=%.4f) -> 0x%08X", out, angle, out);
        return out;
    }
    if (strcmp(name, "D3DXMatrixPerspectiveFovLH") == 0) {
        uint32_t out = D3DX_ARG(0);
        float fovy = d3dx_bits_f32(D3DX_ARG(1));
        float aspect = d3dx_bits_f32(D3DX_ARG(2));
        float zn = d3dx_bits_f32(D3DX_ARG(3));
        float zf = d3dx_bits_f32(D3DX_ARG(4));
        float m[16];
        memset(m, 0, sizeof(m));
        float t = tanf(fovy * 0.5f);
        if (t != 0.0f && aspect != 0.0f && zf != zn) {
            float yScale = 1.0f / t;
            m[0] = yScale / aspect;
            m[5] = yScale;
            m[10] = zf / (zf - zn);
            m[11] = 1.0f;
            m[14] = -zn * zf / (zf - zn);
        }
        if (out) d3dx_put_f32s(out, m, 16);
        if (log && log_cap) {
            d3dx_log_append(log, log_cap, "(out=0x%08X, fovy=%.4f, aspect=%.4f, zn=%.4f, zf=%.4f) -> 0x%08X",
                            out, fovy, aspect, zn, zf, out);
        }
        return out;
    }
    if (strcmp(name, "D3DXMatrixOrthoLH") == 0) {
        uint32_t out = D3DX_ARG(0);
        float w = d3dx_bits_f32(D3DX_ARG(1));
        float h = d3dx_bits_f32(D3DX_ARG(2));
        float zn = d3dx_bits_f32(D3DX_ARG(3));
        float zf = d3dx_bits_f32(D3DX_ARG(4));
        float m[16];
        d3dx_mat_identity(m);
        if (w != 0.0f && h != 0.0f && zf != zn) {
            m[0] = 2.0f / w;
            m[5] = 2.0f / h;
            m[10] = 1.0f / (zf - zn);
            m[14] = -zn / (zf - zn);
        }
        if (out) d3dx_put_f32s(out, m, 16);
        if (log && log_cap) {
            d3dx_log_append(log, log_cap, "(out=0x%08X, w=%.4f, h=%.4f, zn=%.4f, zf=%.4f) -> 0x%08X",
                            out, w, h, zn, zf, out);
        }
        return out;
    }
    if (strcmp(name, "D3DXMatrixDeterminant") == 0) {
        uint32_t in = D3DX_ARG(0);
        float a[16], tmp[16], det = 0.0f;
        d3dx_get_f32s(in, a, 16);
        (void)tmnf_d3dx_matrix_inverse(a, tmp, &det);
        if (log && log_cap) d3dx_log_append(log, log_cap, "(m=0x%08X) -> %.6f", in, det);
        return d3dx_f32_bits(det);
    }
    *handled = 0;
    return 0;
}

static uint32_t d3dx_vec_log_out(char *log, size_t cap, uint32_t out) {
    if (log && cap) d3dx_log_append(log, cap, "(out=0x%08X) -> 0x%08X", out, out);
    return out;
}
static uint32_t d3dx_guest_vector(const char *name, const uint32_t *args, int nargs,
                                  char *log, size_t log_cap, int *handled) {
    *handled = 1;
    int dim = 0;
    const char *fn = NULL;
    if (strncmp(name, "D3DXVec2", 8u) == 0) { dim = 2; fn = name + 8; }
    else if (strncmp(name, "D3DXVec3", 8u) == 0) { dim = 3; fn = name + 8; }
    else if (strncmp(name, "D3DXVec4", 8u) == 0) { dim = 4; fn = name + 8; }
    if (!fn) { *handled = 0; return 0; }
    if (strcmp(fn, "Length") == 0) {
        uint32_t p = D3DX_ARG(0);
        float v[4] = {0,0,0,0};
        if (d3dx_guest_ok(p, (uint32_t)dim * 4u)) d3dx_get_f32s(p, v, dim);
        float len = 0.0f;
        for (int i = 0; i < dim; i++) len += v[i] * v[i];
        len = sqrtf(len);
        if (log && log_cap) d3dx_log_append(log, log_cap, "(v=0x%08X) -> %.6f", p, len);
        return d3dx_f32_bits(len);
    }
    if (strcmp(fn, "Dot") == 0) {
        uint32_t pa = D3DX_ARG(0), pb = D3DX_ARG(1);
        float a[4] = {0,0,0,0}, b[4] = {0,0,0,0};
        if (d3dx_guest_ok(pa, (uint32_t)dim * 4u)) d3dx_get_f32s(pa, a, dim);
        if (d3dx_guest_ok(pb, (uint32_t)dim * 4u)) d3dx_get_f32s(pb, b, dim);
        float d = 0.0f;
        for (int i = 0; i < dim; i++) d += a[i] * b[i];
        if (log && log_cap) d3dx_log_append(log, log_cap, "(a=0x%08X, b=0x%08X) -> %.6f", pa, pb, d);
        return d3dx_f32_bits(d);
    }
    if (strcmp(fn, "Normalize") == 0) {
        uint32_t out = D3DX_ARG(0), pin = D3DX_ARG(1);
        float v[4] = {0,0,0,0};
        if (!out || !d3dx_guest_ok(out, (uint32_t)dim * 4u)) {
            if (log && log_cap) d3dx_log_append(log, log_cap, "(out=0x%08X) -> D3DERR_INVALIDCALL", out);
            return 0u;
        }
        if (d3dx_guest_ok(pin, (uint32_t)dim * 4u)) d3dx_get_f32s(pin, v, dim);
        (void)d3dx_vec_normalize(v, dim);
        d3dx_put_f32s(out, v, dim);
        return d3dx_vec_log_out(log, log_cap, out);
    }
    if (strcmp(fn, "Cross") == 0 && dim == 3) {
        uint32_t out = D3DX_ARG(0), pa = D3DX_ARG(1), pb = D3DX_ARG(2);
        float a[3] = {0,0,0}, b[3] = {0,0,0}, o[3];
        if (!out || !d3dx_guest_ok(out, 12u)) {
            if (log && log_cap) d3dx_log_append(log, log_cap, "(out=0x%08X) -> D3DERR_INVALIDCALL", out);
            return 0u;
        }
        if (d3dx_guest_ok(pa, 12u)) d3dx_get_f32s(pa, a, 3);
        if (d3dx_guest_ok(pb, 12u)) d3dx_get_f32s(pb, b, 3);
        o[0] = a[1] * b[2] - a[2] * b[1];
        o[1] = a[2] * b[0] - a[0] * b[2];
        o[2] = a[0] * b[1] - a[1] * b[0];
        d3dx_put_f32s(out, o, 3);
        return d3dx_vec_log_out(log, log_cap, out);
    }
    if (strcmp(fn, "Add") == 0 || strcmp(fn, "Subtract") == 0 ||
        strcmp(fn, "Minimize") == 0 || strcmp(fn, "Maximize") == 0) {
        uint32_t out = D3DX_ARG(0), pa = D3DX_ARG(1), pb = D3DX_ARG(2);
        float a[4] = {0,0,0,0}, b[4] = {0,0,0,0}, o[4] = {0,0,0,0};
        if (!out || !d3dx_guest_ok(out, (uint32_t)dim * 4u)) {
            if (log && log_cap) d3dx_log_append(log, log_cap, "(out=0x%08X) -> D3DERR_INVALIDCALL", out);
            return 0u;
        }
        if (d3dx_guest_ok(pa, (uint32_t)dim * 4u)) d3dx_get_f32s(pa, a, dim);
        if (d3dx_guest_ok(pb, (uint32_t)dim * 4u)) d3dx_get_f32s(pb, b, dim);
        for (int i = 0; i < dim; i++) {
            if (strcmp(fn, "Add") == 0) o[i] = a[i] + b[i];
            else if (strcmp(fn, "Subtract") == 0) o[i] = a[i] - b[i];
            else if (strcmp(fn, "Minimize") == 0) o[i] = a[i] < b[i] ? a[i] : b[i];
            else o[i] = a[i] > b[i] ? a[i] : b[i];
        }
        d3dx_put_f32s(out, o, dim);
        return d3dx_vec_log_out(log, log_cap, out);
    }
    if (strcmp(fn, "Scale") == 0) {
        uint32_t out = D3DX_ARG(0), pa = D3DX_ARG(1);
        float s = d3dx_bits_f32(D3DX_ARG(2));
        float a[4] = {0,0,0,0}, o[4] = {0,0,0,0};
        if (!out || !d3dx_guest_ok(out, (uint32_t)dim * 4u)) {
            if (log && log_cap) d3dx_log_append(log, log_cap, "(out=0x%08X) -> D3DERR_INVALIDCALL", out);
            return 0u;
        }
        if (d3dx_guest_ok(pa, (uint32_t)dim * 4u)) d3dx_get_f32s(pa, a, dim);
        for (int i = 0; i < dim; i++) o[i] = a[i] * s;
        d3dx_put_f32s(out, o, dim);
        return d3dx_vec_log_out(log, log_cap, out);
    }
    if (strcmp(fn, "Lerp") == 0) {
        uint32_t out = D3DX_ARG(0), pa = D3DX_ARG(1), pb = D3DX_ARG(2);
        float s = d3dx_bits_f32(D3DX_ARG(3));
        float a[4] = {0,0,0,0}, b[4] = {0,0,0,0}, o[4] = {0,0,0,0};
        if (!out || !d3dx_guest_ok(out, (uint32_t)dim * 4u)) {
            if (log && log_cap) d3dx_log_append(log, log_cap, "(out=0x%08X) -> D3DERR_INVALIDCALL", out);
            return 0u;
        }
        if (d3dx_guest_ok(pa, (uint32_t)dim * 4u)) d3dx_get_f32s(pa, a, dim);
        if (d3dx_guest_ok(pb, (uint32_t)dim * 4u)) d3dx_get_f32s(pb, b, dim);
        for (int i = 0; i < dim; i++) o[i] = a[i] + (b[i] - a[i]) * s;
        d3dx_put_f32s(out, o, dim);
        return d3dx_vec_log_out(log, log_cap, out);
    }
    if (dim == 3 && (strcmp(fn, "TransformCoord") == 0 || strcmp(fn, "TransformNormal") == 0 ||
                     strcmp(fn, "Transform") == 0)) {
        uint32_t out = D3DX_ARG(0), pv = D3DX_ARG(1), pm = D3DX_ARG(2);
        int coord = (strcmp(fn, "TransformCoord") == 0);
        int normal = (strcmp(fn, "TransformNormal") == 0);
        int outn = (strcmp(fn, "Transform") == 0) ? 4 : 3;
        float v[3] = {0,0,0}, m[16], o[4] = {0,0,0,0};
        if (!out || !d3dx_guest_ok(out, (uint32_t)outn * 4u)) {
            if (log && log_cap) d3dx_log_append(log, log_cap, "(out=0x%08X) -> D3DERR_INVALIDCALL", out);
            return 0u;
        }
        if (d3dx_guest_ok(pv, 12u)) d3dx_get_f32s(pv, v, 3);
        d3dx_get_f32s(pm, m, 16);
        if (normal) {
            o[0] = v[0] * m[0] + v[1] * m[4] + v[2] * m[8];
            o[1] = v[0] * m[1] + v[1] * m[5] + v[2] * m[9];
            o[2] = v[0] * m[2] + v[1] * m[6] + v[2] * m[10];
        } else {
            o[0] = v[0] * m[0] + v[1] * m[4] + v[2] * m[8] + m[12];
            o[1] = v[0] * m[1] + v[1] * m[5] + v[2] * m[9] + m[13];
            o[2] = v[0] * m[2] + v[1] * m[6] + v[2] * m[10] + m[14];
            o[3] = v[0] * m[3] + v[1] * m[7] + v[2] * m[11] + m[15];
            if (coord && o[3] != 0.0f) { o[0] /= o[3]; o[1] /= o[3]; o[2] /= o[3]; }
        }
        d3dx_put_f32s(out, o, outn);
        return d3dx_vec_log_out(log, log_cap, out);
    }
    if (dim == 4 && strcmp(fn, "Transform") == 0) {
        uint32_t out = D3DX_ARG(0), pv = D3DX_ARG(1), pm = D3DX_ARG(2);
        float v[4] = {0,0,0,0}, m[16], o[4] = {0,0,0,0};
        if (!out || !d3dx_guest_ok(out, 16u)) {
            if (log && log_cap) d3dx_log_append(log, log_cap, "(out=0x%08X) -> D3DERR_INVALIDCALL", out);
            return 0u;
        }
        if (d3dx_guest_ok(pv, 16u)) d3dx_get_f32s(pv, v, 4);
        d3dx_get_f32s(pm, m, 16);
        for (int c = 0; c < 4; c++) {
            o[c] = v[0] * m[c] + v[1] * m[4 + c] + v[2] * m[8 + c] + v[3] * m[12 + c];
        }
        d3dx_put_f32s(out, o, 4);
        return d3dx_vec_log_out(log, log_cap, out);
    }
    *handled = 0;
    return 0;
}

/* ---- Buffer, texture, mesh and effect pool creation --------------------- */

static uint32_t d3dx_guest_create_buffer(const uint32_t *args, int nargs, char *log, size_t log_cap) {
    uint32_t size = D3DX_ARG(0), pp = D3DX_ARG(1);
    if (pp) d3dx_gw32(pp, 0u);
    if (!pp || size == 0u || size > 64u * 1024u * 1024u) {
        if (log && log_cap) d3dx_log_append(log, log_cap, "(size=%u, pp=0x%08X) -> D3DERR_INVALIDCALL", size, pp);
        return D3DX_HR_D3DERR_INVALIDCALL;
    }
    uint8_t *zero = (uint8_t *)calloc(1u, size);
    if (!zero) return D3DX_HR_E_OUTOFMEMORY;
    uint32_t buf = tmnf_d3d9_d3dx_create_buffer(zero, size);
    free(zero);
    if (!buf) {
        if (log && log_cap) d3dx_log_append(log, log_cap, "(size=%u, pp=0x%08X) -> E_OUTOFMEMORY", size, pp);
        return D3DX_HR_E_OUTOFMEMORY;
    }
    d3dx_gw32(pp, buf);
    if (log && log_cap) d3dx_log_append(log, log_cap, "(size=%u, pp=0x%08X) -> S_OK buffer=0x%08X", size, pp, buf);
    return D3DX_HR_OK;
}
static uint32_t d3dx_guest_create_texture_like(const char *name, const uint32_t *args, int nargs,
                                               char *log, size_t log_cap) {
    uint32_t device = D3DX_ARG(0);
    uint32_t out_arg = (strcmp(name, "D3DXCreateTexture") == 0) ? 7u :
                       (strcmp(name, "D3DXCreateCubeTexture") == 0) ? 6u : 8u;
    uint32_t pp = (out_arg < (uint32_t)nargs) ? args[out_arg] : 0u;
    if (pp) d3dx_gw32(pp, 0u);
    if (!device || !pp) {
        if (log && log_cap) d3dx_log_append(log, log_cap, "(device=0x%08X, pp=0x%08X) -> D3DERR_INVALIDCALL", device, pp);
        return D3DX_HR_D3DERR_INVALIDCALL;
    }
    uint32_t a[9];
    uint32_t hr = 0x80004001u;
    if (strcmp(name, "D3DXCreateTexture") == 0) {
        memset(a, 0, sizeof(a));
        uint32_t w = d3dx_dim_or_default(D3DX_ARG(1), 1u);
        uint32_t h = d3dx_dim_or_default(D3DX_ARG(2), 1u);
        uint32_t lv = D3DX_ARG(3) == D3DX_DEFAULT_DIM || D3DX_ARG(3) == D3DX_DEFAULT_NONPOW2_DIM ? 0u : D3DX_ARG(3);
        a[0] = w; a[1] = h; a[2] = lv;
        a[3] = D3DX_ARG(4); a[4] = D3DX_ARG(5); a[5] = D3DX_ARG(6); a[6] = pp;
        hr = d3dx_d3d9_call(device, 23u, a, 8);
    } else if (strcmp(name, "D3DXCreateCubeTexture") == 0) {
        memset(a, 0, sizeof(a));
        a[0] = d3dx_dim_or_default(D3DX_ARG(1), 1u); a[1] = D3DX_ARG(2); a[2] = D3DX_ARG(3);
        a[3] = D3DX_ARG(4); a[4] = D3DX_ARG(5); a[5] = pp;
        hr = d3dx_d3d9_call(device, 25u, a, 7);
    } else {
        memset(a, 0, sizeof(a));
        a[0] = d3dx_dim_or_default(D3DX_ARG(1), 1u); a[1] = d3dx_dim_or_default(D3DX_ARG(2), 1u);
        a[2] = d3dx_dim_or_default(D3DX_ARG(3), 1u); a[3] = D3DX_ARG(4);
        a[4] = D3DX_ARG(5); a[5] = D3DX_ARG(6); a[6] = D3DX_ARG(7); a[7] = pp;
        hr = d3dx_d3d9_call(device, 24u, a, 9);
    }
    uint32_t obj = d3dx_gr32(pp);
    if (hr == 0u && obj == 0u) {
        hr = D3DX_HR_E_OUTOFMEMORY;
        d3dx_gw32(pp, 0u);
    }
    if (log && log_cap) {
        d3dx_log_append(log, log_cap, "(device=0x%08X) -> %s 0x%08X object=0x%08X",
                        device, hr == 0u ? "S_OK" : "HR", hr, obj);
    }
    return hr;
}

/* Small x86 thiscall stubs for guest COM objects (mesh, effect pool). */
static uint32_t d3dx_emit_ret_imm(uint32_t addr, uint32_t imm, uint16_t nargs) {
    uint32_t p = addr;
    uint16_t retb = (uint16_t)((nargs + 1u) * 4u);
    d3dx_gw8(p++, 0xB8u);
    for (int i = 0; i < 4; i++) d3dx_gw8(p++, (uint8_t)(imm >> (i * 8)));
    d3dx_gw8(p++, 0xC2u);
    d3dx_gw8(p++, (uint8_t)retb);
    d3dx_gw8(p++, (uint8_t)(retb >> 8));
    return p;
}
static uint32_t d3dx_emit_field_ret(uint32_t addr, uint32_t off, uint16_t nargs) {
    uint32_t p = addr;
    uint16_t retb = (uint16_t)((nargs + 1u) * 4u);
    d3dx_gw8(p++, 0x8Bu); d3dx_gw8(p++, 0x44u); d3dx_gw8(p++, 0x24u); d3dx_gw8(p++, 0x04u);
    d3dx_gw8(p++, 0x8Bu); d3dx_gw8(p++, 0x80u);
    for (int i = 0; i < 4; i++) d3dx_gw8(p++, (uint8_t)(off >> (i * 8)));
    d3dx_gw8(p++, 0xC2u);
    d3dx_gw8(p++, (uint8_t)retb);
    d3dx_gw8(p++, (uint8_t)(retb >> 8));
    return p;
}
static uint32_t d3dx_emit_out_field(uint32_t addr, uint32_t off, uint32_t arg_index, uint16_t nargs) {
    uint32_t p = addr;
    uint16_t retb = (uint16_t)((nargs + 1u) * 4u);
    uint8_t disp = (uint8_t)(8u + 4u * arg_index);
    d3dx_gw8(p++, 0x8Bu); d3dx_gw8(p++, 0x4Cu); d3dx_gw8(p++, 0x24u); d3dx_gw8(p++, 0x04u);
    d3dx_gw8(p++, 0x8Bu); d3dx_gw8(p++, 0x89u);
    for (int i = 0; i < 4; i++) d3dx_gw8(p++, (uint8_t)(off >> (i * 8)));
    d3dx_gw8(p++, 0x8Bu); d3dx_gw8(p++, 0x44u); d3dx_gw8(p++, 0x24u); d3dx_gw8(p++, disp);
    d3dx_gw8(p++, 0x89u); d3dx_gw8(p++, 0x08u);
    d3dx_gw8(p++, 0x31u); d3dx_gw8(p++, 0xC0u);
    d3dx_gw8(p++, 0xC2u);
    d3dx_gw8(p++, (uint8_t)retb);
    d3dx_gw8(p++, (uint8_t)(retb >> 8));
    return p;
}
static uint32_t d3dx_emit_zero_out(uint32_t addr, uint32_t arg_index, uint16_t nargs, uint32_t retval) {
    uint32_t p = addr;
    uint16_t retb = (uint16_t)((nargs + 1u) * 4u);
    uint8_t disp = (uint8_t)(8u + 4u * arg_index);
    d3dx_gw8(p++, 0x8Bu); d3dx_gw8(p++, 0x44u); d3dx_gw8(p++, 0x24u); d3dx_gw8(p++, disp);
    d3dx_gw8(p++, 0xC7u); d3dx_gw8(p++, 0x00u);
    d3dx_gw8(p++, 0x00u); d3dx_gw8(p++, 0x00u); d3dx_gw8(p++, 0x00u); d3dx_gw8(p++, 0x00u);
    d3dx_gw8(p++, 0xB8u);
    for (int i = 0; i < 4; i++) d3dx_gw8(p++, (uint8_t)(retval >> (i * 8)));
    d3dx_gw8(p++, 0xC2u);
    d3dx_gw8(p++, (uint8_t)retb);
    d3dx_gw8(p++, (uint8_t)(retb >> 8));
    return p;
}
static uint32_t d3dx_emit_query_interface(uint32_t addr) {
    uint32_t p = addr;
    d3dx_gw8(p++, 0x8Bu); d3dx_gw8(p++, 0x44u); d3dx_gw8(p++, 0x24u); d3dx_gw8(p++, 0x08u);
    d3dx_gw8(p++, 0x8Bu); d3dx_gw8(p++, 0x4Cu); d3dx_gw8(p++, 0x24u); d3dx_gw8(p++, 0x04u);
    d3dx_gw8(p++, 0x89u); d3dx_gw8(p++, 0x08u);
    d3dx_gw8(p++, 0x31u); d3dx_gw8(p++, 0xC0u);
    d3dx_gw8(p++, 0xC2u); d3dx_gw8(p++, 0x0Cu); d3dx_gw8(p++, 0x00u);
    return p;
}
static uint32_t d3dx_emit_get_declaration(uint32_t addr, uint32_t decl_off, uint32_t dwords) {
    uint32_t p = addr;
    d3dx_gw8(p++, 0x56u);
    d3dx_gw8(p++, 0x57u);
    d3dx_gw8(p++, 0x8Bu); d3dx_gw8(p++, 0x7Cu); d3dx_gw8(p++, 0x24u); d3dx_gw8(p++, 0x10u);
    d3dx_gw8(p++, 0x8Bu); d3dx_gw8(p++, 0x74u); d3dx_gw8(p++, 0x24u); d3dx_gw8(p++, 0x0Cu);
    d3dx_gw8(p++, 0x8Bu); d3dx_gw8(p++, 0xB6u);
    for (int i = 0; i < 4; i++) d3dx_gw8(p++, (uint8_t)(decl_off >> (i * 8)));
    d3dx_gw8(p++, 0xB9u);
    for (int i = 0; i < 4; i++) d3dx_gw8(p++, (uint8_t)(dwords >> (i * 8)));
    d3dx_gw8(p++, 0xF3u); d3dx_gw8(p++, 0xA5u);
    d3dx_gw8(p++, 0x5Fu);
    d3dx_gw8(p++, 0x5Eu);
    d3dx_gw8(p++, 0x31u); d3dx_gw8(p++, 0xC0u);
    d3dx_gw8(p++, 0xC2u); d3dx_gw8(p++, 0x08u); d3dx_gw8(p++, 0x00u);
    return p;
}

#define D3DX_MESH_OFF_DEVICE   8u
#define D3DX_MESH_OFF_VB      12u
#define D3DX_MESH_OFF_IB      16u
#define D3DX_MESH_OFF_VDATA   20u
#define D3DX_MESH_OFF_IDATA   24u
#define D3DX_MESH_OFF_ADATA   28u
#define D3DX_MESH_OFF_FACES   32u
#define D3DX_MESH_OFF_VERTS   36u
#define D3DX_MESH_OFF_FVF     40u
#define D3DX_MESH_OFF_VBYTES  44u
#define D3DX_MESH_OFF_OPTIONS 48u
#define D3DX_MESH_OFF_DECL    52u
#define D3DX_MESH_SLOTS       29u
#define D3DX_MESH_STUB_STRIDE 64u

static uint32_t d3dx_guest_create_mesh_impl(uint32_t faces, uint32_t verts, uint32_t options,
                                            uint32_t fvf_or_decl, uint32_t device, uint32_t pp_mesh,
                                            int is_fvf, char *log, size_t log_cap) {
    if (pp_mesh) d3dx_gw32(pp_mesh, 0u);
    if (!pp_mesh || !device || faces == 0u || verts == 0u || faces > 0x100000u || verts > 0x400000u) {
        if (log && log_cap) {
            d3dx_log_append(log, log_cap, "(faces=%u, verts=%u) -> D3DERR_INVALIDCALL", faces, verts);
        }
        return D3DX_HR_D3DERR_INVALIDCALL;
    }
    uint8_t decl[65u * 8u];
    uint32_t decl_count = 0u, bpv = 0u, fvf = 0u;
    if (is_fvf) {
        fvf = fvf_or_decl;
        if (!d3dx_build_decl_fvf(fvf, decl, &decl_count, &bpv) || bpv == 0u) {
            if (log && log_cap) d3dx_log_append(log, log_cap, "(fvf=0x%08X) -> D3DERR_INVALIDCALL", fvf);
            return D3DX_HR_D3DERR_INVALIDCALL;
        }
    } else {
        if (!fvf_or_decl || !d3dx_guest_ok(fvf_or_decl, 8u)) {
            if (log && log_cap) d3dx_log_append(log, log_cap, "(decl=0x%08X) -> D3DERR_INVALIDCALL", fvf_or_decl);
            return D3DX_HR_D3DERR_INVALIDCALL;
        }
        memset(decl, 0, sizeof(decl));
        uint32_t ended = 0u, best = 0u;
        for (uint32_t i = 0u; i < 65u; i++) {
            uint32_t e = fvf_or_decl + i * 8u;
            if (!d3dx_guest_ok(e, 8u)) break;
            for (uint32_t k = 0u; k < 8u; k++) decl[i * 8u + k] = d3dx_gr8(e + k);
            if (decl[i * 8u] == 0xFFu) { ended = 1u; decl_count = i + 1u; break; }
            uint32_t off = (uint32_t)decl[i * 8u + 2u] | ((uint32_t)decl[i * 8u + 3u] << 8);
            uint32_t end = off + d3dx_decltype_size(decl[i * 8u + 4u]);
            if (end > best) best = end;
        }
        if (!ended || best == 0u) {
            if (log && log_cap) d3dx_log_append(log, log_cap, "(decl=0x%08X) -> D3DERR_INVALIDCALL", fvf_or_decl);
            return D3DX_HR_D3DERR_INVALIDCALL;
        }
        bpv = best;
    }
    uint64_t vb_bytes64 = (uint64_t)verts * bpv;
    uint32_t index_size = (options & 1u) ? 4u : 2u;
    uint64_t ib_bytes64 = (uint64_t)faces * 3u * index_size;
    if (vb_bytes64 > 64u * 1024u * 1024u || ib_bytes64 > 16u * 1024u * 1024u) {
        if (log && log_cap) d3dx_log_append(log, log_cap, "(faces=%u, verts=%u) -> D3DERR_INVALIDCALL (too large)", faces, verts);
        return D3DX_HR_D3DERR_INVALIDCALL;
    }
    uint32_t scratch = g_d3dx_scratch + 0x60u;
    if (!d3dx_guest_ok(scratch, 16u)) {
        if (log && log_cap) d3dx_log_append(log, log_cap, "(faces=%u, verts=%u) -> D3DERR_INVALIDCALL (no scratch)", faces, verts);
        return D3DX_HR_D3DERR_INVALIDCALL;
    }
    uint32_t a[8];
    memset(a, 0, sizeof(a));
    a[0] = (uint32_t)vb_bytes64; a[1] = 0u; a[2] = fvf; a[3] = 0u; a[4] = scratch + 0u; a[5] = 0u;
    uint32_t hr = d3dx_d3d9_call(device, 26u, a, 6);
    uint32_t vbuf = d3dx_gr32(scratch);
    if (hr != 0u || vbuf == 0u) {
        if (log && log_cap) d3dx_log_append(log, log_cap, "(faces=%u, verts=%u) -> CreatVertexBuffer failed 0x%08X", faces, verts, hr);
        return hr != 0u ? hr : D3DX_HR_E_OUTOFMEMORY;
    }
    memset(a, 0, sizeof(a));
    a[0] = (uint32_t)ib_bytes64; a[1] = 0u; a[2] = index_size == 4u ? 102u : 101u; a[3] = 0u;
    a[4] = scratch + 4u; a[5] = 0u;
    hr = d3dx_d3d9_call(device, 27u, a, 6);
    uint32_t ibuf = d3dx_gr32(scratch + 4u);
    if (hr != 0u || ibuf == 0u) {
        if (log && log_cap) d3dx_log_append(log, log_cap, "(faces=%u, verts=%u) -> CreateIndexBuffer failed 0x%08X", faces, verts, hr);
        return hr != 0u ? hr : D3DX_HR_E_OUTOFMEMORY;
    }
    memset(a, 0, sizeof(a));
    a[2] = scratch + 8u;
    hr = d3dx_d3d9_call(vbuf, 11u, a, 4);
    uint32_t vdata = d3dx_gr32(scratch + 8u);
    if (hr != 0u || vdata == 0u) return D3DX_HR_D3DERR_INVALIDCALL;
    memset(a, 0, sizeof(a));
    a[2] = scratch + 12u;
    hr = d3dx_d3d9_call(ibuf, 11u, a, 4);
    uint32_t idata = d3dx_gr32(scratch + 12u);
    if (hr != 0u || idata == 0u) return D3DX_HR_D3DERR_INVALIDCALL;
    uint32_t code = tmnf_win32_heap_alloc(D3DX_MESH_SLOTS * D3DX_MESH_STUB_STRIDE, 1);
    uint32_t vtbl = tmnf_win32_heap_alloc(D3DX_MESH_SLOTS * 4u, 1);
    uint32_t obj = tmnf_win32_heap_alloc(64u, 1);
    uint32_t decldata = tmnf_win32_heap_alloc(65u * 8u, 1);
    uint32_t adata = tmnf_win32_heap_alloc(faces * 4u, 1);
    if (!code || !vtbl || !obj || !decldata || !adata) {
        if (log && log_cap) d3dx_log_append(log, log_cap, "(faces=%u, verts=%u) -> E_OUTOFMEMORY", faces, verts);
        return D3DX_HR_E_OUTOFMEMORY;
    }
    for (uint32_t i = 0u; i < 65u * 8u; i++) d3dx_gw8(decldata + i, decl[i]);
    for (uint32_t i = 0u; i < faces * 4u; i++) d3dx_gw8(adata + i, 0u);
    uint32_t p;
    /* 0 QueryInterface */
    p = code + 0u * D3DX_MESH_STUB_STRIDE; (void)d3dx_emit_query_interface(p); d3dx_gw32(vtbl + 0u, p);
    p = code + 1u * D3DX_MESH_STUB_STRIDE; (void)d3dx_emit_ret_imm(p, 1u, 0u); d3dx_gw32(vtbl + 4u, p);
    p = code + 2u * D3DX_MESH_STUB_STRIDE; (void)d3dx_emit_ret_imm(p, 0u, 0u); d3dx_gw32(vtbl + 8u, p);
    p = code + 3u * D3DX_MESH_STUB_STRIDE; (void)d3dx_emit_ret_imm(p, 0u, 1u); d3dx_gw32(vtbl + 12u, p);
    p = code + 4u * D3DX_MESH_STUB_STRIDE; (void)d3dx_emit_field_ret(p, D3DX_MESH_OFF_FACES, 0u); d3dx_gw32(vtbl + 16u, p);
    p = code + 5u * D3DX_MESH_STUB_STRIDE; (void)d3dx_emit_field_ret(p, D3DX_MESH_OFF_VERTS, 0u); d3dx_gw32(vtbl + 20u, p);
    p = code + 6u * D3DX_MESH_STUB_STRIDE; (void)d3dx_emit_field_ret(p, D3DX_MESH_OFF_FVF, 0u); d3dx_gw32(vtbl + 24u, p);
    p = code + 7u * D3DX_MESH_STUB_STRIDE; (void)d3dx_emit_get_declaration(p, D3DX_MESH_OFF_DECL, 130u); d3dx_gw32(vtbl + 28u, p);
    p = code + 8u * D3DX_MESH_STUB_STRIDE; (void)d3dx_emit_field_ret(p, D3DX_MESH_OFF_VBYTES, 0u); d3dx_gw32(vtbl + 32u, p);
    p = code + 9u * D3DX_MESH_STUB_STRIDE; (void)d3dx_emit_field_ret(p, D3DX_MESH_OFF_OPTIONS, 0u); d3dx_gw32(vtbl + 36u, p);
    p = code + 10u * D3DX_MESH_STUB_STRIDE; (void)d3dx_emit_out_field(p, D3DX_MESH_OFF_DEVICE, 0u, 1u); d3dx_gw32(vtbl + 40u, p);
    p = code + 11u * D3DX_MESH_STUB_STRIDE; (void)d3dx_emit_zero_out(p, 3u, 4u, 0x80004001u); d3dx_gw32(vtbl + 44u, p);
    p = code + 12u * D3DX_MESH_STUB_STRIDE; (void)d3dx_emit_zero_out(p, 3u, 4u, 0x80004001u); d3dx_gw32(vtbl + 48u, p);
    p = code + 13u * D3DX_MESH_STUB_STRIDE; (void)d3dx_emit_out_field(p, D3DX_MESH_OFF_VB, 0u, 1u); d3dx_gw32(vtbl + 52u, p);
    p = code + 14u * D3DX_MESH_STUB_STRIDE; (void)d3dx_emit_out_field(p, D3DX_MESH_OFF_IB, 0u, 1u); d3dx_gw32(vtbl + 56u, p);
    p = code + 15u * D3DX_MESH_STUB_STRIDE; (void)d3dx_emit_out_field(p, D3DX_MESH_OFF_VDATA, 1u, 2u); d3dx_gw32(vtbl + 60u, p);
    p = code + 16u * D3DX_MESH_STUB_STRIDE; (void)d3dx_emit_ret_imm(p, 0u, 0u); d3dx_gw32(vtbl + 64u, p);
    p = code + 17u * D3DX_MESH_STUB_STRIDE; (void)d3dx_emit_out_field(p, D3DX_MESH_OFF_IDATA, 1u, 2u); d3dx_gw32(vtbl + 68u, p);
    p = code + 18u * D3DX_MESH_STUB_STRIDE; (void)d3dx_emit_ret_imm(p, 0u, 0u); d3dx_gw32(vtbl + 72u, p);
    p = code + 19u * D3DX_MESH_STUB_STRIDE; (void)d3dx_emit_zero_out(p, 1u, 2u, 0u); d3dx_gw32(vtbl + 76u, p);
    p = code + 20u * D3DX_MESH_STUB_STRIDE; (void)d3dx_emit_ret_imm(p, 0x80004001u, 2u); d3dx_gw32(vtbl + 80u, p);
    p = code + 21u * D3DX_MESH_STUB_STRIDE; (void)d3dx_emit_ret_imm(p, 0x80004001u, 2u); d3dx_gw32(vtbl + 84u, p);
    p = code + 22u * D3DX_MESH_STUB_STRIDE; (void)d3dx_emit_ret_imm(p, 0x80004001u, 2u); d3dx_gw32(vtbl + 88u, p);
    p = code + 23u * D3DX_MESH_STUB_STRIDE; (void)d3dx_emit_ret_imm(p, 0x80004001u, 1u); d3dx_gw32(vtbl + 92u, p);
    p = code + 24u * D3DX_MESH_STUB_STRIDE; (void)d3dx_emit_out_field(p, D3DX_MESH_OFF_ADATA, 1u, 2u); d3dx_gw32(vtbl + 96u, p);
    p = code + 25u * D3DX_MESH_STUB_STRIDE; (void)d3dx_emit_ret_imm(p, 0u, 0u); d3dx_gw32(vtbl + 100u, p);
    p = code + 26u * D3DX_MESH_STUB_STRIDE; (void)d3dx_emit_ret_imm(p, 0x80004001u, 7u); d3dx_gw32(vtbl + 104u, p);
    p = code + 27u * D3DX_MESH_STUB_STRIDE; (void)d3dx_emit_ret_imm(p, 0x80004001u, 5u); d3dx_gw32(vtbl + 108u, p);
    p = code + 28u * D3DX_MESH_STUB_STRIDE; (void)d3dx_emit_ret_imm(p, 0u, 2u); d3dx_gw32(vtbl + 112u, p);
    d3dx_gw32(obj + 0u, vtbl);
    d3dx_gw32(obj + D3DX_MESH_OFF_DEVICE, device);
    d3dx_gw32(obj + D3DX_MESH_OFF_VB, vbuf);
    d3dx_gw32(obj + D3DX_MESH_OFF_IB, ibuf);
    d3dx_gw32(obj + D3DX_MESH_OFF_VDATA, vdata);
    d3dx_gw32(obj + D3DX_MESH_OFF_IDATA, idata);
    d3dx_gw32(obj + D3DX_MESH_OFF_ADATA, adata);
    d3dx_gw32(obj + D3DX_MESH_OFF_FACES, faces);
    d3dx_gw32(obj + D3DX_MESH_OFF_VERTS, verts);
    d3dx_gw32(obj + D3DX_MESH_OFF_FVF, fvf);
    d3dx_gw32(obj + D3DX_MESH_OFF_VBYTES, bpv);
    d3dx_gw32(obj + D3DX_MESH_OFF_OPTIONS, options);
    d3dx_gw32(obj + D3DX_MESH_OFF_DECL, decldata);
    d3dx_gw32(pp_mesh, obj);
    if (log && log_cap) {
        d3dx_log_append(log, log_cap,
                        "(faces=%u, verts=%u, %s=0x%X, device=0x%08X) -> S_OK mesh=0x%08X bytes=%u",
                        faces, verts, is_fvf ? "fvf" : "decl", fvf_or_decl, device, obj, bpv);
    }
    (void)decl_count;
    return D3DX_HR_OK;
}
static uint32_t d3dx_guest_create_mesh(const char *name, const uint32_t *args, int nargs,
                                       char *log, size_t log_cap) {
    int is_fvf = (strcmp(name, "D3DXCreateMeshFVF") == 0);
    return d3dx_guest_create_mesh_impl(D3DX_ARG(0), D3DX_ARG(1), D3DX_ARG(2), D3DX_ARG(3),
                                       D3DX_ARG(4), D3DX_ARG(5), is_fvf, log, log_cap);
}
static uint32_t d3dx_guest_create_effect_pool(const uint32_t *args, int nargs, char *log, size_t log_cap) {
    uint32_t pp = D3DX_ARG(0);
    if (pp) d3dx_gw32(pp, 0u);
    if (!pp) {
        if (log && log_cap) d3dx_log_append(log, log_cap, "(pp=0x%08X) -> D3DERR_INVALIDCALL", pp);
        return D3DX_HR_D3DERR_INVALIDCALL;
    }
    uint32_t code = tmnf_win32_heap_alloc(3u * 32u, 1);
    uint32_t vtbl = tmnf_win32_heap_alloc(3u * 4u, 1);
    uint32_t obj = tmnf_win32_heap_alloc(16u, 1);
    if (!code || !vtbl || !obj) return D3DX_HR_E_OUTOFMEMORY;
    uint32_t p = code + 0u; (void)d3dx_emit_query_interface(p); d3dx_gw32(vtbl + 0u, p);
    p = code + 32u; (void)d3dx_emit_ret_imm(p, 1u, 0u); d3dx_gw32(vtbl + 4u, p);
    p = code + 64u; (void)d3dx_emit_ret_imm(p, 0u, 0u); d3dx_gw32(vtbl + 8u, p);
    d3dx_gw32(obj + 0u, vtbl);
    d3dx_gw32(pp, obj);
    if (log && log_cap) d3dx_log_append(log, log_cap, "(pp=0x%08X) -> S_OK pool=0x%08X", pp, obj);
    return D3DX_HR_OK;
}

uint32_t tmnf_d3dx_guest_dispatch(const char *name, const uint32_t *args, int nargs,
                                  uint32_t guest_esp, char *log, size_t log_cap) {
    if (log && log_cap > 0u) log[0] = '\0';
    if (!name) return D3DX_HR_E_FAIL;
    if (!args && nargs > 0) return D3DX_HR_E_FAIL;
    uint32_t base = (guest_esp > 0x1000u) ? ((guest_esp - 0x400u) & ~0xFu) : (guest_esp & ~0xFu);
    if (!d3dx_guest_ok(base, 0x400u)) base = guest_esp & ~0xFu;
    g_d3dx_scratch = base;
    if (log && log_cap > 0u) snprintf(log, log_cap, "%s", name);
    if (strcmp(name, "D3DXGetShaderInputSemantics") == 0)
        return d3dx_guest_shader_semantics(args, nargs, 0, log, log_cap);
    if (strcmp(name, "D3DXGetShaderOutputSemantics") == 0)
        return d3dx_guest_shader_semantics(args, nargs, 1, log, log_cap);
    if (strcmp(name, "D3DXGetShaderSamplers") == 0)
        return d3dx_guest_shader_samplers(args, nargs, log, log_cap);
    if (strcmp(name, "D3DXGetShaderConstantTable") == 0 ||
        strcmp(name, "D3DXGetShaderConstantTableEx") == 0)
        return d3dx_guest_shader_ctable(args, nargs, log, log_cap);
    if (strcmp(name, "D3DXCompileShader") == 0)
        return d3dx_guest_shader_compile(args, nargs, log, log_cap);
    if (strcmp(name, "D3DXGetShaderSize") == 0) {
        uint32_t sh = D3DX_ARG(0);
        uint32_t sz = d3dx_shader_size_at(sh);
        if (log && log_cap) d3dx_log_append(log, log_cap, "(shader=0x%08X) -> %u bytes", sh, sz);
        return sz;
    }
    if (strcmp(name, "D3DXGetShaderVersion") == 0) {
        uint32_t sh = D3DX_ARG(0);
        uint32_t ver = (sh && d3dx_guest_ok(sh, 4u)) ? d3dx_gr32(sh) : 0u;
        if (log && log_cap) d3dx_log_append(log, log_cap, "(shader=0x%08X) -> 0x%08X", sh, ver);
        return ver;
    }
    if (strcmp(name, "D3DXFindShaderComment") == 0)
        return d3dx_guest_find_comment(args, nargs, log, log_cap);
    if (strcmp(name, "D3DXDeclaratorFromFVF") == 0)
        return d3dx_guest_declarator_from_fvf(args, nargs, log, log_cap);
    if (strcmp(name, "D3DXFVFFromDeclarator") == 0)
        return d3dx_guest_fvf_from_declarator(args, nargs, log, log_cap);
    if (strcmp(name, "D3DXGetDeclLength") == 0)
        return d3dx_guest_decl_length(args, nargs, log, log_cap);
    if (strcmp(name, "D3DXGetDeclVertexSize") == 0)
        return d3dx_guest_decl_vertex_size(args, nargs, log, log_cap);
    if (strcmp(name, "D3DXGetFVFVertexSize") == 0)
        return d3dx_guest_fvf_vertex_size(args, nargs, log, log_cap);
    if (strcmp(name, "D3DXCreateBuffer") == 0)
        return d3dx_guest_create_buffer(args, nargs, log, log_cap);
    if (strcmp(name, "D3DXCreateTexture") == 0 ||
        strcmp(name, "D3DXCreateCubeTexture") == 0 ||
        strcmp(name, "D3DXCreateVolumeTexture") == 0)
        return d3dx_guest_create_texture_like(name, args, nargs, log, log_cap);
    if (strcmp(name, "D3DXCreateMesh") == 0 ||
        strcmp(name, "D3DXCreateMeshFVF") == 0)
        return d3dx_guest_create_mesh(name, args, nargs, log, log_cap);
    if (strcmp(name, "D3DXCreateEffectPool") == 0)
        return d3dx_guest_create_effect_pool(args, nargs, log, log_cap);
    {
        int handled = 0;
        uint32_t r = d3dx_guest_matrix2(name, args, nargs, log, log_cap, &handled);
        if (handled) return r;
        r = d3dx_guest_vector(name, args, nargs, log, log_cap, &handled);
        if (handled) return r;
    }
    if (strcmp(name, "D3DXMatrixTranslation") == 0 ||
        strcmp(name, "D3DXMatrixTranspose") == 0 ||
        strcmp(name, "D3DXMatrixInverse") == 0 ||
        strcmp(name, "D3DXPlaneTransform") == 0)
        return d3dx_guest_matrix(name, args, nargs, log, log_cap);
    if (strcmp(name, "D3DXOptimizeFaces") == 0 ||
        strcmp(name, "D3DXOptimizeVertices") == 0)
        return d3dx_guest_optimize(name, args, nargs, log, log_cap);
    if (strcmp(name, "D3DXGetImageInfoFromFileInMemory") == 0)
        return d3dx_guest_image_info(D3DX_ARG(0), D3DX_ARG(1), D3DX_ARG(2), log, log_cap);
    if (strcmp(name, "D3DXGetImageInfoFromFileA") == 0 ||
        strcmp(name, "D3DXGetImageInfoFromFileW") == 0) {
        int wide = (name[strlen(name) - 1u] == 'W');
        uint8_t *data = NULL; uint32_t size = 0u;
        uint32_t hr = d3dx_guest_load_file(D3DX_ARG(0), wide, &data, &size);
        if (hr != 0u) {
            if (log && log_cap) d3dx_log_append(log, log_cap, "(file=0x%08X) -> D3DXERR_INVALIDDATA", D3DX_ARG(0));
            return hr;
        }
        TmnfD3dxImageInfo info;
        int ok = tmnf_d3dx_get_image_info(data, size, &info);
        free(data);
        if (!ok || !D3DX_ARG(1)) {
            if (log && log_cap) d3dx_log_append(log, log_cap, "(file=0x%08X) -> D3DXERR_INVALIDDATA", D3DX_ARG(0));
            return D3DX_HR_D3DXERR_INVALIDDATA;
        }
        d3dx_write_guest_info(D3DX_ARG(1), &info);
        if (log && log_cap) {
            d3dx_log_append(log, log_cap, "(file=0x%08X) -> S_OK %ux%u fmt=%u filefmt=%u",
                            D3DX_ARG(0), info.width, info.height, info.format, info.file_format);
        }
        return D3DX_HR_OK;
    }
    if (strcmp(name, "D3DXCreateTextureFromFileInMemoryEx") == 0)
        return d3dx_guest_texture_from_mem(args, D3DX_ARG(0), D3DX_ARG(1), D3DX_ARG(2), log, log_cap);
    if (strcmp(name, "D3DXCreateTextureFromFileInMemory") == 0) {
        uint32_t a2[15];
        memset(a2, 0, sizeof(a2));
        a2[0] = D3DX_ARG(0); a2[1] = D3DX_ARG(1); a2[2] = D3DX_ARG(2); a2[14] = D3DX_ARG(3);
        return d3dx_guest_texture_from_mem(a2, a2[0], a2[1], a2[2], log, log_cap);
    }
    if (strcmp(name, "D3DXCreateTextureFromFileExA") == 0 ||
        strcmp(name, "D3DXCreateTextureFromFileExW") == 0) {
        int wide = (name[strlen(name) - 1u] == 'W');
        uint8_t *data = NULL; uint32_t size = 0u;
        uint32_t pp = D3DX_ARG(13);
        if (pp) d3dx_gw32(pp, 0u);
        {
            char pathbuf[160];
            pathbuf[0] = '\0';
            if (D3DX_ARG(1)) {
                if (wide) d3dx_guest_wstr(D3DX_ARG(1), pathbuf, sizeof(pathbuf));
                else d3dx_guest_cstr(D3DX_ARG(1), pathbuf, sizeof(pathbuf));
            }
            if (log && log_cap) {
                d3dx_log_append(log, log_cap, " \"%s\"", d3dx_file_basename(pathbuf));
            }
        }
        uint32_t hr = d3dx_guest_load_file(D3DX_ARG(1), wide, &data, &size);
        if (hr != 0u) {
            if (log && log_cap) d3dx_log_append(log, log_cap, "(file=0x%08X) -> D3DXERR_INVALIDDATA", D3DX_ARG(1));
            return hr;
        }
        uint8_t *rgba = NULL; uint32_t iw = 0u, ih = 0u;
        if (!tmnf_d3dx_decode_image(data, size, &rgba, &iw, &ih)) {
            free(data);
            if (log && log_cap) d3dx_log_append(log, log_cap, "(file=0x%08X) -> D3DXERR_INVALIDDATA", D3DX_ARG(1));
            return D3DX_HR_D3DXERR_INVALIDDATA;
        }
        /* 0.16.22: real D3DX fills the caller's D3DXIMAGE_INFO (arg 11). */
        TmnfD3dxImageInfo srcinfo;
        int have_info = tmnf_d3dx_get_image_info(data, size, &srcinfo);
        free(data);
        if (log && log_cap) {
            d3dx_log_append(log, log_cap, "(file=0x%08X, req=%u/%u lv=%u fmt=%u pool=%u)",
                            D3DX_ARG(1), D3DX_ARG(2), D3DX_ARG(3), D3DX_ARG(4),
                            D3DX_ARG(6), D3DX_ARG(7));
        }
        hr = d3dx_create_texture_from_rgba(D3DX_ARG(0), rgba, iw, ih,
                                           D3DX_ARG(2), D3DX_ARG(3), D3DX_ARG(4), D3DX_ARG(5),
                                           D3DX_ARG(6), D3DX_ARG(7), pp, log, log_cap);
        free(rgba);
        if (hr == 0u && have_info) d3dx_write_guest_info(D3DX_ARG(11), &srcinfo);
        if (log && log_cap) d3dx_log_append(log, log_cap, " info=%d", have_info);
        if (hr == 0u && pp) d3dx_guest_name_texture(d3dx_gr32(pp), D3DX_ARG(1), wide);
        return hr;
    }
    if (strcmp(name, "D3DXCreateTextureFromFileA") == 0 ||
        strcmp(name, "D3DXCreateTextureFromFileW") == 0) {
        int wide = (name[strlen(name) - 1u] == 'W');
        uint8_t *data = NULL; uint32_t size = 0u;
        uint32_t pp = D3DX_ARG(2);
        if (pp) d3dx_gw32(pp, 0u);
        uint32_t hr = d3dx_guest_load_file(D3DX_ARG(1), wide, &data, &size);
        if (hr != 0u) {
            if (log && log_cap) d3dx_log_append(log, log_cap, "(file=0x%08X) -> D3DXERR_INVALIDDATA", D3DX_ARG(1));
            return hr;
        }
        uint8_t *rgba = NULL; uint32_t iw = 0u, ih = 0u;
        if (!tmnf_d3dx_decode_image(data, size, &rgba, &iw, &ih)) {
            free(data);
            if (log && log_cap) d3dx_log_append(log, log_cap, "(file=0x%08X) -> D3DXERR_INVALIDDATA", D3DX_ARG(1));
            return D3DX_HR_D3DXERR_INVALIDDATA;
        }
        free(data);
        hr = d3dx_create_texture_from_rgba(D3DX_ARG(0), rgba, iw, ih, 0u, 0u, 1u, 0u, 0u, 0u, pp, log, log_cap);
        free(rgba);
        if (hr == 0u && pp) d3dx_guest_name_texture(d3dx_gr32(pp), D3DX_ARG(1), wide);
        return hr;
    }
    if (strcmp(name, "D3DXLoadSurfaceFromMemory") == 0)
        return d3dx_guest_surface_from_mem(args, nargs, log, log_cap);
    if (strcmp(name, "D3DXLoadSurfaceFromFileInMemory") == 0)
        return d3dx_guest_surface_from_file_mem(args, nargs, log, log_cap);
    if (strcmp(name, "D3DXLoadSurfaceFromSurface") == 0)
        return d3dx_guest_surface_from_surface(args, nargs, log, log_cap);
    if (strcmp(name, "D3DXLoadSurfaceFromFileA") == 0 ||
        strcmp(name, "D3DXLoadSurfaceFromFileW") == 0) {
        int wide = (name[strlen(name) - 1u] == 'W');
        uint8_t *data = NULL; uint32_t size = 0u;
        uint32_t surf = D3DX_ARG(0), dst_rect = D3DX_ARG(2), src_rect = D3DX_ARG(4);
        uint32_t color_key = D3DX_ARG(6), srcinfo_ptr = D3DX_ARG(7);
        uint32_t hr = d3dx_guest_load_file(D3DX_ARG(3), wide, &data, &size);
        if (hr != 0u) {
            if (log && log_cap) d3dx_log_append(log, log_cap, "(file=0x%08X) -> D3DXERR_INVALIDDATA", D3DX_ARG(3));
            return hr;
        }
        TmnfD3dxImageInfo srcinfo;
        int have_info = tmnf_d3dx_get_image_info(data, size, &srcinfo);
        uint8_t *rgba = NULL; uint32_t w = 0u, h = 0u;
        int ok = d3dx_decode_image_for_surface(surf, data, size, &rgba, &w, &h);
        free(data);
        if (!ok) {
            if (log && log_cap) d3dx_log_append(log, log_cap, "(file=0x%08X) -> D3DXERR_INVALIDDATA", D3DX_ARG(3));
            return D3DX_HR_D3DXERR_INVALIDDATA;
        }
        int32_t sl = 0, st = 0, sr = (int32_t)w, sb = (int32_t)h;
        if (src_rect) {
            sl = (int32_t)d3dx_gr32(src_rect + 0u);
            st = (int32_t)d3dx_gr32(src_rect + 4u);
            sr = (int32_t)d3dx_gr32(src_rect + 8u);
            sb = (int32_t)d3dx_gr32(src_rect + 12u);
        }
        d3dx_guest_name_surface(surf, D3DX_ARG(3), wide);
        hr = d3dx_surface_store_rect(surf, rgba, w, h, sl, st, sr, sb,
                                     dst_rect, color_key, log, log_cap, "surface");
        free(rgba);
        /* 0.16.39: the 8th arg is D3DXIMAGE_INFO* pSrcInfo (stdcall @32). */
        if (hr == 0u && srcinfo_ptr && have_info) d3dx_write_guest_info(srcinfo_ptr, &srcinfo);
        if (log && log_cap) d3dx_log_append(log, log_cap, " -> %s", hr == 0u ? "S_OK" : "D3DERR_INVALIDCALL");
        return hr;
    }
    if (strcmp(name, "D3DXSaveSurfaceToFileInMemory") == 0)
        return d3dx_guest_save_surface(D3DX_ARG(2), D3DX_ARG(1), D3DX_ARG(4),
                                       D3DX_ARG(0), 0u, 0, 0, log, log_cap);
    if (strcmp(name, "D3DXSaveSurfaceToFileA") == 0 ||
        strcmp(name, "D3DXSaveSurfaceToFileW") == 0) {
        int wide = (name[strlen(name) - 1u] == 'W');
        return d3dx_guest_save_surface(D3DX_ARG(2), D3DX_ARG(1), D3DX_ARG(4),
                                       0u, D3DX_ARG(0), 1, wide, log, log_cap);
    }
    if (strcmp(name, "D3DXSaveTextureToFileInMemory") == 0 ||
        strcmp(name, "D3DXSaveTextureToFileA") == 0 ||
        strcmp(name, "D3DXSaveTextureToFileW") == 0) {
        int is_file = (strcmp(name, "D3DXSaveTextureToFileInMemory") != 0);
        int wide = (!is_file && name[strlen(name) - 1u] == 'W');
        uint32_t surf = 0u;
        uint32_t hr = d3dx_texture_get_surface(D3DX_ARG(2), &surf);
        if (hr != 0u) {
            if (log && log_cap) d3dx_log_append(log, log_cap, "(tex=0x%08X) -> D3DERR_INVALIDCALL", D3DX_ARG(2));
            return hr;
        }
        return d3dx_guest_save_surface(surf, D3DX_ARG(1), 0u,
                                       D3DX_ARG(0), D3DX_ARG(0), is_file, wide, log, log_cap);
    }
    if (strcmp(name, "D3DXFilterTexture") == 0) {
        uint32_t tex = D3DX_ARG(0);
        if (!tex) {
            if (log && log_cap) d3dx_log_append(log, log_cap, "(tex=0x%08X, level=%u, filter=%u) -> D3DERR_INVALIDCALL",
                                                tex, D3DX_ARG(2), D3DX_ARG(3));
            return D3DX_HR_D3DERR_INVALIDCALL;
        }
        if (log && log_cap) d3dx_log_append(log, log_cap, "(tex=0x%08X, level=%u, filter=%u) -> S_OK (single-level renderer)",
                                            tex, D3DX_ARG(2), D3DX_ARG(3));
        return D3DX_HR_OK;
    }
    if (log && log_cap) d3dx_log_append(log, log_cap, "(...) -> E_FAIL (not implemented)");
    return D3DX_HR_E_FAIL;
}

/* ---- Self-tests --------------------------------------------------------- */

static uint8_t *g_d3dx_test_saved_base = NULL;
static uint32_t g_d3dx_test_saved_size = 0u;
static uint32_t g_d3dx_test_saved_heap = 0u;
static uint8_t *g_d3dx_test_temp = NULL;

static int d3dx_test_begin(void) {
    g_d3dx_test_saved_base = g_tmnf_guest_base;
    g_d3dx_test_saved_size = g_tmnf_guest_size;
    g_d3dx_test_saved_heap = tmnf_win32_heap_mark();
    g_d3dx_test_temp = (uint8_t *)calloc(1u, 128u * 1024u * 1024u);
    if (!g_d3dx_test_temp) return 0;
    g_tmnf_guest_base = g_d3dx_test_temp;
    g_tmnf_guest_size = 128u * 1024u * 1024u;
    g_d3dx_scratch = 0x0037FC00u;
    tmnf_win32_reset(NULL);
    tmnf_win32_heap_rewind(0u);
    (void)tmnf_d3d9_direct3d_create9(0x20u);
    return 1;
}

static void d3dx_test_end(void) {
    g_tmnf_guest_base = g_d3dx_test_saved_base;
    g_tmnf_guest_size = g_d3dx_test_saved_size;
    tmnf_win32_heap_rewind(g_d3dx_test_saved_heap);
    free(g_d3dx_test_temp);
    g_d3dx_test_temp = NULL;
}

static uint32_t d3dx_test_dispatch(const char *name, const uint32_t *args, int nargs,
                                   char *log, size_t log_cap) {
    return tmnf_d3dx_guest_dispatch(name, args, nargs, 0x00380000u, log, log_cap);
}

static uint32_t d3dx_test_put_tokens(const char *src, uint32_t *count_out) {
    uint32_t tokens[2048];
    uint32_t count = 0u;
    char elog[256];
    if (!tmnf_d3dx_assemble_shader(src, (uint32_t)strlen(src), tokens, 2048u, &count,
                                   elog, sizeof(elog))) return 0u;
    uint32_t ptr = tmnf_win32_heap_alloc(count * 4u, 0);
    if (!ptr) return 0u;
    for (uint32_t i = 0u; i < count; i++) d3dx_gw32(ptr + i * 4u, tokens[i]);
    if (count_out) *count_out = count;
    return ptr;
}

int tmnf_d3dx_self_test_guest(char *log, size_t log_cap) {
    if (log && log_cap > 0u) log[0] = '\0';
    if (!d3dx_test_begin()) {
        if (log && log_cap > 0u) snprintf(log, log_cap, "D3DX guest self-test FAIL: no temp guest memory");
        return 0;
    }
    char dlog[512];
    uint32_t pass = 1u;
    static const char shader[] =
        "vs_2_0\n"
        "dcl_position v0\n"
        "dcl_texcoord v1\n"
        "def c0, 1.0, 2.0, 3.0, 4.0\n"
        "mov oPos, v0\n"
        "mov oT0, v1\n";
    uint32_t tok_count = 0u;
    uint32_t toks = d3dx_test_put_tokens(shader, &tok_count);
    uint32_t sem = tmnf_win32_heap_alloc(16u * 8u, 1);
    uint32_t cnt = tmnf_win32_heap_alloc(4u, 1);
    uint32_t pp = tmnf_win32_heap_alloc(4u, 1);
    uint32_t a[16];
    memset(a, 0, sizeof(a));
    a[0] = toks; a[1] = sem; a[2] = cnt;
    d3dx_gw32(cnt, 16u);
    uint32_t hr = d3dx_test_dispatch("D3DXGetShaderInputSemantics", a, 3, dlog, sizeof(dlog));
    uint32_t in_count = d3dx_gr32(cnt);
    uint32_t in_u0 = d3dx_gr32(sem), in_i0 = d3dx_gr32(sem + 4u);
    uint32_t in_u1 = d3dx_gr32(sem + 8u), in_i1 = d3dx_gr32(sem + 12u);
    if (hr != 0u || in_count != 2u || in_u0 != 0u || in_i0 != 0u || in_u1 != 5u || in_i1 != 0u) pass = 0u;
    d3dx_gw32(cnt, 16u);
    hr = d3dx_test_dispatch("D3DXGetShaderOutputSemantics", a, 3, dlog, sizeof(dlog));
    uint32_t out_count = d3dx_gr32(cnt);
    uint32_t out_u0 = d3dx_gr32(sem), out_u1 = d3dx_gr32(sem + 8u);
    if (hr != 0u || out_count < 2u || out_u0 != 0u || out_u1 != 5u) pass = 0u;
    /* sampler declaration */
    static const char ps_shader[] =
        "ps_2_0\n"
        "dcl_2d s0\n"
        "texld r0, t0, s0\n"
        "mov oC0, r0\n";
    uint32_t ps_toks = d3dx_test_put_tokens(ps_shader, &tok_count);
    uint32_t samp = tmnf_win32_heap_alloc(16u * 4u, 1);
    memset(a, 0, sizeof(a));
    a[0] = ps_toks; a[1] = samp; a[2] = cnt;
    hr = d3dx_test_dispatch("D3DXGetShaderSamplers", a, 3, dlog, sizeof(dlog));
    if (hr != 0u || d3dx_gr32(cnt) != 1u) pass = 0u;
    /* constant table */
    a[0] = toks; a[1] = pp;
    hr = d3dx_test_dispatch("D3DXGetShaderConstantTable", a, 2, dlog, sizeof(dlog));
    uint32_t table = d3dx_gr32(pp);
    if (hr != 0u || !table || d3dx_gr32(table) == 0u || d3dx_gr32(table + 12u) == 0u) pass = 0u;
    /* matrix translation */
    uint32_t mout = tmnf_win32_heap_alloc(64u, 1);
    uint32_t bx, by, bz;
    float fx = 1.5f, fy = 2.5f, fz = 3.5f;
    memcpy(&bx, &fx, 4u); memcpy(&by, &fy, 4u); memcpy(&bz, &fz, 4u);
    a[0] = mout; a[1] = bx; a[2] = by; a[3] = bz;
    hr = d3dx_test_dispatch("D3DXMatrixTranslation", a, 4, dlog, sizeof(dlog));
    float m12 = d3dx_grf32(mout + 48u);
    float m0 = d3dx_grf32(mout + 0u);
    if (hr != mout || m12 != 1.5f || m0 != 1.0f) pass = 0u;
    /* plane transform */
    uint32_t pin = tmnf_win32_heap_alloc(16u, 1), pout = tmnf_win32_heap_alloc(16u, 1);
    d3dx_gwf32(pin, 1.0f); d3dx_gwf32(pin + 4u, 0.0f); d3dx_gwf32(pin + 8u, 0.0f); d3dx_gwf32(pin + 12u, 0.0f);
    a[0] = pout; a[1] = pin; a[2] = mout;
    hr = d3dx_test_dispatch("D3DXPlaneTransform", a, 3, dlog, sizeof(dlog));
    if (hr != pout || d3dx_grf32(pout + 0u) != 1.0f || d3dx_grf32(pout + 12u) != 0.0f) pass = 0u;
    /* optimize faces identity remap */
    uint32_t remap = tmnf_win32_heap_alloc(16u, 1);
    a[0] = 0u; a[1] = 4u; a[2] = 8u; a[3] = 0u; a[4] = remap;
    hr = d3dx_test_dispatch("D3DXOptimizeFaces", a, 5, dlog, sizeof(dlog));
    if (hr != 0u || d3dx_gr32(remap) != 0u || d3dx_gr32(remap + 12u) != 3u) pass = 0u;
    if (log && log_cap > 0u) {
        snprintf(log, log_cap,
                 "D3DX guest self-test %s: inputs=%u[%u,%u][%u,%u] outputs=%u[%u][%u] "
                 "samplers=%u table=0x%08X translation=%.2f plane=%.2f remap=%u",
                 pass ? "PASS" : "FAIL", in_count, in_u0, in_i0, in_u1, in_i1,
                 out_count, out_u0, out_u1, d3dx_gr32(cnt), table, m12,
                 d3dx_grf32(pout + 12u), d3dx_gr32(remap + 12u));
    }
    d3dx_test_end();
    return (int)pass;
}

static uint32_t d3dx_test_make_bmp(uint32_t *size_out) {
    uint8_t bmp[70];
    memset(bmp, 0, sizeof(bmp));
    bmp[0] = 'B'; bmp[1] = 'M';
    d3dx_wr32le(bmp + 2u, sizeof(bmp));
    d3dx_wr32le(bmp + 10u, 54u);
    d3dx_wr32le(bmp + 14u, 40u);
    d3dx_wr32le(bmp + 18u, 2u);
    d3dx_wr32le(bmp + 22u, 2u);
    bmp[26] = 1; bmp[27] = 0;
    bmp[28] = 24; bmp[29] = 0;
    d3dx_wr32le(bmp + 34u, 16u);
    /* bottom row: blue, white (BGR, padded to 8 bytes) */
    bmp[54] = 255; bmp[55] = 0; bmp[56] = 0;
    bmp[57] = 255; bmp[58] = 255; bmp[59] = 255;
    /* top row: red, green */
    bmp[62] = 0; bmp[63] = 0; bmp[64] = 255;
    bmp[65] = 0; bmp[66] = 255; bmp[67] = 0;
    uint32_t ptr = tmnf_win32_heap_alloc(sizeof(bmp), 0);
    if (!ptr) return 0u;
    for (size_t i = 0u; i < sizeof(bmp); i++) d3dx_gw8(ptr + (uint32_t)i, bmp[i]);
    if (size_out) *size_out = (uint32_t)sizeof(bmp);
    return ptr;
}

int tmnf_d3dx_self_test_texture(char *log, size_t log_cap) {
    if (log && log_cap > 0u) log[0] = '\0';
    if (!d3dx_test_begin()) {
        if (log && log_cap > 0u) snprintf(log, log_cap, "D3DX texture self-test FAIL: no temp guest memory");
        return 0;
    }
    char dlog[512];
    uint32_t pass = 1u;
    uint32_t bmp_size = 0u;
    uint32_t bmp = d3dx_test_make_bmp(&bmp_size);
    uint32_t info = tmnf_win32_heap_alloc(32u, 1);
    uint32_t pp = tmnf_win32_heap_alloc(4u, 1);
    uint32_t a[16];
    memset(a, 0, sizeof(a));
    a[0] = bmp; a[1] = bmp_size; a[2] = info;
    uint32_t hr = d3dx_test_dispatch("D3DXGetImageInfoFromFileInMemory", a, 3, dlog, sizeof(dlog));
    if (hr != 0u || d3dx_gr32(info + 0u) != 2u || d3dx_gr32(info + 4u) != 2u ||
        d3dx_gr32(info + 24u) != 0u) pass = 0u;
    memset(a, 0, sizeof(a));
    a[0] = 0x000A1440u; a[1] = bmp; a[2] = bmp_size;
    uint32_t info2 = tmnf_win32_heap_alloc(32u, 1);
    for (uint32_t i = 0u; i < 8u; i++) d3dx_gw32(info2 + i * 4u, 0u);
    a[12] = info2;
    a[14] = pp;
    hr = d3dx_test_dispatch("D3DXCreateTextureFromFileInMemoryEx", a, 15, dlog, sizeof(dlog));
    uint32_t tex = d3dx_gr32(pp);
    if (hr != 0u || !tex) pass = 0u;
    /* 0.16.22: real D3DX fills the pSrcInfo D3DXIMAGE_INFO out pointer (arg 12). */
    int srcinfo_ok = (d3dx_gr32(info2 + 0u) == 2u && d3dx_gr32(info2 + 4u) == 2u &&
                      d3dx_gr32(info2 + 24u) == 0u) ? 1 : 0;
    if (!srcinfo_ok) pass = 0u;
    uint32_t base = g_d3dx_scratch;
    uint32_t locked = base + 0x20u;
    memset(a, 0, sizeof(a));
    a[0] = 0u; a[1] = locked;
    uint32_t lock_hr = d3dx_d3d9_call(tex, 19u, a, 4);
    uint32_t pitch = d3dx_gr32(locked + 0u);
    uint32_t bits = d3dx_gr32(locked + 4u);
    int pixels_ok = 0;
    if (lock_hr == 0u && bits && pitch >= 8u) {
        const uint8_t *p0 = g_tmnf_guest_base + bits;
        const uint8_t *p1 = p0 + 4u;
        const uint8_t *p2 = p0 + pitch;
        const uint8_t *p3 = p2 + 4u;
        pixels_ok = (p0[0] == 0u && p0[1] == 0u && p0[2] == 255u && p0[3] == 255u &&
                     p1[0] == 0u && p1[1] == 255u && p1[2] == 0u && p1[3] == 255u &&
                     p2[0] == 255u && p2[1] == 0u && p2[2] == 0u && p2[3] == 255u &&
                     p3[0] == 255u && p3[1] == 255u && p3[2] == 255u && p3[3] == 255u);
    }
    if (!pixels_ok) pass = 0u;
    memset(a, 0, sizeof(a));
    a[0] = 0u;
    (void)d3dx_d3d9_call(tex, 20u, a, 1);
    memset(a, 0, sizeof(a));
    a[0] = tex; a[1] = 0u; a[2] = 0u; a[3] = 0u;
    hr = d3dx_test_dispatch("D3DXFilterTexture", a, 4, dlog, sizeof(dlog));
    if (hr != 0u) pass = 0u;
    /* 0.16.19: D3DX_DEFAULT (0xFFFFFFFF) for Width, Height, MipLevels, Format
     * and Pool must create the texture at the source size with a full mip
     * chain, like the real d3dx9_30. */
    uint32_t def_ok = 0u;
    uint32_t def_tex = 0u;
    uint32_t def_levels = 0u;
    {
        uint32_t pp2 = tmnf_win32_heap_alloc(4u, 1);
        d3dx_gw32(pp2, 0u);
        memset(a, 0, sizeof(a));
        a[0] = 0x000A1440u; a[1] = bmp; a[2] = bmp_size;
        a[3] = D3DX_DEFAULT_DIM; a[4] = D3DX_DEFAULT_DIM;
        a[5] = D3DX_DEFAULT_DIM; a[6] = 0u;
        a[7] = D3DX_DEFAULT_DIM; a[8] = D3DX_DEFAULT_DIM;
        a[14] = pp2;
        uint32_t dhr = d3dx_test_dispatch("D3DXCreateTextureFromFileInMemoryEx", a, 15, dlog, sizeof(dlog));
        def_tex = d3dx_gr32(pp2);
        if (dhr == 0u && def_tex) {
            def_levels = d3dx_d3d9_call(def_tex, 13u, NULL, 0);
            uint32_t desc = tmnf_win32_heap_alloc(32u, 1);
            for (uint32_t i = 0u; i < 8u; i++) d3dx_gw32(desc + i * 4u, 0u);
            memset(a, 0, sizeof(a));
            a[0] = 0u; a[1] = desc;
            uint32_t dhr2 = d3dx_d3d9_call(def_tex, 17u, a, 2);
            uint32_t dw = d3dx_gr32(desc + 24u), dh = d3dx_gr32(desc + 28u);
            def_ok = (dhr2 == 0u && dw == 2u && dh == 2u && def_levels == 2u) ? 1u : 0u;
        }
        if (!def_ok) pass = 0u;
    }
    if (log && log_cap > 0u) {
        snprintf(log, log_cap,
                 "D3DX texture self-test %s: info=%ux%u filefmt=%u texture=0x%08X "
                 "lock=0x%08X pitch=%u pixels=%d filter=0x%08X default_ok=%u default_tex=0x%08X "
                 "default_levels=%u srcinfo_ok=%d",
                 pass ? "PASS" : "FAIL", d3dx_gr32(info), d3dx_gr32(info + 4u),
                 d3dx_gr32(info + 24u), tex, lock_hr, pitch, pixels_ok, hr,
                 def_ok, def_tex, def_levels, srcinfo_ok);
    }
    d3dx_test_end();
    return (int)pass;
}

/* 0.16.39: 16x16 baseline JPEG (4 solid quadrants) for the image decode self-test. */
static const uint8_t kD3dxTestJpeg[708] = {
    0xFFu, 0xD8u, 0xFFu, 0xE0u, 0x00u, 0x10u, 0x4Au, 0x46u, 0x49u, 0x46u, 0x00u, 0x01u, 0x01u, 0x00u, 0x00u, 0x01u,
    0x00u, 0x01u, 0x00u, 0x00u, 0xFFu, 0xDBu, 0x00u, 0x43u, 0x00u, 0x02u, 0x01u, 0x01u, 0x01u, 0x01u, 0x01u, 0x02u,
    0x01u, 0x01u, 0x01u, 0x02u, 0x02u, 0x02u, 0x02u, 0x02u, 0x04u, 0x03u, 0x02u, 0x02u, 0x02u, 0x02u, 0x05u, 0x04u,
    0x04u, 0x03u, 0x04u, 0x06u, 0x05u, 0x06u, 0x06u, 0x06u, 0x05u, 0x06u, 0x06u, 0x06u, 0x07u, 0x09u, 0x08u, 0x06u,
    0x07u, 0x09u, 0x07u, 0x06u, 0x06u, 0x08u, 0x0Bu, 0x08u, 0x09u, 0x0Au, 0x0Au, 0x0Au, 0x0Au, 0x0Au, 0x06u, 0x08u,
    0x0Bu, 0x0Cu, 0x0Bu, 0x0Au, 0x0Cu, 0x09u, 0x0Au, 0x0Au, 0x0Au, 0xFFu, 0xDBu, 0x00u, 0x43u, 0x01u, 0x02u, 0x02u,
    0x02u, 0x02u, 0x02u, 0x02u, 0x05u, 0x03u, 0x03u, 0x05u, 0x0Au, 0x07u, 0x06u, 0x07u, 0x0Au, 0x0Au, 0x0Au, 0x0Au,
    0x0Au, 0x0Au, 0x0Au, 0x0Au, 0x0Au, 0x0Au, 0x0Au, 0x0Au, 0x0Au, 0x0Au, 0x0Au, 0x0Au, 0x0Au, 0x0Au, 0x0Au, 0x0Au,
    0x0Au, 0x0Au, 0x0Au, 0x0Au, 0x0Au, 0x0Au, 0x0Au, 0x0Au, 0x0Au, 0x0Au, 0x0Au, 0x0Au, 0x0Au, 0x0Au, 0x0Au, 0x0Au,
    0x0Au, 0x0Au, 0x0Au, 0x0Au, 0x0Au, 0x0Au, 0x0Au, 0x0Au, 0x0Au, 0x0Au, 0x0Au, 0x0Au, 0x0Au, 0x0Au, 0xFFu, 0xC0u,
    0x00u, 0x11u, 0x08u, 0x00u, 0x10u, 0x00u, 0x10u, 0x03u, 0x01u, 0x22u, 0x00u, 0x02u, 0x11u, 0x01u, 0x03u, 0x11u,
    0x01u, 0xFFu, 0xC4u, 0x00u, 0x1Fu, 0x00u, 0x00u, 0x01u, 0x05u, 0x01u, 0x01u, 0x01u, 0x01u, 0x01u, 0x01u, 0x00u,
    0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x01u, 0x02u, 0x03u, 0x04u, 0x05u, 0x06u, 0x07u, 0x08u, 0x09u,
    0x0Au, 0x0Bu, 0xFFu, 0xC4u, 0x00u, 0xB5u, 0x10u, 0x00u, 0x02u, 0x01u, 0x03u, 0x03u, 0x02u, 0x04u, 0x03u, 0x05u,
    0x05u, 0x04u, 0x04u, 0x00u, 0x00u, 0x01u, 0x7Du, 0x01u, 0x02u, 0x03u, 0x00u, 0x04u, 0x11u, 0x05u, 0x12u, 0x21u,
    0x31u, 0x41u, 0x06u, 0x13u, 0x51u, 0x61u, 0x07u, 0x22u, 0x71u, 0x14u, 0x32u, 0x81u, 0x91u, 0xA1u, 0x08u, 0x23u,
    0x42u, 0xB1u, 0xC1u, 0x15u, 0x52u, 0xD1u, 0xF0u, 0x24u, 0x33u, 0x62u, 0x72u, 0x82u, 0x09u, 0x0Au, 0x16u, 0x17u,
    0x18u, 0x19u, 0x1Au, 0x25u, 0x26u, 0x27u, 0x28u, 0x29u, 0x2Au, 0x34u, 0x35u, 0x36u, 0x37u, 0x38u, 0x39u, 0x3Au,
    0x43u, 0x44u, 0x45u, 0x46u, 0x47u, 0x48u, 0x49u, 0x4Au, 0x53u, 0x54u, 0x55u, 0x56u, 0x57u, 0x58u, 0x59u, 0x5Au,
    0x63u, 0x64u, 0x65u, 0x66u, 0x67u, 0x68u, 0x69u, 0x6Au, 0x73u, 0x74u, 0x75u, 0x76u, 0x77u, 0x78u, 0x79u, 0x7Au,
    0x83u, 0x84u, 0x85u, 0x86u, 0x87u, 0x88u, 0x89u, 0x8Au, 0x92u, 0x93u, 0x94u, 0x95u, 0x96u, 0x97u, 0x98u, 0x99u,
    0x9Au, 0xA2u, 0xA3u, 0xA4u, 0xA5u, 0xA6u, 0xA7u, 0xA8u, 0xA9u, 0xAAu, 0xB2u, 0xB3u, 0xB4u, 0xB5u, 0xB6u, 0xB7u,
    0xB8u, 0xB9u, 0xBAu, 0xC2u, 0xC3u, 0xC4u, 0xC5u, 0xC6u, 0xC7u, 0xC8u, 0xC9u, 0xCAu, 0xD2u, 0xD3u, 0xD4u, 0xD5u,
    0xD6u, 0xD7u, 0xD8u, 0xD9u, 0xDAu, 0xE1u, 0xE2u, 0xE3u, 0xE4u, 0xE5u, 0xE6u, 0xE7u, 0xE8u, 0xE9u, 0xEAu, 0xF1u,
    0xF2u, 0xF3u, 0xF4u, 0xF5u, 0xF6u, 0xF7u, 0xF8u, 0xF9u, 0xFAu, 0xFFu, 0xC4u, 0x00u, 0x1Fu, 0x01u, 0x00u, 0x03u,
    0x01u, 0x01u, 0x01u, 0x01u, 0x01u, 0x01u, 0x01u, 0x01u, 0x01u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x01u,
    0x02u, 0x03u, 0x04u, 0x05u, 0x06u, 0x07u, 0x08u, 0x09u, 0x0Au, 0x0Bu, 0xFFu, 0xC4u, 0x00u, 0xB5u, 0x11u, 0x00u,
    0x02u, 0x01u, 0x02u, 0x04u, 0x04u, 0x03u, 0x04u, 0x07u, 0x05u, 0x04u, 0x04u, 0x00u, 0x01u, 0x02u, 0x77u, 0x00u,
    0x01u, 0x02u, 0x03u, 0x11u, 0x04u, 0x05u, 0x21u, 0x31u, 0x06u, 0x12u, 0x41u, 0x51u, 0x07u, 0x61u, 0x71u, 0x13u,
    0x22u, 0x32u, 0x81u, 0x08u, 0x14u, 0x42u, 0x91u, 0xA1u, 0xB1u, 0xC1u, 0x09u, 0x23u, 0x33u, 0x52u, 0xF0u, 0x15u,
    0x62u, 0x72u, 0xD1u, 0x0Au, 0x16u, 0x24u, 0x34u, 0xE1u, 0x25u, 0xF1u, 0x17u, 0x18u, 0x19u, 0x1Au, 0x26u, 0x27u,
    0x28u, 0x29u, 0x2Au, 0x35u, 0x36u, 0x37u, 0x38u, 0x39u, 0x3Au, 0x43u, 0x44u, 0x45u, 0x46u, 0x47u, 0x48u, 0x49u,
    0x4Au, 0x53u, 0x54u, 0x55u, 0x56u, 0x57u, 0x58u, 0x59u, 0x5Au, 0x63u, 0x64u, 0x65u, 0x66u, 0x67u, 0x68u, 0x69u,
    0x6Au, 0x73u, 0x74u, 0x75u, 0x76u, 0x77u, 0x78u, 0x79u, 0x7Au, 0x82u, 0x83u, 0x84u, 0x85u, 0x86u, 0x87u, 0x88u,
    0x89u, 0x8Au, 0x92u, 0x93u, 0x94u, 0x95u, 0x96u, 0x97u, 0x98u, 0x99u, 0x9Au, 0xA2u, 0xA3u, 0xA4u, 0xA5u, 0xA6u,
    0xA7u, 0xA8u, 0xA9u, 0xAAu, 0xB2u, 0xB3u, 0xB4u, 0xB5u, 0xB6u, 0xB7u, 0xB8u, 0xB9u, 0xBAu, 0xC2u, 0xC3u, 0xC4u,
    0xC5u, 0xC6u, 0xC7u, 0xC8u, 0xC9u, 0xCAu, 0xD2u, 0xD3u, 0xD4u, 0xD5u, 0xD6u, 0xD7u, 0xD8u, 0xD9u, 0xDAu, 0xE2u,
    0xE3u, 0xE4u, 0xE5u, 0xE6u, 0xE7u, 0xE8u, 0xE9u, 0xEAu, 0xF2u, 0xF3u, 0xF4u, 0xF5u, 0xF6u, 0xF7u, 0xF8u, 0xF9u,
    0xFAu, 0xFFu, 0xDAu, 0x00u, 0x0Cu, 0x03u, 0x01u, 0x00u, 0x02u, 0x11u, 0x03u, 0x11u, 0x00u, 0x3Fu, 0x00u, 0xF8u,
    0xBEu, 0xBFu, 0x4Au, 0x2Bu, 0xF0u, 0x6Eu, 0xBFu, 0xB8u, 0x8Au, 0x3Eu, 0x93u, 0x1Fu, 0x41u, 0x9Fu, 0xF8u, 0x87u,
    0x1Fu, 0xD9u, 0x5Fu, 0xF1u, 0x90u, 0x7Bu, 0x7Fu, 0x6Fu, 0xEDu, 0xFFu, 0x00u, 0xE6u, 0x13u, 0x93u, 0x97u, 0x93u,
    0xD8u, 0xFFu, 0x00u, 0xD4u, 0x4Cu, 0xEFu, 0x7Eu, 0x7Fu, 0x2Bu, 0x5Bu, 0xADu, 0xF4u, 0x5Fu, 0x4Cu, 0x1Eu, 0x25u,
    0xFFu, 0x00u, 0x89u, 0xD1u, 0xFEu, 0xC4u, 0xFDu, 0xD7u, 0xF6u, 0x57u, 0xF6u, 0x57u, 0xD6u, 0x7Eu, 0xD7u, 0xD6u,
    0xBDu, 0xAFu, 0xD6u, 0xBEu, 0xAFu, 0xE5u, 0x87u, 0xE4u, 0xE4u, 0xFAu, 0xBFu, 0xF7u, 0xF9u, 0xB9u, 0xFEu, 0xCFu,
    0x2Fu, 0xBDu, 0xFFu, 0xD9u
};

int tmnf_d3dx_self_test_surface(char *log, size_t log_cap) {
    if (log && log_cap > 0u) log[0] = '\0';
    if (!d3dx_test_begin()) {
        if (log && log_cap > 0u) snprintf(log, log_cap, "D3DX surface self-test FAIL: no temp guest memory");
        return 0;
    }
    char dlog[512];
    uint32_t pass = 1u;
    uint32_t pp_surf = tmnf_win32_heap_alloc(4u, 1);
    uint32_t a[16];
    memset(a, 0, sizeof(a));
    a[0] = 4u; a[1] = 4u; a[2] = 21u; a[3] = 0u; a[4] = pp_surf; a[5] = 0u;
    uint32_t hr = d3dx_d3d9_call(0x000A1440u, 36u, a, 6);
    uint32_t surf = d3dx_gr32(pp_surf);
    if (hr != 0u || !surf) pass = 0u;
    uint32_t src = tmnf_win32_heap_alloc(16u, 0);
    /* BGRA: red, green, blue, white */
    d3dx_gw32(src + 0u, 0xFF0000FFu);
    d3dx_gw32(src + 4u, 0xFF00FF00u);
    d3dx_gw32(src + 8u, 0xFFFF0000u);
    d3dx_gw32(src + 12u, 0xFFFFFFFFu);
    uint32_t dst_rect = tmnf_win32_heap_alloc(16u, 0);
    uint32_t src_rect = tmnf_win32_heap_alloc(16u, 0);
    d3dx_gw32(dst_rect + 0u, 0u); d3dx_gw32(dst_rect + 4u, 0u);
    d3dx_gw32(dst_rect + 8u, 2u); d3dx_gw32(dst_rect + 12u, 2u);
    d3dx_gw32(src_rect + 0u, 0u); d3dx_gw32(src_rect + 4u, 0u);
    d3dx_gw32(src_rect + 8u, 2u); d3dx_gw32(src_rect + 12u, 2u);
    memset(a, 0, sizeof(a));
    a[0] = surf; a[1] = 0u; a[2] = dst_rect; a[3] = src; a[4] = 21u;
    a[5] = 8u; a[6] = 0u; a[7] = src_rect; a[8] = 0u; a[9] = 0u;
    hr = d3dx_test_dispatch("D3DXLoadSurfaceFromMemory", a, 10, dlog, sizeof(dlog));
    if (hr != 0u) pass = 0u;
    uint32_t locked = g_d3dx_scratch + 0x20u;
    memset(a, 0, sizeof(a));
    a[0] = locked;
    uint32_t lock_hr = d3dx_d3d9_call(surf, 13u, a, 3);
    uint32_t bits = d3dx_gr32(locked + 4u);
    int mem_ok = 0;
    if (lock_hr == 0u && bits && d3dx_guest_ok(bits, 8u)) {
        mem_ok = (d3dx_gr32(bits) == 0xFF0000FFu && d3dx_gr32(bits + 4u) == 0xFF00FF00u);
    }
    if (!mem_ok) pass = 0u;
    memset(a, 0, sizeof(a));
    a[0] = 0u;
    (void)d3dx_d3d9_call(surf, 14u, a, 0);
    uint32_t pp_buf = tmnf_win32_heap_alloc(4u, 1);
    int save_ok = 1;
    for (uint32_t fmt = 0u; fmt < 4u; fmt++) {
        if (fmt == 1u) continue;
        d3dx_gw32(pp_buf, 0u);
        memset(a, 0, sizeof(a));
        a[0] = pp_buf; a[1] = fmt; a[2] = surf; a[3] = 0u; a[4] = 0u;
        hr = d3dx_test_dispatch("D3DXSaveSurfaceToFileInMemory", a, 5, dlog, sizeof(dlog));
        uint32_t buf = d3dx_gr32(pp_buf);
        if (hr != 0u || !buf) { save_ok = 0; break; }
        memset(a, 0, sizeof(a));
        uint32_t p = d3dx_d3d9_call(buf, 3u, a, 0);
        uint32_t sz = d3dx_d3d9_call(buf, 4u, a, 0);
        if (!p || !sz) { save_ok = 0; break; }
        const uint8_t *d = g_tmnf_guest_base + p;
        if (fmt == 0u && (d[0] != 'B' || d[1] != 'M')) save_ok = 0;
        if (fmt == 2u && d[0] != 0x89u) save_ok = 0;
        if (fmt == 3u && memcmp(d, "DDS ", 4u) != 0) save_ok = 0;
    }
    if (!save_ok) pass = 0u;
    uint32_t pp_surf2 = tmnf_win32_heap_alloc(4u, 1);
    memset(a, 0, sizeof(a));
    a[0] = 4u; a[1] = 4u; a[2] = 21u; a[3] = 0u; a[4] = pp_surf2; a[5] = 0u;
    (void)d3dx_d3d9_call(0x000A1440u, 36u, a, 6);
    uint32_t surf2 = d3dx_gr32(pp_surf2);
    int surf2_ok = 0;
    if (surf2) {
        memset(a, 0, sizeof(a));
        a[0] = surf2; a[1] = 0u; a[2] = dst_rect; a[3] = surf; a[4] = 0u;
        a[5] = src_rect; a[6] = 0u; a[7] = 0u;
        hr = d3dx_test_dispatch("D3DXLoadSurfaceFromSurface", a, 8, dlog, sizeof(dlog));
        uint32_t locked2 = g_d3dx_scratch + 0x20u;
        memset(a, 0, sizeof(a)); a[0] = locked2;
        uint32_t lh = d3dx_d3d9_call(surf2, 13u, a, 3);
        uint32_t b2 = d3dx_gr32(locked2 + 4u);
        if (hr == 0u && lh == 0u && b2 && d3dx_guest_ok(b2, 4u) &&
            d3dx_gr32(b2) == 0xFF0000FFu) surf2_ok = 1;
        memset(a, 0, sizeof(a)); a[0] = 0u;
        (void)d3dx_d3d9_call(surf2, 14u, a, 0);
    }
    if (!surf2_ok) pass = 0u;
    uint32_t bmp_size = 0u;
    uint32_t bmp = d3dx_test_make_bmp(&bmp_size);
    int filemem_ok = 0;
    int bmp_info_ok = 0;
    if (surf2 && bmp) {
        uint32_t info_bmp = tmnf_win32_heap_alloc(32u, 1);
        for (uint32_t i = 0u; i < 8u; i++) d3dx_gw32(info_bmp + i * 4u, 0u);
        memset(a, 0, sizeof(a));
        a[0] = surf2; a[1] = 0u; a[2] = dst_rect; a[3] = bmp; a[4] = bmp_size;
        a[5] = 0u; a[6] = 0u; a[7] = 0u; a[8] = info_bmp;
        hr = d3dx_test_dispatch("D3DXLoadSurfaceFromFileInMemory", a, 9, dlog, sizeof(dlog));
        if (hr == 0u) filemem_ok = 1;
        /* 0.16.39: the 9th arg (D3DXIMAGE_INFO*) is filled like real D3DX. */
        if (d3dx_gr32(info_bmp + 0u) == 2u && d3dx_gr32(info_bmp + 4u) == 2u &&
            d3dx_gr32(info_bmp + 24u) == 0u) bmp_info_ok = 1;
    }
    if (!filemem_ok || !bmp_info_ok) pass = 0u;
    /* 0.16.39: baseline JPEG decoding through D3DXLoadSurfaceFromFileInMemory.
     * The Huffman table build missed the per-length left shift, so the first
     * block failed and challenge thumbnails returned D3DXERR_INVALIDDATA. */
    int jpgmem_ok = 0;
    {
        uint32_t pp_surf3 = tmnf_win32_heap_alloc(4u, 1);
        d3dx_gw32(pp_surf3, 0u);
        memset(a, 0, sizeof(a));
        a[0] = 16u; a[1] = 16u; a[2] = 21u; a[3] = 0u; a[4] = pp_surf3; a[5] = 0u;
        uint32_t chr = d3dx_d3d9_call(0x000A1440u, 36u, a, 6);
        uint32_t surf3 = d3dx_gr32(pp_surf3);
        uint32_t jbuf = tmnf_win32_heap_alloc((uint32_t)sizeof(kD3dxTestJpeg), 0);
        uint32_t info_jpg = tmnf_win32_heap_alloc(32u, 1);
        if (jbuf && info_jpg) {
            memcpy(g_tmnf_guest_base + jbuf, kD3dxTestJpeg, sizeof(kD3dxTestJpeg));
            for (uint32_t i = 0u; i < 8u; i++) d3dx_gw32(info_jpg + i * 4u, 0u);
            int info_before = 0;
            int pix_ok = 0;
            if (chr == 0u && surf3) {
                memset(a, 0, sizeof(a));
                a[0] = surf3; a[1] = 0u; a[2] = 0u; a[3] = jbuf;
                a[4] = (uint32_t)sizeof(kD3dxTestJpeg); a[5] = 0u; a[6] = 1u; a[7] = 0u;
                a[8] = info_jpg;
                hr = d3dx_test_dispatch("D3DXLoadSurfaceFromFileInMemory", a, 9, dlog, sizeof(dlog));
                if (hr == 0u) info_before = 1;
                if (d3dx_gr32(info_jpg + 0u) == 16u && d3dx_gr32(info_jpg + 4u) == 16u &&
                    d3dx_gr32(info_jpg + 24u) == 1u) info_before = info_before ? 2 : 0;
                uint32_t locked3 = g_d3dx_scratch + 0x20u;
                memset(a, 0, sizeof(a));
                a[0] = locked3;
                uint32_t lh = d3dx_d3d9_call(surf3, 13u, a, 3);
                uint32_t pitch3 = d3dx_gr32(locked3 + 0u);
                uint32_t bits3 = d3dx_gr32(locked3 + 4u);
                if (lh == 0u && bits3 && pitch3 >= 64u && d3dx_guest_ok(bits3, 16u * pitch3)) {
                    uint32_t p00 = d3dx_gr32(bits3);
                    uint32_t p11 = d3dx_gr32(bits3 + 8u * pitch3 + 8u * 4u);
                    int r0 = (int)((p00 >> 16) & 255u), g0 = (int)((p00 >> 8) & 255u), b0 = (int)(p00 & 255u);
                    int r1 = (int)((p11 >> 16) & 255u), g1 = (int)((p11 >> 8) & 255u), b1 = (int)(p11 & 255u);
                    if (r0 > 200 && g0 < 60 && b0 < 60 && r1 > 200 && g1 > 200 && b1 > 200) pix_ok = 1;
                }
                memset(a, 0, sizeof(a));
                a[0] = 0u;
                (void)d3dx_d3d9_call(surf3, 14u, a, 0);
            }
            if (info_before == 2 && pix_ok) jpgmem_ok = 1;
        }
    }
    if (!jpgmem_ok) pass = 0u;
    if (log && log_cap > 0u) {
        snprintf(log, log_cap,
                 "D3DX surface self-test %s: surface=0x%08X load=0x%08X mem=%d "
                 "save=%d fromSurface=%d fromFileMemory=%d bmpinfo=%d jpgmem=%d",
                 pass ? "PASS" : "FAIL", surf, hr, mem_ok, save_ok, surf2_ok, filemem_ok,
                 bmp_info_ok, jpgmem_ok);
    }
    d3dx_test_end();
    return (int)pass;
}

/* 0.16.11: compressed-destination surface load self-test. A 4x4 DXT5 texture
 * receives D3DXLoadSurfaceFromMemory from a BGRA source rect offset inside a
 * larger image; the override must have the right pixels and must not overflow
 * the 16-byte compressed texture buffer into the texture allocated next.
 * Also checks ColorKey and DXT4 (DXT5 layout) decode. */
int tmnf_d3dx_self_test_surface_formats(char *log, size_t log_cap) {
    if (log && log_cap > 0u) log[0] = '\0';
    if (!d3dx_test_begin()) {
        if (log && log_cap > 0u) snprintf(log, log_cap, "D3DX surface formats self-test FAIL: no temp guest memory");
        return 0;
    }
    char dlog[512];
    uint32_t pass = 1u;
    int dxt5_ok = 0, guard_ok = 0, colorkey_ok = 0, dxt4_ok = 0;
    uint32_t a[16];
    uint32_t pp_tex = tmnf_win32_heap_alloc(4u, 1);
    uint32_t pp_surf = tmnf_win32_heap_alloc(4u, 1);
    uint32_t pp_surf2 = tmnf_win32_heap_alloc(4u, 1);
    uint32_t pp_surf3 = tmnf_win32_heap_alloc(4u, 1);
    uint32_t pp_surf4 = tmnf_win32_heap_alloc(4u, 1);
    uint32_t locked = g_d3dx_scratch + 0x20u;

    /* 4x4 DXT5 background texture. */
    memset(a, 0, sizeof(a));
    a[0] = 4u; a[1] = 4u; a[2] = 1u; a[3] = 0u; a[4] = 0x35545844u; a[5] = 0u; a[6] = pp_tex;
    uint32_t hr = d3dx_d3d9_call(0x000A1440u, 23u, a, 8);
    uint32_t tex = d3dx_gr32(pp_tex);
    if (hr != 0u || !tex) pass = 0u;
    memset(a, 0, sizeof(a)); a[0] = 0u; a[1] = pp_surf;
    if (tex) hr = d3dx_d3d9_call(tex, 18u, a, 2);
    uint32_t surf = d3dx_gr32(pp_surf);
    if (!surf) pass = 0u;

    /* Guard texture allocated right after the compressed texture buffer. */
    uint32_t tex_guard = 0u;
    if (pass) {
        memset(a, 0, sizeof(a));
        a[0] = 2u; a[1] = 2u; a[2] = 1u; a[3] = 0u; a[4] = 21u; a[5] = 0u; a[6] = pp_tex;
        hr = d3dx_d3d9_call(0x000A1440u, 23u, a, 8);
        tex_guard = d3dx_gr32(pp_tex);
        memset(a, 0, sizeof(a)); a[0] = 0u; a[1] = locked;
        if (hr == 0u && tex_guard && d3dx_d3d9_call(tex_guard, 19u, a, 4) == 0u) {
            uint32_t gb = d3dx_gr32(locked + 4u);
            if (gb) for (uint32_t i = 0u; i < 4u; i++) d3dx_gw32(gb + i * 4u, 0xFFFF0000u);
            memset(a, 0, sizeof(a)); a[0] = 0u;
            (void)d3dx_d3d9_call(tex_guard, 20u, a, 1);
        } else {
            pass = 0u;
        }
    }

    /* 4x4 BGRA source: red everywhere, blue inside the (1,1)-(3,3) source rect. */
    uint32_t src = tmnf_win32_heap_alloc(4u * 4u * 4u, 1);
    for (uint32_t i = 0u; i < 16u; i++) d3dx_gw32(src + i * 4u, 0xFFFF0000u);
    for (uint32_t y = 1u; y < 3u; y++)
        for (uint32_t x = 1u; x < 3u; x++)
            d3dx_gw32(src + (y * 4u + x) * 4u, 0xFF0000FFu);
    uint32_t rect = tmnf_win32_heap_alloc(16u, 1);
    d3dx_gw32(rect + 0u, 1u); d3dx_gw32(rect + 4u, 1u);
    d3dx_gw32(rect + 8u, 3u); d3dx_gw32(rect + 12u, 3u);
    if (surf) {
        memset(a, 0, sizeof(a));
        a[0] = surf; a[1] = 0u; a[2] = 0u; a[3] = src; a[4] = 21u;
        a[5] = 16u; a[6] = 0u; a[7] = rect; a[8] = 0u; a[9] = 0u;
        hr = d3dx_test_dispatch("D3DXLoadSurfaceFromMemory", a, 10, dlog, sizeof(dlog));
        /* Read the compressed surface back into a BGRA screening surface. */
        memset(a, 0, sizeof(a));
        a[0] = 4u; a[1] = 4u; a[2] = 21u; a[3] = 0u; a[4] = pp_surf2; a[5] = 0u;
        (void)d3dx_d3d9_call(0x000A1440u, 36u, a, 6);
        uint32_t surf2 = d3dx_gr32(pp_surf2);
        if (hr == 0u && surf2) {
            memset(a, 0, sizeof(a));
            a[0] = surf2; a[1] = 0u; a[2] = 0u; a[3] = surf; a[4] = 0u;
            a[5] = 0u; a[6] = 0u; a[7] = 0u;
            hr = d3dx_test_dispatch("D3DXLoadSurfaceFromSurface", a, 8, dlog, sizeof(dlog));
            memset(a, 0, sizeof(a)); a[0] = locked;
            uint32_t lh = d3dx_d3d9_call(surf2, 13u, a, 3);
            uint32_t bits = d3dx_gr32(locked + 4u);
            if (hr == 0u && lh == 0u && bits) {
                int all_blue = 1;
                for (uint32_t i = 0u; i < 16u; i++) {
                    if (d3dx_gr32(bits + i * 4u) != 0xFF0000FFu) all_blue = 0;
                }
                dxt5_ok = all_blue;
            }
            memset(a, 0, sizeof(a)); a[0] = 0u;
            (void)d3dx_d3d9_call(surf2, 14u, a, 0);
        }
    }

    /* Guard pixels must still be red (the old blit wrote 64 bytes into the
     * 16-byte DXT5 texture buffer and overflowed into this texture). */
    if (tex_guard) {
        memset(a, 0, sizeof(a)); a[0] = 0u; a[1] = locked;
        uint32_t lh = d3dx_d3d9_call(tex_guard, 19u, a, 4);
        uint32_t gb = d3dx_gr32(locked + 4u);
        if (lh == 0u && gb) {
            int ok = 1;
            for (uint32_t i = 0u; i < 4u; i++) {
                if (d3dx_gr32(gb + i * 4u) != 0xFFFF0000u) ok = 0;
            }
            guard_ok = ok;
        }
        memset(a, 0, sizeof(a)); a[0] = 0u;
        (void)d3dx_d3d9_call(tex_guard, 20u, a, 1);
    }

    /* ColorKey: pixels matching the key RGB get alpha 0. */
    uint32_t src2 = tmnf_win32_heap_alloc(16u, 1);
    d3dx_gw32(src2 + 0u, 0xFFFF0000u);
    d3dx_gw32(src2 + 4u, 0xFF0000FFu);
    d3dx_gw32(src2 + 8u, 0xFFFF0000u);
    d3dx_gw32(src2 + 12u, 0xFF0000FFu);
    uint32_t surf3 = 0u;
    memset(a, 0, sizeof(a));
    a[0] = 2u; a[1] = 2u; a[2] = 21u; a[3] = 0u; a[4] = pp_surf3; a[5] = 0u;
    (void)d3dx_d3d9_call(0x000A1440u, 36u, a, 6);
    surf3 = d3dx_gr32(pp_surf3);
    if (surf3) {
        memset(a, 0, sizeof(a));
        a[0] = surf3; a[1] = 0u; a[2] = 0u; a[3] = src2; a[4] = 21u;
        a[5] = 8u; a[6] = 0u; a[7] = 0u; a[8] = 0u; a[9] = 0xFF0000FFu;
        hr = d3dx_test_dispatch("D3DXLoadSurfaceFromMemory", a, 10, dlog, sizeof(dlog));
        memset(a, 0, sizeof(a)); a[0] = locked;
        uint32_t lh = d3dx_d3d9_call(surf3, 13u, a, 3);
        uint32_t bits = d3dx_gr32(locked + 4u);
        if (hr == 0u && lh == 0u && bits) {
            colorkey_ok = (d3dx_gr32(bits + 0u) == 0xFFFF0000u &&
                           d3dx_gr32(bits + 4u) == 0x000000FFu) ? 1 : 0;
        }
        memset(a, 0, sizeof(a)); a[0] = 0u;
        (void)d3dx_d3d9_call(surf3, 14u, a, 0);
    }

    /* DXT4 (DXT5 layout) block decode into a BGRA surface. */
    uint32_t block = tmnf_win32_heap_alloc(16u, 1);
    d3dx_gw8(block + 0u, 255u); d3dx_gw8(block + 1u, 255u); /* alpha block, indices 0 */
    d3dx_gw8(block + 8u, 0x1Fu); d3dx_gw8(block + 9u, 0x00u); /* color c0 = blue 565 */
    d3dx_gw8(block + 10u, 0x00u); d3dx_gw8(block + 11u, 0x00u);
    uint32_t surf4 = 0u;
    memset(a, 0, sizeof(a));
    a[0] = 4u; a[1] = 4u; a[2] = 21u; a[3] = 0u; a[4] = pp_surf4; a[5] = 0u;
    (void)d3dx_d3d9_call(0x000A1440u, 36u, a, 6);
    surf4 = d3dx_gr32(pp_surf4);
    if (surf4) {
        uint32_t rect4 = tmnf_win32_heap_alloc(16u, 1);
        d3dx_gw32(rect4 + 0u, 0u); d3dx_gw32(rect4 + 4u, 0u);
        d3dx_gw32(rect4 + 8u, 4u); d3dx_gw32(rect4 + 12u, 4u);
        memset(a, 0, sizeof(a));
        a[0] = surf4; a[1] = 0u; a[2] = 0u; a[3] = block; a[4] = 0x34545844u;
        a[5] = 16u; a[6] = 0u; a[7] = rect4; a[8] = 0u; a[9] = 0u;
        hr = d3dx_test_dispatch("D3DXLoadSurfaceFromMemory", a, 10, dlog, sizeof(dlog));
        memset(a, 0, sizeof(a)); a[0] = locked;
        uint32_t lh = d3dx_d3d9_call(surf4, 13u, a, 3);
        uint32_t bits = d3dx_gr32(locked + 4u);
        if (hr == 0u && lh == 0u && bits && d3dx_gr32(bits) == 0xFF0000FFu) dxt4_ok = 1;
        memset(a, 0, sizeof(a)); a[0] = 0u;
        (void)d3dx_d3d9_call(surf4, 14u, a, 0);
    }

    pass = (pass && dxt5_ok && guard_ok && colorkey_ok && dxt4_ok) ? 1u : 0u;
    if (log && log_cap > 0u) {
        snprintf(log, log_cap,
                 "D3DX surface formats self-test %s: dxt5_ok=%d guard_ok=%d colorkey_ok=%d dxt4_ok=%d",
                 pass ? "PASS" : "FAIL", dxt5_ok, guard_ok, colorkey_ok, dxt4_ok);
    }
    d3dx_test_end();
    return (int)pass;
}


/* 0.16.0: D3DX calls that return a float through ST(0) on x86. The guest
 * dispatch returns the float bit pattern in eax; the Win32 handler pushes
 * that value onto the x87 stack for these names. */
int tmnf_d3dx_guest_returns_float(const char *name) {
    if (!name) return 0;
    return strcmp(name, "D3DXVec2Length") == 0 || strcmp(name, "D3DXVec2Dot") == 0 ||
           strcmp(name, "D3DXVec3Length") == 0 || strcmp(name, "D3DXVec3Dot") == 0 ||
           strcmp(name, "D3DXVec4Length") == 0 || strcmp(name, "D3DXVec4Dot") == 0 ||
           strcmp(name, "D3DXMatrixDeterminant") == 0;
}
