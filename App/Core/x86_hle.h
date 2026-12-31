#ifndef X86_HLE_H
#define X86_HLE_H

#include "x86_core.h"
#include "x86_mem.h"

/* =========================================================================
 * Native in-WASM C HLE accelerators dispatched via custom opcode:
 *   0F FE <u8 id>
 * Zero overhead on normal x86 instructions; zero WASM<->JS crossings!
 * ========================================================================= */

#define HLE_BLOWFISH_DOBLOCK 1
#define HLE_MDCT_BACKWARD    2
#define HLE_MEMCPY           3
#define HLE_MEMSET           4
#define HLE_CRC32            5

/* ---- 1. CClassicCrypto_BlowFish::DoBlock (0x0090d6e0, __thiscall, ret 8) ----
 * Layout at this (ECX):
 *   +0x0000: uint32_t P[18]
 *   +0x0048: uint32_t S0[256]
 *   +0x0448: uint32_t S1[256]
 *   +0x0848: uint32_t S2[256]
 *   +0x0C48: uint32_t S3[256]
 */
static void hle_blowfish_doblock(CpuState *c) {
    uint32_t esp = c->gpr[REG_ESP];
    uint32_t ret_eip = mem_r32(c, esp);
    uint32_t in_ptr  = mem_r32(c, esp + 4u);
    uint32_t out_ptr = mem_r32(c, esp + 8u);
    uint32_t self    = c->gpr[REG_ECX];
    if (!check_addr(c, self, 0x1048u) || !check_addr(c, in_ptr, 8u) || !check_addr(c, out_ptr, 8u)) {
        return;
    }

    const uint32_t *P  = (const uint32_t *)tmnf_guest_ptr(self);
    const uint32_t *S0 = (const uint32_t *)tmnf_guest_ptr(self + 0x0048u);
    const uint32_t *S1 = (const uint32_t *)tmnf_guest_ptr(self + 0x0448u);
    const uint32_t *S2 = (const uint32_t *)tmnf_guest_ptr(self + 0x0848u);
    const uint32_t *S3 = (const uint32_t *)tmnf_guest_ptr(self + 0x0C48u);

    uint32_t L, R;
    __builtin_memcpy(&L, (const void *)tmnf_guest_ptr(in_ptr), 4);
    __builtin_memcpy(&R, (const void *)tmnf_guest_ptr(in_ptr + 4u), 4);

    L ^= P[0];
    for (int i = 1; i <= 15; i += 2) {
        uint32_t fL = ((S0[L >> 24] + S1[(L >> 16) & 0xFFu]) ^ S2[(L >> 8) & 0xFFu]) + S3[L & 0xFFu];
        R ^= fL ^ P[i];
        uint32_t fR = ((S0[R >> 24] + S1[(R >> 16) & 0xFFu]) ^ S2[(R >> 8) & 0xFFu]) + S3[R & 0xFFu];
        L ^= fR ^ P[i + 1];
    }
    uint32_t out_lo = R ^ P[17];
    uint32_t out_hi = L;

    __builtin_memcpy((void *)tmnf_guest_ptr(out_ptr), &out_lo, 4);
    __builtin_memcpy((void *)tmnf_guest_ptr(out_ptr + 4u), &out_hi, 4);

    c->gpr[REG_ESP] = esp + 12u; /* ret 8 */
    c->eip = ret_eip;
}

/* ---- 2. libvorbis _mdct_backward (0x00a071c0, __cdecl) ----
 * Matches Xiph libvorbis mdct.c (DATA_TYPE = float) bit-for-bit.
 */
static inline void hle_mdct_butterfly_8(float *x) {
    float r0 = x[6] + x[2];
    float r1 = x[6] - x[2];
    float r2 = x[4] + x[0];
    float r3 = x[4] - x[0];

    x[6] = r0 + r2;
    x[4] = r0 - r2;

    r0 = x[5] - x[1];
    r2 = x[7] - x[3];
    x[0] = r1 + r0;
    x[2] = r1 - r0;

    r0 = x[5] + x[1];
    r1 = x[7] + x[3];
    x[3] = r2 + r3;
    x[1] = r2 - r3;
    x[7] = r1 + r0;
    x[5] = r1 - r0;
}

static inline void hle_mdct_butterfly_16(float *x) {
    const float cPI2_8 = 0.70710678118654752441f;
    float r0 = x[1]  - x[9];
    float r1 = x[0]  - x[8];

    x[8]  += x[0];
    x[9]  += x[1];
    x[0]   = (r0 + r1) * cPI2_8;
    x[1]   = (r0 - r1) * cPI2_8;

    r0     = x[3]  - x[11];
    r1     = x[10] - x[2];
    x[10] += x[2];
    x[11] += x[3];
    x[2]   = r0;
    x[3]   = r1;

    r0     = x[12] - x[4];
    r1     = x[13] - x[5];
    x[12] += x[4];
    x[13] += x[5];
    x[4]   = (r0 - r1) * cPI2_8;
    x[5]   = (r0 + r1) * cPI2_8;

    r0     = x[14] - x[6];
    r1     = x[15] - x[7];
    x[14] += x[6];
    x[15] += x[7];
    x[6]   = r0;
    x[7]   = r1;

    hle_mdct_butterfly_8(x);
    hle_mdct_butterfly_8(x + 8);
}

static inline void hle_mdct_butterfly_32(float *x) {
    const float cPI3_8 = 0.38268343236508977175f;
    const float cPI2_8 = 0.70710678118654752441f;
    const float cPI1_8 = 0.92387953251128675613f;

    float r0 = x[30] - x[14];
    float r1 = x[31] - x[15];
    x[30] += x[14];
    x[31] += x[15];
    x[14]  = r0;
    x[15]  = r1;

    r0     = x[28] - x[12];
    r1     = x[29] - x[13];
    x[28] += x[12];
    x[29] += x[13];
    x[12]  = r0 * cPI1_8 - r1 * cPI3_8;
    x[13]  = r0 * cPI3_8 + r1 * cPI1_8;

    r0     = x[26] - x[10];
    r1     = x[27] - x[11];
    x[26] += x[10];
    x[27] += x[11];
    x[10]  = (r0 - r1) * cPI2_8;
    x[11]  = (r0 + r1) * cPI2_8;

    r0     = x[24] - x[8];
    r1     = x[25] - x[9];
    x[24] += x[8];
    x[25] += x[9];
    x[8]   = r0 * cPI3_8 - r1 * cPI1_8;
    x[9]   = r1 * cPI3_8 + r0 * cPI1_8;

    r0     = x[22] - x[6];
    r1     = x[7]  - x[23];
    x[22] += x[6];
    x[23] += x[7];
    x[6]   = r1;
    x[7]   = r0;

    r0     = x[4]  - x[20];
    r1     = x[5]  - x[21];
    x[20] += x[4];
    x[21] += x[5];
    x[4]   = r1 * cPI1_8 + r0 * cPI3_8;
    x[5]   = r1 * cPI3_8 - r0 * cPI1_8;

    r0     = x[2]  - x[18];
    r1     = x[3]  - x[19];
    x[18] += x[2];
    x[19] += x[3];
    x[2]   = (r1 + r0) * cPI2_8;
    x[3]   = (r1 - r0) * cPI2_8;

    r0     = x[0]  - x[16];
    r1     = x[1]  - x[17];
    x[16] += x[0];
    x[17] += x[1];
    x[0]   = r1 * cPI3_8 + r0 * cPI1_8;
    x[1]   = r1 * cPI1_8 - r0 * cPI3_8;

    hle_mdct_butterfly_16(x);
    hle_mdct_butterfly_16(x + 16);
}

static inline void hle_mdct_butterfly_first(const float *T, float *x, int points) {
    float *x1 = x + points - 8;
    float *x2 = x + (points >> 1) - 8;
    float r0, r1;
    do {
        r0 = x1[6] - x2[6]; r1 = x1[7] - x2[7];
        x1[6] += x2[6];     x1[7] += x2[7];
        x2[6] = r1 * T[1] + r0 * T[0];
        x2[7] = r1 * T[0] - r0 * T[1];

        r0 = x1[4] - x2[4]; r1 = x1[5] - x2[5];
        x1[4] += x2[4];     x1[5] += x2[5];
        x2[4] = r1 * T[5] + r0 * T[4];
        x2[5] = r1 * T[4] - r0 * T[5];

        r0 = x1[2] - x2[2]; r1 = x1[3] - x2[3];
        x1[2] += x2[2];     x1[3] += x2[3];
        x2[2] = r1 * T[9] + r0 * T[8];
        x2[3] = r1 * T[8] - r0 * T[9];

        r0 = x1[0] - x2[0]; r1 = x1[1] - x2[1];
        x1[0] += x2[0];     x1[1] += x2[1];
        x2[0] = r1 * T[13] + r0 * T[12];
        x2[1] = r1 * T[12] - r0 * T[13];

        x1 -= 8;
        x2 -= 8;
        T += 16;
    } while (x2 >= x);
}

static inline void hle_mdct_butterfly_generic(const float *T, float *x, int points, int trigint) {
    float *x1 = x + points - 8;
    float *x2 = x + (points >> 1) - 8;
    float r0, r1;
    do {
        r0 = x1[6] - x2[6]; r1 = x1[7] - x2[7];
        x1[6] += x2[6];     x1[7] += x2[7];
        x2[6] = r1 * T[1] + r0 * T[0];
        x2[7] = r1 * T[0] - r0 * T[1];
        T += trigint;

        r0 = x1[4] - x2[4]; r1 = x1[5] - x2[5];
        x1[4] += x2[4];     x1[5] += x2[5];
        x2[4] = r1 * T[1] + r0 * T[0];
        x2[5] = r1 * T[0] - r0 * T[1];
        T += trigint;

        r0 = x1[2] - x2[2]; r1 = x1[3] - x2[3];
        x1[2] += x2[2];     x1[3] += x2[3];
        x2[2] = r1 * T[1] + r0 * T[0];
        x2[3] = r1 * T[0] - r0 * T[1];
        T += trigint;

        r0 = x1[0] - x2[0]; r1 = x1[1] - x2[1];
        x1[0] += x2[0];     x1[1] += x2[1];
        x2[0] = r1 * T[1] + r0 * T[0];
        x2[1] = r1 * T[0] - r0 * T[1];
        T += trigint;

        x1 -= 8;
        x2 -= 8;
    } while (x2 >= x);
}

static void hle_mdct_backward(CpuState *c) {
    uint32_t esp      = c->gpr[REG_ESP];
    uint32_t ret_eip  = mem_r32(c, esp);
    uint32_t init_ptr = mem_r32(c, esp + 4u);
    uint32_t in_ptr   = mem_r32(c, esp + 8u);
    uint32_t out_ptr  = mem_r32(c, esp + 12u);

    if (!check_addr(c, init_ptr, 20u)) return;
    int32_t  n        = (int32_t)mem_r32(c, init_ptr + 0u);
    int32_t  log2n    = (int32_t)mem_r32(c, init_ptr + 4u);
    uint32_t trig_va  = mem_r32(c, init_ptr + 8u);
    uint32_t brev_va  = mem_r32(c, init_ptr + 12u);

    if (n <= 0 || (n & 31) != 0 || !check_addr(c, in_ptr, (uint32_t)(n >> 1) * 4u) ||
        !check_addr(c, out_ptr, (uint32_t)n * 4u) || !check_addr(c, trig_va, (uint32_t)(n + (n >> 2)) * 4u) ||
        !check_addr(c, brev_va, (uint32_t)(n >> 2) * 4u)) {
        return;
    }

    const float   *trig   = (const float *)tmnf_guest_ptr(trig_va);
    const int32_t *bitrev = (const int32_t *)tmnf_guest_ptr(brev_va);
    const float   *in     = (const float *)tmnf_guest_ptr(in_ptr);
    float         *out    = (float *)tmnf_guest_ptr(out_ptr);

    int n2 = n >> 1;
    int n4 = n >> 2;

    /* 1. Pre-rotate */
    {
        const float *iX = in + n2 - 7;
        float       *oX = out + n2 + n4;
        const float *T  = trig + n4;
        do {
            oX -= 4;
            oX[0] = -iX[2] * T[3] - iX[0] * T[2];
            oX[1] =  iX[0] * T[3] - iX[2] * T[2];
            oX[2] = -iX[6] * T[1] - iX[4] * T[0];
            oX[3] =  iX[4] * T[1] - iX[6] * T[0];
            iX -= 8;
            T  += 4;
        } while (iX >= in);

        iX = in + n2 - 8;
        oX = out + n2 + n4;
        T  = trig + n4;
        do {
            T  -= 4;
            oX[0] =  iX[4] * T[3] + iX[6] * T[2];
            oX[1] =  iX[4] * T[2] - iX[6] * T[3];
            oX[2] =  iX[0] * T[1] + iX[2] * T[0];
            oX[3] =  iX[0] * T[0] - iX[2] * T[1];
            iX -= 8;
            oX += 4;
        } while (iX >= in);
    }

    /* 2. Butterflies */
    {
        float *x = out + n2;
        int stages = log2n - 5;
        if (--stages > 0) {
            hle_mdct_butterfly_first(trig, x, n2);
        }
        for (int i = 1; --stages > 0; i++) {
            int count = 1 << i;
            int step  = n2 >> i;
            int tint  = 4 << i;
            for (int j = 0; j < count; j++) {
                hle_mdct_butterfly_generic(trig, x + step * j, step, tint);
            }
        }
        for (int j = 0; j < n2; j += 32) {
            hle_mdct_butterfly_32(x + j);
        }
    }

    /* 3. Bitreverse */
    {
        const int32_t *bit = bitrev;
        float *w0 = out;
        float *w1 = out + n2;
        const float *x = out + n2;
        const float *T = trig + n;

        do {
            const float *x0 = x + bit[0];
            const float *x1 = x + bit[1];

            float r0 = x0[1] - x1[1];
            float r1 = x0[0] + x1[0];
            float r2 = r1 * T[0] + r0 * T[1];
            float r3 = r1 * T[1] - r0 * T[0];

            w1 -= 4;

            r0 = 0.5f * (x0[1] + x1[1]);
            r1 = 0.5f * (x0[0] - x1[0]);

            w0[0] = r0 + r2;
            w1[2] = r0 - r2;
            w0[1] = r1 + r3;
            w1[3] = r3 - r1;

            x0 = x + bit[2];
            x1 = x + bit[3];

            r0 = x0[1] - x1[1];
            r1 = x0[0] + x1[0];
            r2 = r1 * T[2] + r0 * T[3];
            r3 = r1 * T[3] - r0 * T[2];

            r0 = 0.5f * (x0[1] + x1[1]);
            r1 = 0.5f * (x0[0] - x1[0]);

            w0[2] = r0 + r2;
            w1[0] = r0 - r2;
            w0[3] = r1 + r3;
            w1[1] = r3 - r1;

            T   += 4;
            bit += 4;
            w0  += 4;
        } while (w0 < w1);
    }

    /* 4. Post-rotate */
    {
        const float *T  = trig + n2;
        const float *iX = out;
        float       *oX1 = out + n2 + n4;
        float       *oX2 = out + n2 + n4;
        do {
            oX1 -= 4;
            oX1[3] =  iX[0] * T[1] - iX[1] * T[0];
            oX2[0] = -(iX[0] * T[0] + iX[1] * T[1]);

            oX1[2] =  iX[2] * T[3] - iX[3] * T[2];
            oX2[1] = -(iX[2] * T[2] + iX[3] * T[3]);

            oX1[1] =  iX[4] * T[5] - iX[5] * T[4];
            oX2[2] = -(iX[4] * T[4] + iX[5] * T[5]);

            oX1[0] =  iX[6] * T[7] - iX[7] * T[6];
            oX2[3] = -(iX[6] * T[6] + iX[7] * T[7]);

            oX2 += 4;
            iX  += 8;
            T   += 8;
        } while (iX < oX1);

        const float *iXr = out + n2 + n4;
        float       *oX  = out + n4;
        float       *oXm = out + n4;
        do {
            oX  -= 4;
            iXr -= 4;
            oXm[0] = -(oX[3] = iXr[3]);
            oXm[1] = -(oX[2] = iXr[2]);
            oXm[2] = -(oX[1] = iXr[1]);
            oXm[3] = -(oX[0] = iXr[0]);
            oXm += 4;
        } while (oXm < iXr);

        const float *iX2 = out + n2 + n4;
        float       *oX3 = out + n2 + n4;
        do {
            oX3 -= 4;
            oX3[0] = iX2[3];
            oX3[1] = iX2[2];
            oX3[2] = iX2[1];
            oX3[3] = iX2[0];
            iX2 += 4;
        } while (oX3 > out + n2);
    }

    c->gpr[REG_ESP] = esp + 4u; /* cdecl */
    c->eip = ret_eip;
}

/* ---- 3. Fast overlap-safe _memcpy / _memmove (0x0040c730, 0x0040a8c0, __cdecl) ---- */
static void hle_memcpy(CpuState *c) {
    uint32_t esp     = c->gpr[REG_ESP];
    uint32_t ret_eip = mem_r32(c, esp);
    uint32_t dst_va  = mem_r32(c, esp + 4u);
    uint32_t src_va  = mem_r32(c, esp + 8u);
    uint32_t n       = mem_r32(c, esp + 12u);

    if (n > 0u) {
        if (!check_addr(c, dst_va, n) || !check_addr(c, src_va, n)) return;
        uint8_t *d = (uint8_t *)tmnf_guest_ptr(dst_va);
        const uint8_t *s = (const uint8_t *)tmnf_guest_ptr(src_va);
        if (d < s || d >= s + n) {
            /* Forward copy: 8 bytes at a time */
            uint32_t i = 0;
            while (i + 8u <= n) {
                uint64_t v;
                __builtin_memcpy(&v, s + i, 8);
                __builtin_memcpy(d + i, &v, 8);
                i += 8u;
            }
            while (i < n) { d[i] = s[i]; i++; }
        } else if (d > s) {
            /* Backward copy for overlapping memmove */
            uint32_t i = n;
            while (i >= 8u) {
                i -= 8u;
                uint64_t v;
                __builtin_memcpy(&v, s + i, 8);
                __builtin_memcpy(d + i, &v, 8);
            }
            while (i > 0u) { i--; d[i] = s[i]; }
        }
    }

    c->gpr[REG_EAX] = dst_va;
    c->gpr[REG_ESP] = esp + 4u;
    c->eip = ret_eip;
}

/* ---- 4. Fast _memset (0x0040af70, __cdecl) ---- */
static void hle_memset(CpuState *c) {
    uint32_t esp     = c->gpr[REG_ESP];
    uint32_t ret_eip = mem_r32(c, esp);
    uint32_t dst_va  = mem_r32(c, esp + 4u);
    uint8_t  val     = (uint8_t)(mem_r32(c, esp + 8u) & 0xFFu);
    uint32_t n       = mem_r32(c, esp + 12u);

    if (n > 0u) {
        if (!check_addr(c, dst_va, n)) return;
        uint8_t *d = (uint8_t *)tmnf_guest_ptr(dst_va);
        uint64_t v64 = (uint64_t)val * 0x0101010101010101ULL;
        uint32_t i = 0;
        while (i + 8u <= n) {
            __builtin_memcpy(d + i, &v64, 8);
            i += 8u;
        }
        while (i < n) { d[i] = val; i++; }
    }

    c->gpr[REG_EAX] = dst_va;
    c->gpr[REG_ESP] = esp + 4u;
    c->eip = ret_eip;
}

/* ---- 5. Fast IEEE 802.3 _crc32 (0x00913f00, __cdecl) ---- */
static uint32_t hle_crc32_table[256];
static int hle_crc32_inited = 0;

static void hle_crc32(CpuState *c) {
    uint32_t esp     = c->gpr[REG_ESP];
    uint32_t ret_eip = mem_r32(c, esp);
    uint32_t crc     = mem_r32(c, esp + 4u);
    uint32_t buf_va  = mem_r32(c, esp + 8u);
    uint32_t len     = mem_r32(c, esp + 12u);

    if (!buf_va) {
        c->gpr[REG_EAX] = 0;
        c->gpr[REG_ESP] = esp + 4u;
        c->eip = ret_eip;
        return;
    }
    if (len > 0u && !check_addr(c, buf_va, len)) return;

    if (!hle_crc32_inited) {
        for (uint32_t i = 0; i < 256u; i++) {
            uint32_t v = i;
            for (int k = 0; k < 8; k++) {
                v = (v & 1u) ? (0xEDB88320u ^ (v >> 1)) : (v >> 1);
            }
            hle_crc32_table[i] = v;
        }
        hle_crc32_inited = 1;
    }

    const uint8_t *p = (const uint8_t *)tmnf_guest_ptr(buf_va);
    uint32_t acc = ~crc;
    for (uint32_t i = 0; i < len; i++) {
        acc = hle_crc32_table[(acc ^ p[i]) & 0xFFu] ^ (acc >> 8);
    }

    c->gpr[REG_EAX] = ~acc;
    c->gpr[REG_ESP] = esp + 4u;
    c->eip = ret_eip;
}

/* ---- 6..26. Ultra-hot CRT, MD5, OpenAL, Win32 & Fast Slab Allocator (zero JS crossing!) ---- */
#define HLE_ISALNUM           6
#define HLE_ISALPHA           7
#define HLE_ISDIGIT           8
#define HLE_TOLOWER           9
#define HLE_STRICMP           10
#define HLE_ISSPACE           11
#define HLE_TOUPPER           12
#define HLE_RETURN_ZERO_CDECL 13
#define HLE_MD5_PROCESS       14
#define HLE_HEAP_ALLOC        15
#define HLE_HEAP_FREE         16
#define HLE_HEAP_SIZE         17
#define HLE_HEAP_REALLOC      18
#define HLE_MALLOC            19
#define HLE_FREE              20
#define HLE_STDCALL1_ZERO     21
#define HLE_GET_LAST_ERROR    22
#define HLE_SET_LAST_ERROR    23
#define HLE_TLS_GET_VALUE     24
#define HLE_ISNAN             25
#define HLE_FINITE            26
#define HLE_D3D_SET_VS        27
#define HLE_D3D_SET_PS        28
#define HLE_D3D_SET_VDECL     29
#define HLE_D3D_SET_FVF       30
#define HLE_D3D_SET_IB        31
#define HLE_D3D_SET_STREAM    32
#define HLE_D3D_SET_TEX       33
#define HLE_D3D_SET_RS        34
#define HLE_D3D_SET_SS        35
#define HLE_D3D_SET_VS_CONSTF 36
#define HLE_D3D_SET_PS_CONSTF 37
#define HLE_D3D_SET_TRANSFORM 38
#define HLE_D3D_QUERY_ISSUE   39
#define HLE_D3D_QUERY_GETDATA 40
#define HLE_QPC               41
#define HLE_GM_BOX_TEST_INTER 42
#define HLE_GM_BOX_SET_MINMAX 43
#define HLE_GM_ISO4_SET_MULT  44
#define HLE_GM_VEC3_SET_MULT  45
#define HLE_RADIX_SORT_FLOAT  46
#define HLE_GM_VEC4_SET_MULT  47
#define HLE_GM_VEC3_MULT      48
#define HLE_CRT_CISQRT        49
#define HLE_CRT_FLOOR         50
#define HLE_CRT_CICOS         51
#define HLE_CRT_MODF          52
#define HLE_VB_LOCK           53
#define HLE_VB_UNLOCK         54
#define HLE_D3D_SET_VS_CONSTI 55
#define HLE_D3D_SET_VS_CONSTB 56
#define HLE_D3D_SET_PS_CONSTB 57
#define HLE_D3D_SET_TSS       58
#define HLE_D3D_SET_VIEWPORT  59
#define HLE_STDCALL2_ZERO     60
#define HLE_STDCALL3_ZERO     61
#define HLE_GET_TICK_MS       62
#define HLE_SURF_ADDREF       63
#define HLE_SURF_RELEASE      64
#define HLE_CRT_CISIN         65
#define HLE_LOAD_SPRITE_GEN   66
#define HLE_GM_ISO4_NUSCALE_INV 67
#define HLE_GM_FRUSTUM_TEST_INTER 68
#define HLE_GM_FRUSTUM_LOCATED_TEST_INTER 69
#define HLE_STATEBLOCK_SET_CONSTF 70
#define HLE_COMPUTE_WORLD_MAT 71
#define HLE_GM_BOX_SET_MULT   72
#define HLE_GM_BOX_INCLUDE    73
#define HLE_CRT_CIEXP         74

/* 0.16.52: CPlugBitmap::ComputeMipMapLevel (0x00842A60). The texture loader
 * builds every mip level of every texture through this function, a 4x4
 * Gaussian-weighted downsample with a per-byte x87 multiply-add inner loop.
 * The 0.16.51 map-load log showed load frames executing 600-700 million guest
 * instructions each, almost all in that loop at 0x8431C0..0x843250 (the JIT
 * emits ~27 arm64 instructions per guest instruction there), making map
 * loading take 40-60 seconds. This handler reproduces the function in C:
 * the same integer control flow, the same guest memory accesses and the same
 * x87 operation sequence on the real CpuState FPU stack (via the fpu_* helpers
 * from x86_fpu.h), so the pixels and FPU state are bit-identical to running
 * the guest code. Anything outside the translated subset - the weight table
 * not built yet, the 16-bit pixel path (format code 6), a zero or oversized
 * bytes-per-pixel, bad guest pointers - declines before touching any state and
 * the trampoline runs the original x86 function. */
#define HLE_PLUG_MIPMAP_LEVEL 75

/* x87 operation mirrors used by the ComputeMipMapLevel handler: each one
 * performs exactly one x87 operation with the same double arithmetic as
 * exec_fpu() in x86_fpu.h. hle_mm_r() rounds its argument through a volatile
 * double so the compiler cannot fuse a multiply and an add into one FMA where
 * x87 rounds both steps separately. */
static inline double hle_mm_r(double v) { volatile double t = v; return t; }
static inline void hle_mm_fxch(CpuState *c, int i) {
    double t = fpu_get(c, 0);
    fpu_set(c, 0, fpu_get(c, i));
    fpu_set(c, i, t);
}
static inline void hle_mm_fld_st(CpuState *c, int i) { fpu_push(c, fpu_get(c, i)); }
static inline void hle_mm_fstp_st(CpuState *c, int i) { fpu_set(c, i, fpu_get(c, 0)); fpu_pop(c); }
static inline void hle_mm_fild_i32(CpuState *c, int32_t v) { fpu_push(c, (double)v); }
static inline void hle_mm_fld_f32(CpuState *c, float v) { fpu_push(c, (double)v); }
static inline float hle_mm_fstp_f32(CpuState *c) { return (float)fpu_pop(c); }
static inline void hle_mm_fcomp_i(CpuState *c, int i) {
    double a = fpu_get(c, 0), b = fpu_get(c, i);
    fpu_set_cc(c, a, b);
    fpu_pop(c);
}
static inline int hle_mm_ah5_parity_even(const CpuState *c) {
    /* fnstsw ax; test ah,5; jp: ah bit0 is C0, bit2 is C2 */
    uint32_t m = ((c->fpu_sw >> 8) & 0xFFu) & 5u;
    return (__builtin_popcount(m) & 1) == 0;
}
static inline void hle_mm_fdiv_i(CpuState *c, int i) { fpu_set(c, 0, hle_mm_r(fpu_get(c, 0) / fpu_get(c, i))); }        /* D8 F0+i: st0 /= st(i) */
static inline void hle_mm_fsub_0i(CpuState *c, int i) { fpu_set(c, 0, hle_mm_r(fpu_get(c, 0) - fpu_get(c, i))); }      /* D8 E0+i: st0 -= st(i) */
static inline void hle_mm_fsub_i0(CpuState *c, int i) { fpu_set(c, i, hle_mm_r(fpu_get(c, i) - fpu_get(c, 0))); }      /* DC E8+i: st(i) -= st0 */
static inline void hle_mm_fsubrp_i(CpuState *c, int i) { fpu_set(c, i, hle_mm_r(fpu_get(c, 0) - fpu_get(c, i))); fpu_pop(c); } /* DE E0+i: st(i)=st0-st(i), pop */
static inline void hle_mm_fdivrp_i(CpuState *c, int i) { fpu_set(c, i, hle_mm_r(fpu_get(c, 0) / fpu_get(c, i))); fpu_pop(c); } /* DE F0+i: st(i)=st0/st(i), pop */
static inline void hle_mm_fdivp_i(CpuState *c, int i) { fpu_set(c, i, hle_mm_r(fpu_get(c, i) / fpu_get(c, 0))); fpu_pop(c); }  /* DE F8+i: st(i)/=st0, pop */
static inline void hle_mm_fmulp_i(CpuState *c, int i) { fpu_set(c, i, hle_mm_r(fpu_get(c, i) * fpu_get(c, 0))); fpu_pop(c); }  /* DE C8+i: st(i)*=st0, pop */
static inline void hle_mm_faddp_i(CpuState *c, int i) { fpu_set(c, i, hle_mm_r(fpu_get(c, i) + fpu_get(c, 0))); fpu_pop(c); }  /* DE C0+i: st(i)+=st0, pop */
static inline void hle_mm_fmul_i(CpuState *c, int i) { fpu_set(c, 0, hle_mm_r(fpu_get(c, 0) * fpu_get(c, i))); }        /* D8 C8+i: st0 *= st(i) */
static inline void hle_mm_fadd_i(CpuState *c, int i) { fpu_set(c, 0, hle_mm_r(fpu_get(c, 0) + fpu_get(c, i))); }        /* D8 C0+i: st0 += st(i) */
static inline void hle_mm_fmul_f32(CpuState *c, float v) { fpu_set(c, 0, hle_mm_r(fpu_get(c, 0) * (double)v)); }       /* D8 /1 m32 */
static inline void hle_mm_fadd_f32(CpuState *c, float v) { fpu_set(c, 0, hle_mm_r(fpu_get(c, 0) + (double)v)); }       /* D8 /0 m32 */

/* TexelAddress (0x00840C70): wraps/mirrors/clamps one texel coordinate for
 * the four addressing modes. */
static inline uint32_t hle_mm_texel_address(uint32_t mode, int32_t coord, uint32_t size, uint32_t mask) {
    if (coord < 0) {
        switch (mode) {
            case 0u: return ((uint32_t)coord + size * 8u) & mask;
            case 1u: return (0u - (uint32_t)coord) & mask;
            case 2u: return 0u;
            case 3u: return (uint32_t)coord;
            default: return 0u;
        }
    }
    if (coord < (int32_t)size) return (uint32_t)coord;
    switch (mode) {
        case 0u: return (uint32_t)coord & mask;
        case 1u: return (size * 8u - (uint32_t)coord - 1u) & mask;
        case 2u: return mask;
        default: return (uint32_t)coord;
    }
}

static inline uint32_t hle_mm_u32(const uint8_t *base, uint32_t addr) {
    uint32_t v;
    __builtin_memcpy(&v, base + addr, 4u);
    return v;
}
static inline float hle_mm_f32(const uint8_t *base, uint32_t addr) {
    float v;
    __builtin_memcpy(&v, base + addr, 4u);
    return v;
}
static inline double hle_mm_f64(const uint8_t *base, uint32_t addr) {
    double v;
    __builtin_memcpy(&v, base + addr, 8u);
    return v;
}
static inline double hle_mm_fild_u32(uint32_t v) {
    double d = (double)(int32_t)v;
    if ((int32_t)v < 0) d += 4294967296.0;  /* fild + fadd dword [0xc418d0] (2^32) */
    return d;
}
/* The colour tail's output byte: fld v; fmul st(1) (* 127.0); fadd st(1)
 * (+ 127.0); fistp qword with the rounding control set to truncate; low 32
 * bits clamped to 0..254. */
static inline uint32_t hle_mm_tail_byte(CpuState *c, float val) {
    hle_mm_fld_f32(c, val);
    hle_mm_fmul_i(c, 1);
    hle_mm_fadd_i(c, 1);
    int64_t iv = (int64_t)__builtin_trunc(fpu_pop(c));
    uint32_t eax = (uint32_t)(uint64_t)iv;
    if (eax == 0u) return 0u;
    if (eax >= 0xfeu) return 0xfeu;
    return eax;
}

/* 0.16.53: counters for the frame log: calls, ran, declined by invalid
 * weights, declined by the 16-bit format, declined by a bad pointer/size and
 * declined for another reason. */
static uint32_t g_hle_mm_stats[6];

static void hle_plug_mipmap_level(CpuState *c) {
    uint8_t *gb = g_tmnf_guest_base;
    uint32_t mem_limit = c->mem_limit;
    g_hle_mm_stats[0]++;
    if (!gb) { g_hle_mm_stats[5]++; return; }
#define MM_OK(a, n) ((uint64_t)(a) >= 0x1000ull && (uint64_t)(a) + (uint64_t)(n) <= (uint64_t)mem_limit)
    uint32_t esp = c->gpr[REG_ESP];
    if (!MM_OK(esp, 20u)) { g_hle_mm_stats[5]++; return; }
    uint32_t ret_eip = hle_mm_u32(gb, esp);
    uint32_t level   = hle_mm_u32(gb, esp + 4u);
    uint32_t dst     = hle_mm_u32(gb, esp + 8u);
    uint32_t src     = hle_mm_u32(gb, esp + 12u);
    uint32_t this_ptr = c->gpr[REG_ECX];
    uint32_t delta = g_tmnf_image_base - 0x00400000u;
    uint32_t weights_va = 0x00d6e5f8u + delta;
    uint32_t d127_va = 0x00b55d48u + delta;
    uint32_t d255_va = 0x00b55d50u + delta;
    uint32_t f1e10_va = 0x00d10dd4u + delta;
    uint32_t f2p32_va = 0x00c418d0u + delta;
    if (!MM_OK(weights_va, 64u) || !MM_OK(d127_va, 16u) ||
        !MM_OK(f1e10_va, 4u) || !MM_OK(f2p32_va, 4u)) { g_hle_mm_stats[4]++; return; }
    /* 0.16.53: the 0.16.52 phone log still ran the mipmap loop in guest code
     * (frame 60 slowest frame: 551M instructions hot at 0x8432xx), so the old
     * gate on the init flag at 0xd1163c was rejecting calls in the game. Test
     * the weight table itself instead: the 4x4 Gaussian weights are finite,
     * of moderate size and normalised (the sum is about 1). */
    {
        double wsum = 0.0;
        int wok = 1;
        for (int wi = 0; wi < 16; wi++) {
            float w = hle_mm_f32(gb, weights_va + (uint32_t)wi * 4u);
            if (!(w == w) || w < -8.0f || w > 16.0f) { wok = 0; break; }
            wsum += (double)w;
        }
        if (!wok || wsum < 0.25 || wsum > 4.0) {
            /* 0.16.56: the first mipmap call of the session was declined here
             * because the guest builds the weight table on that call (flag
             * 0xd1163c, 0x842ab6..0x842ba6). The declined call then ran the
             * whole per-byte loop in guest x87: the 0.16.55 log's slowest
             * frame, 2.49 s / 551M instructions hot at 0x843238..0x84324F.
             * Build the table here instead. The 16 values are the guest init
             * loop's own output (exp(-1.501*((i-1.5)^2+(j-1.5)^2)) through
             * the CRT __CIexp, normalised by the float sum, stored as float)
             * captured once from TmForever.exe in the host harness. The
             * guest clears the init flag as it fills the table; mirror that. */
            uint32_t flag_va = 0x00d1163cu + delta;
            if (!MM_OK(flag_va, 4u) || hle_mm_u32(gb, flag_va) == 0u) { g_hle_mm_stats[2]++; return; }
            static const uint32_t kInitWeights[16] = {
                0x3a12d802u, 0x3c38b579u, 0x3c38b579u, 0x3a12d802u,
                0x3c38b579u, 0x3e685679u, 0x3e685679u, 0x3c38b579u,
                0x3c38b579u, 0x3e685679u, 0x3e685679u, 0x3c38b579u,
                0x3a12d802u, 0x3c38b579u, 0x3c38b579u, 0x3a12d802u,
            };
            for (uint32_t wi = 0; wi < 16u; wi++) {
                __builtin_memcpy(gb + weights_va + wi * 4u, &kInitWeights[wi], 4u);
            }
            uint32_t zero = 0u;
            __builtin_memcpy(gb + flag_va, &zero, 4u);
        }
    }
    if (!MM_OK(this_ptr, 0x74u)) { g_hle_mm_stats[4]++; return; }
    uint32_t img = hle_mm_u32(gb, this_ptr + 0x48u);
    if (!MM_OK(img, 0x28u)) { g_hle_mm_stats[4]++; return; }
    uint32_t img_w = hle_mm_u32(gb, img + 0x18u);
    uint32_t img_h = hle_mm_u32(gb, img + 0x1cu);
    uint32_t fmtword = hle_mm_u32(gb, img + 0x24u);
    uint32_t fmtcode = (fmtword >> 5) & 0xfu;
    uint32_t bpp = (fmtword >> 2) & 7u;
    if (fmtcode == 6u) { g_hle_mm_stats[3]++; return; } /* 16-bit pixel path not translated */
    if (bpp == 0u || bpp > 7u) { g_hle_mm_stats[4]++; return; }
    uint32_t maxdim = (img_w >= img_h) ? img_w : img_h;
    if (maxdim == 0u) { g_hle_mm_stats[4]++; return; }
    uint32_t levels = 32u - (uint32_t)__builtin_clz(maxdim); /* bsr(max)+1 */
    uint32_t sh = (level - 1u) & 31u;
    uint32_t src_w = img_w >> sh;
    if (src_w <= 1u) src_w = 1u;
    uint32_t src_h = img_h >> sh;
    if (src_h <= 1u) src_h = 1u;
    uint32_t out_w = src_w >> 1;
    if (out_w <= 1u) out_w = 1u;
    uint32_t out_h = src_h >> 1;
    if (out_h <= 1u) out_h = 1u;
    uint32_t stride = src_w * bpp;
    uint64_t src_bytes = (uint64_t)src_w * (uint64_t)src_h * (uint64_t)bpp;
    uint64_t dst_bytes = (uint64_t)out_w * (uint64_t)out_h * (uint64_t)bpp;
    /* Mode 3 returns the coordinate unmasked, so a tap can sit one texel
     * before or after the level buffer (the 32-bit address arithmetic wraps
     * like the guest's). Keep a margin around src so reads can never leave
     * guest memory; anything else declines. */
    uint64_t src_pad = (uint64_t)stride * 2u + 0x1000u;
    if (!MM_OK(dst, dst_bytes + 4u) ||
        (uint64_t)src < 0x1000ull + src_pad ||
        (uint64_t)src + src_bytes + src_pad > (uint64_t)mem_limit) { g_hle_mm_stats[4]++; return; }
    uint32_t flags4c = hle_mm_u32(gb, this_ptr + 0x4cu);
    uint32_t flags50 = hle_mm_u32(gb, this_ptr + 0x50u);
    float f_this58 = hle_mm_f32(gb, this_ptr + 0x58u);
    uint32_t mode_x = (flags4c >> 25) & 3u;
    uint32_t mode_y = (flags4c >> 27) & 3u;
    double c127 = hle_mm_f64(gb, d127_va);
    double c255 = hle_mm_f64(gb, d255_va);
    float c1e10 = hle_mm_f32(gb, f1e10_va);
    double c2p32 = (double)hle_mm_f32(gb, f2p32_va);

    /* f (0x842c1a..0x842ca4) and the dither bias (0x842ca8..0x842cd3). */
    uint32_t tbl_count = hle_mm_u32(gb, this_ptr + 0x5cu);
    float f_slot;
    if (tbl_count > 0u) {
        uint32_t tbl_data = hle_mm_u32(gb, this_ptr + 0x60u);
        uint32_t idx = level;
        if (idx > tbl_count - 1u) idx = tbl_count - 1u;
        if (!MM_OK(tbl_data, (uint64_t)idx * 4u + 4u)) { g_hle_mm_stats[4]++; return; }
        f_slot = hle_mm_f32(gb, tbl_data + idx * 4u);
    } else {
        double a = hle_mm_fild_u32(levels - level - 1u);
        double b = hle_mm_fild_u32(levels - 1u);
        f_slot = (float)hle_mm_r(a / b);
    }
    double om_d = hle_mm_r(1.0 - (double)f_slot);
    float om_slot = (float)om_d;
    double db_d = hle_mm_r((double)om_slot * (double)f_this58);
    db_d = hle_mm_r(db_d * c255);
    float db_slot = (float)db_d;

    fpu_push(c, c127); /* 0x842cfe: persistent 127.0 for the colour tail */

    uint32_t dp_off = dst;
    uint32_t border = ((flags50 >> 6) & 3u) + 1u;
    int overlay_enabled = (flags50 & 0x00180000u) != 0u;
    uint32_t col0 = (flags50 & 0x00080000u) ? 0u : 3u;
    uint32_t col1 = (flags50 & 0x00100000u) ? 4u : 3u;
    uint32_t col_end = (bpp <= col1) ? bpp : col1;
    uint32_t fmt = flags4c & 0xffu;
    uint32_t border_src = this_ptr + 0x6cu;

    for (uint32_t y = 0; y < out_h; y++) {
        for (uint32_t x = 0; x < out_w; x++) {
            float temp[8];
            for (uint32_t k = 0; k < bpp; k++) temp[k] = 0.0f;
            if (mode_x == 0u && mode_y == 0u) {
                uint32_t ybase = src_h + (y << 1) - 1u;
                uint32_t xbase = src_w + (x << 1) - 1u;
                for (uint32_t row = 0; row < 4u; row++) {
                    uint32_t ycoord = (ybase + row) & (src_h - 1u);
                    uint32_t rowaddr = src + ycoord * stride;
                    for (uint32_t col = 0; col < 4u; col++) {
                        float w = hle_mm_f32(gb, weights_va + (row * 4u + col) * 4u);
                        uint32_t xcoord = (xbase + col) & (src_w - 1u);
                        const uint8_t *px = gb + (uint32_t)(rowaddr + xcoord * bpp);
                        for (uint32_t k = 0; k < bpp; k++) {
                            /* byte * float is exact in double, so an FMA here
                             * rounds the same as fild/fmul/fadd/fstp. */
                            double acc = (double)temp[k] + (double)px[k] * (double)w;
                            temp[k] = (float)acc;
                        }
                    }
                }
            } else {
                fpu_pop(c); /* 0x843136 fstp st(0) */
                for (uint32_t row = 0; row < 4u; row++) {
                    uint32_t ycoord = hle_mm_texel_address(mode_y, (int32_t)((y << 1) - 1u + row),
                                                           src_h, src_h - 1u);
                    uint32_t rowaddr = src + ycoord * stride;
                    for (uint32_t col = 0; col < 4u; col++) {
                        float w = hle_mm_f32(gb, weights_va + (row * 4u + col) * 4u);
                        uint32_t xcoord = hle_mm_texel_address(mode_x, (int32_t)((x << 1) - 1u + col),
                                                               src_w, src_w - 1u);
                        const uint8_t *px = gb + (uint32_t)(rowaddr + xcoord * bpp);
                        for (uint32_t k = 0; k < bpp; k++) {
                            double acc = (double)temp[k] + (double)px[k] * (double)w;
                            temp[k] = (float)acc;
                        }
                    }
                }
                fpu_push(c, c127); /* 0x84327c fld qword [0xb55d48] */
            }
            /* 0x843075..0x8430a2: round the accumulators to bytes. */
            fpu_pop(c); /* 0x84307b fstp st(0) */
            for (uint32_t k = 0; k < bpp; k++) {
                float vf = (float)(double)temp[k];
                int32_t iv = (int32_t)fpu_round_mode(c, (double)vf);
                gb[dp_off + k] = (uint8_t)(uint32_t)iv;
            }
            fpu_push(c, c127); /* 0x84309e fld qword [0xb55d48] */
            /* 0x8430a4..0x843131: border colour on edge pixels. */
            if (overlay_enabled) {
                int interior = (y >= border) && (y < out_h - border) &&
                               (x >= border) && (x < out_w - border);
                if (!interior) {
                    for (uint32_t k = col0; k < col_end; k++)
                        gb[dp_off + k] = gb[border_src + k];
                }
            }
            /* 0x843287..0x8432d1: alpha dither. */
            if (bpp == 4u && (flags4c & 0x20000000u) != 0u) {
                uint32_t av = gb[dp_off + 3u];
                hle_mm_fild_i32(c, (int32_t)av);
                hle_mm_fmul_f32(c, f_slot);
                hle_mm_fadd_f32(c, db_slot);
                int32_t iv = (int32_t)__builtin_trunc(fpu_pop(c));
                gb[dp_off + 3u] = (uint8_t)(uint32_t)iv;
            }
            /* 0x8432d5..0x8435f2: colour channel normalisation tail. */
            uint32_t p1 = 0u, p2 = 0u, p3 = 0u;
            int do_colour = 1;
            if (fmt == 0x0au || fmt == 0x1cu) { p1 = dp_off + 2u; p2 = dp_off + 1u; p3 = dp_off; }
            else if (fmt == 0x14u) { p1 = dp_off + 2u; p2 = dp_off; p3 = dp_off + 3u; }
            else if (fmt == 0x1bu) { p1 = dp_off + 3u; p2 = dp_off + 1u; p3 = dp_off; }
            else do_colour = 0;
            if (do_colour) {
                float s68, s6c, s70, s10, s44, s48, s4c;
                uint32_t si;
                /* 0x843332..0x84336b: v = channel / 127 - 1 */
                si = gb[p1];
                hle_mm_fild_i32(c, (int32_t)si);
                si = gb[p2];
                hle_mm_fdiv_i(c, 1);
                uint32_t cbyte = gb[p3];
                fpu_push(c, 1.0);
                hle_mm_fsub_i0(c, 1);
                hle_mm_fxch(c, 1);
                s68 = hle_mm_fstp_f32(c);
                hle_mm_fild_i32(c, (int32_t)si);
                si = cbyte;
                hle_mm_fdiv_i(c, 2);
                hle_mm_fsub_0i(c, 1);
                s6c = hle_mm_fstp_f32(c);
                hle_mm_fild_i32(c, (int32_t)si);
                hle_mm_fdiv_i(c, 2);
                hle_mm_fsubrp_i(c, 1);
                s70 = hle_mm_fstp_f32(c);
                /* 0x84336f..0x843395: squared length of (v1, v2, v3) */
                hle_mm_fld_f32(c, s6c);
                hle_mm_fld_st(c, 0);
                hle_mm_fld_f32(c, s68);
                hle_mm_fld_st(c, 0);
                hle_mm_fld_f32(c, s70);
                hle_mm_fld_st(c, 0);
                hle_mm_fld_st(c, 2);
                hle_mm_fmulp_i(c, 3);
                hle_mm_fld_st(c, 4);
                hle_mm_fmulp_i(c, 5);
                hle_mm_fxch(c, 2);
                hle_mm_faddp_i(c, 4);
                hle_mm_fld_st(c, 1);
                hle_mm_fmulp_i(c, 2);
                hle_mm_fxch(c, 3);
                hle_mm_faddp_i(c, 1);
                s10 = hle_mm_fstp_f32(c);
                hle_mm_fld_f32(c, s10);
                fpu_push(c, (double)c1e10);
                hle_mm_fcomp_i(c, 1);
                int jp = hle_mm_ah5_parity_even(c);
                if (jp) {
                    fpu_pop(c);
                    hle_mm_fxch(c, 1);
                    hle_mm_fxch(c, 3);
                } else {
                    hle_mm_fstp_st(c, 2);
                    hle_mm_fstp_st(c, 2);
                    hle_mm_fstp_st(c, 1);
                    hle_mm_fstp_st(c, 1);
                    /* call __CIsqrt */
                    fpu_set(c, 0, __builtin_sqrt(fpu_get(c, 0)));
                    s10 = hle_mm_fstp_f32(c);
                    hle_mm_fld_f32(c, s10);
                    fpu_push(c, 1.0);
                    hle_mm_fdivrp_i(c, 1);
                    s10 = hle_mm_fstp_f32(c);
                    hle_mm_fld_f32(c, s10);
                    hle_mm_fld_st(c, 0);
                    hle_mm_fmul_f32(c, s68);
                    s68 = hle_mm_fstp_f32(c);
                    hle_mm_fld_f32(c, s6c);
                    hle_mm_fmul_i(c, 1);
                    s6c = hle_mm_fstp_f32(c);
                    hle_mm_fmul_f32(c, s70);
                    s70 = hle_mm_fstp_f32(c);
                    hle_mm_fld_f32(c, s70);
                    hle_mm_fld_f32(c, s6c);
                    hle_mm_fld_f32(c, s68);
                    fpu_push(c, c127);
                }
                /* 0x843407..0x843501: blend with the mip level's own mip
                 * count ratio and normalise once more. */
                hle_mm_fild_i32(c, (int32_t)level);
                if ((int32_t)level < 0) hle_mm_fadd_f32(c, (float)c2p32);
                uint32_t lm1 = levels - 1u;
                hle_mm_fild_i32(c, (int32_t)lm1);
                if ((int32_t)lm1 < 0) hle_mm_fadd_f32(c, (float)c2p32);
                hle_mm_fdivp_i(c, 1);
                s10 = hle_mm_fstp_f32(c);
                hle_mm_fld_st(c, 1);
                fpu_push(c, 0.0);
                hle_mm_fld_st(c, 0);
                hle_mm_fsubrp_i(c, 2);
                hle_mm_fxch(c, 1);
                s44 = hle_mm_fstp_f32(c);
                hle_mm_fsub_0i(c, 3);
                s48 = hle_mm_fstp_f32(c);
                hle_mm_fld_st(c, 3);
                fpu_push(c, 1.0);
                hle_mm_fsubrp_i(c, 1);
                s4c = hle_mm_fstp_f32(c);
                hle_mm_fld_f32(c, s44);
                hle_mm_fld_f32(c, s10);
                hle_mm_fld_st(c, 0);
                hle_mm_fmulp_i(c, 2);
                hle_mm_fxch(c, 1);
                s44 = hle_mm_fstp_f32(c);
                hle_mm_fld_f32(c, s48);
                hle_mm_fmul_i(c, 1);
                s48 = hle_mm_fstp_f32(c);
                hle_mm_fmul_f32(c, s4c);
                s4c = hle_mm_fstp_f32(c);
                hle_mm_fld_f32(c, s44);
                hle_mm_faddp_i(c, 2);
                hle_mm_fxch(c, 1);
                s44 = hle_mm_fstp_f32(c);
                hle_mm_fld_f32(c, s48);
                hle_mm_faddp_i(c, 2);
                hle_mm_fxch(c, 1);
                s48 = hle_mm_fstp_f32(c);
                hle_mm_fld_f32(c, s4c);
                hle_mm_faddp_i(c, 2);
                hle_mm_fxch(c, 1);
                s4c = hle_mm_fstp_f32(c);
                hle_mm_fld_f32(c, s48);
                hle_mm_fld_f32(c, s44);
                hle_mm_fld_f32(c, s4c);
                hle_mm_fld_st(c, 2);
                hle_mm_fmulp_i(c, 3);
                hle_mm_fld_st(c, 1);
                hle_mm_fmulp_i(c, 2);
                hle_mm_fxch(c, 2);
                hle_mm_faddp_i(c, 1);
                hle_mm_fld_st(c, 1);
                hle_mm_fmulp_i(c, 2);
                hle_mm_faddp_i(c, 1);
                s10 = hle_mm_fstp_f32(c);
                hle_mm_fld_f32(c, s10);
                fpu_push(c, (double)c1e10);
                hle_mm_fcomp_i(c, 1);
                int jp2 = hle_mm_ah5_parity_even(c);
                if (jp2) {
                    fpu_pop(c);
                } else {
                    hle_mm_fstp_st(c, 1);
                    fpu_set(c, 0, __builtin_sqrt(fpu_get(c, 0)));
                    s10 = hle_mm_fstp_f32(c);
                    hle_mm_fld_f32(c, s10);
                    fpu_push(c, 1.0);
                    hle_mm_fdivrp_i(c, 1);
                    s10 = hle_mm_fstp_f32(c);
                    hle_mm_fld_f32(c, s10);
                    hle_mm_fld_st(c, 0);
                    hle_mm_fmul_f32(c, s44);
                    s44 = hle_mm_fstp_f32(c);
                    hle_mm_fld_st(c, 0);
                    hle_mm_fmul_f32(c, s48);
                    s48 = hle_mm_fstp_f32(c);
                    hle_mm_fmul_f32(c, s4c);
                    s4c = hle_mm_fstp_f32(c);
                    fpu_push(c, c127);
                }
                /* 0x843519..0x8435f2: three bytes. */
                gb[p1] = (uint8_t)hle_mm_tail_byte(c, s44);
                gb[p2] = (uint8_t)hle_mm_tail_byte(c, s48);
                gb[p3] = (uint8_t)hle_mm_tail_byte(c, s4c);
            }
            dp_off += bpp;
        }
    }
    fpu_pop(c); /* 0x842f0b fstp st(0) */
    c->gpr[REG_EAX] = dp_off - dst;
    c->gpr[REG_ESP] = esp + 16u;
    c->eip = ret_eip;
    g_hle_mm_stats[1]++;
#undef MM_OK
}

/* 0.16.54: CHmsZoneVPacker::PrecalcLighting_Spot (0x005609D0). The map-load
 * lighting pass calls it once per (vertex, light) pair and the 0.16.53 log
 * showed a load window running 7.5-9.8 billion guest instructions almost all
 * in its x87 body (top eips 0x005609D0..0x00560B75). The handler reproduces
 * the function in C with the same double-precision x87 operations and the
 * same float32 stores, so the colour entries and the FPU condition codes match
 * running the guest code. Entry 77 patches the call inside the vertex loop at
 * 0x00561D3D and walks the whole remaining range itself, which also removes
 * the per-vertex guest call and loop overhead. Anything outside the translated
 * function - a bad pointer, an unexpected return site - declines before
 * touching any state, and the trampoline runs the original x86 code. */
#define HLE_PRECALC_LIGHTING_SPOT      76
#define HLE_PRECALC_LIGHTING_SPOT_LOOP 77

/* counters: 0 calls, 1 ran, 2 loop calls, 3 loop vertices, 4 loop ran,
 * 5 declined */
static uint32_t g_hle_pls_stats[6];

static inline double hle_pls_r(double v) { volatile double t = v; return t; }
static inline uint32_t hle_pls_u32(const uint8_t *gb, uint32_t a) {
    uint32_t v;
    __builtin_memcpy(&v, gb + a, 4u);
    return v;
}
static inline float hle_pls_f32(const uint8_t *gb, uint32_t a) {
    float v;
    __builtin_memcpy(&v, gb + a, 4u);
    return v;
}
static inline void hle_pls_wf32(uint8_t *gb, uint32_t a, float v) {
    __builtin_memcpy(gb + a, &v, 4u);
}
static inline int hle_pls_ok(uint32_t a, uint64_t n, uint32_t mem_limit) {
    return (uint64_t)a >= 0x1000ull && (uint64_t)a + n <= (uint64_t)mem_limit;
}

/* __CIpow as the interpreter runs the CRT default path (FYL2X then
 * __twoToTOS: FRNDINT/F2XM1/FSCALE) with base = ST(1), exponent = ST(0). */
static double hle_pls_pow(const CpuState *c, double base, double exp) {
    double t = hle_pls_r(exp * js_log2(base));
    double n = fpu_round_mode(c, t);
    double frac = hle_pls_r(t - n);
    double a = hle_pls_r(js_pow(2.0, frac) - 1.0);
    double b = hle_pls_r(a + 1.0);
    return hle_pls_r(b * js_pow(2.0, __builtin_trunc(n)));
}

/* GxLightSpot::ComputeAttenuation_Hyberbolic (0x00560860) and
 * ComputeAttenuation_1minusD2 (0x00560940): __thiscall, arg1 = distance,
 * arg2 = cone dot. Both return the attenuation as a float. */
static float hle_pls_atten_hyperbolic(CpuState *c, const uint8_t *gb, uint32_t light,
                                      float dist, float dot) {
    double b0 = (double)hle_pls_f32(gb, light + 0xb0u);
    fpu_set_cc(c, b0, (double)dot);
    if (b0 > (double)dot) return 0.0f;
    double l78 = (double)hle_pls_f32(gb, light + 0x78u);
    double l7c = (double)hle_pls_f32(gb, light + 0x7cu);
    double A = (double)dist;
    double t = hle_pls_r(hle_pls_r(l7c * A) + l78);
    t = hle_pls_r(A * t);
    float df = (float)hle_pls_r(1.0 / hle_pls_r(t + 1.0));
    double ac = (double)hle_pls_f32(gb, light + 0xacu);
    fpu_set_cc(c, ac, (double)dot);
    if (!(ac > (double)dot)) return df;
    float ratiof = (float)hle_pls_r(hle_pls_r((double)dot - b0) / hle_pls_r(ac - b0));
    float pf = (float)hle_pls_pow(c, (double)ratiof, (double)hle_pls_f32(gb, light + 0xa8u));
    return (float)hle_pls_r((double)pf * (double)df);
}

static float hle_pls_atten_1minusd2(CpuState *c, const uint8_t *gb, uint32_t light,
                                    float dist, float dot) {
    double b0 = (double)hle_pls_f32(gb, light + 0xb0u);
    fpu_set_cc(c, b0, (double)dot);
    if (b0 > (double)dot) return 0.0f;
    double l68 = (double)hle_pls_f32(gb, light + 0x68u);
    float uf = (float)hle_pls_r((double)dist / l68);
    float qf = (float)hle_pls_r(1.0 - hle_pls_r((double)uf * (double)uf));
    double ac = (double)hle_pls_f32(gb, light + 0xacu);
    fpu_set_cc(c, ac, (double)dot);
    if (!(ac > (double)dot)) return qf;
    float ratiof = (float)hle_pls_r(hle_pls_r((double)dot - b0) / hle_pls_r(ac - b0));
    float pf = (float)hle_pls_pow(c, (double)ratiof, (double)hle_pls_f32(gb, light + 0xa8u));
    return (float)hle_pls_r((double)pf * (double)qf);
}

/* The body of PrecalcLighting_Spot. The caller validates every pointer and
 * size; colour_va points at a 16-byte GxColor (three float channels updated
 * in place), vertex_va at a 0x18 byte vertex position/normal prefix. */
static void hle_pls_spot(CpuState *c, uint8_t *gb, uint32_t color_va, uint32_t vertex_va,
                         uint32_t spot_va, uint32_t spot0, uint32_t light) {
    float sx = hle_pls_f32(gb, spot_va + 8u);
    float sy = hle_pls_f32(gb, spot_va + 0xcu);
    float sz = hle_pls_f32(gb, spot_va + 0x10u);
    float vx = hle_pls_f32(gb, vertex_va);
    float vy = hle_pls_f32(gb, vertex_va + 4u);
    float vz = hle_pls_f32(gb, vertex_va + 8u);
    float dxf = (float)hle_pls_r((double)sx - (double)vx);
    float dyf = (float)hle_pls_r((double)sy - (double)vy);
    float dzf = (float)hle_pls_r((double)sz - (double)vz);
    double d2x = hle_pls_r((double)dxf * (double)dxf);
    double d2y = hle_pls_r((double)dyf * (double)dyf);
    double d2z = hle_pls_r((double)dzf * (double)dzf);
    float d2f = (float)hle_pls_r(hle_pls_r(d2x + d2y) + d2z);
    float distf = (float)__builtin_sqrt((double)d2f);
    double c1 = (double)1e-5f; /* f32 at 0x00B59B1C */
    fpu_set_cc(c, (double)distf, c1);
    if (distf < c1) return;
    double l68 = (double)hle_pls_f32(gb, light + 0x68u);
    fpu_set_cc(c, l68, (double)distf);
    if (l68 < (double)distf) return;
    float invdf = (float)hle_pls_r(1.0 / (double)distf);
    dxf = (float)hle_pls_r((double)invdf * (double)dxf);
    dyf = (float)hle_pls_r((double)invdf * (double)dyf);
    dzf = (float)hle_pls_r((double)invdf * (double)dzf);
    float snx = hle_pls_f32(gb, spot_va + 0x14u);
    float sny = hle_pls_f32(gb, spot_va + 0x18u);
    float snz = hle_pls_f32(gb, spot_va + 0x1cu);
    double sdx = hle_pls_r((double)snx * (double)dxf);
    double sdy = hle_pls_r((double)sny * (double)dyf);
    double sdz = hle_pls_r((double)snz * (double)dzf);
    float dotf = (float)hle_pls_r(hle_pls_r(sdy + sdx) + sdz);
    float attf;
    if ((gb[light + 0x64u] & 0x38u) == 0u)
        attf = hle_pls_atten_hyperbolic(c, gb, light, distf, dotf);
    else
        attf = hle_pls_atten_1minusd2(c, gb, light, distf, dotf);
    {
        uint64_t cbits = 0x3f1a36e2e0000000ull; /* f64 at 0x00B36298: 1e-4f */
        double c2;
        __builtin_memcpy(&c2, &cbits, 8u);
        fpu_set_cc(c, (double)attf, c2);
        if ((double)attf < c2) return;
    }
    float amtf = attf;
    if ((gb[spot0 + 0x54u] & 4u) != 0u) {
        float n0 = hle_pls_f32(gb, vertex_va + 0xcu);
        float n1 = hle_pls_f32(gb, vertex_va + 0x10u);
        float n2 = hle_pls_f32(gb, vertex_va + 0x14u);
        double nd1 = hle_pls_r((double)n1 * (double)dyf);
        double nd0 = hle_pls_r((double)n0 * (double)dxf);
        double nd2 = hle_pls_r((double)n2 * (double)dzf);
        float ndf = (float)hle_pls_r(hle_pls_r(nd1 + nd0) + nd2);
        fpu_set_cc(c, (double)ndf, 0.0); /* GmFunc::Max compares ndf with 0.0 */
        float mf = (ndf < 0.0f) ? 0.0f : ndf; /* GmFunc::Max(0.0f, ndf) */
        amtf = (float)hle_pls_r((double)mf * (double)attf);
    }
    float lr = hle_pls_f32(gb, light + 0x2cu);
    float lg = hle_pls_f32(gb, light + 0x30u);
    float lb = hle_pls_f32(gb, light + 0x34u);
    float dr = (float)hle_pls_r((double)lr * (double)amtf);
    float dg = (float)hle_pls_r((double)lg * (double)amtf);
    float db = (float)hle_pls_r((double)amtf * (double)lb);
    float cr = hle_pls_f32(gb, color_va);
    float cg = hle_pls_f32(gb, color_va + 4u);
    float cb = hle_pls_f32(gb, color_va + 8u);
    hle_pls_wf32(gb, color_va, (float)hle_pls_r((double)cr + (double)dr));
    hle_pls_wf32(gb, color_va + 4u, (float)hle_pls_r((double)cg + (double)dg));
    hle_pls_wf32(gb, color_va + 8u, (float)hle_pls_r((double)cb + (double)db));
}

static void hle_precalc_lighting_spot(CpuState *c) {
    uint8_t *gb = g_tmnf_guest_base;
    uint32_t mem_limit = c->mem_limit;
    g_hle_pls_stats[0]++;
    if (!gb) { g_hle_pls_stats[5]++; return; }
    uint32_t esp = c->gpr[REG_ESP];
    if (!hle_pls_ok(esp, 0x14u, mem_limit)) { g_hle_pls_stats[5]++; return; }
    uint32_t ret_eip = hle_pls_u32(gb, esp);
    uint32_t color_va = hle_pls_u32(gb, esp + 4u);
    uint32_t vertex_va = hle_pls_u32(gb, esp + 8u);
    uint32_t spot_va = hle_pls_u32(gb, esp + 0xcu);
    if (!hle_pls_ok(color_va, 16u, mem_limit) || !hle_pls_ok(vertex_va, 0x18u, mem_limit) ||
        !hle_pls_ok(spot_va, 0x20u, mem_limit)) { g_hle_pls_stats[5]++; return; }
    uint32_t spot0 = hle_pls_u32(gb, spot_va);
    uint32_t light = hle_pls_u32(gb, spot_va + 4u);
    if (!hle_pls_ok(spot0, 0x58u, mem_limit) || !hle_pls_ok(light, 0xb4u, mem_limit)) {
        g_hle_pls_stats[5]++;
        return;
    }
    hle_pls_spot(c, gb, color_va, vertex_va, spot_va, spot0, light);
    c->gpr[REG_ESP] = esp + 0x10u;
    c->eip = ret_eip;
    g_hle_pls_stats[1]++;
}

/* 0x00561D3D, the PrecalcLighting_Spot call of the octree vertex loop:
 *   lea edx,[esp+0xb8] ; push edx ; push edi ; push esi ; mov ecx,0xd67ba0 ;
 *   call CFastBuffer<GxColor>::operator[] ; mov ecx,[esp+0x54] ; push eax ;
 *   call PrecalcLighting_Spot ; add esi,1 ; add edi,0x28 ; cmp esi,ebp ;
 *   jb 0x00561D24
 * The handler runs every remaining iteration (indices esi..ebp-1 over the
 * colour buffer at 0xd67ba0 and the 0x28-byte vertices at edi) and returns
 * with esi/edi set for the last one, so the loop tail at 0x00561D42 exits the
 * loop exactly like the guest. */
static void hle_precalc_lighting_spot_loop(CpuState *c) {
    uint8_t *gb = g_tmnf_guest_base;
    uint32_t mem_limit = c->mem_limit;
    uint32_t delta = g_tmnf_image_base - 0x00400000u;
    g_hle_pls_stats[2]++;
    if (!gb) { g_hle_pls_stats[5]++; return; }
    /* the call at 0x561d3d was replaced by the jmp to the trampoline, so the
     * three pushed arguments sit at [esp], [esp+4], [esp+8] (no return
     * address) and the handler pops them itself. */
    uint32_t esp = c->gpr[REG_ESP];
    if (!hle_pls_ok(esp, 0x10u, mem_limit)) { g_hle_pls_stats[5]++; return; }
    uint32_t color_va = hle_pls_u32(gb, esp);
    uint32_t vertex_va = hle_pls_u32(gb, esp + 4u);
    uint32_t spot_va = hle_pls_u32(gb, esp + 8u);
    uint32_t buf = 0x00d67ba0u + delta;
    if (!hle_pls_ok(buf, 8u, mem_limit) || !hle_pls_ok(spot_va, 0x20u, mem_limit)) {
        g_hle_pls_stats[5]++;
        return;
    }
    uint32_t base = hle_pls_u32(gb, buf + 4u); /* CFastBuffer<GxColor>::data */
    uint32_t i0 = c->gpr[REG_ESI];
    uint32_t iend = c->gpr[REG_EBP];
    if (iend <= i0 || iend - i0 > 0x100000u) { g_hle_pls_stats[5]++; return; }
    uint32_t count = iend - i0;
    if (c->gpr[REG_EDI] != vertex_va) { g_hle_pls_stats[5]++; return; }
    uint64_t cstart = (uint64_t)base + (uint64_t)i0 * 16u;
    if (cstart != (uint64_t)color_va ||
        !hle_pls_ok((uint32_t)cstart, (uint64_t)count * 16u, mem_limit) ||
        !hle_pls_ok(vertex_va, (uint64_t)count * 0x28u, mem_limit)) {
        g_hle_pls_stats[5]++;
        return;
    }
    uint32_t spot0 = hle_pls_u32(gb, spot_va);
    uint32_t light = hle_pls_u32(gb, spot_va + 4u);
    if (!hle_pls_ok(spot0, 0x58u, mem_limit) || !hle_pls_ok(light, 0xb4u, mem_limit)) {
        g_hle_pls_stats[5]++;
        return;
    }
    for (uint32_t k = 0u; k < count; k++) {
        hle_pls_spot(c, gb, (uint32_t)(cstart + (uint64_t)k * 16u),
                     vertex_va + k * 0x28u, spot_va, spot0, light);
    }
    c->gpr[REG_ESI] = iend - 1u;
    c->gpr[REG_EDI] = vertex_va + (count - 1u) * 0x28u;
    c->gpr[REG_ESP] = esp + 0xcu;
    c->eip = 0x00561d42u + delta;
    g_hle_pls_stats[3] += count;
    g_hle_pls_stats[4]++;
}

extern double js_now(void);

/* Shared linear-memory D3D9 fast-state mirror at D3D9_STATE_ADDR (0x01920000) */
#define D3D9_OFF_ACTIVE_DEV    0x0000u
#define D3D9_OFF_VS_PTR        0x0004u
#define D3D9_OFF_PS_PTR        0x0008u
#define D3D9_OFF_VDECL_PTR     0x000Cu
#define D3D9_OFF_FVF           0x0010u
#define D3D9_OFF_IB_PTR        0x0014u
#define D3D9_OFF_VS_CONST_VER  0x0018u
#define D3D9_OFF_PS_CONST_VER  0x001Cu
#define D3D9_OFF_XFORM_MASK    0x0020u
#define D3D9_OFF_VS_CONSTI_VER 0x0024u
#define D3D9_OFF_VS_CONSTB_VER 0x0028u
#define D3D9_OFF_PS_CONSTB_VER 0x002Cu
#define D3D9_OFF_VP_VER        0x0030u
#define D3D9_OFF_DIRTY_MASK    0x0034u
#define D3D9_OFF_VS_DIRTY_RNG  0x0038u
#define D3D9_OFF_PS_DIRTY_RNG  0x003Cu
#define D3D9_OFF_TEXTURES      0x0040u

#define D3D9_DIRTY_RS          (1u << 0)
#define D3D9_DIRTY_SHADER      (1u << 1)
#define D3D9_DIRTY_VS_CONST    (1u << 2)
#define D3D9_DIRTY_PS_CONST    (1u << 3)
#define D3D9_DIRTY_TEX         (1u << 4)
#define D3D9_DIRTY_SS          (1u << 5)
#define D3D9_DIRTY_VP_RT       (1u << 6)
#define D3D9_DIRTY_VB_IB_DECL  (1u << 7)
#define D3D9_DIRTY_MISC        (1u << 8)

static inline void d3d9_mark_dirty(uint32_t bit) {
    *(uint32_t *)(uintptr_t)(D3D9_STATE_ADDR + D3D9_OFF_DIRTY_MASK) |= bit;
}
#define D3D9_OFF_STREAMS       0x0080u
#define D3D9_OFF_RS            0x0140u
#define D3D9_OFF_SS            0x0540u
#define D3D9_OFF_VS_CONST_F    0x0940u
#define D3D9_OFF_PS_CONST_F    0x1940u
#define D3D9_OFF_TRANSFORMS    0x2740u
#define D3D9_OFF_VS_CONST_I    0x2B40u
#define D3D9_OFF_VS_CONST_B    0x2C40u
#define D3D9_OFF_PS_CONST_B    0x2C80u
#define D3D9_OFF_TSS           0x2CC0u
#define D3D9_OFF_VIEWPORT      0x30C0u

#define VB_MAGIC_FAST   0x56423939u
#define SURF_MAGIC_FAST 0x53524639u

/* Dedicated 64 MB in-WASM small-object slab arena (16..4096 B, 16-byte aligned).
 * Matches SLAB_START..SLAB_END reserved below HEAP_START=0x06000000 in src/runtime/memory.js. */
#define HLE_SLAB_START      0x02000000u
#define HLE_SLAB_END        0x06000000u
#define HLE_SLAB_MAGIC_LIVE 0x534C4142u /* 'SLAB' */
#define HLE_SLAB_MAGIC_FREE 0x46524545u /* 'FREE' */

static uint32_t hle_slab_bump = HLE_SLAB_START;
static uint32_t hle_slab_free_heads[9];

static inline void hle_slab_reset(void) {
    hle_slab_bump = HLE_SLAB_START;
    for (int i = 0; i < 9; i++) hle_slab_free_heads[i] = 0u;
}

static inline int hle_slab_class(uint32_t size) {
    if (size > 4096u) return -1;
    if (size <= 16u) return 0;
    int cls = (32 - __builtin_clz(size - 1u)) - 4;
    return cls < 0 ? 0 : cls;
}

static inline uint32_t hle_slab_alloc(uint32_t size, int zero) {
    int cls = hle_slab_class(size);
    if (cls < 0) return 0u;
    uint32_t cap = 16u << cls;
    uint32_t ptr = hle_slab_free_heads[cls];
    if (ptr != 0u) {
        hle_slab_free_heads[cls] = *(const uint32_t *)(uintptr_t)ptr;
        *(uint32_t *)(uintptr_t)(ptr - 16u) = HLE_SLAB_MAGIC_LIVE;
        if (zero) __builtin_memset((void *)(uintptr_t)ptr, 0, cap);
        return ptr;
    }
    uint32_t total = 16u + cap;
    if (hle_slab_bump + total > HLE_SLAB_END) return 0u;
    uint32_t hdr = hle_slab_bump;
    hle_slab_bump += total;
    *(uint32_t *)(uintptr_t)(hdr + 0u) = HLE_SLAB_MAGIC_LIVE;
    *(uint32_t *)(uintptr_t)(hdr + 4u) = (uint32_t)cls;
    ptr = hdr + 16u;
    if (zero) __builtin_memset((void *)(uintptr_t)ptr, 0, cap);
    return ptr;
}

static inline int hle_slab_free(uint32_t ptr) {
    if (ptr < HLE_SLAB_START + 16u || ptr >= HLE_SLAB_END || (ptr & 15u) != 0u) return 0;
    uint32_t magic = *(const uint32_t *)(uintptr_t)(ptr - 16u);
    if (magic != HLE_SLAB_MAGIC_LIVE) return 1;
    uint32_t cls = *(const uint32_t *)(uintptr_t)(ptr - 12u);
    if (cls >= 9u) return 1;
    *(uint32_t *)(uintptr_t)(ptr - 16u) = HLE_SLAB_MAGIC_FREE;
    *(uint32_t *)(uintptr_t)ptr = hle_slab_free_heads[cls];
    hle_slab_free_heads[cls] = ptr;
    return 1;
}

static inline uint32_t hle_slab_size(uint32_t ptr) {
    if (ptr < HLE_SLAB_START + 16u || ptr >= HLE_SLAB_END || (ptr & 15u) != 0u) return 0u;
    if (*(const uint32_t *)(uintptr_t)(ptr - 16u) != HLE_SLAB_MAGIC_LIVE) return 0u;
    uint32_t cls = *(const uint32_t *)(uintptr_t)(ptr - 12u);
    return cls < 9u ? (16u << cls) : 0u;
}

static inline void hle_cdecl_ret(CpuState *c, uint32_t eax) {
    uint32_t esp = c->gpr[REG_ESP];
    uint32_t ret_eip = mem_r32(c, esp);
    c->gpr[REG_EAX] = eax;
    c->gpr[REG_ESP] = esp + 4u;
    c->eip = ret_eip;
}

static inline void hle_stdcall_ret(CpuState *c, uint32_t eax, uint32_t n_args) {
    uint32_t esp = c->gpr[REG_ESP];
    uint32_t ret_eip = mem_r32(c, esp);
    c->gpr[REG_EAX] = eax;
    c->gpr[REG_ESP] = esp + 4u + n_args * 4u;
    c->eip = ret_eip;
}

/* ---- 14. Fast RFC 1321 md5_process (0x00913f20, EAX=data64, [ESP+4]=md5_state_s*, cdecl ret) ---- */
static inline uint32_t md5_rol(uint32_t x, uint32_t s) { return (x << s) | (x >> (32u - s)); }

static void hle_md5_process(CpuState *c) {
    uint32_t esp      = c->gpr[REG_ESP];
    uint32_t ret_eip  = mem_r32(c, esp);
    uint32_t pms_va   = mem_r32(c, esp + 4u);
    uint32_t data_va  = c->gpr[REG_EAX];
    if (!check_addr(c, data_va, 64u) || !check_addr(c, pms_va, 24u)) return;

    uint32_t x[16];
    __builtin_memcpy(x, (const void *)tmnf_guest_ptr(data_va), 64);

    uint32_t abcd[4];
    __builtin_memcpy(abcd, (const void *)tmnf_guest_ptr(pms_va + 8u), 16);
    uint32_t a = abcd[0], b = abcd[1], cc = abcd[2], d = abcd[3];

    static const uint32_t k[64] = {
        0xd76aa478u,0xe8c7b756u,0x242070dbu,0xc1bdceeeu,0xf57c0fafu,0x4787c62au,0xa8304613u,0xfd469501u,
        0x698098d8u,0x8b44f7afu,0xffff5bb1u,0x895cd7beu,0x6b901122u,0xfd987193u,0xa679438eu,0x49b40821u,
        0xf61e2562u,0xc040b340u,0x265e5a51u,0xe9b6c7aau,0xd62f105du,0x02441453u,0xd8a1e681u,0xe7d3fbc8u,
        0x21e1cde6u,0xc33707d6u,0xf4d50d87u,0x455a14edu,0xa9e3e905u,0xfcefa3f8u,0x676f02d9u,0x8d2a4c8au,
        0xfffa3942u,0x8771f681u,0x6d9d6122u,0xfde5380cu,0xa4beea44u,0x4bdecfa9u,0xf6bb4b60u,0xbebfbc70u,
        0x289b7ec6u,0xeaa127fau,0xd4ef3085u,0x04881d05u,0xd9d4d039u,0xe6db99e5u,0x1fa27cf8u,0xc4ac5665u,
        0xf4292244u,0x432aff97u,0xab9423a7u,0xfc93a039u,0x655b59c3u,0x8f0ccc92u,0xffeff47du,0x85845dd1u,
        0x6fa87e4fu,0xfe2ce6e0u,0xa3014314u,0x4e0811a1u,0xf7537e82u,0xbd3af235u,0x2ad7d2bbu,0xeb86d391u
    };
    static const uint8_t s[64] = {
        7,12,17,22,7,12,17,22,7,12,17,22,7,12,17,22,
        5, 9,14,20,5, 9,14,20,5, 9,14,20,5, 9,14,20,
        4,11,16,23,4,11,16,23,4,11,16,23,4,11,16,23,
        6,10,15,21,6,10,15,21,6,10,15,21,6,10,15,21
    };

    for (uint32_t i = 0; i < 64u; i++) {
        uint32_t f, g;
        if (i < 16u)      { f = (b & cc) | ((~b) & d); g = i; }
        else if (i < 32u) { f = (d & b) | ((~d) & cc); g = (5u * i + 1u) & 15u; }
        else if (i < 48u) { f = b ^ cc ^ d;            g = (3u * i + 5u) & 15u; }
        else              { f = cc ^ (b | (~d));       g = (7u * i) & 15u; }
        uint32_t tmp = d;
        d = cc;
        cc = b;
        b = b + md5_rol(a + f + k[i] + x[g], s[i]);
        a = tmp;
    }

    abcd[0] += a; abcd[1] += b; abcd[2] += cc; abcd[3] += d;
    __builtin_memcpy((void *)tmnf_guest_ptr(pms_va + 8u), abcd, 16);

    c->gpr[REG_ESP] = esp + 4u;
    c->eip = ret_eip;
}

static void hle_stricmp(CpuState *c) {
    uint32_t esp = c->gpr[REG_ESP];
    uint32_t ret_eip = mem_r32(c, esp);
    uint32_t a = mem_r32(c, esp + 4u);
    uint32_t b = mem_r32(c, esp + 8u);
    int32_t diff = 0;
    if (a >= 0x1000u && b >= 0x1000u && a < c->mem_limit && b < c->mem_limit) {
        const uint8_t *pa = (const uint8_t *)tmnf_guest_ptr(a);
        const uint8_t *pb = (const uint8_t *)tmnf_guest_ptr(b);
        uint64_t alim = (uint64_t)c->mem_limit - a;
        uint64_t blim = (uint64_t)c->mem_limit - b;
        uint64_t i = 0u;
        for (;;) {
            if (i >= alim || i >= blim) { diff = 0; break; }
            uint8_t ca = pa[i];
            uint8_t cb = pb[i];
            if (ca >= 'A' && ca <= 'Z') ca += 32;
            if (cb >= 'A' && cb <= 'Z') cb += 32;
            if (ca != cb || ca == 0) {
                diff = (int32_t)ca - (int32_t)cb;
                break;
            }
            i++;
        }
    }
    c->gpr[REG_EAX] = (uint32_t)diff;
    c->gpr[REG_ESP] = esp + 4u;
    c->eip = ret_eip;
}

/* =========================================================================
 * 0.16.56: small leaf functions of the map-load windows.
 *
 * The 0.16.55 log spent most of the level-load time in a few tiny functions
 * the game calls from its Gbx/object/string loops: the CFastBuffer<>
 * operator[] getters (3-4 guest instructions, called once per element from
 * the caller's loop), CFastBuffer<>::Find (a linear scan run on every
 * CSystemFile::Read), CFastString::Compare (a byte-at-a-time compare) and
 * CSystemPackDesc::IsChecksumNull. With the JIT's per-instruction cost the
 * call itself dwarfed the work. Each is patched at its function entry like
 * the other fast-HLE sites, so every caller gets the C version; every
 * handler validates its pointers first and declines (returns without changing
 * anything) on anything unexpected so the trampoline runs the original code.
 * ========================================================================= */
#define HLE_FASTBUF_IDX_WCHAR   78 /* CFastBuffer<wchar_t>::operator[] 0x0042dd60 */
#define HLE_FASTBUF_IDX_DWORD   79 /* CFastBuffer<4-byte>::operator[]  0x0069c730 */
#define HLE_FASTBUF_IDX_GXCOLOR 80 /* CFastBuffer<GxColor>::operator[]  0x004d4780 */
#define HLE_FASTBUF_FIND_MATID  81 /* CFastBuffer<EPlugSurfaceMaterialId>::Find 0x004171a0 */
#define HLE_CFASTSTRING_COMPARE 82 /* CFastString::Compare 0x008fed50 */
#define HLE_SYSPACKDESC_ISNULL  83 /* CSystemPackDesc::IsChecksumNull 0x00442210 */
#define HLE_BLOWFISH_CBC_READ   84 /* CClassicBufferCrypted::BlowfishCBC_Read 0x00910be0 */

/* leaf handler counters for the frame log:
 * 0 compare, 1 idx_wchar, 2 idx_dword, 3 idx_gxcolor, 4 find, 5 isnull */
static uint32_t g_hle_leaf_stats[6];
/* BlowfishCBC_Read counters: 0 calls, 1 ran, 2 refills, 3 bytes, 4 declined */
static uint32_t g_hle_bcbc_stats[5];

static inline int hle_leaf_ok(uint32_t a, uint64_t n, uint32_t mem_limit) {
    return (uint64_t)a >= 0x1000ull && (uint64_t)a + n <= (uint64_t)mem_limit &&
           (uint64_t)a + n <= 0xFFFFFFFFull;
}
static inline uint32_t hle_leaf_u32(const uint8_t *base, uint32_t a) {
    uint32_t v;
    __builtin_memcpy(&v, base + a, 4u);
    return v;
}
static inline void hle_leaf_w32(uint8_t *base, uint32_t a, uint32_t v) {
    __builtin_memcpy(base + a, &v, 4u);
}

/* CFastBuffer<T>::operator[]: mov eax,[ecx+4]; mov ecx,[esp+4];
 * lea eax,[eax+ecx*(2|4|16)]; ret 4. shift is 1, 2 or 4 (log2 of sizeof T). */
static void hle_fastbuf_index(CpuState *c, int stat, uint32_t shift) {
    uint8_t *gb = g_tmnf_guest_base;
    if (!gb) return;
    uint32_t ml = c->mem_limit;
    uint32_t esp = c->gpr[REG_ESP];
    uint32_t self = c->gpr[REG_ECX];
    if (!hle_leaf_ok(esp, 8u, ml) || !hle_leaf_ok(self, 8u, ml)) return;
    uint32_t ret_eip = hle_leaf_u32(gb, esp);
    uint32_t idx = hle_leaf_u32(gb, esp + 4u);
    uint32_t data = hle_leaf_u32(gb, self + 4u);
    c->gpr[REG_EAX] = data + (idx << shift);
    c->gpr[REG_ESP] = esp + 8u;
    c->eip = ret_eip;
    g_hle_leaf_stats[stat]++;
}

/* CFastBuffer<EPlugSurfaceMaterialId>::Find: linear scan of a dword array,
 * returns the index or 0xFFFFFFFF (ret 4). */
static void hle_fastbuf_find_matid(CpuState *c) {
    uint8_t *gb = g_tmnf_guest_base;
    if (!gb) return;
    uint32_t ml = c->mem_limit;
    uint32_t esp = c->gpr[REG_ESP];
    uint32_t self = c->gpr[REG_ECX];
    if (!hle_leaf_ok(esp, 8u, ml) || !hle_leaf_ok(self, 8u, ml)) return;
    uint32_t ret_eip = hle_leaf_u32(gb, esp);
    uint32_t arg = hle_leaf_u32(gb, esp + 4u);
    if (!hle_leaf_ok(arg, 4u, ml)) return;
    uint32_t count = hle_leaf_u32(gb, self);
    uint32_t data = hle_leaf_u32(gb, self + 4u);
    if (count != 0u && !hle_leaf_ok(data, (uint64_t)count * 4u, ml)) return;
    uint32_t key = hle_leaf_u32(gb, arg);
    uint32_t res = 0xFFFFFFFFu;
    if (count != 0u) {
        const uint8_t *p = gb + data;
        for (uint32_t i = 0; i < count; i++) {
            if (hle_leaf_u32(p, i * 4u) == key) { res = i; break; }
        }
    }
    c->gpr[REG_EAX] = res;
    c->gpr[REG_ESP] = esp + 8u;
    c->eip = ret_eip;
    g_hle_leaf_stats[4]++;
}

/* CFastString::Compare(const SStringParam& other, unsigned count) (ret 8).
 * this: +0 length, +4 char* data. other: +0 char* data, +4 length.
 * count == 0: NUL-terminated byte compare, -1/0/1.
 * count != 0: -1 if count exceeds either length, else _strncmp (which stops
 * at a NUL and returns the unsigned byte difference). */
static void hle_cfaststring_compare(CpuState *c) {
    uint8_t *gb = g_tmnf_guest_base;
    if (!gb) return;
    uint32_t ml = c->mem_limit;
    uint32_t esp = c->gpr[REG_ESP];
    uint32_t self = c->gpr[REG_ECX];
    if (!hle_leaf_ok(esp, 12u, ml) || !hle_leaf_ok(self, 8u, ml)) return;
    uint32_t ret_eip = hle_leaf_u32(gb, esp);
    uint32_t other = hle_leaf_u32(gb, esp + 4u);
    uint32_t count = hle_leaf_u32(gb, esp + 8u);
    if (!hle_leaf_ok(other, 8u, ml)) return;
    uint32_t this_len = hle_leaf_u32(gb, self);
    uint32_t this_data = hle_leaf_u32(gb, self + 4u);
    uint32_t other_len = hle_leaf_u32(gb, other + 4u);
    uint32_t other_data = hle_leaf_u32(gb, other);
    int32_t res = 0;
    if (count == 0u) {
        if (!hle_leaf_ok(this_data, 1u, ml) || !hle_leaf_ok(other_data, 1u, ml)) return;
        const uint8_t *a = gb + this_data, *b = gb + other_data;
        uint64_t alim = (uint64_t)ml - this_data, blim = (uint64_t)ml - other_data;
        uint64_t i = 0;
        for (;;) {
            if (i >= alim || i >= blim) return; /* no terminator: let the guest run */
            uint8_t ca = a[i], cb = b[i];
            if (ca != cb) { res = (ca < cb) ? -1 : 1; break; }
            if (ca == 0u) { res = 0; break; }
            i++;
        }
    } else if (count > this_len || count > other_len) {
        res = -1;
    } else {
        if (!hle_leaf_ok(this_data, count, ml) || !hle_leaf_ok(other_data, count, ml)) return;
        const uint8_t *a = gb + this_data, *b = gb + other_data;
        res = 0;
        for (uint32_t i = 0; i < count; i++) {
            uint8_t ca = a[i], cb = b[i];
            if (ca == 0u || cb == 0u || ca != cb) { res = (int32_t)ca - (int32_t)cb; break; }
        }
    }
    c->gpr[REG_EAX] = (uint32_t)res;
    c->gpr[REG_ESP] = esp + 12u;
    c->eip = ret_eip;
    g_hle_leaf_stats[0]++;
}

/* CSystemPackDesc::IsChecksumNull(const SNat128&) (0x00442210, cdecl): 1 when
 * the 16 bytes equal the null-checksum template at 0x00d55a00, else 0. */
static void hle_syspackdesc_ischecksum_null(CpuState *c) {
    uint8_t *gb = g_tmnf_guest_base;
    if (!gb) return;
    uint32_t ml = c->mem_limit;
    uint32_t esp = c->gpr[REG_ESP];
    if (!hle_leaf_ok(esp, 8u, ml)) return;
    uint32_t arg = hle_leaf_u32(gb, esp + 4u);
    uint32_t delta = g_tmnf_image_base - 0x00400000u;
    uint32_t tmpl = 0x00d55a00u + delta;
    if (!hle_leaf_ok(arg, 16u, ml) || !hle_leaf_ok(tmpl, 16u, ml)) return;
    uint32_t res = 1u;
    for (uint32_t i = 0; i < 4u; i++) {
        if (hle_leaf_u32(gb, arg + i * 4u) != hle_leaf_u32(gb, tmpl + i * 4u)) { res = 0u; break; }
    }
    c->gpr[REG_EAX] = res;
    c->gpr[REG_ESP] = esp + 4u;
    c->eip = hle_leaf_u32(gb, esp);
    g_hle_leaf_stats[5]++;
}

/* One Blowfish block on a P/S key schedule in guest memory (same rounds and
 * word arithmetic as hle_blowfish_doblock / CClassicCrypto_BlowFish::DoBlock). */
static inline void hle_blowfish_words(const uint8_t *crypto, uint32_t L, uint32_t R,
                                      uint32_t *out_lo, uint32_t *out_hi) {
    const uint8_t *P  = crypto;
    const uint8_t *S0 = crypto + 0x0048u;
    const uint8_t *S1 = crypto + 0x0448u;
    const uint8_t *S2 = crypto + 0x0848u;
    const uint8_t *S3 = crypto + 0x0c48u;
    uint32_t l = L ^ hle_leaf_u32(P, 0u);
    uint32_t r = R;
    for (int i = 1; i <= 15; i += 2) {
        uint32_t fL = ((hle_leaf_u32(S0, (l >> 24) * 4u) + hle_leaf_u32(S1, ((l >> 16) & 0xFFu) * 4u)) ^
                       hle_leaf_u32(S2, ((l >> 8) & 0xFFu) * 4u)) + hle_leaf_u32(S3, (l & 0xFFu) * 4u);
        r ^= fL ^ hle_leaf_u32(P, (uint32_t)i * 4u);
        uint32_t fR = ((hle_leaf_u32(S0, (r >> 24) * 4u) + hle_leaf_u32(S1, ((r >> 16) & 0xFFu) * 4u)) ^
                       hle_leaf_u32(S2, ((r >> 8) & 0xFFu) * 4u)) + hle_leaf_u32(S3, (r & 0xFFu) * 4u);
        l ^= fR ^ hle_leaf_u32(P, (uint32_t)(i + 1) * 4u);
    }
    *out_lo = r ^ hle_leaf_u32(P, 17u * 4u);
    *out_hi = l;
}

/* CClassicBufferCrypted::BlowfishCBC_Read (0x00910be0, __thiscall, ret 8).
 *
 * The 0.16.55 log's load windows (frames 601-720) ran ~1.8 billion guest
 * instructions each in its byte-copy loop (0x00910C8F..0x00910CB0: ten guest
 * instructions per byte, with the 0x100-byte refill doing ReadAll and 32
 * Blowfish blocks). This handler reproduces the function in C. For a refill
 * it needs the underlying buffer's Read; it takes the full path only when
 * that buffer is a CSystemFileMemMapped (the pack-file reader CPlugFilePack
 * wraps in CClassicBufferCrypted, vtable 0x00baeda0), whose Read it mirrors
 * (copy the clamped range from the mapped view, advance +0x14, update the
 * 0xd5574c byte counter). For any other underlying buffer it still handles a
 * call whose bytes are already in the 0x100-byte buffer and declines the
 * rest, before touching any state, so the trampoline runs the guest code. */
static void hle_blowfish_cbc_read(CpuState *c) {
    uint8_t *gb = g_tmnf_guest_base;
    uint32_t ml = c->mem_limit;
    g_hle_bcbc_stats[0]++;
    if (!gb) { g_hle_bcbc_stats[4]++; return; }
    uint32_t esp = c->gpr[REG_ESP];
    uint32_t self = c->gpr[REG_ECX];
    if (!hle_leaf_ok(esp, 12u, ml) || !hle_leaf_ok(self, 0x154u, ml)) { g_hle_bcbc_stats[4]++; return; }
    uint32_t ret_eip = hle_leaf_u32(gb, esp);
    uint32_t dst = hle_leaf_u32(gb, esp + 4u);
    uint32_t len = hle_leaf_u32(gb, esp + 8u);
    uint32_t avail = hle_leaf_u32(gb, self + 0x150u);
    if (avail > 0x100u) { g_hle_bcbc_stats[4]++; return; }
    if (len != 0u && !hle_leaf_ok(dst, len, ml)) { g_hle_bcbc_stats[4]++; return; }
    if (len == 0u) {
        c->gpr[REG_EAX] = 0u;
        c->gpr[REG_ESP] = esp + 12u;
        c->eip = ret_eip;
        g_hle_bcbc_stats[1]++;
        return;
    }
    if (len <= 0x100u - avail) {
        __builtin_memcpy(gb + dst, gb + self + 0x50u + avail, len);
        hle_leaf_w32(gb, self + 0x150u, avail + len);
        c->gpr[REG_EAX] = len;
        c->gpr[REG_ESP] = esp + 12u;
        c->eip = ret_eip;
        g_hle_bcbc_stats[1]++;
        g_hle_bcbc_stats[3] += len;
        return;
    }
    uint32_t delta = g_tmnf_image_base - 0x00400000u;
    uint32_t und = hle_leaf_u32(gb, self + 0x0cu);
    uint32_t cipher = hle_leaf_u32(gb, self + 0x30u);
    if (!hle_leaf_ok(und, 0x28u, ml) || !hle_leaf_ok(cipher, 0x104cu, ml)) { g_hle_bcbc_stats[4]++; return; }
    if (hle_leaf_u32(gb, und) != 0x00baeda0u + delta) { g_hle_bcbc_stats[4]++; return; }
    uint32_t uoff = hle_leaf_u32(gb, und + 0x14u);
    uint32_t usize = hle_leaf_u32(gb, und + 0x18u);
    uint32_t umap = hle_leaf_u32(gb, und + 0x24u);
    uint32_t g_cnt_va = 0x00d5574cu + delta;
    uint32_t g_flag_va = 0x00d54254u + delta;
    uint32_t g_sect_va = 0x00d55718u + delta;
    if (!hle_leaf_ok(g_cnt_va, 4u, ml) || !hle_leaf_ok(g_flag_va, 4u, ml) ||
        !hle_leaf_ok(g_sect_va, 4u, ml)) { g_hle_bcbc_stats[4]++; return; }
    if (uoff > usize || (usize != 0u && !hle_leaf_ok(umap, usize, ml))) {
        g_hle_bcbc_stats[4]++;
        return;
    }
    uint32_t av = avail;
    uint32_t written = 0u;
    uint32_t refills = 0u;
    while (written < len) {
        if (av < 0x100u) {
            uint32_t chunk = 0x100u - av;
            uint32_t left = len - written;
            if (chunk > left) chunk = left;
            __builtin_memcpy(gb + dst + written, gb + self + 0x50u + av, chunk);
            av += chunk;
            written += chunk;
            continue;
        }
        /* Refill: ReadAll@CClassicBuffer(self+0xc, self+0x50, 0x100) through
         * CSystemFileMemMapped::Read. */
        uint32_t got = 0u;
        int ok = 1;
        while (got < 0x100u) {
            hle_leaf_w32(gb, g_flag_va, 1u);
            uint32_t o = hle_leaf_u32(gb, und + 0x14u);
            uint32_t want = 0x100u - got;
            uint32_t n;
            if ((uint32_t)(o + want) <= usize) n = want;
            else if (usize <= o) n = 0u;
            else n = usize - o;
            if (n == 0u) { ok = 0; break; }
            __builtin_memcpy(gb + self + 0x50u + got, gb + umap + o, n);
            hle_leaf_w32(gb, und + 0x14u, o + n);
            uint32_t cnt = hle_leaf_u32(gb, g_cnt_va) + n;
            if (cnt > 0x40000u && hle_leaf_u32(gb, g_sect_va) == 0u) cnt = 0u;
            hle_leaf_w32(gb, g_cnt_va, cnt);
            got += n;
        }
        if (!ok) {
            hle_leaf_w32(gb, self + 0x150u, av);
            c->gpr[REG_EAX] = written;
            c->gpr[REG_ESP] = esp + 12u;
            c->eip = ret_eip;
            g_hle_bcbc_stats[1]++;
            g_hle_bcbc_stats[2] += refills;
            g_hle_bcbc_stats[3] += written;
            return;
        }
        refills++;
        uint32_t chain_lo = hle_leaf_u32(gb, self + 0x38u) ^ hle_leaf_u32(gb, self + 0x40u);
        uint32_t chain_hi = hle_leaf_u32(gb, self + 0x3cu) ^ hle_leaf_u32(gb, self + 0x44u);
        for (uint32_t bi = 0u; bi < 32u; bi++) {
            uint32_t blo = hle_leaf_u32(gb, self + 0x50u + bi * 8u);
            uint32_t bhi = hle_leaf_u32(gb, self + 0x50u + bi * 8u + 4u);
            uint32_t dlo, dhi;
            hle_blowfish_words(gb + cipher, blo, bhi, &dlo, &dhi);
            hle_leaf_w32(gb, self + 0x50u + bi * 8u, dlo ^ chain_lo);
            hle_leaf_w32(gb, self + 0x50u + bi * 8u + 4u, dhi ^ chain_hi);
            chain_lo = blo;
            chain_hi = bhi;
        }
        hle_leaf_w32(gb, self + 0x38u, chain_lo);
        hle_leaf_w32(gb, self + 0x3cu, chain_hi);
        hle_leaf_w32(gb, self + 0x40u, 0u);
        hle_leaf_w32(gb, self + 0x44u, 0u);
        av = 0u;
    }
    hle_leaf_w32(gb, self + 0x150u, av);
    c->gpr[REG_EAX] = len;
    c->gpr[REG_ESP] = esp + 12u;
    c->eip = ret_eip;
    g_hle_bcbc_stats[1]++;
    g_hle_bcbc_stats[2] += refills;
    g_hle_bcbc_stats[3] += len;
}

/* =========================================================================
 * 0.16.58: zlib inflate fast-HLE + the remaining load-window leaf getters.
 *
 * The 0.16.56 log's load windows (frames 1140-1440 and 4800-5280, ~25 s
 * each) were dominated by the game's own zlib inflate (inflate_fast /
 * longest_match / inflate ran millions of guest instructions per compressed
 * block). The game's only zlib entry points are _inflateInit_/_inflateInit2_,
 * _inflate, _inflateReset (inside init) and _inflateEnd: the pack/zip readers
 * ("CClassicBufferZlib" and minizip's _unz*). Each is patched at its entry;
 * our own streaming inflate lives here, keyed by the guest z_stream address.
 *
 * Wrapper modes: zlib (adler32), gzip (crc32 + isize), raw deflate (zip
 * members via minizip, -15) and auto (31). The decoder is resumable across
 * calls: the guest passes 0x100-byte input chunks and a 0x400-byte output
 * buffer (Z_SYNC_FLUSH), so bit-buffer, block/table state, pending match copy
 * and the 32 KB history window all persist in the stream state. Output,
 * status codes, strm->total_in/total_out/next_in/avail_in/next_out/avail_out
 * and the check value (strm->adler) follow zlib. Unsupported args at init
 * decline before touching state, so the guest zlib still runs that stream.
 * ========================================================================= */
#define HLE_FASTBUF_GETCOUNT    85 /* CFastBuffer<T>::GetCount 0x0081af00 */
#define HLE_FASTBUF_IDX_SKIN    86 /* CFastBuffer<USSkinIndex>::operator[] 0x009353f0 */
#define HLE_FASTBUF_IDX_VERTEX  87 /* CFastBuffer<VGxVertex>::operator[] 0x005cf2e0 */
#define HLE_FASTBUF_IDX_VERTEX2 88 /* CFastBuffer<VGxVertex2>::operator[] 0x006f6510 */
#define HLE_FASTBUF_IDX_VISLOC  89 /* CFastBuffer<USVisualLocation>::operator[] 0x008c06b0 */
#define HLE_GETELEM_IN_CAT      90 /* CFastBufferCat<SParam*,SFastCatSmall>::GetElemInCat 0x004171d0 */
#define HLE_GETELEM_IN_ALL      91 /* CFastBufferCat<CMwId,SFastCat>::GetElemInAll 0x004287c0 */
#define HLE_SPARAM_FIDS_COMPARE 92 /* SParam_Fids::Compare 0x00428510 */
#define HLE_ZLIB_INIT2          93 /* _inflateInit2_ 0x00917670 */
#define HLE_ZLIB_INIT           94 /* _inflateInit_ 0x00917740 */
#define HLE_ZLIB_INFLATE        95 /* _inflate 0x00917870 */
#define HLE_ZLIB_RESET          96 /* _inflateReset 0x00917610 */
#define HLE_ZLIB_END            97 /* _inflateEnd 0x00918e60 */

/* fid/leaf2 counters: 0 getcount, 1 idxskin, 2 idxvertex, 3 idxvertex2,
 * 4 idxvisloc, 5 getelemcat, 6 getelemall, 7 sparam_fids_compare */
static uint32_t g_hle_fid_stats[8];
/* zlib counters: 0 inflate calls, 1 inits, 2 stream ends, 3 bytes in,
 * 4 bytes out, 5 declined */
static uint32_t g_hle_zlib_stats[6];

/* copy of the 0.16.56 fastbuf operator[] for non-power-of-two strides:
 * mov eax,[esp+4]; imul/lea stride; add eax,[ecx+4]; ret 4 */
static void hle_fastbuf_index_stride(CpuState *c, int stat, uint32_t stride) {
    uint8_t *gb = g_tmnf_guest_base;
    if (!gb) return;
    uint32_t ml = c->mem_limit;
    uint32_t esp = c->gpr[REG_ESP];
    uint32_t self = c->gpr[REG_ECX];
    if (!hle_leaf_ok(esp, 8u, ml) || !hle_leaf_ok(self, 8u, ml)) return;
    uint32_t ret_eip = hle_leaf_u32(gb, esp);
    uint32_t idx = hle_leaf_u32(gb, esp + 4u);
    uint32_t data = hle_leaf_u32(gb, self + 4u);
    c->gpr[REG_EAX] = data + idx * stride;
    c->gpr[REG_ESP] = esp + 8u;
    c->eip = ret_eip;
    g_hle_fid_stats[stat]++;
}

/* CFastBuffer<T>::GetCount (0x0081af00): mov eax,[ecx]; ret */
static void hle_fastbuf_getcount(CpuState *c) {
    uint8_t *gb = g_tmnf_guest_base;
    if (!gb) return;
    uint32_t ml = c->mem_limit;
    uint32_t esp = c->gpr[REG_ESP];
    uint32_t self = c->gpr[REG_ECX];
    if (!hle_leaf_ok(esp, 4u, ml) || !hle_leaf_ok(self, 4u, ml)) return;
    uint32_t ret_eip = hle_leaf_u32(gb, esp);
    c->gpr[REG_EAX] = hle_leaf_u32(gb, self);
    c->gpr[REG_ESP] = esp + 4u;
    c->eip = ret_eip;
    g_hle_fid_stats[0]++;
}

/* CFastBufferCat<...>::GetElemInCat(unsigned sub, unsigned catId) ret 8:
 *   idx = u16[ u32(this+4) + catId*2 ] low byte + sub
 *   return u32(this+0x10) + idx*4 */
static void hle_get_elem_in_cat(CpuState *c) {
    uint8_t *gb = g_tmnf_guest_base;
    if (!gb) return;
    uint32_t ml = c->mem_limit;
    uint32_t esp = c->gpr[REG_ESP];
    uint32_t self = c->gpr[REG_ECX];
    if (!hle_leaf_ok(esp, 12u, ml) || !hle_leaf_ok(self, 0x14u, ml)) return;
    uint32_t ret_eip = hle_leaf_u32(gb, esp);
    uint32_t sub = hle_leaf_u32(gb, esp + 4u);
    uint32_t cat = hle_leaf_u32(gb, esp + 8u);
    uint32_t descs = hle_leaf_u32(gb, self + 4u);
    uint32_t elems = hle_leaf_u32(gb, self + 0x10u);
    if (descs < 0x1000u || elems < 0x1000u) return;
    uint64_t da = (uint64_t)descs + (uint64_t)cat * 2u;
    if (da + 1u > (uint64_t)ml) return;
    uint32_t idx = (uint32_t)gb[da] + sub;
    uint32_t res = elems + idx * 4u;
    if (res < 0x1000u || (uint64_t)res + 4u > (uint64_t)ml) return;
    c->gpr[REG_EAX] = res;
    c->gpr[REG_ESP] = esp + 12u;
    c->eip = ret_eip;
    g_hle_fid_stats[5]++;
}

/* CFastBufferCat<...>::GetElemInAll(unsigned i) ret 4: add ecx,0xc ;
 * jmp CFastBuffer<...>::operator[] -> return u32(this+0x10) + i*4 */
static void hle_get_elem_in_all(CpuState *c) {
    uint8_t *gb = g_tmnf_guest_base;
    if (!gb) return;
    uint32_t ml = c->mem_limit;
    uint32_t esp = c->gpr[REG_ESP];
    uint32_t self = c->gpr[REG_ECX];
    if (!hle_leaf_ok(esp, 8u, ml) || !hle_leaf_ok(self, 0x14u, ml)) return;
    uint32_t ret_eip = hle_leaf_u32(gb, esp);
    uint32_t idx = hle_leaf_u32(gb, esp + 4u);
    uint32_t elems = hle_leaf_u32(gb, self + 0x10u);
    uint32_t res = elems + idx * 4u;
    if (res < 0x1000u || (uint64_t)res + 4u > (uint64_t)ml) return;
    c->gpr[REG_EAX] = res;
    c->gpr[REG_ESP] = esp + 8u;
    c->eip = ret_eip;
    g_hle_fid_stats[6]++;
}

/* SParam_Fids::Compare(const SParam& other, int& equal, int& earlyOut) ret 0xc
 * (0x00428510): compares type fields this+4 / other+4 and this+0x24 /
 * other+0x24 (mismatch sets earlyOut=1, equal=0 and stops), else earlyOut is
 * set 0 and the fields this+0x14, +0x10, the CFastString length at +0x18 and
 * the NUL-terminated string data at +0x1c decide equal (0 or 1). */
static void hle_sparam_fids_compare(CpuState *c) {
    uint8_t *gb = g_tmnf_guest_base;
    if (!gb) return;
    uint32_t ml = c->mem_limit;
    uint32_t esp = c->gpr[REG_ESP];
    uint32_t self = c->gpr[REG_ECX];
    if (!hle_leaf_ok(esp, 16u, ml) || !hle_leaf_ok(self, 0x28u, ml)) return;
    uint32_t ret_eip = hle_leaf_u32(gb, esp);
    uint32_t other = hle_leaf_u32(gb, esp + 4u);
    uint32_t out_equal = hle_leaf_u32(gb, esp + 8u);
    uint32_t out_early = hle_leaf_u32(gb, esp + 12u);
    if (!hle_leaf_ok(other, 0x28u, ml) || !hle_leaf_ok(out_equal, 4u, ml) ||
        !hle_leaf_ok(out_early, 4u, ml)) return;
    uint32_t res_early = 0u, res_equal = 0u;
    if (hle_leaf_u32(gb, self + 4u) != hle_leaf_u32(gb, other + 4u) ||
        hle_leaf_u32(gb, self + 0x24u) != hle_leaf_u32(gb, other + 0x24u)) {
        res_early = 1u;
        res_equal = 0u;
    } else if (hle_leaf_u32(gb, self + 0x14u) == hle_leaf_u32(gb, other + 0x14u) &&
               hle_leaf_u32(gb, self + 0x10u) == hle_leaf_u32(gb, other + 0x10u) &&
               hle_leaf_u32(gb, self + 0x18u) == hle_leaf_u32(gb, other + 0x18u)) {
        uint32_t adata = hle_leaf_u32(gb, self + 0x1cu);
        uint32_t bdata = hle_leaf_u32(gb, other + 0x1cu);
        if (adata == bdata) {
            res_equal = 1u;
        } else {
            if (!hle_leaf_ok(adata, 1u, ml) || !hle_leaf_ok(bdata, 1u, ml)) return;
            const uint8_t *pa = gb + adata, *pb = gb + bdata;
            uint64_t la = (uint64_t)ml - adata, lb = (uint64_t)ml - bdata;
            uint64_t i = 0u;
            int eq = 0;
            for (;;) {
                if (i >= la || i >= lb) return; /* no terminator: decline */
                uint8_t ca = pa[i], cb = pb[i];
                if (ca != cb) { eq = 0; break; }
                if (ca == 0u) { eq = 1; break; }
                i++;
            }
            res_equal = (uint32_t)eq;
        }
    }
    hle_leaf_w32(gb, out_equal, res_equal);
    hle_leaf_w32(gb, out_early, res_early);
    /* eax as the guest leaves it: the out_equal pointer on the early
     * mismatch branch, else the equal flag (the caller ignores it). */
    c->gpr[REG_EAX] = res_early ? out_equal : res_equal;
    c->gpr[REG_ESP] = esp + 16u;
    c->eip = ret_eip;
    g_hle_fid_stats[7]++;
}

/* ---- zlib inflate ---- */
#define HLE_Z_MAX        8
#define HLE_Z_WINSIZE    32768u
#define HLE_Z_TBLBITS    11
#define HLE_Z_TBLSIZE    (1u << HLE_Z_TBLBITS)
#define HLE_Z_TBLMASK    (HLE_Z_TBLSIZE - 1u)

#define HLE_Z_OK           0
#define HLE_Z_STREAM_END   1
#define HLE_Z_NEED_DICT    2
#define HLE_Z_DATA_ERROR (-3)

#define HLE_Z_MODE_ZLIB 0
#define HLE_Z_MODE_GZIP 1
#define HLE_Z_MODE_RAW  2
#define HLE_Z_MODE_AUTO 3

#define HLE_Z_PH_HEADER     0
#define HLE_Z_PH_GZIP_HDR   1
#define HLE_Z_PH_BLOCK      2
#define HLE_Z_PH_STORED_LEN 3
#define HLE_Z_PH_STORED     4
#define HLE_Z_PH_TABLE      5
#define HLE_Z_PH_SYMBOL     6
#define HLE_Z_PH_LEN        7
#define HLE_Z_PH_DIST       8
#define HLE_Z_PH_DIST_EXTRA 9
#define HLE_Z_PH_COPY       10
#define HLE_Z_PH_TRAILER    11
#define HLE_Z_PH_DONE       12
#define HLE_Z_PH_NEED_DICT  13

typedef struct {
    uint16_t count[16];
    uint16_t symbol[288];
    uint32_t fast[HLE_Z_TBLSIZE];
} HleZHuff;

typedef struct {
    uint8_t  in_use;
    uint8_t  mode;
    uint8_t  phase;
    uint8_t  bfinal;
    uint32_t strm;
    uint32_t hold;
    int      bits;
    int      step;
    uint32_t check;
    uint32_t chk_addr;
    uint64_t out_total;
    uint32_t hist_len;
    uint32_t wpos;
    uint32_t hdr_n;
    uint8_t  hdr[12];
    uint32_t gz_skip;
    uint8_t  gz_flags;
    uint32_t tmpn;
    uint8_t  tmp[8];
    int      nlit, ndist, ncode;
    int      cl_idx, cl_prev, cl_step;
    int      pend_sym;
    int      copy_len, copy_dist;
    uint8_t  lens[320];
    HleZHuff lit_dyn;
    HleZHuff dist_dyn;
    const HleZHuff *lit;
    const HleZHuff *dist;
    uint8_t  win[HLE_Z_WINSIZE];
} HleZStream;

static HleZStream g_hle_z[HLE_Z_MAX];
static HleZHuff g_hle_z_fixed_lit;
static HleZHuff g_hle_z_fixed_dist;
static int g_hle_z_fixed_ready;

typedef struct {
    uint8_t *gb;
    uint32_t in_addr, in_avail, in_taken;
    uint32_t out_addr, out_avail, out_written;
    uint32_t hold;
    int bits;
} HleZBr;

static inline uint32_t hle_z_bitrev(uint32_t c, int len) {
    uint32_t r = 0u;
    for (int i = 0; i < len; i++) { r = (r << 1) | (c & 1u); c >>= 1; }
    return r;
}

static int hle_z_build(HleZHuff *h, const uint8_t *lens, int nsym) {
    __builtin_memset(h->count, 0, sizeof(h->count));
    for (int i = 0; i < nsym; i++) {
        if (lens[i] > 15u) return -1;
        if (lens[i] != 0u) h->count[lens[i]]++;
    }
    int left = 1;
    for (int len = 1; len <= 15; len++) {
        left <<= 1;
        left -= h->count[len];
        if (left < 0) return -1;
    }
    uint16_t offs[16];
    offs[1] = 0;
    for (int len = 1; len < 15; len++) offs[len + 1] = (uint16_t)(offs[len] + h->count[len]);
    for (int sym = 0; sym < nsym; sym++) {
        if (lens[sym] != 0u) h->symbol[offs[lens[sym]]++] = (uint16_t)sym;
    }
    __builtin_memset(h->fast, 0, sizeof(h->fast));
    int code = 0, idx = 0;
    for (int len = 1; len <= 15; len++) {
        int cnt = h->count[len];
        for (int k = 0; k < cnt; k++) {
            int sym = h->symbol[idx++];
            if (len <= HLE_Z_TBLBITS) {
                uint32_t rev = hle_z_bitrev((uint32_t)code, len);
                uint32_t stepb = 1u << len;
                for (uint32_t t = rev; t < HLE_Z_TBLSIZE; t += stepb) {
                    h->fast[t] = ((uint32_t)len << 16) | (uint32_t)sym;
                }
            }
            code++;
        }
        code <<= 1;
    }
    return 0;
}

static void hle_z_fixed_setup(void) {
    if (g_hle_z_fixed_ready) return;
    uint8_t l[288], d[32];
    for (int i = 0; i < 144; i++) l[i] = 8;
    for (int i = 144; i < 256; i++) l[i] = 9;
    for (int i = 256; i < 280; i++) l[i] = 7;
    for (int i = 280; i < 288; i++) l[i] = 8;
    for (int i = 0; i < 32; i++) d[i] = 5;
    (void)hle_z_build(&g_hle_z_fixed_lit, l, 288);
    (void)hle_z_build(&g_hle_z_fixed_dist, d, 32);
    g_hle_z_fixed_ready = 1;
}

static inline int hle_z_pull(HleZBr *br) {
    if (br->in_avail == 0u) return 0;
    br->hold |= (uint32_t)br->gb[br->in_addr++] << br->bits;
    br->bits += 8;
    br->in_avail--;
    br->in_taken++;
    return 1;
}
static int hle_z_ensure(HleZBr *br, int n) {
    while (br->bits < n) { if (!hle_z_pull(br)) return 0; }
    return 1;
}
static inline int hle_z_get(HleZBr *br, int n) {
    uint32_t v = br->hold & ((1u << n) - 1u);
    br->hold >>= n;
    br->bits -= n;
    return (int)v;
}
static int hle_z_read_byte(HleZBr *br, uint8_t *out) {
    if (br->bits >= 8) { *out = (uint8_t)hle_z_get(br, 8); return 1; }
    if (br->in_avail == 0u) return 0;
    *out = br->gb[br->in_addr++];
    br->in_avail--;
    br->in_taken++;
    return 1;
}

/* Canonical Huffman decode, atomic on NEED (-2) / bad (-1). */
static int hle_z_decode(HleZBr *br, const HleZHuff *h) {
    while (br->bits < HLE_Z_TBLBITS) { if (!hle_z_pull(br)) break; }
    if (br->bits >= HLE_Z_TBLBITS) {
        uint32_t e = h->fast[br->hold & HLE_Z_TBLMASK];
        if (e != 0u) {
            int len = (int)(e >> 16);
            br->hold >>= len;
            br->bits -= len;
            return (int)(e & 0xffffu);
        }
    }
    uint32_t sh = br->hold, sa = br->in_addr, sv = br->in_avail, st = br->in_taken;
    int sb = br->bits;
    int code = 0, first = 0, index = 0;
    for (int len = 1; len <= 15; len++) {
        if (br->bits == 0) {
            if (!hle_z_pull(br)) {
                br->hold = sh; br->bits = sb;
                br->in_addr = sa; br->in_avail = sv; br->in_taken = st;
                return -2;
            }
        }
        code |= (int)(br->hold & 1u);
        br->hold >>= 1;
        br->bits--;
        int cnt = h->count[len];
        if (code - cnt < first) return (int)h->symbol[index + (code - first)];
        index += cnt;
        first += cnt;
        first <<= 1;
        code <<= 1;
    }
    return -1;
}

static uint32_t hle_z_adler32(uint32_t adler, const uint8_t *p, uint32_t len) {
    uint32_t s1 = adler & 0xffffu, s2 = (adler >> 16) & 0xffffu;
    while (len) {
        uint32_t n = len < 5552u ? len : 5552u;
        len -= n;
        while (n--) { s1 += *p++; s2 += s1; }
        s1 %= 65521u;
        s2 %= 65521u;
    }
    return (s2 << 16) | s1;
}
static uint32_t hle_z_crc32(uint32_t crc, const uint8_t *p, uint32_t len) {
    if (!hle_crc32_inited) {
        for (uint32_t i = 0; i < 256u; i++) {
            uint32_t v = i;
            for (int k = 0; k < 8; k++) v = (v & 1u) ? (0xEDB88320u ^ (v >> 1)) : (v >> 1);
            hle_crc32_table[i] = v;
        }
        hle_crc32_inited = 1;
    }
    uint32_t acc = ~crc;
    while (len--) acc = hle_crc32_table[(acc ^ *p++) & 0xffu] ^ (acc >> 8);
    return ~acc;
}

static inline void hle_z_put(HleZStream *z, HleZBr *br, uint8_t v) {
    br->gb[br->out_addr++] = v;
    br->out_avail--;
    br->out_written++;
    z->win[z->wpos] = v;
    z->wpos = (z->wpos + 1u) & (HLE_Z_WINSIZE - 1u);
    if (z->hist_len < HLE_Z_WINSIZE) z->hist_len++;
}

/* Fold the output produced since the last sync into the running check value. */
static void hle_z_sync_check(HleZStream *z, HleZBr *br) {
    if (br->out_addr == z->chk_addr) return;
    uint32_t n = br->out_addr - z->chk_addr;
    const uint8_t *p = br->gb + z->chk_addr;
    if (z->mode == HLE_Z_MODE_ZLIB) z->check = hle_z_adler32(z->check, p, n);
    else if (z->mode == HLE_Z_MODE_GZIP) z->check = hle_z_crc32(z->check, p, n);
    z->chk_addr = br->out_addr;
    z->out_total += n;
}

static HleZStream *hle_z_find(uint32_t strm) {
    for (int i = 0; i < HLE_Z_MAX; i++) {
        if (g_hle_z[i].in_use && g_hle_z[i].strm == strm) return &g_hle_z[i];
    }
    return NULL;
}

static void hle_z_reset_state(HleZStream *z, int mode) {
    uint32_t strm = z->strm;
    __builtin_memset(z, 0, sizeof(*z));
    z->in_use = 1;
    z->strm = strm;
    z->mode = (uint8_t)mode;
    z->phase = (mode == HLE_Z_MODE_RAW) ? HLE_Z_PH_BLOCK : HLE_Z_PH_HEADER;
    z->check = (mode == HLE_Z_MODE_ZLIB) ? 1u : 0u;
}

/* Parse windowBits for inflateInit2_ (zlib semantics): 8..15 zlib, -8..-15
 * raw, 16+8..16+15 gzip, 32+8..32+15 auto, 0 -> zlib 15. */
static int hle_z_parse_wbits(int wb, int *out_mode) {
    if (wb == 0) { *out_mode = HLE_Z_MODE_ZLIB; return 15; }
    if (wb >= 32 && wb <= 47) {
        int w = wb - 32;
        if (w == 0) w = 15;
        if (w < 8 || w > 15) return 0;
        *out_mode = HLE_Z_MODE_AUTO;
        return w;
    }
    if (wb >= 16 && wb <= 31) {
        int w = wb - 16;
        if (w == 0) w = 15;
        if (w < 8 || w > 15) return 0;
        *out_mode = HLE_Z_MODE_GZIP;
        return w;
    }
    if (wb >= 8 && wb <= 15) { *out_mode = HLE_Z_MODE_ZLIB; return wb; }
    if (wb <= -8 && wb >= -15) { *out_mode = HLE_Z_MODE_RAW; return -wb; }
    return 0;
}

static int hle_z_init_common(CpuState *c, uint32_t strm, int wbits, uint32_t ver_va,
                             uint32_t stream_size) {
    uint8_t *gb = g_tmnf_guest_base;
    uint32_t ml = c->mem_limit;
    if (!gb) return 0;
    if (stream_size != 0x38u) return 0;
    if (!hle_leaf_ok(strm, 0x38u, ml)) return 0;
    if (ver_va != 0u) {
        if (!hle_leaf_ok(ver_va, 1u, ml) || gb[ver_va] != '1') return 0;
    }
    int mode = 0;
    if (!hle_z_parse_wbits(wbits, &mode)) return 0;
    HleZStream *z = hle_z_find(strm);
    if (!z) {
        for (int i = 0; i < HLE_Z_MAX; i++) {
            if (!g_hle_z[i].in_use) { z = &g_hle_z[i]; break; }
        }
    }
    if (!z) return 0;
    z->strm = strm;
    hle_z_reset_state(z, mode);
    /* zlib's inflateInit_ resets these fields of the caller's z_stream. */
    hle_leaf_w32(gb, strm + 0x08u, 0u); /* total_in */
    hle_leaf_w32(gb, strm + 0x14u, 0u); /* total_out */
    hle_leaf_w32(gb, strm + 0x18u, 0u); /* msg */
    hle_leaf_w32(gb, strm + 0x1cu, 1u); /* state (non-NULL marker) */
    hle_leaf_w32(gb, strm + 0x2cu, 0u); /* data_type */
    hle_leaf_w32(gb, strm + 0x30u, z->check); /* adler */
    g_hle_zlib_stats[1]++;
    return 1;
}

static void hle_z_inflate_init2(CpuState *c) {
    uint8_t *gb = g_tmnf_guest_base;
    if (!gb) return;
    uint32_t esp = c->gpr[REG_ESP];
    if (!hle_leaf_ok(esp, 20u, c->mem_limit)) return;
    uint32_t strm = hle_leaf_u32(gb, esp + 4u);
    int wbits = (int)hle_leaf_u32(gb, esp + 8u);
    uint32_t ver_va = hle_leaf_u32(gb, esp + 12u);
    uint32_t stream_size = hle_leaf_u32(gb, esp + 16u);
    if (!hle_z_init_common(c, strm, wbits, ver_va, stream_size)) {
        g_hle_zlib_stats[5]++;
        return;
    }
    hle_cdecl_ret(c, HLE_Z_OK);
}
static void hle_z_inflate_init(CpuState *c) {
    uint8_t *gb = g_tmnf_guest_base;
    if (!gb) return;
    uint32_t esp = c->gpr[REG_ESP];
    if (!hle_leaf_ok(esp, 16u, c->mem_limit)) return;
    uint32_t strm = hle_leaf_u32(gb, esp + 4u);
    uint32_t ver_va = hle_leaf_u32(gb, esp + 8u);
    uint32_t stream_size = hle_leaf_u32(gb, esp + 12u);
    if (!hle_z_init_common(c, strm, 15, ver_va, stream_size)) {
        g_hle_zlib_stats[5]++;
        return;
    }
    hle_cdecl_ret(c, HLE_Z_OK);
}
static void hle_z_inflate_reset(CpuState *c) {
    uint8_t *gb = g_tmnf_guest_base;
    if (!gb) return;
    uint32_t esp = c->gpr[REG_ESP];
    if (!hle_leaf_ok(esp, 8u, c->mem_limit)) return;
    uint32_t strm = hle_leaf_u32(gb, esp + 4u);
    HleZStream *z = hle_z_find(strm);
    if (!z) { g_hle_zlib_stats[5]++; return; }
    int mode = z->mode;
    if (mode == HLE_Z_MODE_AUTO) mode = HLE_Z_MODE_ZLIB;
    hle_z_reset_state(z, mode);
    hle_leaf_w32(gb, strm + 0x08u, 0u);
    hle_leaf_w32(gb, strm + 0x14u, 0u);
    hle_leaf_w32(gb, strm + 0x18u, 0u);
    hle_leaf_w32(gb, strm + 0x2cu, 0u);
    hle_leaf_w32(gb, strm + 0x30u, z->check);
    hle_cdecl_ret(c, HLE_Z_OK);
}
static void hle_z_inflate_end(CpuState *c) {
    uint8_t *gb = g_tmnf_guest_base;
    if (!gb) return;
    uint32_t esp = c->gpr[REG_ESP];
    if (!hle_leaf_ok(esp, 8u, c->mem_limit)) return;
    uint32_t strm = hle_leaf_u32(gb, esp + 4u);
    HleZStream *z = hle_z_find(strm);
    if (!z) { g_hle_zlib_stats[5]++; return; }
    z->in_use = 0;
    z->strm = 0u;
    hle_leaf_w32(gb, strm + 0x1cu, 0u);
    hle_cdecl_ret(c, HLE_Z_OK);
}

static int hle_z_run(HleZStream *z, HleZBr *br) {
    uint8_t *gb = br->gb;
    int status = HLE_Z_OK;
    for (;;) {
        switch (z->phase) {
        case HLE_Z_PH_HEADER: {
            while (z->hdr_n < 2u) {
                uint8_t b;
                if (!hle_z_read_byte(br, &b)) goto suspend;
                z->hdr[z->hdr_n++] = b;
            }
            if (z->mode == HLE_Z_MODE_AUTO) {
                z->mode = (z->hdr[0] == 0x1fu && z->hdr[1] == 0x8bu) ? HLE_Z_MODE_GZIP : HLE_Z_MODE_ZLIB;
            }
            if (z->mode == HLE_Z_MODE_ZLIB) {
                if (z->step == 0) {
                    uint32_t cmf = z->hdr[0], flg = z->hdr[1];
                    if ((cmf & 0x0fu) != 8u || (cmf >> 4) > 7u ||
                        ((cmf * 256u + flg) % 31u) != 0u) {
                        status = HLE_Z_DATA_ERROR; break;
                    }
                    z->check = 1u;
                    z->step = (flg & 0x20u) ? 1 : 2;
                    z->tmpn = 0;
                }
                if (z->step == 1) {
                    /* dictionary id follows: consume its 4 bytes, Z_NEED_DICT */
                    uint8_t b;
                    while (z->tmpn < 4u) {
                        if (!hle_z_read_byte(br, &b)) goto suspend;
                        z->tmpn++;
                    }
                    z->phase = HLE_Z_PH_NEED_DICT;
                    status = HLE_Z_NEED_DICT;
                    break;
                }
                z->phase = HLE_Z_PH_BLOCK;
                continue;
            }
            /* gzip: 10-byte header (the first 2 are already in hdr) */
            while (z->hdr_n < 10u) {
                uint8_t b;
                if (!hle_z_read_byte(br, &b)) goto suspend;
                z->hdr[z->hdr_n++] = b;
            }
            if (z->hdr[0] != 0x1fu || z->hdr[1] != 0x8bu || z->hdr[2] != 8u ||
                (z->hdr[3] & 0xe0u) != 0u) {
                status = HLE_Z_DATA_ERROR; break;
            }
            z->gz_flags = z->hdr[3];
            z->step = 0;
            z->phase = HLE_Z_PH_GZIP_HDR;
            continue;
        }
        case HLE_Z_PH_GZIP_HDR: {
            for (;;) {
                if (z->step == 0) z->step = (z->gz_flags & 0x04u) ? 1 : 3;
                if (z->step == 1) {
                    uint8_t b;
                    z->tmpn = 0;
                    while (z->tmpn < 2u) {
                        if (!hle_z_read_byte(br, &b)) goto suspend;
                        z->tmp[z->tmpn++] = b;
                    }
                    z->gz_skip = (uint32_t)z->tmp[0] | ((uint32_t)z->tmp[1] << 8);
                    z->step = 2;
                }
                if (z->step == 2) {
                    while (z->gz_skip > 0u) {
                        uint8_t b;
                        if (!hle_z_read_byte(br, &b)) goto suspend;
                        z->gz_skip--;
                    }
                    z->step = 3;
                }
                if (z->step == 3) z->step = (z->gz_flags & 0x08u) ? 4 : 5;
                if (z->step == 4) {
                    for (;;) {
                        uint8_t b;
                        if (!hle_z_read_byte(br, &b)) goto suspend;
                        if (b == 0u) break;
                    }
                    z->step = 5;
                }
                if (z->step == 5) z->step = (z->gz_flags & 0x10u) ? 6 : 7;
                if (z->step == 6) {
                    for (;;) {
                        uint8_t b;
                        if (!hle_z_read_byte(br, &b)) goto suspend;
                        if (b == 0u) break;
                    }
                    z->step = 7;
                }
                if (z->step == 7) {
                    if (z->gz_flags & 0x02u) { z->step = 8; z->tmpn = 0; }
                    else z->step = 9;
                }
                if (z->step == 8) {
                    uint8_t b;
                    while (z->tmpn < 2u) {
                        if (!hle_z_read_byte(br, &b)) goto suspend;
                        z->tmpn++;
                    }
                    z->step = 9;
                }
                if (z->step == 9) {
                    z->check = 0u;
                    z->phase = HLE_Z_PH_BLOCK;
                    z->step = 0;
                    break;
                }
            }
            continue;
        }
        case HLE_Z_PH_BLOCK: {
            if (!hle_z_ensure(br, 3)) goto suspend;
            z->bfinal = (uint8_t)hle_z_get(br, 1);
            int btype = hle_z_get(br, 2);
            if (btype == 0) {
                int drop = br->bits & 7;
                if (drop) { br->hold >>= drop; br->bits -= drop; }
                z->tmpn = 0;
                z->phase = HLE_Z_PH_STORED_LEN;
                continue;
            }
            if (btype == 1) {
                hle_z_fixed_setup();
                z->lit = &g_hle_z_fixed_lit;
                z->dist = &g_hle_z_fixed_dist;
                z->phase = HLE_Z_PH_SYMBOL;
                continue;
            }
            if (btype == 2) {
                z->step = 0;
                z->phase = HLE_Z_PH_TABLE;
                continue;
            }
            status = HLE_Z_DATA_ERROR;
            break;
        }
        case HLE_Z_PH_STORED_LEN: {
            uint8_t b;
            while (z->tmpn < 4u) {
                if (!hle_z_read_byte(br, &b)) goto suspend;
                z->tmp[z->tmpn++] = b;
            }
            uint32_t len = (uint32_t)z->tmp[0] | ((uint32_t)z->tmp[1] << 8);
            uint32_t nlen = (uint32_t)z->tmp[2] | ((uint32_t)z->tmp[3] << 8);
            if ((len ^ 0xffffu) != nlen) { status = HLE_Z_DATA_ERROR; break; }
            z->copy_len = (int)len;
            if (len == 0u) {
                if (z->bfinal) { z->tmpn = 0; z->phase = HLE_Z_PH_TRAILER; }
                else z->phase = HLE_Z_PH_BLOCK;
            } else {
                z->phase = HLE_Z_PH_STORED;
            }
            continue;
        }
        case HLE_Z_PH_STORED: {
            int n = z->copy_len;
            if (n <= 0) {
                if (z->bfinal) { z->tmpn = 0; z->phase = HLE_Z_PH_TRAILER; }
                else z->phase = HLE_Z_PH_BLOCK;
                continue;
            }
            if (br->out_avail == 0u) goto suspend;
            while (n > 0 && br->bits >= 8 && br->out_avail > 0u) {
                uint8_t v = (uint8_t)hle_z_get(br, 8);
                hle_z_put(z, br, v);
                n--;
            }
            if (n > 0 && br->bits == 0 && br->in_avail > 0u && br->out_avail > 0u) {
                uint32_t k = (uint32_t)n;
                if (k > br->in_avail) k = br->in_avail;
                if (k > br->out_avail) k = br->out_avail;
                uint32_t copied = 0u;
                while (copied < k) {
                    uint32_t w = HLE_Z_WINSIZE - z->wpos;
                    if (w > k - copied) w = k - copied;
                    __builtin_memcpy(z->win + z->wpos, gb + br->in_addr + copied, w);
                    z->wpos = (z->wpos + w) & (HLE_Z_WINSIZE - 1u);
                    copied += w;
                }
                __builtin_memmove(gb + br->out_addr, gb + br->in_addr, k);
                uint32_t nh = z->hist_len + k;
                if (nh > HLE_Z_WINSIZE) nh = HLE_Z_WINSIZE;
                z->hist_len = nh;
                br->in_addr += k;
                br->in_avail -= k;
                br->in_taken += k;
                br->out_addr += k;
                br->out_avail -= k;
                br->out_written += k;
                n -= (int)k;
            }
            z->copy_len = n;
            if (n == 0) {
                if (z->bfinal) { z->tmpn = 0; z->phase = HLE_Z_PH_TRAILER; }
                else z->phase = HLE_Z_PH_BLOCK;
                continue;
            }
            goto suspend;
        }
        case HLE_Z_PH_TABLE: {
            if (z->step == 0) {
                if (!hle_z_ensure(br, 5)) goto suspend;
                z->nlit = hle_z_get(br, 5) + 257;
                z->step = 1;
            }
            if (z->step == 1) {
                if (!hle_z_ensure(br, 5)) goto suspend;
                z->ndist = hle_z_get(br, 5) + 1;
                z->step = 2;
            }
            if (z->step == 2) {
                if (!hle_z_ensure(br, 4)) goto suspend;
                z->ncode = hle_z_get(br, 4) + 4;
                z->cl_idx = 0;
                z->cl_step = 0;
                __builtin_memset(z->lens, 0, 19u);
                z->step = 3;
            }
            if (z->step == 3) {
                static const uint8_t ord[19] = {
                    16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15
                };
                while (z->cl_idx < z->ncode) {
                    if (!hle_z_ensure(br, 3)) goto suspend;
                    z->lens[ord[z->cl_idx++]] = (uint8_t)hle_z_get(br, 3);
                }
                if (z->nlit > 286 || z->ndist > 30) { status = HLE_Z_DATA_ERROR; break; }
                if (hle_z_build(&z->lit_dyn, z->lens, 19) != 0) { status = HLE_Z_DATA_ERROR; break; }
                z->cl_idx = 0;
                z->cl_prev = 0;
                z->step = 4;
            }
            if (z->step == 4) {
                int total = z->nlit + z->ndist;
                while (z->cl_idx < total) {
                    int sym = hle_z_decode(br, &z->lit_dyn);
                    if (sym == -2) goto suspend;
                    if (sym < 0) { status = HLE_Z_DATA_ERROR; break; }
                    if (sym < 16) {
                        z->lens[z->cl_idx++] = (uint8_t)sym;
                        z->cl_prev = sym;
                    } else if (sym <= 18) {
                        if (sym == 16 && z->cl_idx == 0) { status = HLE_Z_DATA_ERROR; break; }
                        z->pend_sym = sym;
                        z->step = 5;
                        break;
                    } else {
                        status = HLE_Z_DATA_ERROR;
                        break;
                    }
                }
                if (status != HLE_Z_OK) break;
                if (z->step == 5) continue;
                if (z->cl_idx >= total) {
                    if (z->lens[256] == 0u) { status = HLE_Z_DATA_ERROR; break; }
                    if (hle_z_build(&z->lit_dyn, z->lens, z->nlit) != 0) {
                        status = HLE_Z_DATA_ERROR; break;
                    }
                    if (hle_z_build(&z->dist_dyn, z->lens + z->nlit, z->ndist) != 0) {
                        status = HLE_Z_DATA_ERROR; break;
                    }
                    z->lit = &z->lit_dyn;
                    z->dist = &z->dist_dyn;
                    z->phase = HLE_Z_PH_SYMBOL;
                    continue;
                }
            }
            if (z->step == 5) {
                int sym = z->pend_sym;
                int eb = (sym == 16) ? 2 : (sym == 17) ? 3 : 7;
                if (!hle_z_ensure(br, eb)) goto suspend;
                int extra = hle_z_get(br, eb);
                int cnt = (sym == 16) ? (3 + extra) : (sym == 17) ? (3 + extra) : (11 + extra);
                int total = z->nlit + z->ndist;
                if (z->cl_idx + cnt > total) { status = HLE_Z_DATA_ERROR; break; }
                uint8_t val = (sym == 16) ? (uint8_t)z->cl_prev : 0u;
                if (sym != 16) z->cl_prev = 0;
                while (cnt-- > 0) z->lens[z->cl_idx++] = val;
                z->step = 4;
            }
            continue;
        }
        case HLE_Z_PH_SYMBOL: {
            for (;;) {
                if (br->out_avail == 0u) goto suspend;
                int sym = hle_z_decode(br, z->lit);
                if (sym == -2) goto suspend;
                if (sym < 0) { status = HLE_Z_DATA_ERROR; break; }
                if (sym < 256) {
                    hle_z_put(z, br, (uint8_t)sym);
                    continue;
                }
                if (sym == 256) {
                    if (z->bfinal) { z->tmpn = 0; z->phase = HLE_Z_PH_TRAILER; }
                    else z->phase = HLE_Z_PH_BLOCK;
                    break;
                }
                if (sym > 285) { status = HLE_Z_DATA_ERROR; break; }
                z->pend_sym = sym;
                z->phase = HLE_Z_PH_LEN;
                break;
            }
            if (status != HLE_Z_OK) break;
            continue;
        }
        case HLE_Z_PH_LEN: {
            static const uint16_t kLenBase[29] = {
                3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31,
                35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258
            };
            static const uint8_t kLenExtra[29] = {
                0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2,
                3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0
            };
            int i = z->pend_sym - 257;
            int eb = kLenExtra[i];
            if (eb > 0) {
                if (!hle_z_ensure(br, eb)) goto suspend;
            }
            z->copy_len = (int)kLenBase[i] + (eb > 0 ? hle_z_get(br, eb) : 0);
            z->phase = HLE_Z_PH_DIST;
            continue;
        }
        case HLE_Z_PH_DIST: {
            int sym = hle_z_decode(br, z->dist);
            if (sym == -2) goto suspend;
            if (sym < 0 || sym > 29) { status = HLE_Z_DATA_ERROR; break; }
            z->pend_sym = sym;
            z->phase = HLE_Z_PH_DIST_EXTRA;
            continue;
        }
        case HLE_Z_PH_DIST_EXTRA: {
            static const uint16_t kDistBase[30] = {
                1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193,
                257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193,
                12289, 16385, 24577
            };
            static const uint8_t kDistExtra[30] = {
                0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6,
                7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13
            };
            int i = z->pend_sym;
            int eb = kDistExtra[i];
            if (eb > 0) {
                if (!hle_z_ensure(br, eb)) goto suspend;
            }
            uint32_t dist = (uint32_t)kDistBase[i] + (uint32_t)(eb > 0 ? hle_z_get(br, eb) : 0);
            if (dist > z->hist_len) { status = HLE_Z_DATA_ERROR; break; }
            z->copy_dist = (int)dist;
            z->phase = HLE_Z_PH_COPY;
            continue;
        }
        case HLE_Z_PH_COPY: {
            int remaining = z->copy_len;
            uint32_t dist = (uint32_t)z->copy_dist;
            while (remaining > 0) {
                if (br->out_avail == 0u) { z->copy_len = remaining; goto suspend; }
                uint8_t v = z->win[(z->wpos - dist) & (HLE_Z_WINSIZE - 1u)];
                hle_z_put(z, br, v);
                remaining--;
            }
            z->copy_len = 0;
            z->phase = HLE_Z_PH_SYMBOL;
            continue;
        }
        case HLE_Z_PH_TRAILER: {
            int drop = br->bits & 7;
            if (drop) { br->hold >>= drop; br->bits -= drop; }
            if (z->mode == HLE_Z_MODE_RAW) {
                z->phase = HLE_Z_PH_DONE;
                status = HLE_Z_STREAM_END;
                break;
            }
            hle_z_sync_check(z, br);
            uint32_t need = (z->mode == HLE_Z_MODE_GZIP) ? 8u : 4u;
            while (z->tmpn < need) {
                uint8_t b;
                if (!hle_z_read_byte(br, &b)) goto suspend;
                z->tmp[z->tmpn++] = b;
            }
            if (z->mode == HLE_Z_MODE_ZLIB) {
                uint32_t a = ((uint32_t)z->tmp[0] << 24) | ((uint32_t)z->tmp[1] << 16) |
                             ((uint32_t)z->tmp[2] << 8) | (uint32_t)z->tmp[3];
                if (a != z->check) { status = HLE_Z_DATA_ERROR; break; }
            } else {
                uint32_t crc = (uint32_t)z->tmp[0] | ((uint32_t)z->tmp[1] << 8) |
                               ((uint32_t)z->tmp[2] << 16) | ((uint32_t)z->tmp[3] << 24);
                uint32_t isz = (uint32_t)z->tmp[4] | ((uint32_t)z->tmp[5] << 8) |
                               ((uint32_t)z->tmp[6] << 16) | ((uint32_t)z->tmp[7] << 24);
                if (crc != z->check || isz != (uint32_t)(z->out_total & 0xffffffffu)) {
                    status = HLE_Z_DATA_ERROR; break;
                }
            }
            z->phase = HLE_Z_PH_DONE;
            status = HLE_Z_STREAM_END;
            break;
        }
        case HLE_Z_PH_DONE:
            status = HLE_Z_STREAM_END;
            break;
        case HLE_Z_PH_NEED_DICT:
            status = HLE_Z_NEED_DICT;
            break;
        default:
            status = HLE_Z_DATA_ERROR;
            break;
        }
        break;
    suspend:
        status = HLE_Z_OK;
        break;
    }
    return status;
}

static void hle_z_inflate(CpuState *c) {
    uint8_t *gb = g_tmnf_guest_base;
    if (!gb) return;
    uint32_t ml = c->mem_limit;
    uint32_t esp = c->gpr[REG_ESP];
    g_hle_zlib_stats[0]++;
    if (!hle_leaf_ok(esp, 12u, ml)) { g_hle_zlib_stats[5]++; return; }
    uint32_t ret_eip = hle_leaf_u32(gb, esp);
    uint32_t strm = hle_leaf_u32(gb, esp + 4u);
    HleZStream *z = hle_z_find(strm);
    if (!z || !hle_leaf_ok(strm, 0x38u, ml)) { g_hle_zlib_stats[5]++; return; }
    uint32_t t_in = hle_leaf_u32(gb, strm + 0x08u);
    uint32_t t_out = hle_leaf_u32(gb, strm + 0x14u);
    HleZBr br;
    br.gb = gb;
    br.in_addr = hle_leaf_u32(gb, strm + 0x00u);
    br.in_avail = hle_leaf_u32(gb, strm + 0x04u);
    br.in_taken = 0u;
    br.out_addr = hle_leaf_u32(gb, strm + 0x0cu);
    br.out_avail = hle_leaf_u32(gb, strm + 0x10u);
    br.out_written = 0u;
    br.hold = z->hold;
    br.bits = z->bits;
    if (br.in_avail > 0u) {
        uint64_t end = (uint64_t)br.in_addr + br.in_avail;
        if (end > (uint64_t)ml) br.in_avail = (br.in_addr < ml) ? (ml - br.in_addr) : 0u;
    }
    if (br.out_avail > 0u) {
        uint64_t end = (uint64_t)br.out_addr + br.out_avail;
        if (end > (uint64_t)ml) br.out_avail = (br.out_addr < ml) ? (ml - br.out_addr) : 0u;
    }
    z->chk_addr = br.out_addr;
    int status = hle_z_run(z, &br);
    if (status == HLE_Z_DATA_ERROR) z->phase = 255; /* sticky error state */
    hle_z_sync_check(z, &br);
    hle_leaf_w32(gb, strm + 0x00u, br.in_addr);
    hle_leaf_w32(gb, strm + 0x04u, br.in_avail);
    hle_leaf_w32(gb, strm + 0x08u, t_in + br.in_taken);
    hle_leaf_w32(gb, strm + 0x0cu, br.out_addr);
    hle_leaf_w32(gb, strm + 0x10u, br.out_avail);
    hle_leaf_w32(gb, strm + 0x14u, t_out + br.out_written);
    if (z->mode != HLE_Z_MODE_RAW) hle_leaf_w32(gb, strm + 0x30u, z->check);
    z->hold = br.hold;
    z->bits = br.bits;
    g_hle_zlib_stats[3] += br.in_taken;
    g_hle_zlib_stats[4] += br.out_written;
    if (status == HLE_Z_STREAM_END) g_hle_zlib_stats[2]++;
    if (status == HLE_Z_OK && br.in_taken == 0u && br.out_written == 0u) status = -5; /* Z_BUF_ERROR */
    c->gpr[REG_EAX] = (uint32_t)status;
    c->gpr[REG_ESP] = esp + 4u;
    c->eip = ret_eip;
}

static inline void exec_hle_op(CpuState *c, uint8_t id) {
    /* IDs 0x80..0xFF belong to the native host callback table. */
    if (id >= 0x80u && tmnf_core_dispatch_hle(c, id)) return;
    switch (id) {
        case HLE_BLOWFISH_DOBLOCK: hle_blowfish_doblock(c); return;
        case HLE_MDCT_BACKWARD:    hle_mdct_backward(c);    return;
        case HLE_MEMCPY:           hle_memcpy(c);           return;
        case HLE_MEMSET:           hle_memset(c);           return;
        case HLE_CRC32:            hle_crc32(c);            return;
        case HLE_ISALNUM: {
            uint32_t ch = mem_r32(c, c->gpr[REG_ESP] + 4u) & 0xFFu;
            uint32_t r = ((ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9')) ? 1u : 0u;
            hle_cdecl_ret(c, r); return;
        }
        case HLE_ISALPHA: {
            uint32_t ch = mem_r32(c, c->gpr[REG_ESP] + 4u) & 0xFFu;
            uint32_t r = ((ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z')) ? 1u : 0u;
            hle_cdecl_ret(c, r); return;
        }
        case HLE_ISDIGIT: {
            uint32_t ch = mem_r32(c, c->gpr[REG_ESP] + 4u) & 0xFFu;
            hle_cdecl_ret(c, (ch >= '0' && ch <= '9') ? 1u : 0u); return;
        }
        case HLE_TOLOWER: {
            uint32_t ch = mem_r32(c, c->gpr[REG_ESP] + 4u) & 0xFFu;
            hle_cdecl_ret(c, (ch >= 'A' && ch <= 'Z') ? (ch + 32u) : ch); return;
        }
        case HLE_STRICMP:          hle_stricmp(c); return;
        case HLE_ISSPACE: {
            uint32_t ch = mem_r32(c, c->gpr[REG_ESP] + 4u) & 0xFFu;
            hle_cdecl_ret(c, (ch == ' ' || (ch >= 9u && ch <= 13u)) ? 1u : 0u); return;
        }
        case HLE_TOUPPER: {
            uint32_t ch = mem_r32(c, c->gpr[REG_ESP] + 4u) & 0xFFu;
            hle_cdecl_ret(c, (ch >= 'a' && ch <= 'z') ? (ch - 32u) : ch); return;
        }
        case HLE_RETURN_ZERO_CDECL: hle_cdecl_ret(c, 0u); return;
        case HLE_MD5_PROCESS:       hle_md5_process(c); return;
        case HLE_HEAP_ALLOC: {
            uint32_t esp = c->gpr[REG_ESP];
            uint32_t flags = mem_r32(c, esp + 8u);
            uint32_t size  = mem_r32(c, esp + 12u);
            uint32_t ptr   = hle_slab_alloc(size, (flags & 8u) != 0u);
            if (ptr != 0u) hle_stdcall_ret(c, ptr, 3u);
            return; /* if ptr == 0, fall through to E9 JS HeapAlloc thunk */
        }
        case HLE_HEAP_FREE: {
            uint32_t esp = c->gpr[REG_ESP];
            uint32_t ptr = mem_r32(c, esp + 12u);
            if (ptr == 0u || hle_slab_free(ptr)) hle_stdcall_ret(c, 1u, 3u);
            return; /* else fall through to E9 JS HeapFree thunk */
        }
        case HLE_HEAP_SIZE: {
            uint32_t esp = c->gpr[REG_ESP];
            uint32_t ptr = mem_r32(c, esp + 12u);
            uint32_t sz  = hle_slab_size(ptr);
            if (sz != 0u) hle_stdcall_ret(c, sz, 3u);
            return; /* else fall through to E9 JS HeapSize thunk */
        }
        case HLE_HEAP_REALLOC: {
            uint32_t esp    = c->gpr[REG_ESP];
            uint32_t flags  = mem_r32(c, esp + 8u);
            uint32_t ptr    = mem_r32(c, esp + 12u);
            uint32_t new_sz = mem_r32(c, esp + 16u);
            int zero = (flags & 8u) != 0u;
            if (ptr == 0u) {
                uint32_t np = hle_slab_alloc(new_sz, zero);
                if (np != 0u) hle_stdcall_ret(c, np, 4u);
                return;
            }
            uint32_t old_sz = hle_slab_size(ptr);
            if (old_sz != 0u) {
                if (new_sz <= old_sz) { hle_stdcall_ret(c, ptr, 4u); return; }
                uint32_t np = hle_slab_alloc(new_sz, zero);
                if (np != 0u) {
                    __builtin_memcpy((void *)(uintptr_t)np, (const void *)(uintptr_t)ptr, old_sz);
                    hle_slab_free(ptr);
                    hle_stdcall_ret(c, np, 4u);
                    return;
                }
            }
            return; /* fall through to E9 JS HeapReAlloc thunk */
        }
        case HLE_MALLOC: {
            uint32_t esp  = c->gpr[REG_ESP];
            uint32_t size = mem_r32(c, esp + 4u);
            uint32_t ptr  = hle_slab_alloc(size, 0);
            if (ptr != 0u) hle_cdecl_ret(c, ptr);
            return;
        }
        case HLE_FREE: {
            uint32_t esp = c->gpr[REG_ESP];
            uint32_t ptr = mem_r32(c, esp + 4u);
            if (ptr == 0u || hle_slab_free(ptr)) hle_cdecl_ret(c, 0u);
            return;
        }
        case HLE_STDCALL1_ZERO:
            hle_stdcall_ret(c, 0u, 1u);
            return;
        case HLE_GET_LAST_ERROR:
            hle_stdcall_ret(c, mem_r32(c, TEB_DEFAULT_ADDR + 0x34u), 0u);
            return;
        case HLE_SET_LAST_ERROR: {
            uint32_t err = mem_r32(c, c->gpr[REG_ESP] + 4u);
            mem_w32(c, TEB_DEFAULT_ADDR + 0x34u, err);
            hle_stdcall_ret(c, 0u, 1u);
            return;
        }
        case HLE_TLS_GET_VALUE: {
            uint32_t idx = mem_r32(c, c->gpr[REG_ESP] + 4u);
            if (idx < 64u) {
                hle_stdcall_ret(c, mem_r32(c, TEB_DEFAULT_ADDR + 0xE10u + idx * 4u), 1u);
            }
            return; /* idx >= 64 falls through to JS TlsGetValue */
        }
        case HLE_ISNAN: {
            uint32_t esp = c->gpr[REG_ESP];
            double d = mem_rf64(c, esp + 4u);
            hle_cdecl_ret(c, __builtin_isnan(d) ? 1u : 0u);
            return;
        }
        case HLE_FINITE: {
            uint32_t esp = c->gpr[REG_ESP];
            double d = mem_rf64(c, esp + 4u);
            hle_cdecl_ret(c, __builtin_isfinite(d) ? 1u : 0u);
            return;
        }
        /* ---- 27..40. Zero-crossing in-WASM D3D9 State-Setter & Query HLE ---- */
        case HLE_D3D_SET_VS: {
            uint32_t esp = c->gpr[REG_ESP];
            if (mem_r32(c, esp + 4u) == *(const uint32_t *)(uintptr_t)(D3D9_STATE_ADDR + D3D9_OFF_ACTIVE_DEV)) {
                uint32_t v = mem_r32(c, esp + 8u);
                uint32_t *slot = (uint32_t *)(uintptr_t)(D3D9_STATE_ADDR + D3D9_OFF_VS_PTR);
                if (*slot != v) { *slot = v; d3d9_mark_dirty(D3D9_DIRTY_SHADER); }
                hle_stdcall_ret(c, 0u, 2u);
            }
            return;
        }
        case HLE_D3D_SET_PS: {
            uint32_t esp = c->gpr[REG_ESP];
            if (mem_r32(c, esp + 4u) == *(const uint32_t *)(uintptr_t)(D3D9_STATE_ADDR + D3D9_OFF_ACTIVE_DEV)) {
                uint32_t v = mem_r32(c, esp + 8u);
                uint32_t *slot = (uint32_t *)(uintptr_t)(D3D9_STATE_ADDR + D3D9_OFF_PS_PTR);
                if (*slot != v) { *slot = v; d3d9_mark_dirty(D3D9_DIRTY_SHADER); }
                hle_stdcall_ret(c, 0u, 2u);
            }
            return;
        }
        case HLE_D3D_SET_VDECL: {
            uint32_t esp = c->gpr[REG_ESP];
            if (mem_r32(c, esp + 4u) == *(const uint32_t *)(uintptr_t)(D3D9_STATE_ADDR + D3D9_OFF_ACTIVE_DEV)) {
                uint32_t v = mem_r32(c, esp + 8u);
                uint32_t *s1 = (uint32_t *)(uintptr_t)(D3D9_STATE_ADDR + D3D9_OFF_VDECL_PTR);
                uint32_t *s2 = (uint32_t *)(uintptr_t)(D3D9_STATE_ADDR + D3D9_OFF_FVF);
                if (*s1 != v || *s2 != 0u) { *s1 = v; *s2 = 0u; d3d9_mark_dirty(D3D9_DIRTY_VB_IB_DECL); }
                hle_stdcall_ret(c, 0u, 2u);
            }
            return;
        }
        case HLE_D3D_SET_FVF: {
            uint32_t esp = c->gpr[REG_ESP];
            if (mem_r32(c, esp + 4u) == *(const uint32_t *)(uintptr_t)(D3D9_STATE_ADDR + D3D9_OFF_ACTIVE_DEV)) {
                uint32_t v = mem_r32(c, esp + 8u);
                uint32_t *s1 = (uint32_t *)(uintptr_t)(D3D9_STATE_ADDR + D3D9_OFF_FVF);
                uint32_t *s2 = (uint32_t *)(uintptr_t)(D3D9_STATE_ADDR + D3D9_OFF_VDECL_PTR);
                if (*s1 != v || *s2 != 0u) { *s1 = v; *s2 = 0u; d3d9_mark_dirty(D3D9_DIRTY_VB_IB_DECL); }
                hle_stdcall_ret(c, 0u, 2u);
            }
            return;
        }
        case HLE_D3D_SET_IB: {
            uint32_t esp = c->gpr[REG_ESP];
            if (mem_r32(c, esp + 4u) == *(const uint32_t *)(uintptr_t)(D3D9_STATE_ADDR + D3D9_OFF_ACTIVE_DEV)) {
                uint32_t v = mem_r32(c, esp + 8u);
                uint32_t *slot = (uint32_t *)(uintptr_t)(D3D9_STATE_ADDR + D3D9_OFF_IB_PTR);
                if (*slot != v) { *slot = v; d3d9_mark_dirty(D3D9_DIRTY_VB_IB_DECL); }
                hle_stdcall_ret(c, 0u, 2u);
            }
            return;
        }
        case HLE_D3D_SET_STREAM: {
            uint32_t esp = c->gpr[REG_ESP];
            if (mem_r32(c, esp + 4u) == *(const uint32_t *)(uintptr_t)(D3D9_STATE_ADDR + D3D9_OFF_ACTIVE_DEV)) {
                uint32_t st = mem_r32(c, esp + 8u) & 15u;
                uint32_t *dst = (uint32_t *)(uintptr_t)(D3D9_STATE_ADDR + D3D9_OFF_STREAMS) + st * 3u;
                uint32_t vb = mem_r32(c, esp + 12u);
                uint32_t off = mem_r32(c, esp + 16u);
                uint32_t str = mem_r32(c, esp + 20u);
                if (dst[0] != vb || dst[1] != off || dst[2] != str) {
                    dst[0] = vb; dst[1] = off; dst[2] = str;
                    d3d9_mark_dirty(D3D9_DIRTY_VB_IB_DECL);
                }
                hle_stdcall_ret(c, 0u, 5u);
            }
            return;
        }
        case HLE_D3D_SET_TEX: {
            uint32_t esp = c->gpr[REG_ESP];
            if (mem_r32(c, esp + 4u) == *(const uint32_t *)(uintptr_t)(D3D9_STATE_ADDR + D3D9_OFF_ACTIVE_DEV)) {
                uint32_t stage = mem_r32(c, esp + 8u);
                if (stage < 16u) {
                    uint32_t v = mem_r32(c, esp + 12u);
                    uint32_t *slot = &((uint32_t *)(uintptr_t)(D3D9_STATE_ADDR + D3D9_OFF_TEXTURES))[stage];
                    if (*slot != v) { *slot = v; d3d9_mark_dirty(D3D9_DIRTY_TEX); }
                    hle_stdcall_ret(c, 0u, 3u);
                }
            }
            return;
        }
        case HLE_D3D_SET_RS: {
            uint32_t esp = c->gpr[REG_ESP];
            if (mem_r32(c, esp + 4u) == *(const uint32_t *)(uintptr_t)(D3D9_STATE_ADDR + D3D9_OFF_ACTIVE_DEV)) {
                uint32_t state = mem_r32(c, esp + 8u);
                if (state < 256u) {
                    uint32_t v = mem_r32(c, esp + 12u);
                    uint32_t *slot = &((uint32_t *)(uintptr_t)(D3D9_STATE_ADDR + D3D9_OFF_RS))[state];
                    if (*slot != v) {
                        *slot = v;
                        d3d9_mark_dirty((state == 15u || state == 25u) ? (D3D9_DIRTY_RS | D3D9_DIRTY_SHADER) : D3D9_DIRTY_RS);
                    }
                    hle_stdcall_ret(c, 0u, 3u);
                }
            }
            return;
        }
        case HLE_D3D_SET_SS: {
            uint32_t esp = c->gpr[REG_ESP];
            if (mem_r32(c, esp + 4u) == *(const uint32_t *)(uintptr_t)(D3D9_STATE_ADDR + D3D9_OFF_ACTIVE_DEV)) {
                uint32_t stage = mem_r32(c, esp + 8u);
                uint32_t type  = mem_r32(c, esp + 12u);
                if (stage < 16u && type < 16u) {
                    uint32_t v = mem_r32(c, esp + 16u);
                    uint32_t *slot = &((uint32_t *)(uintptr_t)(D3D9_STATE_ADDR + D3D9_OFF_SS))[(stage << 4) | type];
                    if (*slot != v) { *slot = v; d3d9_mark_dirty(D3D9_DIRTY_SS); }
                    hle_stdcall_ret(c, 0u, 4u);
                }
            }
            return;
        }
        case HLE_D3D_SET_VS_CONSTF: {
            uint32_t esp = c->gpr[REG_ESP];
            if (mem_r32(c, esp + 4u) == *(const uint32_t *)(uintptr_t)(D3D9_STATE_ADDR + D3D9_OFF_ACTIVE_DEV)) {
                uint32_t start = mem_r32(c, esp + 8u);
                uint32_t ptr   = mem_r32(c, esp + 12u);
                uint32_t cnt   = mem_r32(c, esp + 16u);
                if (start < 256u) {
                    uint32_t max_n = 256u - start;
                    uint32_t n = cnt < max_n ? cnt : max_n;
                    uint32_t bytes = n * 16u;
                    if (bytes == 0u || check_addr(c, ptr, bytes)) {
                        if (bytes > 0u) {
                            __builtin_memcpy((void *)(uintptr_t)(D3D9_STATE_ADDR + D3D9_OFF_VS_CONST_F + start * 16u),
                                             (const void *)(uintptr_t)ptr, bytes);
                            (*(uint32_t *)(uintptr_t)(D3D9_STATE_ADDR + D3D9_OFF_VS_CONST_VER))++;
                            d3d9_mark_dirty(D3D9_DIRTY_VS_CONST);
                        }
                        hle_stdcall_ret(c, 0u, 4u);
                    }
                } else {
                    hle_stdcall_ret(c, 0u, 4u);
                }
            }
            return;
        }
        case HLE_D3D_SET_PS_CONSTF: {
            uint32_t esp = c->gpr[REG_ESP];
            if (mem_r32(c, esp + 4u) == *(const uint32_t *)(uintptr_t)(D3D9_STATE_ADDR + D3D9_OFF_ACTIVE_DEV)) {
                uint32_t start = mem_r32(c, esp + 8u);
                uint32_t ptr   = mem_r32(c, esp + 12u);
                uint32_t cnt   = mem_r32(c, esp + 16u);
                if (start < 224u) {
                    uint32_t max_n = 224u - start;
                    uint32_t n = cnt < max_n ? cnt : max_n;
                    uint32_t bytes = n * 16u;
                    if (bytes == 0u || check_addr(c, ptr, bytes)) {
                        if (bytes > 0u) {
                            __builtin_memcpy((void *)(uintptr_t)(D3D9_STATE_ADDR + D3D9_OFF_PS_CONST_F + start * 16u),
                                             (const void *)(uintptr_t)ptr, bytes);
                            (*(uint32_t *)(uintptr_t)(D3D9_STATE_ADDR + D3D9_OFF_PS_CONST_VER))++;
                            d3d9_mark_dirty(D3D9_DIRTY_PS_CONST);
                        }
                        hle_stdcall_ret(c, 0u, 4u);
                    }
                } else {
                    hle_stdcall_ret(c, 0u, 4u);
                }
            }
            return;
        }
        case HLE_D3D_SET_TRANSFORM: {
            uint32_t esp = c->gpr[REG_ESP];
            if (mem_r32(c, esp + 4u) == *(const uint32_t *)(uintptr_t)(D3D9_STATE_ADDR + D3D9_OFF_ACTIVE_DEV)) {
                uint32_t type = mem_r32(c, esp + 8u);
                uint32_t ptr  = mem_r32(c, esp + 12u);
                int slot = -1;
                if (type == 2u) slot = 0;        /* D3DTS_VIEW */
                else if (type == 3u) slot = 1;   /* D3DTS_PROJECTION */
                else if (type == 256u) slot = 2; /* D3DTS_WORLD */
                else if (type >= 16u && type <= 23u) slot = (int)(3u + (type - 16u)); /* TEX0..7 */
                if (slot >= 0 && check_addr(c, ptr, 64u)) {
                    __builtin_memcpy((void *)(uintptr_t)(D3D9_STATE_ADDR + D3D9_OFF_TRANSFORMS + (uint32_t)slot * 64u),
                                     (const void *)(uintptr_t)ptr, 64);
                    *(uint32_t *)(uintptr_t)(D3D9_STATE_ADDR + D3D9_OFF_XFORM_MASK) |= (1u << (uint32_t)slot);
                    d3d9_mark_dirty(D3D9_DIRTY_MISC);
                    hle_stdcall_ret(c, 0u, 3u);
                }
            }
            return;
        }
        case HLE_D3D_QUERY_ISSUE: {
            uint32_t self = mem_r32(c, c->gpr[REG_ESP] + 4u);
            if (check_addr(c, self, 8u) && mem_r32(c, self + 4u) == 9u) return; /* OCCLUSION -> JS WebGL2 query */
            hle_stdcall_ret(c, 0u, 2u);
            return;
        }
        case HLE_D3D_QUERY_GETDATA: {
            uint32_t esp = c->gpr[REG_ESP];
            uint32_t self = mem_r32(c, esp + 4u);
            if (check_addr(c, self, 8u) && mem_r32(c, self + 4u) == 9u) return; /* OCCLUSION -> JS WebGL2 query */
            uint32_t p   = mem_r32(c, esp + 8u);
            uint32_t sz  = mem_r32(c, esp + 12u);
            if (p != 0u && sz >= 4u && check_addr(c, p, 4u)) {
                mem_w32(c, p, 1u);
            }
            hle_stdcall_ret(c, 0u, 4u);
            return;
        }
        case HLE_QPC: {
            uint32_t ptr = mem_r32(c, c->gpr[REG_ESP] + 4u);
            if (check_addr(c, ptr, 8u)) {
                double ms = js_now();
                uint64_t us = (ms > 0.0) ? (uint64_t)(ms * 1000.0) : 1ULL;
                if (us == 0ULL) us = 1ULL;
                mem_w64(c, ptr, us);
            }
            hle_stdcall_ret(c, 1u, 1u);
            return;
        }
        /* ---- 42..45. Ultra-hot 3D culling & matrix math leaf functions (52% of PC3 in-car CPU!) ---- */
        case HLE_GM_BOX_TEST_INTER: {
            /* 0x00537530: GmBoxAligned::TestInter(const GmBoxAligned &other), __thiscall, ret 4 */
            uint32_t esp = c->gpr[REG_ESP];
            uint32_t ret_eip = mem_r32(c, esp);
            uint32_t a = c->gpr[REG_ECX];
            uint32_t b = mem_r32(c, esp + 4u);
            if (!check_addr(c, a, 24u) || !check_addr(c, b, 24u)) return;
            float fa[6], fb[6];
            __builtin_memcpy(fa, (const void *)tmnf_guest_ptr(a), 24);
            __builtin_memcpy(fb, (const void *)tmnf_guest_ptr(b), 24);
            uint32_t res = 0u;
            if ((fb[5] + fa[5]) >= __builtin_fabsf(fb[2] - fa[2]) &&
                (fb[4] + fa[4]) >= __builtin_fabsf(fb[1] - fa[1]) &&
                (fb[3] + fa[3]) >= __builtin_fabsf(fb[0] - fa[0])) {
                res = 1u;
            }
            c->gpr[REG_EAX] = res;
            c->gpr[REG_ESP] = esp + 8u;
            c->eip = ret_eip;
            return;
        }
        case HLE_GM_BOX_SET_MINMAX: {
            /* 0x0052c600: GmBoxAligned::SetMinMax(const GmVec3 &min, const GmVec3 &max), __thiscall, ret 8 */
            uint32_t esp = c->gpr[REG_ESP];
            uint32_t ret_eip = mem_r32(c, esp);
            uint32_t dst = c->gpr[REG_ECX];
            uint32_t pmin = mem_r32(c, esp + 4u);
            uint32_t pmax = mem_r32(c, esp + 8u);
            if (!check_addr(c, dst, 24u) || !check_addr(c, pmin, 12u) || !check_addr(c, pmax, 12u)) return;
            float mn[3], mx[3], out[6];
            __builtin_memcpy(mn, (const void *)tmnf_guest_ptr(pmin), 12);
            __builtin_memcpy(mx, (const void *)tmnf_guest_ptr(pmax), 12);
            out[0] = (mn[0] + mx[0]) * 0.5f;
            out[1] = (mn[1] + mx[1]) * 0.5f;
            out[2] = (mn[2] + mx[2]) * 0.5f;
            out[3] = (mx[0] - mn[0]) * 0.5f;
            out[4] = (mx[1] - mn[1]) * 0.5f;
            out[5] = (mx[2] - mn[2]) * 0.5f;
            __builtin_memcpy((void *)tmnf_guest_ptr(dst), out, 24);
            c->gpr[REG_ESP] = esp + 12u;
            c->eip = ret_eip;
            return;
        }
        case HLE_GM_ISO4_SET_MULT: {
            /* 0x008e2750: GmIso4::SetMult(const GmIso4 &b, const GmIso4 &a), __thiscall, ret 8 (out = a * b) */
            uint32_t esp = c->gpr[REG_ESP];
            uint32_t ret_eip = mem_r32(c, esp);
            uint32_t dst = c->gpr[REG_ECX];
            uint32_t pb  = mem_r32(c, esp + 4u);
            uint32_t pa  = mem_r32(c, esp + 8u);
            if (!check_addr(c, dst, 48u) || !check_addr(c, pb, 48u) || !check_addr(c, pa, 48u)) return;
            float a[12], b[12], o[12];
            __builtin_memcpy(a, (const void *)tmnf_guest_ptr(pa), 48);
            __builtin_memcpy(b, (const void *)tmnf_guest_ptr(pb), 48);
            o[0]  = a[0]*b[0] + a[1]*b[3] + a[2]*b[6];
            o[1]  = a[0]*b[1] + a[1]*b[4] + a[2]*b[7];
            o[2]  = a[0]*b[2] + a[1]*b[5] + a[2]*b[8];
            o[3]  = a[3]*b[0] + a[4]*b[3] + a[5]*b[6];
            o[4]  = a[3]*b[1] + a[4]*b[4] + a[5]*b[7];
            o[5]  = a[3]*b[2] + a[4]*b[5] + a[5]*b[8];
            o[6]  = a[6]*b[0] + a[7]*b[3] + a[8]*b[6];
            o[7]  = a[6]*b[1] + a[7]*b[4] + a[8]*b[7];
            o[8]  = a[6]*b[2] + a[7]*b[5] + a[8]*b[8];
            o[9]  = a[0]*b[9] + a[1]*b[10] + a[2]*b[11] + a[9];
            o[10] = a[3]*b[9] + a[4]*b[10] + a[5]*b[11] + a[10];
            o[11] = a[6]*b[9] + a[7]*b[10] + a[8]*b[11] + a[11];
            __builtin_memcpy((void *)tmnf_guest_ptr(dst), o, 48);
            c->gpr[REG_ESP] = esp + 12u;
            c->eip = ret_eip;
            return;
        }
        case HLE_GM_VEC3_SET_MULT: {
            /* 0x004574a0: GmVec3::SetMult(const GmVec3 &v, const GmMat3 &m), __thiscall, ret 8 */
            uint32_t esp = c->gpr[REG_ESP];
            uint32_t ret_eip = mem_r32(c, esp);
            uint32_t dst = c->gpr[REG_ECX];
            uint32_t pv  = mem_r32(c, esp + 4u);
            uint32_t pm  = mem_r32(c, esp + 8u);
            if (!check_addr(c, dst, 12u) || !check_addr(c, pv, 12u) || !check_addr(c, pm, 36u)) return;
            float v[3], m[9], o[3];
            __builtin_memcpy(v, (const void *)tmnf_guest_ptr(pv), 12);
            __builtin_memcpy(m, (const void *)tmnf_guest_ptr(pm), 36);
            o[0] = m[0]*v[0] + m[1]*v[1] + m[2]*v[2];
            o[1] = m[3]*v[0] + m[4]*v[1] + m[5]*v[2];
            o[2] = m[6]*v[0] + m[7]*v[1] + m[8]*v[2];
            __builtin_memcpy((void *)tmnf_guest_ptr(dst), o, 12);
            c->gpr[REG_ESP] = esp + 12u;
            c->eip = ret_eip;
            return;
        }
        /* ---- 46. Pierre Terdiman CFastRadixSort::Sort(const float *input, uint32_t nb) (0x0090f3a0, __thiscall, ret 8) ---- */
        case HLE_RADIX_SORT_FLOAT: {
            uint32_t esp = c->gpr[REG_ESP];
            uint32_t ret_eip = mem_r32(c, esp);
            uint32_t self = c->gpr[REG_ECX];
            uint32_t in_va = mem_r32(c, esp + 4u);
            uint32_t nb = mem_r32(c, esp + 8u);
            if (!in_va || nb == 0u) {
                c->gpr[REG_EAX] = self;
                c->gpr[REG_ESP] = esp + 12u;
                c->eip = ret_eip;
                return;
            }
            if (!check_addr(c, self, 24u)) return;
            uint32_t cur_sz  = mem_r32(c, self + 0u);
            uint32_t prev_sz = mem_r32(c, self + 4u);
            uint32_t r1_va   = mem_r32(c, self + 8u);
            uint32_t r2_va   = mem_r32(c, self + 12u);
            /* Only fast-path when already allocated (nb <= cur_sz); first-time Resize falls through! */
            if (nb > cur_sz || !check_addr(c, in_va, nb * 4u) ||
                !check_addr(c, r1_va, nb * 4u) || !check_addr(c, r2_va, nb * 4u)) {
                return;
            }
            mem_w32(c, self + 16u, mem_r32(c, self + 16u) + 1u); /* mTotalCalls++ */
            uint32_t *ranks  = (uint32_t *)tmnf_guest_ptr(r1_va);
            uint32_t *ranks2 = (uint32_t *)tmnf_guest_ptr(r2_va);
            if (nb != prev_sz) {
                for (uint32_t i = 0; i < nb; i++) ranks[i] = i;
                mem_w32(c, self + 4u, nb);
            }
            const uint32_t *in_u32 = (const uint32_t *)tmnf_guest_ptr(in_va);
            const float    *in_f32 = (const float *)tmnf_guest_ptr(in_va);
            uint32_t hist[1024];
            __builtin_memset(hist, 0, sizeof(hist));
            uint32_t *h0 = hist, *h1 = hist + 256, *h2 = hist + 512, *h3 = hist + 768;
            int already_sorted = 1;
            float prev_val = in_f32[ranks[0]];
            for (uint32_t i = 0; i < nb; i++) {
                if (already_sorted) {
                    float cur_val = in_f32[ranks[i]];
                    if (cur_val < prev_val) already_sorted = 0;
                    else prev_val = cur_val;
                }
                uint32_t v = in_u32[i];
                h0[v & 0xFFu]++;
                h1[(v >> 8) & 0xFFu]++;
                h2[(v >> 16) & 0xFFu]++;
                h3[(v >> 24) & 0xFFu]++;
            }
            if (already_sorted) {
                mem_w32(c, self + 20u, mem_r32(c, self + 20u) + 1u); /* mNbHits++ */
                c->gpr[REG_EAX] = self;
                c->gpr[REG_ESP] = esp + 12u;
                c->eip = ret_eip;
                return;
            }
            uint32_t nb_neg = 0u;
            for (uint32_t i = 128u; i < 256u; i++) nb_neg += h3[i];
            uint32_t offset[256];
            for (uint32_t pass = 0u; pass < 4u; pass++) {
                uint32_t *h = hist + (pass << 8);
                uint32_t shift = pass << 3;
                uint32_t first_b = (in_u32[0] >> shift) & 0xFFu;
                if (h[first_b] == nb) {
                    if (pass == 3u && first_b >= 128u) {
                        for (uint32_t i = 0; i < nb; i++) ranks2[i] = ranks[nb - 1u - i];
                        uint32_t *tmp = ranks; ranks = ranks2; ranks2 = tmp;
                        uint32_t tv = r1_va; r1_va = r2_va; r2_va = tv;
                    }
                    continue;
                }
                if (pass < 3u) {
                    uint32_t acc = 0u;
                    for (uint32_t i = 0; i < 256u; i++) { offset[i] = acc; acc += h[i]; }
                    for (uint32_t i = 0; i < nb; i++) {
                        uint32_t idx = ranks[i];
                        uint32_t b = (in_u32[idx] >> shift) & 0xFFu;
                        ranks2[offset[b]++] = idx;
                    }
                } else {
                    /* Pass 3: IEEE-754 sign-magnitude order (negatives reversed before positives) */
                    offset[0] = nb_neg;
                    for (uint32_t i = 1u; i < 128u; i++) offset[i] = offset[i - 1u] + h[i - 1u];
                    offset[255] = 0u;
                    for (uint32_t i = 254u; i >= 128u; i--) offset[i] = offset[i + 1u] + h[i + 1u];
                    for (uint32_t i = 128u; i < 256u; i++) offset[i] += h[i];
                    for (uint32_t i = 0; i < nb; i++) {
                        uint32_t idx = ranks[i];
                        uint32_t b = in_u32[idx] >> 24;
                        if (b < 128u) ranks2[offset[b]++] = idx;
                        else          ranks2[--offset[b]] = idx;
                    }
                }
                uint32_t *tmp = ranks; ranks = ranks2; ranks2 = tmp;
                uint32_t tv = r1_va; r1_va = r2_va; r2_va = tv;
            }
            mem_w32(c, self + 8u, r1_va);
            mem_w32(c, self + 12u, r2_va);
            c->gpr[REG_EAX] = self;
            c->gpr[REG_ESP] = esp + 12u;
            c->eip = ret_eip;
            return;
        }
        /* ---- 47. GmVec4::SetMult(const GmVec4 &v, const GmMat4 &m) (0x008e5c00, __thiscall, ret 8) ---- */
        case HLE_GM_VEC4_SET_MULT: {
            uint32_t esp = c->gpr[REG_ESP];
            uint32_t ret_eip = mem_r32(c, esp);
            uint32_t dst = c->gpr[REG_ECX];
            uint32_t pv  = mem_r32(c, esp + 4u);
            uint32_t pm  = mem_r32(c, esp + 8u);
            if (!check_addr(c, dst, 16u) || !check_addr(c, pv, 16u) || !check_addr(c, pm, 64u)) return;
            float v[4], m[16], o[4];
            __builtin_memcpy(v, (const void *)tmnf_guest_ptr(pv), 16);
            __builtin_memcpy(m, (const void *)tmnf_guest_ptr(pm), 64);
            o[0] = m[0]*v[0]  + m[1]*v[1]  + m[2]*v[2]  + m[3]*v[3];
            o[1] = m[4]*v[0]  + m[5]*v[1]  + m[6]*v[2]  + m[7]*v[3];
            o[2] = m[8]*v[0]  + m[9]*v[1]  + m[10]*v[2] + m[11]*v[3];
            o[3] = m[12]*v[0] + m[13]*v[1] + m[14]*v[2] + m[15]*v[3];
            __builtin_memcpy((void *)tmnf_guest_ptr(dst), o, 16);
            c->gpr[REG_ESP] = esp + 12u;
            c->eip = ret_eip;
            return;
        }
        /* ---- 48. GmVec3::Mult(const GmIso4 &m) (0x0045bc60, __thiscall, ret 4, in-place) ---- */
        case HLE_GM_VEC3_MULT: {
            uint32_t esp = c->gpr[REG_ESP];
            uint32_t ret_eip = mem_r32(c, esp);
            uint32_t dst = c->gpr[REG_ECX];
            uint32_t pm  = mem_r32(c, esp + 4u);
            if (!check_addr(c, dst, 12u) || !check_addr(c, pm, 48u)) return;
            float v[3], m[12], o[3];
            __builtin_memcpy(v, (const void *)tmnf_guest_ptr(dst), 12);
            __builtin_memcpy(m, (const void *)tmnf_guest_ptr(pm), 48);
            o[0] = m[0]*v[0] + m[1]*v[1] + m[2]*v[2] + m[9];
            o[1] = m[3]*v[0] + m[4]*v[1] + m[5]*v[2] + m[10];
            o[2] = m[6]*v[0] + m[7]*v[1] + m[8]*v[2] + m[11];
            __builtin_memcpy((void *)tmnf_guest_ptr(dst), o, 12);
            c->gpr[REG_ESP] = esp + 8u;
            c->eip = ret_eip;
            return;
        }
        /* ---- 49..52. Fast CRT x87 math helpers (__CIsqrt, __floor_default, __CIcos_default, __modf_default) ---- */
        case HLE_CRT_CISQRT: {
            double x = c->fpu_st[c->fpu_top & 7u];
            if (x >= 0.0 && __builtin_isfinite(x)) {
                c->fpu_st[c->fpu_top & 7u] = __builtin_sqrt(x);
                uint32_t esp = c->gpr[REG_ESP];
                c->eip = mem_r32(c, esp);
                c->gpr[REG_ESP] = esp + 4u;
            }
            return;
        }
        case HLE_CRT_FLOOR: {
            uint32_t esp = c->gpr[REG_ESP];
            double x = mem_rf64(c, esp + 4u);
            if (__builtin_isfinite(x)) {
                c->fpu_top = (c->fpu_top - 1u) & 7u;
                c->fpu_st[c->fpu_top] = __builtin_floor(x);
                c->eip = mem_r32(c, esp);
                c->gpr[REG_ESP] = esp + 4u;
            }
            return;
        }
        case HLE_CRT_CICOS: {
            double x = c->fpu_st[c->fpu_top & 7u];
            if (__builtin_isfinite(x)) {
                c->fpu_st[c->fpu_top & 7u] = wasm_cos(x);
                uint32_t esp = c->gpr[REG_ESP];
                c->eip = mem_r32(c, esp);
                c->gpr[REG_ESP] = esp + 4u;
            }
            return;
        }
        case HLE_CRT_CISIN: {
            double x = c->fpu_st[c->fpu_top & 7u];
            if (__builtin_isfinite(x)) {
                c->fpu_st[c->fpu_top & 7u] = wasm_sin(x);
                uint32_t esp = c->gpr[REG_ESP];
                c->eip = mem_r32(c, esp);
                c->gpr[REG_ESP] = esp + 4u;
            }
            return;
        }
        case HLE_CRT_MODF: {
            uint32_t esp = c->gpr[REG_ESP];
            double x = mem_rf64(c, esp + 4u);
            uint32_t iptr = mem_r32(c, esp + 12u);
            if (__builtin_isfinite(x) && check_addr(c, iptr, 8u)) {
                double ip = __builtin_trunc(x);
                mem_wf64(c, iptr, ip);
                c->fpu_top = (c->fpu_top - 1u) & 7u;
                c->fpu_st[c->fpu_top] = x - ip;
                c->eip = mem_r32(c, esp);
                c->gpr[REG_ESP] = esp + 4u;
            }
            return;
        }
        /* ---- 53..64. Zero-crossing VB Lock/Unlock, D3D9 ConstI/B/TSS/Viewport, Surface Ref, Tick ---- */
        case HLE_VB_LOCK: {
            uint32_t esp = c->gpr[REG_ESP];
            uint32_t obj = mem_r32(c, esp + 4u);
            if (check_addr(c, obj, 28u) && *(const uint32_t *)(uintptr_t)(obj + 4u) == VB_MAGIC_FAST) {
                uint32_t off  = mem_r32(c, esp + 8u);
                uint32_t size = mem_r32(c, esp + 12u);
                uint32_t out  = mem_r32(c, esp + 16u);
                uint32_t buf  = *(const uint32_t *)(uintptr_t)(obj + 8u);
                uint32_t len  = *(const uint32_t *)(uintptr_t)(obj + 12u);
                uint32_t rem  = (off < len) ? (len - off) : 0u;
                uint32_t sz   = (size == 0u || size > rem) ? rem : size;
                uint32_t *pmin = (uint32_t *)(uintptr_t)(obj + 20u);
                uint32_t *pmax = (uint32_t *)(uintptr_t)(obj + 24u);
                if (off < *pmin) *pmin = off;
                if (off + sz > *pmax) *pmax = off + sz;
                if (check_addr(c, out, 4u)) mem_w32(c, out, buf + off);
                hle_stdcall_ret(c, 0u, 5u);
            }
            return;
        }
        case HLE_VB_UNLOCK: {
            uint32_t esp = c->gpr[REG_ESP];
            uint32_t obj = mem_r32(c, esp + 4u);
            if (check_addr(c, obj, 28u) && *(const uint32_t *)(uintptr_t)(obj + 4u) == VB_MAGIC_FAST) {
                *(uint32_t *)(uintptr_t)(obj + 16u) = 1u; /* dirtyFlag */
                hle_stdcall_ret(c, 0u, 1u);
            }
            return;
        }
        case HLE_D3D_SET_VS_CONSTI: {
            uint32_t esp = c->gpr[REG_ESP];
            if (mem_r32(c, esp + 4u) == *(const uint32_t *)(uintptr_t)(D3D9_STATE_ADDR + D3D9_OFF_ACTIVE_DEV)) {
                uint32_t start = mem_r32(c, esp + 8u);
                uint32_t ptr   = mem_r32(c, esp + 12u);
                uint32_t cnt   = mem_r32(c, esp + 16u);
                if (start < 16u) {
                    uint32_t n = (start + cnt <= 16u) ? cnt : (16u - start);
                    uint32_t bytes = n * 16u;
                    if (bytes == 0u || check_addr(c, ptr, bytes)) {
                        if (bytes > 0u) {
                            __builtin_memcpy((void *)(uintptr_t)(D3D9_STATE_ADDR + D3D9_OFF_VS_CONST_I + start * 16u),
                                             (const void *)(uintptr_t)ptr, bytes);
                            (*(uint32_t *)(uintptr_t)(D3D9_STATE_ADDR + D3D9_OFF_VS_CONSTI_VER))++;
                            d3d9_mark_dirty(D3D9_DIRTY_MISC);
                        }
                        hle_stdcall_ret(c, 0u, 4u);
                    }
                } else {
                    hle_stdcall_ret(c, 0u, 4u);
                }
            }
            return;
        }
        case HLE_D3D_SET_VS_CONSTB: {
            uint32_t esp = c->gpr[REG_ESP];
            if (mem_r32(c, esp + 4u) == *(const uint32_t *)(uintptr_t)(D3D9_STATE_ADDR + D3D9_OFF_ACTIVE_DEV)) {
                uint32_t start = mem_r32(c, esp + 8u);
                uint32_t ptr   = mem_r32(c, esp + 12u);
                uint32_t cnt   = mem_r32(c, esp + 16u);
                if (start < 16u) {
                    uint32_t n = (start + cnt <= 16u) ? cnt : (16u - start);
                    if (n == 0u || check_addr(c, ptr, n * 4u)) {
                        int32_t *dst = (int32_t *)(uintptr_t)(D3D9_STATE_ADDR + D3D9_OFF_VS_CONST_B);
                        for (uint32_t i = 0; i < n; i++) dst[start + i] = mem_r32(c, ptr + i * 4u) ? 1 : 0;
                        if (n > 0u) {
                            (*(uint32_t *)(uintptr_t)(D3D9_STATE_ADDR + D3D9_OFF_VS_CONSTB_VER))++;
                            d3d9_mark_dirty(D3D9_DIRTY_MISC);
                        }
                        hle_stdcall_ret(c, 0u, 4u);
                    }
                } else {
                    hle_stdcall_ret(c, 0u, 4u);
                }
            }
            return;
        }
        case HLE_D3D_SET_PS_CONSTB: {
            uint32_t esp = c->gpr[REG_ESP];
            if (mem_r32(c, esp + 4u) == *(const uint32_t *)(uintptr_t)(D3D9_STATE_ADDR + D3D9_OFF_ACTIVE_DEV)) {
                uint32_t start = mem_r32(c, esp + 8u);
                uint32_t ptr   = mem_r32(c, esp + 12u);
                uint32_t cnt   = mem_r32(c, esp + 16u);
                if (start < 16u) {
                    uint32_t n = (start + cnt <= 16u) ? cnt : (16u - start);
                    if (n == 0u || check_addr(c, ptr, n * 4u)) {
                        int32_t *dst = (int32_t *)(uintptr_t)(D3D9_STATE_ADDR + D3D9_OFF_PS_CONST_B);
                        for (uint32_t i = 0; i < n; i++) dst[start + i] = mem_r32(c, ptr + i * 4u) ? 1 : 0;
                        if (n > 0u) {
                            (*(uint32_t *)(uintptr_t)(D3D9_STATE_ADDR + D3D9_OFF_PS_CONSTB_VER))++;
                            d3d9_mark_dirty(D3D9_DIRTY_MISC);
                        }
                        hle_stdcall_ret(c, 0u, 4u);
                    }
                } else {
                    hle_stdcall_ret(c, 0u, 4u);
                }
            }
            return;
        }
        case HLE_D3D_SET_TSS: {
            uint32_t esp = c->gpr[REG_ESP];
            if (mem_r32(c, esp + 4u) == *(const uint32_t *)(uintptr_t)(D3D9_STATE_ADDR + D3D9_OFF_ACTIVE_DEV)) {
                uint32_t stage = mem_r32(c, esp + 8u);
                uint32_t type  = mem_r32(c, esp + 12u);
                if (stage < 8u && type < 32u) {
                    ((uint32_t *)(uintptr_t)(D3D9_STATE_ADDR + D3D9_OFF_TSS))[(stage << 5) | type] = mem_r32(c, esp + 16u);
                    d3d9_mark_dirty(D3D9_DIRTY_MISC | D3D9_DIRTY_SHADER);
                    hle_stdcall_ret(c, 0u, 4u);
                }
            }
            return;
        }
        case HLE_D3D_SET_VIEWPORT: {
            uint32_t esp = c->gpr[REG_ESP];
            if (mem_r32(c, esp + 4u) == *(const uint32_t *)(uintptr_t)(D3D9_STATE_ADDR + D3D9_OFF_ACTIVE_DEV)) {
                uint32_t ptr = mem_r32(c, esp + 8u);
                if (check_addr(c, ptr, 24u)) {
                    __builtin_memcpy((void *)(uintptr_t)(D3D9_STATE_ADDR + D3D9_OFF_VIEWPORT),
                                     (const void *)(uintptr_t)ptr, 24);
                    (*(uint32_t *)(uintptr_t)(D3D9_STATE_ADDR + D3D9_OFF_VP_VER))++;
                    d3d9_mark_dirty(D3D9_DIRTY_VP_RT);
                    hle_stdcall_ret(c, 0u, 2u);
                }
            }
            return;
        }
        case HLE_STDCALL2_ZERO:
            hle_stdcall_ret(c, 0u, 2u);
            return;
        case HLE_STDCALL3_ZERO:
            hle_stdcall_ret(c, 0u, 3u);
            return;
        case HLE_GET_TICK_MS: {
            double ms = js_now();
            uint32_t t = (ms > 0.0) ? (uint32_t)ms : 0u;
            hle_stdcall_ret(c, t, 0u);
            return;
        }
        case HLE_SURF_ADDREF: {
            uint32_t esp = c->gpr[REG_ESP];
            uint32_t obj = mem_r32(c, esp + 4u);
            if (check_addr(c, obj, 12u) && *(const uint32_t *)(uintptr_t)(obj + 4u) == SURF_MAGIC_FAST) {
                uint32_t *rc = (uint32_t *)(uintptr_t)(obj + 8u);
                uint32_t nv = ++(*rc);
                hle_stdcall_ret(c, nv, 1u);
            }
            return;
        }
        case HLE_SURF_RELEASE: {
            uint32_t esp = c->gpr[REG_ESP];
            uint32_t obj = mem_r32(c, esp + 4u);
            if (check_addr(c, obj, 12u) && *(const uint32_t *)(uintptr_t)(obj + 4u) == SURF_MAGIC_FAST) {
                uint32_t *rc = (uint32_t *)(uintptr_t)(obj + 8u);
                uint32_t nv = (*rc > 0u) ? --(*rc) : 0u;
                hle_stdcall_ret(c, nv, 1u);
            }
            return;
        }
        /* ---- 66. CLoadGeomDynaSpriteGen<0,0,1,0,0,0>::LoadSprite (0x009778f0, __thiscall, ret 4) ---- */
        case HLE_LOAD_SPRITE_GEN: {
            uint32_t esp = c->gpr[REG_ESP];
            uint32_t ret_eip = mem_r32(c, esp);
            uint32_t self = c->gpr[REG_ECX];
            uint32_t pv = mem_r32(c, esp + 4u);
            if (!check_addr(c, self, 0x68u) || !check_addr(c, pv, 40u)) return;
            uint32_t out_va = mem_r32(c, self + 0x60u);
            uint32_t uv_arr = mem_r32(c, self + 0x64u);
            if (!check_addr(c, out_va, 96u) || !check_addr(c, uv_arr, 8u)) return;
            uint32_t uv_cnt  = mem_r32(c, uv_arr + 0u);
            uint32_t uv_data = mem_r32(c, uv_arr + 4u);
            uint32_t uv_idx  = mem_r32(c, pv + 0x10u);
            if (uv_idx >= uv_cnt) uv_idx = 0u;
            uint32_t uv_ptr = uv_data + uv_idx * 16u;
            if (!check_addr(c, uv_ptr, 16u)) return;

            float v[10], basis[6], uv[4];
            __builtin_memcpy(v, (const void *)tmnf_guest_ptr(pv), 40);
            __builtin_memcpy(basis, (const void *)tmnf_guest_ptr(self + 8u), 24);
            __builtin_memcpy(uv, (const void *)tmnf_guest_ptr(uv_ptr), 16);

            /* Pack D3DCOLOR exactly matching fistp word [r,g,b,a]*255 + (d2<<8)|d1 */
            int16_t ri = (int16_t)__builtin_rint((double)v[6] * 255.0);
            int16_t gi = (int16_t)__builtin_rint((double)v[7] * 255.0);
            int16_t bi = (int16_t)__builtin_rint((double)v[8] * 255.0);
            int16_t ai = (int16_t)__builtin_rint((double)v[9] * 255.0);
            uint32_t d1 = ((uint32_t)(uint16_t)ri << 16) | (uint32_t)(uint16_t)bi;
            uint32_t d2 = ((uint32_t)(uint16_t)ai << 16) | (uint32_t)(uint16_t)gi;
            uint32_t col = d1 | (d2 << 8);

            float sx = v[3];
            float sy = sx * v[5];
            float ax0 = basis[0] * sx, ax1 = basis[1] * sx, ax2 = basis[2] * sx;
            float ay0 = basis[3] * sy, ay1 = basis[4] * sy, ay2 = basis[5] * sy;
            float px = v[0], py = v[1], pz = v[2];

            struct { float x, y, z; uint32_t c; float u, v; } q[4];
            /* v0: pos - ax + ay, (u0, v0) */
            q[0].x = (px - ax0) + ay0; q[0].y = (py - ax1) + ay1; q[0].z = (pz - ax2) + ay2; q[0].c = col; q[0].u = uv[0]; q[0].v = uv[1];
            /* v1: pos - ax - ay, (u1, v0) */
            q[1].x = (px - ax0) - ay0; q[1].y = (py - ax1) - ay1; q[1].z = (pz - ax2) - ay2; q[1].c = col; q[1].u = uv[2]; q[1].v = uv[1];
            /* v2: pos + ax + ay, (u0, v1) */
            q[2].x = (px + ax0) + ay0; q[2].y = (py + ax1) + ay1; q[2].z = (pz + ax2) + ay2; q[2].c = col; q[2].u = uv[0]; q[2].v = uv[3];
            /* v3: pos + ax - ay, (u1, v1) */
            q[3].x = (px + ax0) - ay0; q[3].y = (py + ax1) - ay1; q[3].z = (pz + ax2) - ay2; q[3].c = col; q[3].u = uv[2]; q[3].v = uv[3];

            __builtin_memcpy((void *)tmnf_guest_ptr(out_va), q, 96);
            mem_w32(c, self + 0x60u, out_va + 96u);
            c->gpr[REG_ESP] = esp + 8u;
            c->eip = ret_eip;
            return;
        }
        /* ---- 67. GmIso4::NUScaleSetInverse(const GmIso4 &src) (0x008e2640, __thiscall, ret 4) ---- */
        case HLE_GM_ISO4_NUSCALE_INV: {
            uint32_t esp = c->gpr[REG_ESP];
            uint32_t ret_eip = mem_r32(c, esp);
            uint32_t dst = c->gpr[REG_ECX];
            uint32_t src = mem_r32(c, esp + 4u);
            if (!check_addr(c, dst, 48u) || !check_addr(c, src, 48u)) return;
            float s[12], o[12];
            __builtin_memcpy(s, (const void *)tmnf_guest_ptr(src), 48);
            float m0 = s[0], m1 = s[3], m2 = s[6];
            float m3 = s[1], m4 = s[4], m5 = s[7];
            float m6 = s[2], m7 = s[5], m8 = s[8];
            float i0 = 1.0f / (m0*m0 + m1*m1 + m2*m2);
            float i1 = 1.0f / (m3*m3 + m4*m4 + m5*m5);
            float i2 = 1.0f / (m6*m6 + m7*m7 + m8*m8);
            o[0] = m0 * i0; o[1] = m1 * i0; o[2] = m2 * i0;
            o[3] = m3 * i1; o[4] = m4 * i1; o[5] = m5 * i1;
            o[6] = m6 * i2; o[7] = m7 * i2; o[8] = m8 * i2;
            float nx = -s[9], ny = -s[10], nz = -s[11];
            o[9]  = o[0]*nx + o[1]*ny + o[2]*nz;
            o[10] = o[3]*nx + o[4]*ny + o[5]*nz;
            o[11] = o[6]*nx + o[7]*ny + o[8]*nz;
            __builtin_memcpy((void *)tmnf_guest_ptr(dst), o, 48);
            c->gpr[REG_ESP] = esp + 8u;
            c->eip = ret_eip;
            return;
        }
        /* ---- 68. GmFrustum::TestInter(const GmBoxAligned &box, uint32_t ignoreNear) (0x008dfe20, __thiscall, ret 8) ---- */
        case HLE_GM_FRUSTUM_TEST_INTER: {
            uint32_t esp = c->gpr[REG_ESP];
            uint32_t ret_eip = mem_r32(c, esp);
            uint32_t pf = c->gpr[REG_ECX];
            uint32_t pb = mem_r32(c, esp + 4u);
            uint32_t ign = mem_r32(c, esp + 8u);
            if (!check_addr(c, pf, 28u) || !check_addr(c, pb, 24u)) return;
            uint32_t fu[7];
            float ff[7], b[6];
            __builtin_memcpy(fu, (const void *)tmnf_guest_ptr(pf), 28);
            __builtin_memcpy(ff, fu, 28);
            __builtin_memcpy(b, (const void *)tmnf_guest_ptr(pb), 24);
            uint32_t res = 0u;
            if (fu[0] != 0u) {
                if ((b[5] + ff[6]) >= __builtin_fabsf(b[2] - ff[3]) &&
                    (b[4] + ff[5]) >= __builtin_fabsf(b[1] - ff[2]) &&
                    (b[3] + ff[4]) >= __builtin_fabsf(b[0] - ff[1])) {
                    res = 1u;
                }
            } else {
                float zmax = b[2] + b[5];
                if (!(ff[3] > zmax)) {
                    float zmin = b[2] - b[5];
                    if (ign != 0u || !(ff[6] < zmin)) {
                        float zp[2] = { zmin, zmax };
                        float r0 = zp[fu[1] >> 31] * ff[1];
                        float r1 = zp[fu[2] >> 31] * ff[2];
                        float r2 = zp[(~fu[4]) >> 31] * ff[4];
                        float r3 = zp[(~fu[5]) >> 31] * ff[5];
                        float b0 = b[0] - b[3], b1 = b[1] - b[4];
                        float b2 = b[0] + b[3], b3 = b[1] + b[4];
                        if ((b0 <= r2) && (b2 >= r0) && (b1 <= r3) && (b3 >= r1)) {
                            res = 1u;
                        }
                    }
                }
            }
            c->gpr[REG_EAX] = res;
            c->gpr[REG_ESP] = esp + 12u;
            c->eip = ret_eip;
            return;
        }
        /* ---- 69. GmFrustumLocated::TestInter(const GmBoxAligned &box, const GmIso4 &iso) (0x008f4650, __thiscall, ret 8) ---- */
        case HLE_GM_FRUSTUM_LOCATED_TEST_INTER: {
            uint32_t esp = c->gpr[REG_ESP];
            uint32_t ret_eip = mem_r32(c, esp);
            uint32_t self = c->gpr[REG_ECX];
            uint32_t pb = mem_r32(c, esp + 4u);
            uint32_t pi = mem_r32(c, esp + 8u);
            if (!check_addr(c, self, 0x7Cu) || !check_addr(c, pb, 24u) || !check_addr(c, pi, 48u)) return;
            uint32_t fu[7];
            float ff[7], a[12], bi[12], iso[12], box[6], b[6];
            __builtin_memcpy(fu, (const void *)tmnf_guest_ptr(self), 28);
            __builtin_memcpy(ff, fu, 28);
            __builtin_memcpy(a, (const void *)tmnf_guest_ptr(self + 0x4Cu), 48);
            __builtin_memcpy(bi, (const void *)tmnf_guest_ptr(pi), 48);
            __builtin_memcpy(box, (const void *)tmnf_guest_ptr(pb), 24);
            iso[0]  = a[0]*bi[0] + a[1]*bi[3] + a[2]*bi[6];
            iso[1]  = a[0]*bi[1] + a[1]*bi[4] + a[2]*bi[7];
            iso[2]  = a[0]*bi[2] + a[1]*bi[5] + a[2]*bi[8];
            iso[3]  = a[3]*bi[0] + a[4]*bi[3] + a[5]*bi[6];
            iso[4]  = a[3]*bi[1] + a[4]*bi[4] + a[5]*bi[7];
            iso[5]  = a[3]*bi[2] + a[4]*bi[5] + a[5]*bi[8];
            iso[6]  = a[6]*bi[0] + a[7]*bi[3] + a[8]*bi[6];
            iso[7]  = a[6]*bi[1] + a[7]*bi[4] + a[8]*bi[7];
            iso[8]  = a[6]*bi[2] + a[7]*bi[5] + a[8]*bi[8];
            iso[9]  = a[0]*bi[9] + a[1]*bi[10] + a[2]*bi[11] + a[9];
            iso[10] = a[3]*bi[9] + a[4]*bi[10] + a[5]*bi[11] + a[10];
            iso[11] = a[6]*bi[9] + a[7]*bi[10] + a[8]*bi[11] + a[11];
            b[0] = iso[0]*box[0] + iso[1]*box[1] + iso[2]*box[2] + iso[9];
            b[1] = iso[3]*box[0] + iso[4]*box[1] + iso[5]*box[2] + iso[10];
            b[2] = iso[6]*box[0] + iso[7]*box[1] + iso[8]*box[2] + iso[11];
            b[3] = __builtin_fabsf(iso[0])*box[3] + __builtin_fabsf(iso[1])*box[4] + __builtin_fabsf(iso[2])*box[5];
            b[4] = __builtin_fabsf(iso[3])*box[3] + __builtin_fabsf(iso[4])*box[4] + __builtin_fabsf(iso[5])*box[5];
            b[5] = __builtin_fabsf(iso[6])*box[3] + __builtin_fabsf(iso[7])*box[4] + __builtin_fabsf(iso[8])*box[5];
            uint32_t res = 0u;
            if (fu[0] != 0u) {
                if ((b[5] + ff[6]) >= __builtin_fabsf(b[2] - ff[3]) &&
                    (b[4] + ff[5]) >= __builtin_fabsf(b[1] - ff[2]) &&
                    (b[3] + ff[4]) >= __builtin_fabsf(b[0] - ff[1])) {
                    res = 1u;
                }
            } else {
                float zmax = b[2] + b[5];
                if (!(ff[3] > zmax)) {
                    float zmin = b[2] - b[5];
                    float zp[2] = { zmin, zmax };
                    float r0 = zp[fu[1] >> 31] * ff[1];
                    float r1 = zp[fu[2] >> 31] * ff[2];
                    float r2 = zp[(~fu[4]) >> 31] * ff[4];
                    float r3 = zp[(~fu[5]) >> 31] * ff[5];
                    float b0 = b[0] - b[3], b1 = b[1] - b[4];
                    float b2 = b[0] + b[3], b3 = b[1] + b[4];
                    if ((b0 <= r2) && (b2 >= r0) && (b1 <= r3) && (b3 >= r1)) {
                        res = 1u;
                    }
                }
            }
            c->gpr[REG_EAX] = res;
            c->gpr[REG_ESP] = esp + 12u;
            c->eip = ret_eip;
            return;
        }
        /* ---- 70. CDx9StateBlock::SetShaderConstantF (0x0096a6c0, __cdecl, guarded: falls through on Resize) ---- */
        case HLE_STATEBLOCK_SET_CONSTF: {
            uint32_t esp = c->gpr[REG_ESP];
            uint32_t ret_eip = mem_r32(c, esp);
            uint32_t pipe  = mem_r32(c, esp + 4u);
            uint32_t start = mem_r32(c, esp + 8u);
            uint32_t src   = mem_r32(c, esp + 12u);
            uint32_t cnt   = mem_r32(c, esp + 16u);
            if (pipe > 1u) return;
            uint32_t arr_va = 0x00d77054u + pipe * 12u;
            uint32_t cap = mem_r32(c, arr_va);
            uint32_t data = mem_r32(c, arr_va + 4u);
            if (start + cnt > cap) return; /* fall through to Resize */
            if (cnt == 0u) {
                c->gpr[REG_ESP] = esp + 4u;
                c->eip = ret_eip;
                return;
            }
            uint32_t dev_ptr = mem_r32(c, 0x00d76f70u);
            if (dev_ptr != *(const uint32_t *)(uintptr_t)(D3D9_STATE_ADDR + D3D9_OFF_ACTIVE_DEV)) return;
            uint32_t bytes_all = cnt * 16u;
            if (!check_addr(c, src, bytes_all) || !check_addr(c, data + start * 16u, bytes_all)) return;
            const uint64_t *s64 = (const uint64_t *)(uintptr_t)src;
            uint64_t *d64 = (uint64_t *)(uintptr_t)(data + start * 16u);
            uint32_t first = 0u;
            while (first < cnt && d64[first * 2u] == s64[first * 2u] && d64[first * 2u + 1u] == s64[first * 2u + 1u]) {
                first++;
            }
            if (first < cnt) {
                uint32_t last = cnt - 1u;
                while (last > first && d64[last * 2u] == s64[last * 2u] && d64[last * 2u + 1u] == s64[last * 2u + 1u]) {
                    last--;
                }
                uint32_t rem = last - first + 1u;
                uint32_t reg0 = start + first;
                uint32_t nb = rem * 16u;
                __builtin_memcpy((void *)(uintptr_t)(data + reg0 * 16u), (const void *)(uintptr_t)(src + first * 16u), nb);
                uint32_t max_regs = (pipe == 0u) ? 256u : 224u;
                if (reg0 < max_regs) {
                    uint32_t n2 = (reg0 + rem <= max_regs) ? rem : (max_regs - reg0);
                    uint32_t off = (pipe == 0u) ? D3D9_OFF_VS_CONST_F : D3D9_OFF_PS_CONST_F;
                    uint32_t ver = (pipe == 0u) ? D3D9_OFF_VS_CONST_VER : D3D9_OFF_PS_CONST_VER;
                    __builtin_memcpy((void *)(uintptr_t)(D3D9_STATE_ADDR + off + reg0 * 16u),
                                     (const void *)(uintptr_t)(src + first * 16u), n2 * 16u);
                    (*(uint32_t *)(uintptr_t)(D3D9_STATE_ADDR + ver))++;
                    d3d9_mark_dirty(pipe == 0u ? D3D9_DIRTY_VS_CONST : D3D9_DIRTY_PS_CONST);
                }
            }
            c->gpr[REG_ESP] = esp + 4u;
            c->eip = ret_eip;
            return;
        }
        /* ---- 71. CVisionViewportDx9::ComputeDriverWorldMatrix (0x0095ab10, __thiscall, ret 4) ---- */
        case HLE_COMPUTE_WORLD_MAT: {
            uint32_t esp = c->gpr[REG_ESP];
            uint32_t ret_eip = mem_r32(c, esp);
            uint32_t loc = mem_r32(c, esp + 4u);
            if (!check_addr(c, loc, 0xA4u)) return;
            float s[12], d[16];
            __builtin_memcpy(s, (const void *)tmnf_guest_ptr(loc), 48);
            d[0] = s[0];  d[1] = s[3];  d[2] = s[6];   d[3] = 0.0f;
            d[4] = s[1];  d[5] = s[4];  d[6] = s[7];   d[7] = 0.0f;
            d[8] = s[2];  d[9] = s[5];  d[10] = s[8];  d[11] = 0.0f;
            d[12] = s[9]; d[13] = s[10]; d[14] = s[11]; d[15] = 1.0f;
            __builtin_memcpy((void *)tmnf_guest_ptr(loc + 0x30u), d, 64);
            uint32_t flags = (mem_r32(c, loc + 0xA0u) & ~2u) | 1u;
            mem_w32(c, loc + 0xA0u, flags);
            c->gpr[REG_EAX] = flags;
            c->gpr[REG_ESP] = esp + 8u;
            c->eip = ret_eip;
            return;
        }
        /* ---- 72. GmBoxAligned::SetMult(const GmBoxAligned &box, const GmIso4 &iso) (0x008e5230, __thiscall, ret 8) ---- */
        case HLE_GM_BOX_SET_MULT: {
            uint32_t esp = c->gpr[REG_ESP];
            uint32_t ret_eip = mem_r32(c, esp);
            uint32_t dst = c->gpr[REG_ECX];
            uint32_t pb = mem_r32(c, esp + 4u);
            uint32_t pi = mem_r32(c, esp + 8u);
            if (!check_addr(c, dst, 24u) || !check_addr(c, pb, 24u) || !check_addr(c, pi, 48u)) return;
            float box[6], iso[12], o[6];
            __builtin_memcpy(box, (const void *)tmnf_guest_ptr(pb), 24);
            __builtin_memcpy(iso, (const void *)tmnf_guest_ptr(pi), 48);
            o[0] = iso[0]*box[0] + iso[1]*box[1] + iso[2]*box[2] + iso[9];
            o[1] = iso[3]*box[0] + iso[4]*box[1] + iso[5]*box[2] + iso[10];
            o[2] = iso[6]*box[0] + iso[7]*box[1] + iso[8]*box[2] + iso[11];
            o[3] = __builtin_fabsf(iso[0])*box[3] + __builtin_fabsf(iso[1])*box[4] + __builtin_fabsf(iso[2])*box[5];
            o[4] = __builtin_fabsf(iso[3])*box[3] + __builtin_fabsf(iso[4])*box[4] + __builtin_fabsf(iso[5])*box[5];
            o[5] = __builtin_fabsf(iso[6])*box[3] + __builtin_fabsf(iso[7])*box[4] + __builtin_fabsf(iso[8])*box[5];
            __builtin_memcpy((void *)tmnf_guest_ptr(dst), o, 24);
            c->gpr[REG_ESP] = esp + 12u;
            c->eip = ret_eip;
            return;
        }
        /* ---- 73. GmBoxAligned::Include(const GmBoxAligned &other) (0x008e5610, __thiscall, ret 4) ---- */
        case HLE_GM_BOX_INCLUDE: {
            uint32_t esp = c->gpr[REG_ESP];
            uint32_t ret_eip = mem_r32(c, esp);
            uint32_t pa = c->gpr[REG_ECX];
            uint32_t pb = mem_r32(c, esp + 4u);
            if (!check_addr(c, pa, 24u) || !check_addr(c, pb, 24u)) return;
            float a[6], b[6];
            __builtin_memcpy(a, (const void *)tmnf_guest_ptr(pa), 24);
            __builtin_memcpy(b, (const void *)tmnf_guest_ptr(pb), 24);
            if (0.0f > a[3]) {
                __builtin_memcpy((void *)tmnf_guest_ptr(pa), b, 24);
            } else if (!(0.0f > b[3])) {
                float minx = (a[0] - a[3] < b[0] - b[3]) ? (a[0] - a[3]) : (b[0] - b[3]);
                float miny = (a[1] - a[4] < b[1] - b[4]) ? (a[1] - a[4]) : (b[1] - b[4]);
                float minz = (a[2] - a[5] < b[2] - b[5]) ? (a[2] - a[5]) : (b[2] - b[5]);
                float maxx = (a[0] + a[3] > b[0] + b[3]) ? (a[0] + a[3]) : (b[0] + b[3]);
                float maxy = (a[1] + a[4] > b[1] + b[4]) ? (a[1] + a[4]) : (b[1] + b[4]);
                float maxz = (a[2] + a[5] > b[2] + b[5]) ? (a[2] + a[5]) : (b[2] + b[5]);
                a[0] = (minx + maxx) * 0.5f; a[3] = (maxx - minx) * 0.5f;
                a[1] = (miny + maxy) * 0.5f; a[4] = (maxy - miny) * 0.5f;
                a[2] = (minz + maxz) * 0.5f; a[5] = (maxz - minz) * 0.5f;
                __builtin_memcpy((void *)tmnf_guest_ptr(pa), a, 24);
            }
            c->gpr[REG_ESP] = esp + 8u;
            c->eip = ret_eip;
            return;
        }
        /* ---- 74. __CIexp / __CIexp_default (0x009c26cc / 0x009c2711) ---- */
        case HLE_CRT_CIEXP: {
            double x = c->fpu_st[c->fpu_top & 7u];
            if (x > -700.0 && x < 700.0) {
                c->fpu_st[c->fpu_top & 7u] = wasm_exp(x);
                uint32_t esp = c->gpr[REG_ESP];
                c->eip = mem_r32(c, esp);
                c->gpr[REG_ESP] = esp + 4u;
            }
            return;
        }
        case HLE_PLUG_MIPMAP_LEVEL: hle_plug_mipmap_level(c); return;
        case HLE_PRECALC_LIGHTING_SPOT: hle_precalc_lighting_spot(c); return;
        case HLE_PRECALC_LIGHTING_SPOT_LOOP: hle_precalc_lighting_spot_loop(c); return;
        case HLE_FASTBUF_IDX_WCHAR:   hle_fastbuf_index(c, 1, 1u); return;
        case HLE_FASTBUF_IDX_DWORD:   hle_fastbuf_index(c, 2, 2u); return;
        case HLE_FASTBUF_IDX_GXCOLOR: hle_fastbuf_index(c, 3, 4u); return;
        case HLE_FASTBUF_FIND_MATID:  hle_fastbuf_find_matid(c); return;
        case HLE_CFASTSTRING_COMPARE: hle_cfaststring_compare(c); return;
        case HLE_SYSPACKDESC_ISNULL:  hle_syspackdesc_ischecksum_null(c); return;
        case HLE_BLOWFISH_CBC_READ:   hle_blowfish_cbc_read(c); return;
        /* 0.16.58: remaining load-window leaf getters and zlib inflate */
        case HLE_FASTBUF_GETCOUNT:    hle_fastbuf_getcount(c); return;
        case HLE_FASTBUF_IDX_SKIN:    hle_fastbuf_index_stride(c, 1, 1u); return;
        case HLE_FASTBUF_IDX_VERTEX:  hle_fastbuf_index_stride(c, 2, 0x28u); return;
        case HLE_FASTBUF_IDX_VERTEX2: hle_fastbuf_index_stride(c, 3, 0x20u); return;
        case HLE_FASTBUF_IDX_VISLOC:  hle_fastbuf_index_stride(c, 4, 0xa4u); return;
        case HLE_GETELEM_IN_CAT:      hle_get_elem_in_cat(c); return;
        case HLE_GETELEM_IN_ALL:      hle_get_elem_in_all(c); return;
        case HLE_SPARAM_FIDS_COMPARE: hle_sparam_fids_compare(c); return;
        case HLE_ZLIB_INIT2:          hle_z_inflate_init2(c); return;
        case HLE_ZLIB_INIT:           hle_z_inflate_init(c); return;
        case HLE_ZLIB_INFLATE:        hle_z_inflate(c); return;
        case HLE_ZLIB_RESET:          hle_z_inflate_reset(c); return;
        case HLE_ZLIB_END:            hle_z_inflate_end(c); return;
        default:
            /* 0.16.55: test-only handler (JIT self-test for a 0F 3F handler
             * that stops the run with its own eip, like D3D9 Present). */
            if (g_x86_test_hle && g_x86_test_hle(c, id)) return;
            c->unimpl_opcode = 0x0F3Fu;
            c->stop_reason = STOP_UNIMPL;
            return;
    }
}

#endif
