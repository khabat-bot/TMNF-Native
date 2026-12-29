#ifndef X86_CORE_H
#define X86_CORE_H

#include <stdint.h>

#define CPU_STATE_ADDR  0x00020000u
#define TEB_DEFAULT_ADDR 0x00010000u
#define THUNK_BASE_ADDR 0x01800000u
#define THUNK_END_ADDR  0x01900000u
#define THUNK_STRIDE    8u
#define D3D9_STATE_ADDR 0x01920000u

/* Stop reasons returned by x86_run() */
#define STOP_LIMIT       0
#define STOP_THUNK       1
#define STOP_UNIMPL      2
#define STOP_HLT         3
#define STOP_FAULT       4
#define STOP_INT3        5
#define STOP_RET_HOST    6
#define STOP_YIELD       7

/* Fault kinds stored in CpuState.fault_kind when STOP_FAULT fires */
#define FAULT_NONE        0u
#define FAULT_FETCH       1u  /* instruction fetch outside guest memory */
#define FAULT_DATA        2u  /* data read/write outside guest memory */
#define FAULT_DIV0        3u  /* divide by zero */

/* Special return sentinel address for host->guest calls (call_x86) */
#define HOST_RETURN_ADDR 0x019FFFF0u

/* EFLAGS bits */
#define CF_MASK 0x0001u
#define PF_MASK 0x0004u
#define AF_MASK 0x0010u
#define ZF_MASK 0x0040u
#define SF_MASK 0x0080u
#define DF_MASK 0x0400u
#define OF_MASK 0x0800u

/* Register indices matching x86 encoding */
#define REG_EAX 0
#define REG_ECX 1
#define REG_EDX 2
#define REG_EBX 3
#define REG_ESP 4
#define REG_EBP 5
#define REG_ESI 6
#define REG_EDI 7

typedef union {
    uint8_t  u8[16];
    int8_t   i8[16];
    uint16_t u16[8];
    int16_t  i16[8];
    uint32_t u32[4];
    int32_t  i32[4];
    uint64_t u64[2];
    int64_t  i64[2];
    float    f32[4];
    double   f64[2];
} XmmReg;

typedef struct {
    /* Offset 0: 8 GPRs (32 bytes) */
    uint32_t gpr[8];
    /* Offset 32 */
    uint32_t eip;
    uint32_t eflags;
    uint32_t fs_base;
    uint32_t gs_base;
    /* Offset 48 */
    uint32_t stop_reason;
    uint32_t thunk_id;
    uint32_t fault_addr;
    uint32_t unimpl_opcode;
    /* Offset 64 */
    uint64_t insn_count;
    uint64_t tsc;
    /* Offset 80: x87 FPU state */
    double   fpu_st[8];
    uint32_t fpu_top;
    uint32_t fpu_cw;
    uint32_t fpu_sw;
    uint32_t fpu_tw;
    /* Offset 160: SSE/SSE2 registers (128 bytes) */
    XmmReg   xmm[8];
    /* Offset 288: MXCSR + MMX */
    uint32_t mxcsr;
    uint32_t mem_limit;
    uint64_t mmx[8];
    /* Offset 360: Debug / trace */
    uint32_t last_eip;
    uint32_t unimpl_eip;
    uint32_t unimpl_prefix;
    uint32_t trace_enabled;
    uint32_t fault_kind;
} CpuState;

/* Optional arm64 JIT hook: return 1 when the hook executed the block and
 * updated CpuState; 0 falls back to the interpreter. */
typedef int (*TmnfJitExecuteFn)(void *context, CpuState *c, uint32_t stop_eip,
                               uint64_t stop_insn, int depth, uint16_t threshold);
typedef void (*TmnfJitClearFn)(void *context);
void x86_set_jit_hook(void *context, TmnfJitExecuteFn execute, TmnfJitClearFn clear);
void x86_get_jit_hook(void **context, TmnfJitExecuteFn *execute, TmnfJitClearFn *clear);
int x86_jit_execute_hook(CpuState *c, uint32_t stop_eip, uint64_t stop_insn, int depth, uint16_t threshold);
void x86_jit_clear_hook(void);

/* 0.16.46: helpers the arm64 JIT calls from generated blocks for instructions
 * it does not translate inline (SSE via exec_sse, and the 0F 3F HLE stubs). */
void x86_exec_hle(CpuState *c, uint8_t id);
int x86_jit_sse_step(CpuState *c, uint32_t op2, int prefix_simd, uint32_t seg);
int x86_jit_string_step(CpuState *c, uint8_t op, int op16, int rep, uint32_t seg);
int x86_jit_div_step(CpuState *c, uint8_t op, int op16, uint32_t seg);

/* 0.16.47: runtime interpreter opcode histogram (frame log diagnostics).
 * Index 0..255 is a one-byte opcode, 256+op2 is a 0x0F two-byte opcode. */
#define X86_INTERP_OP_PROFILE_SIZE 512u
void x86_interp_op_profile_snapshot(uint64_t *out);

/* 0.16.53: ComputeMipMapLevel fast HLE counters (calls, ran, declined by
 * weights, 16-bit format, bounds, other), for the frame log. */
void x86_hle_mipmap_stats(uint32_t out[6]);
/* 0.16.53: 0xD9 x87 forms the interpreter ran, indexed by ModRM byte. */
void x86_x87_d9_profile_snapshot(uint32_t *out);

/* 0.16.54: PrecalcLighting_Spot fast HLE counters (calls, ran, loop calls,
 * loop vertices, loop ran, declined), for the frame log. */
void x86_hle_plspot_stats(uint32_t out[6]);
/* 0.16.56: leaf fast-HLE counters (compare, idx_wchar, idx_dword, idx_gxcolor,
 * find, ischecksumnull) and BlowfishCBC_Read counters (calls, ran, refills,
 * bytes, declined), for the frame log. */
void x86_hle_leaf_stats(uint32_t out[6]);
void x86_hle_bcbc_stats(uint32_t out[5]);
/* 0.16.58: fid/leaf getter counters (getcount, idxskin, idxvertex, idxvertex2,
 * idxvisloc, getelemcat, getelemall, sparam_fids_compare) and zlib inflate
 * counters (calls, inits, stream ends, bytes in, bytes out, declined). */
void x86_hle_fid_stats(uint32_t out[8]);
void x86_hle_zlib_stats(uint32_t out[6]);
/* 0.16.54: the 0F 3F HLE opcode called from compiled blocks (x86_hle.h). */
int x86_jit_hle_step(CpuState *c, uint32_t id);

/* 0.16.55: test-only HLE handler for ids exec_hle_op does not know. The JIT
 * self-test sets it to check that a 0F 3F handler which stops the run with its
 * own eip (as D3D9 Present does) resumes at that eip. NULL when unused. */
extern int (*g_x86_test_hle)(CpuState *c, uint8_t id);

#endif
