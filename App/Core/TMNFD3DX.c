#include "TMNFD3DX.h"

#include <ctype.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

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
            while (i < len && (isalnum((unsigned char)src[i]) || src[i] == '.')) {
                if (k < 31) toks[n].text[k++] = (char)src[i];
                i++;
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
    int num = 0;
    int has_num = 0;
    while (name[k] && isdigit((unsigned char)name[k])) {
        has_num = 1;
        num = num * 10 + (name[k] - '0');
        k++;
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
        i += 2;
    }

    /* Suffix modifiers: _sat / _x2 / _bx2 / _dz / _abs ... */
    while (i < a->ntoks && a->toks[i].kind == 1 && a->toks[i].text[0] == '_') {
        const char *s = a->toks[i].text;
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
        else break;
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

static int parse_number(D3DXAsm *a, int *idx, int *is_float, uint32_t *bits) {
    int i = *idx;
    while (i < a->ntoks && is_punct(&a->toks[i], ",")) i++;
    int neg = 0;
    if (i < a->ntoks && is_punct(&a->toks[i], "-")) { neg = 1; i++; }
    if (i >= a->ntoks || a->toks[i].kind != 1) return 0;
    const char *s = a->toks[i].text;
    if (is_float) {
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
