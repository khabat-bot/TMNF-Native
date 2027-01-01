/* x86-32 -> arm64 block JIT for TMNF-Native.
 *
 * Implements the interpreter hook contract (x86_set_jit_hook): called at a
 * basic block entry, it looks up or compiles a native block for CpuState.eip
 * and runs it. Blocks cover the common integer instructions, call C helpers
 * for SSE, string and DIV/IDIV instructions, and end at a control transfer or
 * before any instruction the JIT does not translate (rare opcodes). The
 * interpreter runs those instructions and the next branch/call re-enters the
 * JIT.
 *
 * Register use inside generated code:
 *   x19  CpuState *c            x20  guest memory base
 *   x21  JitTables *            x22..x28 = EAX ECX EDX EBX ESP EBP ESI (w regs)
 *   guest EDI lives in CpuState.gpr[7] and is loaded/stored on use
 *   w9..w18 temporaries; w17 is the memory address temp, w18 is scratch
 *   helper calls spill/reload the cached guest GPRs and preserve x19..x28
 *
 * Every exit stores the guest eip (and cached GPRs), adds the executed guest
 * instruction count to insn_count (and 4 per instruction to tsc), and returns
 * an exit code in w0 to the C dispatcher. The dispatcher applies interpreter
 * semantics for that exit (fault reporting, cache flush) and chains the next
 * block while the budget and stop conditions allow.
 *
 * All code is exact against the interpreter in x86_core.c. The generated code
 * is never entered when executable memory is unavailable (for example on an
 * iOS build without a JIT entitlement): the interpreter runs unchanged.
 */

#include "x86_jit_arm64.h"
#include "x86_mem.h"


#if !defined(X86_JIT_HOST_FREESTANDING)
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
int tmnf_core_init(uint8_t *memory, uint32_t size);
#endif
#include <stddef.h>

#ifndef X86_JIT_HOST_FREESTANDING
/* Test progress to stdout so the CI test log shows the last step before a
 * crash or hang; the app itself never calls the self-test. */
static void jit_test_logf(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vprintf(fmt, ap);
    va_end(ap);
    printf("\n");
    fflush(stdout);
}
#else
#define jit_test_logf(...) ((void)0)
#endif

#if defined(__aarch64__) || defined(__arm64__) || defined(X86_JIT_HOST_FREESTANDING)
#define X86_JIT_ARM64 1
#else
#define X86_JIT_ARM64 0
#endif

#if X86_JIT_ARM64

void x86_init(uint32_t mem_limit);
uint32_t x86_run(uint32_t max_steps);
extern int js_dispatch_thunk(void);
#ifndef X86_JIT_HOST_FREESTANDING
extern int tmnf_win32_try_fast_thunk(void *cpu, uint32_t thunk_id);
#endif


/* ---------------------------------------------------------------- offsets */
#define OFF_GPR(r)    ((uint32_t)(offsetof(CpuState, gpr) + (size_t)(r) * 4u))
#define OFF_EDI       OFF_GPR(7)
#define OFF_EIP       ((uint32_t)offsetof(CpuState, eip))
#define OFF_EFLAGS    ((uint32_t)offsetof(CpuState, eflags))
#define OFF_FSBASE    ((uint32_t)offsetof(CpuState, fs_base))
#define OFF_GSBASE    ((uint32_t)offsetof(CpuState, gs_base))
#define OFF_STOP      ((uint32_t)offsetof(CpuState, stop_reason))
#define OFF_FAULTADR  ((uint32_t)offsetof(CpuState, fault_addr))
#define OFF_INSNS     ((uint32_t)offsetof(CpuState, insn_count))
#define OFF_TSC       ((uint32_t)offsetof(CpuState, tsc))
#define OFF_XMM(r)    ((uint32_t)(offsetof(CpuState, xmm) + (size_t)(r) * 16u))

/* exit codes returned in w0 */
#define JEXIT_FALLTHROUGH 1u  /* eip set; dispatcher chains or returns to interpreter */
#define JEXIT_FAULT       2u  /* data fault: fault_addr set, eip at faulting instruction */
#define JEXIT_INVALIDATE  3u  /* a store hit a translated page: flush cache */

/* cached guest registers (arm64 w-register numbers; guest REG_* indices are
 * 0..7 from x86_core.h) */
#define JREG_EAX 22
#define JREG_ECX 23
#define JREG_EDX 24
#define JREG_EBX 25
#define JREG_ESP 26
#define JREG_EBP 27
#define JREG_ESI 28

/* temporary register assignments */
#define TBASE 8   /* scratch byte/word temps */
#define TADDR 17  /* memory effective address / fault address */
/* NOTE: x18 (the old TSCR) is the reserved platform register on Apple arm64
 * and must never be touched by emitted code; use memory/other temps instead. */

#define C_REGS 19
#define C_BASE 20
#define C_TAB  21

static const int kGuestReg[8] = { JREG_EAX, JREG_ECX, JREG_EDX, JREG_EBX,
                                  JREG_ESP, JREG_EBP, JREG_ESI, -1 /* EDI */ };

/* --------------------------------------------------------------- tables -- */
typedef struct JitTables {
    uint32_t flags_add[16];     /* offset 0:   SF|ZF|CF|OF from NZCV after adds/adcs */
    uint32_t flags_sub[16];     /* offset 64:  SF|ZF|!CF|OF after subs/sbcs/cmp/neg */
    uint32_t flags_logic[16];   /* offset 128: SF|ZF from ands (N/Z) */
    uint32_t flags_incdec[16];  /* offset 192: SF|ZF|OF */
    uint32_t clear_exact;       /* offset 256: ~(CF|PF|AF|ZF|SF|OF) */
    uint32_t clear_keepcf;      /* offset 260: ~(PF|AF|ZF|SF|OF) */
    uint32_t lim1, lim2, lim4, lim8, lim16; /* 264..280: mem_limit - 0x1000 - size */
    uint32_t pad0;              /* 284 */
    uint8_t *page_bitmap;       /* 288: self-modifying code page map */
    uint8_t *parity;            /* 296: PF_MASK per low byte value */
    uint32_t inval_seen;        /* 304: set by a translating store, read at the exit */
    uint64_t insn_limit;        /* 312: stop_insn for self-loop budget checks */
    /* 0.16.48: direct block chaining. Compiled blocks tail-jump through this
     * shared dispatcher to the next block after the prologue, keeping the
     * frame and the cached guest GPRs alive across blocks. */
    uint8_t *chain;             /* 320: JitChainEntry[] direct-mapped table */
    uint8_t *chain_dispatch;    /* 328: shared dispatcher entry code */
    uint32_t stop_eip;          /* 336: hook stop address */
    uint32_t pad1;              /* 340 */
    uint64_t chain_blocks;      /* 344: chained block count (diagnostics) */
} JitTables;

#define TBL_OFF_SUB      ((uint32_t)offsetof(JitTables, flags_sub))
#define TBL_OFF_LOGIC    ((uint32_t)offsetof(JitTables, flags_logic))
#define TBL_OFF_INCDEC   ((uint32_t)offsetof(JitTables, flags_incdec))
#define TBL_OFF_CLEAR    ((uint32_t)offsetof(JitTables, clear_exact))
#define TBL_OFF_KEEPCF   ((uint32_t)offsetof(JitTables, clear_keepcf))
#define TBL_OFF_LIM(n)   ((uint32_t)(offsetof(JitTables, lim1) + (uint32_t)(n) * 4u))
#define TBL_OFF_BITMAP   ((uint32_t)offsetof(JitTables, page_bitmap))
#define TBL_OFF_PARITY   ((uint32_t)offsetof(JitTables, parity))
#define TBL_OFF_INVAL    ((uint32_t)offsetof(JitTables, inval_seen))
#define TBL_OFF_INSN_LIMIT ((uint32_t)offsetof(JitTables, insn_limit))
#define TBL_OFF_CHAIN    ((uint32_t)offsetof(JitTables, chain))
#define TBL_OFF_CHAIN_DISPATCH ((uint32_t)offsetof(JitTables, chain_dispatch))
#define TBL_OFF_STOP_EIP ((uint32_t)offsetof(JitTables, stop_eip))
#define TBL_OFF_CHAIN_BLOCKS ((uint32_t)offsetof(JitTables, chain_blocks))

/* 0.16.48: direct-mapped cache from guest eip to a block's chain entry (the
 * generated code just after the block prologue). A miss exits to the C hook,
 * which finds or compiles the block as before. */
typedef struct JitChainEntry {
    uint32_t eip;
    uint32_t insn_count;
    uint8_t *entry;
} JitChainEntry;

#define JIT_CHAIN_SLOTS 32768u
#define JIT_DISPATCH_RESERVE 256u
static JitChainEntry g_jit_chain[JIT_CHAIN_SLOTS];

static JitTables g_tables;
static uint8_t g_parity[256];
static int g_tables_ready = 0;

static uint32_t parity_flag(uint32_t v) {
    v &= 0xFFu;
    v ^= v >> 4; v ^= v >> 2; v ^= v >> 1;
    return (v & 1u) ? 0u : PF_MASK;
}

static void jit_tables_init(void) {
    if (g_tables_ready) return;
    for (uint32_t i = 0; i < 16; i++) {
        uint32_t n = (i >> 3) & 1u, z = (i >> 2) & 1u, c = (i >> 1) & 1u, v = i & 1u;
        uint32_t base = (n ? SF_MASK : 0u) | (z ? ZF_MASK : 0u) | (v ? OF_MASK : 0u);
        g_tables.flags_add[i]    = base | (c ? CF_MASK : 0u);
        g_tables.flags_sub[i]    = base | (c ? 0u : CF_MASK);
        g_tables.flags_logic[i]  = (n ? SF_MASK : 0u) | (z ? ZF_MASK : 0u);
        g_tables.flags_incdec[i] = base;
    }
    g_tables.clear_exact  = ~(CF_MASK | PF_MASK | AF_MASK | ZF_MASK | SF_MASK | OF_MASK);
    g_tables.clear_keepcf = ~(PF_MASK | AF_MASK | ZF_MASK | SF_MASK | OF_MASK);
    for (uint32_t i = 0; i < 256; i++) g_parity[i] = (uint8_t)parity_flag(i);
    g_tables.page_bitmap = NULL;
    g_tables.parity = g_parity;
    g_tables.chain = (uint8_t *)g_jit_chain;
    g_tables.chain_dispatch = NULL;
    g_tables.stop_eip = 0xFFFFFFFFu;
    g_tables.chain_blocks = 0u;
    g_tables_ready = 1;
}

static void jit_tables_set_limits(uint32_t mem_limit) {
    uint32_t base = mem_limit - 0x1000u;
    g_tables.lim1  = base - 1u;
    g_tables.lim2  = base - 2u;
    g_tables.lim4  = base - 4u;
    g_tables.lim8  = base - 8u;
    g_tables.lim16 = base - 16u;
}

static void jit_trace(const char *what, uint32_t a, uint32_t b);

/* ------------------------------------------------------ platform layer -- */
#if defined(X86_JIT_HOST_FREESTANDING)
extern void *x86_jit_os_alloc(size_t len);
extern int x86_jit_os_rx(void *p, size_t len);
extern int x86_jit_os_rw(void *p, size_t len);
extern void x86_jit_os_flush(void *p, size_t len);
static void jit_os_write_begin(void) {}
static void jit_os_write_end(void) {}
#elif defined(__APPLE__)
#include <TargetConditionals.h>
#include <sys/mman.h>
#include <sys/types.h>
#include <unistd.h>
#include <pthread.h>
#include <libkern/OSCacheControl.h>
/* pthread_jit_write_protect_np is macOS only (not available on iOS or the
 * simulator). On the iOS simulator the JIT pages are a plain RW mmap switched
 * with mprotect, which the simulator allows without a debugger; on a device
 * StikDebug prepares the executable regions for us. */
#if TARGET_OS_OSX
#define X86_JIT_APPLE_WRITE_PROTECT 1
#else
#define X86_JIT_APPLE_WRITE_PROTECT 0
#endif
/* True iPhone/iPad device (not the simulator): TXM/SPTM needs the StikJIT
 * "universal" iOS 26 protocol to prepare each executable region. */
#if TARGET_OS_IPHONE && !TARGET_OS_SIMULATOR
#define X86_JIT_IOS_TRUE_DEVICE 1
#else
#define X86_JIT_IOS_TRUE_DEVICE 0
#endif
#if X86_JIT_IOS_TRUE_DEVICE
#include <mach/mach.h>
#ifndef VM_FLAGS_ANYWHERE
#define VM_FLAGS_ANYWHERE 0x0001
#endif
extern kern_return_t mach_vm_remap(vm_map_t target_task,
                                   mach_vm_address_t *target_address,
                                   mach_vm_size_t size,
                                   mach_vm_offset_t mask,
                                   int flags,
                                   vm_map_t src_task,
                                   mach_vm_address_t src_address,
                                   boolean_t copy,
                                   vm_prot_t *cur_protection,
                                   vm_prot_t *max_protection,
                                   vm_inherit_t inheritance);
/* Split W^X the way AetherPS4/MeloNX do: the debugger allocates and prepares
 * the RX region (_M<size>,rx via JIT26PrepareRegion(NULL, size)), then
 * mach_vm_remap(copy=FALSE) makes a writable alias of the same physical
 * pages. Code is written through the alias and runs from the RX mapping. */
static void *x86_jit26_rw_alias(void *rx, size_t len) {
    mach_vm_address_t alias = 0;
    vm_prot_t cur = 0, max = 0;
    kern_return_t kr = mach_vm_remap(mach_task_self(), &alias,
                                     (mach_vm_size_t)len, 0,
                                     VM_FLAGS_ANYWHERE, mach_task_self(),
                                     (mach_vm_address_t)(uintptr_t)rx, FALSE,
                                     &cur, &max, VM_INHERIT_NONE);
    if (kr != KERN_SUCCESS || alias == 0) return NULL;
    if (mprotect((void *)(uintptr_t)alias, len, PROT_READ | PROT_WRITE) != 0) return NULL;
    return (void *)(uintptr_t)alias;
}
/* StikDebug prepares a region by writing 0x69 to the start of every 16 KiB
 * page through the debug connection. A page that was not prepared stays
 * non-executable and faults when run, so verify the mark came through. */
static int x86_jit26_prepared(const void *rx, size_t len) {
    const uint8_t *p = (const uint8_t *)rx;
    for (size_t off = 0; off < len; off += 16384u) {
        if (p[off] != 0x69) return 0;
    }
    return 1;
}
__attribute__((noinline, naked))
static void *x86_jit26_prepare_region(void *address, size_t length) {
    __asm__ volatile(
        "mov x16, #1\n"
        "brk #0xf00d\n"
        "ret\n"
    );
}
__attribute__((noinline, naked))
static void x86_jit26_detach(void) {
    __asm__ volatile(
        "mov x16, #0\n"
        "brk #0xf00d\n"
        "ret\n"
    );
}
#endif
static int g_os_mapjit = 0;
static int g_ios_prepared = 0; /* regions prepared via the StikJIT script */

#if X86_JIT_IOS_TRUE_DEVICE
/* On a device a plain mprotect(PROT_READ|PROT_EXEC) can return 0 while the
 * kernel keeps the page r-- (no JIT permission); executing it then kills the
 * app. iOS only allows executable mappings while a debugger is attached (the
 * StikDebug JIT flow): check CS_DEBUGGED in the code signing status. Without
 * it the JIT stays off and the interpreter runs. */
#ifndef CS_OPS_STATUS
#define CS_OPS_STATUS 0
#endif
#ifndef CS_DEBUGGED
#define CS_DEBUGGED 0x10000000u
#endif
extern int csops(pid_t pid, unsigned int ops, void *useraddr, size_t usersize);
static int x86_jit_os_allows_exec(void) {
    uint32_t flags = 0;
    if (csops(getpid(), CS_OPS_STATUS, &flags, sizeof(flags)) != 0) return 0;
    return (flags & (uint32_t)CS_DEBUGGED) != 0;
}
#else
/* macOS and the iOS simulator run under the Mac's own memory rules: an
 * executable page needs no debugger, and mprotect switches RW/RX directly. */
static int x86_jit_os_allows_exec(void) { return 1; }
#endif

static void *x86_jit_os_alloc(size_t len) {
    g_os_mapjit = 0;
    if (!x86_jit_os_allows_exec()) { jit_trace("init no debugger", 0, 0); return NULL; }

#if X86_JIT_APPLE_WRITE_PROTECT && defined(__arm64__) && defined(MAP_JIT)
    if (pthread_jit_write_protect_supported_np()) {
        void *p = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON | MAP_JIT, -1, 0);
        if (p != MAP_FAILED) { g_os_mapjit = 1; return p; }
    }
#endif
#if defined(MAP_JIT) && TARGET_OS_OSX
    {
        void *p = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON | MAP_JIT, -1, 0);
        if (p != MAP_FAILED) return p;
    }
#endif
    /* macOS fallback and the iOS simulator: a writable mapping that is
     * switched with mprotect. MAP_JIT is left out here because on Apple
     * Silicon its pages follow the pthread JIT write-protect state. */
    void *p = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    return p == MAP_FAILED ? NULL : p;
}
static int x86_jit_os_rx(void *p, size_t len) {
#if X86_JIT_APPLE_WRITE_PROTECT
    if (g_os_mapjit) { (void)p; (void)len; pthread_jit_write_protect_np(1); return 0; }
#endif
    if (g_ios_prepared) { (void)p; (void)len; return 0; }
    if (mprotect(p, len, PROT_READ | PROT_EXEC) != 0) return -1;
    /* After a successful StikJIT prepare + detach the process is no longer
     * CS_DEBUGGED, but the prepared regions can still be switched RW/RX. */
    if (!g_ios_prepared && !x86_jit_os_allows_exec()) return -1;
    return 0;
}
static int x86_jit_os_rw(void *p, size_t len) {
#if X86_JIT_APPLE_WRITE_PROTECT
    if (g_os_mapjit) { (void)p; (void)len; pthread_jit_write_protect_np(0); return 0; }
#endif
    if (g_ios_prepared) { (void)p; (void)len; return 0; }
    return mprotect(p, len, PROT_READ | PROT_WRITE) == 0 ? 0 : -1;
}
static void x86_jit_os_flush(void *p, size_t len) { sys_icache_invalidate(p, len); }
static void jit_os_write_begin(void) {
#if X86_JIT_APPLE_WRITE_PROTECT
    if (g_os_mapjit) pthread_jit_write_protect_np(0);
#endif
}
static void jit_os_write_end(void) {
#if X86_JIT_APPLE_WRITE_PROTECT
    if (g_os_mapjit) pthread_jit_write_protect_np(1);
#endif
}
#elif defined(__linux__)
#include <sys/mman.h>
static void *x86_jit_os_alloc(size_t len) {
    void *p = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    return p == MAP_FAILED ? NULL : p;
}
static int x86_jit_os_rx(void *p, size_t len) { return mprotect(p, len, PROT_READ | PROT_EXEC) == 0 ? 0 : -1; }
static int x86_jit_os_rw(void *p, size_t len) { return mprotect(p, len, PROT_READ | PROT_WRITE) == 0 ? 0 : -1; }
static void x86_jit_os_flush(void *p, size_t len) { __builtin___clear_cache((char *)p, (char *)p + len); }
static void jit_os_write_begin(void) {}
static void jit_os_write_end(void) {}
#else
static void *x86_jit_os_alloc(size_t len) { (void)len; return NULL; }
static int x86_jit_os_rx(void *p, size_t len) { (void)p; (void)len; return -1; }
static int x86_jit_os_rw(void *p, size_t len) { (void)p; (void)len; return -1; }
static void x86_jit_os_flush(void *p, size_t len) { (void)p; (void)len; }
static void jit_os_write_begin(void) {}
static void jit_os_write_end(void) {}
#endif

/* -------------------------------------------------------------- state --- */
typedef int (*JitFn)(CpuState *c, uint8_t *guest_base, void *tables);

typedef struct JitBlock {
    uint32_t guest_eip;
    uint32_t next_eip;     /* guest eip right after the last translated insn */
    uint32_t insn_count;   /* guest instructions translated */
    uint8_t *code;         /* entry point (inside a chunk) */
    struct JitBlock *next; /* hash chain */
} JitBlock;

#define JIT_CHUNK_SIZE        (64u * 1024u)
#define JIT_MAX_CHUNKS        256
/* 0.16.43: the block table ran out after 8192 blocks, which the game reaches
 * during startup (menu and loader code), so later code such as the challenge
 * loader's mipmap loops was never translated: no new block compiled, and the
 * 8 MB code cache was never full enough to recycle either. The table is now
 * 4x larger with the hash table scaled with it; the cache still recycles by
 * flushing when the chunks are full.
 * 0.16.48: the code chunks filled every ~6 frames during a race, flushing
 * every compiled block and re-warming the 16-hit hot table each time. The
 * chunk supply is doubled to 16 MB (the device loop keeps whatever the
 * debugger manages to prepare) and capacity flushes now keep the hot/dead
 * tables so blocks recompile on first use instead of falling back to the
 * interpreter for 16 visits. */
#define JIT_BLOCK_SLOTS       32768
#define JIT_TABLE_SIZE        16384u
#define JIT_HOT_SLOTS         2048u
#define JIT_DEAD_SLOTS        32768u
#define JIT_MAX_GUEST_PAGES   131074u  /* 512 MB guest / 4 KB + 2 */
#define JIT_BLOCK_MAX_CODE    4096u
#define JIT_BLOCK_MAX_INSNS   64u
#define JIT_FRAME_SIZE        112u

static uint8_t g_jit_page_bitmap[JIT_MAX_GUEST_PAGES];
static JitBlock g_jit_blocks[JIT_BLOCK_SLOTS];

static uint8_t *g_test_last_code = NULL;
static uint32_t g_test_last_len = 0;

static struct {
    int inited;
    int available;
    int enabled;
    int force_unavailable;
    uint8_t *guest_base;
    uint32_t mem_limit;
    uint8_t *chunks[JIT_MAX_CHUNKS];     /* writable chunk base (mmap RW) */
    uint8_t *xchunks[JIT_MAX_CHUNKS];    /* executable view (alias on iOS) */
    int nchunks;
    int cur_chunk;
    uint32_t chunk_used;
    int chunk_rx;
    JitBlock *table[JIT_TABLE_SIZE];
    uint32_t nblocks;
    uint32_t dispatch_len;               /* reserved bytes at the start of chunk 0 */
    uint32_t hot_eip[JIT_HOT_SLOTS];
    uint16_t hot_count[JIT_HOT_SLOTS];
    uint32_t dead_eip[JIT_DEAD_SLOTS];
    TmnfJitArm64Stats stats;
} J;

uint32_t x86_jit_retry_eip = 0u;

static int g_user_enabled = 1; /* persisted user toggle (diagnostics) */
#ifndef X86_JIT_HOST_FREESTANDING
static int g_jit_verify = -1;
#endif
uint32_t x86_run(uint32_t max_steps);
void x86_set_recomp(int enabled);
static uint32_t g_jit_skip_lo = 0u, g_jit_skip_hi = 0u; /* host bisect: don't JIT eips in [lo,hi) */
static uint32_t g_jit_only_lo = 0u, g_jit_only_hi = 0u; /* host bisect: only JIT eips in [lo,hi) */
static int g_jit_only_set = 0;
static int g_jit_skip_init = 0;
static void jit_skip_init_once(void) {
#ifndef X86_JIT_HOST_FREESTANDING
    if (g_jit_skip_init) return;
    g_jit_skip_init = 1;
    const char *lo = getenv("JIT_SKIP_LO"), *hi = getenv("JIT_SKIP_HI");
    if (lo && hi) {
        g_jit_skip_lo = (uint32_t)strtoul(lo, NULL, 16);
        g_jit_skip_hi = (uint32_t)strtoul(hi, NULL, 16);
    }
    const char *olo = getenv("JIT_ONLY_LO"), *ohi = getenv("JIT_ONLY_HI");
    if (olo && ohi) {
        g_jit_only_lo = (uint32_t)strtoul(olo, NULL, 16);
        g_jit_only_hi = (uint32_t)strtoul(ohi, NULL, 16);
        g_jit_only_set = 1;
    }
#endif
}

/* Optional trace hook (set from the app) so a frozen run's saved log shows
 * the last JIT step reached. Capped so it never floods the log. The most
 * recent lines always stay in a ring so a bad exit can dump them. */
#define JIT_TRACE_CAP 400
#define JIT_TRACE_RING 64u
static TmnfJitLogFn g_jit_trace_fn = NULL;
static int g_jit_trace_count = 0;
static uint32_t g_jit_hook_calls = 0;
static uint32_t g_jit_blocks_total = 0;
static char g_jit_ring[JIT_TRACE_RING][96];
static uint32_t g_jit_ring_next = 0;

void x86_jit_arm64_set_log(TmnfJitLogFn fn) {
    g_jit_trace_fn = fn;
    g_jit_trace_count = 0;
    g_jit_hook_calls = 0;
    g_jit_blocks_total = 0;
    g_jit_ring_next = 0;
    for (uint32_t i = 0; i < JIT_TRACE_RING; i++) g_jit_ring[i][0] = '\0';
}

static void jit_trace(const char *what, uint32_t a, uint32_t b) {
    if (!g_jit_trace_fn) return;
    static const char hx[] = "0123456789ABCDEF";
    char buf[96];
    int pos = 0;
    while (*what && pos < 60) buf[pos++] = *what++;
    buf[pos++] = ' ';
    buf[pos++] = 'a'; buf[pos++] = '=';
    if (pos + 10 < 96) {
        buf[pos++] = '0'; buf[pos++] = 'x';
        for (int i = 0; i < 8; i++) buf[pos++] = hx[(a >> (28 - 4 * i)) & 15u];
    }
    buf[pos++] = ' ';
    buf[pos++] = 'b'; buf[pos++] = '=';
    if (pos + 10 < 96) {
        buf[pos++] = '0'; buf[pos++] = 'x';
        for (int i = 0; i < 8; i++) buf[pos++] = hx[(b >> (28 - 4 * i)) & 15u];
    }
    buf[pos] = '\0';
    __builtin_memcpy(g_jit_ring[g_jit_ring_next], buf, (size_t)pos + 1u);
    g_jit_ring_next = (g_jit_ring_next + 1u) % JIT_TRACE_RING;
    if (g_jit_trace_count >= JIT_TRACE_CAP) return;
    g_jit_trace_count++;
    g_jit_trace_fn(buf);
}

/* Write the last ring of trace lines to the log (a bad exit happened). */
static void jit_trace_dump_ring(const char *why, uint32_t a, uint32_t b) {
    if (!g_jit_trace_fn) return;
    g_jit_trace_count = 0;
    for (uint32_t i = 0; i < JIT_TRACE_RING; i++) {
        uint32_t idx = (g_jit_ring_next + i) % JIT_TRACE_RING;
        if (g_jit_ring[idx][0]) g_jit_trace_fn(g_jit_ring[idx]);
    }
    jit_trace(why, a, b);
}

/* Dump 32 guest bytes at eip as trace lines (for a bad exit). */
static void jit_trace_guest_bytes(uint32_t eip) {
    if (!g_jit_trace_fn || !g_tmnf_guest_base) return;
    uint32_t d[8];
    for (uint32_t i = 0; i < 8u; i++) {
        uint32_t a = eip + i * 4u;
        d[i] = 0;
        if (a + 4u <= J.mem_limit) __builtin_memcpy(&d[i], g_tmnf_guest_base + a, 4u);
    }
    jit_trace("bad bytes 0", d[0], d[1]);
    jit_trace("bad bytes 8", d[2], d[3]);
    jit_trace("bad bytes 16", d[4], d[5]);
    jit_trace("bad bytes 24", d[6], d[7]);
}

static void jit_clear_code_state(void) {
    for (uint32_t i = 0; i < JIT_TABLE_SIZE; i++) J.table[i] = NULL;
    __builtin_memset(g_jit_chain, 0, sizeof(g_jit_chain));
    __builtin_memset(g_jit_page_bitmap, 0, sizeof(g_jit_page_bitmap));
    J.nblocks = 0;
    uint32_t reserve = J.dispatch_len;
    if (J.nchunks > 0) {
        J.cur_chunk = 0;
        J.chunk_used = reserve;
        if (x86_jit_os_rw(J.chunks[0], JIT_CHUNK_SIZE) == 0) {
            J.chunk_rx = 0;
            jit_os_write_begin();
        } else {
            J.cur_chunk = -1; /* nothing writable; compile will fail and fall back */
            J.chunk_rx = 1;
        }
    } else {
        J.cur_chunk = -1;
        J.chunk_used = 0;
        J.chunk_rx = 0;
    }
    J.stats.cache_flushes++;
}

static void jit_flush_internal(void) {
    for (uint32_t i = 0; i < JIT_HOT_SLOTS; i++) { J.hot_eip[i] = 0; J.hot_count[i] = 0; }
    for (uint32_t i = 0; i < JIT_DEAD_SLOTS; i++) J.dead_eip[i] = 0u;
    jit_clear_code_state();
}

/* 0.16.48: capacity flush for the code cache. Guest code has not changed, so
 * hot and dead entries stay valid: hot blocks recompile on their first visit
 * instead of running in the interpreter for HOT_THRESHOLD visits again. */
static void jit_recycle_cache(void) {
    jit_clear_code_state();
}

static int jit_chunk_next(void) {
    if (J.cur_chunk + 1 >= J.nchunks) return 0;
    J.cur_chunk++;
    J.chunk_used = 0;
    J.chunk_rx = 1;
    return 1;
}

/* Make at least `need` bytes writable at the current chunk position. Seals
 * the chunk RX when moving to a new one. Returns the writable pointer. */
static uint8_t *jit_chunk_take(uint32_t need) {
    for (;;) {
        if (J.cur_chunk < 0) return NULL;
        if ((JIT_CHUNK_SIZE - J.chunk_used) < need) {
            if (!J.chunk_rx) {
                if (x86_jit_os_rx(J.chunks[J.cur_chunk], JIT_CHUNK_SIZE) != 0) return NULL;
                J.chunk_rx = 1;
            }
            if (!jit_chunk_next()) return NULL;
            continue;
        }
        if (J.chunk_rx) {
            if (x86_jit_os_rw(J.chunks[J.cur_chunk], JIT_CHUNK_SIZE) != 0) return NULL;
            J.chunk_rx = 0;
        }
        jit_os_write_begin();
        uint8_t *p = &J.chunks[J.cur_chunk][J.chunk_used];
        J.chunk_used += need;
        return p;
    }
}

/* Flush only the bytes just written: flushing the whole used chunk after
 * every block compiled made icache invalidation quadratic in compiles. */
static int jit_chunk_seal(uint32_t flush_off, uint32_t flush_len) {
    if (J.cur_chunk < 0) return 0;
    jit_os_write_end();
    if (flush_len) x86_jit_os_flush(J.xchunks[J.cur_chunk] + flush_off, flush_len);
    if (!J.chunk_rx) {
        if (x86_jit_os_rx(J.chunks[J.cur_chunk], JIT_CHUNK_SIZE) != 0) return -1;
        J.chunk_rx = 1;
    }
    return 0;
}

static int jit_emit_dispatch_bytes(uint8_t *dst);
static int jit_install_dispatch(void);

static int jit_init(void) {
    if (J.inited) {
        if (J.available) return 1;
        /* The first attempt (for example before the user attached the JIT
         * script) failed: allow a later x86_init to retry. */
        J.inited = 0;
        J.nchunks = 0;
        J.cur_chunk = -1;
        J.chunk_used = 0;
        J.chunk_rx = 0;
    }
    J.inited = 1;
    jit_trace("init start", 0, 0);
    jit_trace("init build", 12, 0); /* 12 = debugger-allocated RX prepared, then RW alias */
    if (J.force_unavailable) { J.available = 0; jit_trace("init forced off", 0, 0); return 0; }
    jit_tables_init();
    g_tables.page_bitmap = g_jit_page_bitmap;
    g_tables.chain = (uint8_t *)g_jit_chain;
    J.enabled = g_user_enabled;
    J.cur_chunk = -1;
    J.dispatch_len = 0;
#if X86_JIT_IOS_TRUE_DEVICE
    /* iOS 26 TXM/SPTM (AetherPS4/MeloNX flow): the debugger allocates and
     * prepares the RX region (JIT26PrepareRegion(NULL, size) -> _M<size>,rx),
     * then a writable alias shares the prepared physical pages. A region we
     * map ourselves stays non-executable even after prepare, so it must come
     * from the debugger. */
    if (!x86_jit_os_allows_exec()) { J.available = 0; jit_trace("init no debugger", 0, 0); return 0; }
    for (int i = 0; i < JIT_MAX_CHUNKS; i++) {
        void *rx = x86_jit26_prepare_region(NULL, JIT_CHUNK_SIZE);
        if (rx == NULL) break;
        if (!x86_jit26_prepared(rx, JIT_CHUNK_SIZE)) {
            if (i == 0) {
                J.available = 0;
                jit_trace("init not prepared", (uint32_t)i, 0);
                return 0;
            }
            break;
        }
        J.xchunks[i] = (uint8_t *)rx;
        J.nchunks = i + 1;
    }
    jit_trace("init prepared", (uint32_t)J.nchunks, 0);
    if (J.nchunks == 0) { J.available = 0; jit_trace("init no rx", 0, 0); return 0; }
    for (int i = 0; i < J.nchunks; i++) {
        void *rw = x86_jit26_rw_alias(J.xchunks[i], JIT_CHUNK_SIZE);
        if (rw == NULL) {
            if (i == 0) {
                J.available = 0;
                jit_trace("init alias failed", (uint32_t)i, 0);
                return 0;
            }
            J.nchunks = i;
            break;
        }
        J.chunks[i] = (uint8_t *)rw;
    }
    jit_trace("init alias", (uint32_t)(uintptr_t)J.xchunks[0], (uint32_t)(uintptr_t)J.chunks[0]);
    x86_jit26_detach();
    g_ios_prepared = 1;
    J.cur_chunk = 0;
    J.chunk_used = 0;
    J.chunk_rx = 1;
    J.available = 1;
    if (!jit_install_dispatch()) {
        J.available = 0;
        jit_trace("init dispatch failed", 0, 0);
        return 0;
    }
    jit_trace("init available", 1, 0);
    return 1;
#else
    for (int i = 0; i < JIT_MAX_CHUNKS; i++) {
        uint8_t *p = (uint8_t *)x86_jit_os_alloc(JIT_CHUNK_SIZE);
        if (p == NULL) break;
        J.chunks[i] = p;
        J.xchunks[i] = p;
        J.nchunks = i + 1;
    }
    jit_trace("init chunks", (uint32_t)J.nchunks, (uint32_t)JIT_CHUNK_SIZE);
    if (J.nchunks == 0) { J.available = 0; jit_trace("init no chunks", 0, 0); return 0; }
    if (x86_jit_os_rx(J.chunks[0], JIT_CHUNK_SIZE) != 0) {
        J.available = 0;
        jit_trace("init rx failed", 0, 0);
        return 0;
    }
    if (x86_jit_os_rw(J.chunks[0], JIT_CHUNK_SIZE) != 0) {
        J.available = 0;
        jit_trace("init rw failed", 0, 0);
        return 0;
    }
    J.cur_chunk = 0;
    J.chunk_used = 0;
    J.chunk_rx = 0;
    J.available = 1;
    if (!jit_install_dispatch()) {
        J.available = 0;
        jit_trace("init dispatch failed", 0, 0);
        return 0;
    }
    jit_trace("init available", 1, 0);
    return 1;
#endif
}

int x86_jit_arm64_available(void) { return J.available && !J.force_unavailable; }
void x86_jit_arm64_set_enabled(int enabled) { g_user_enabled = enabled ? 1 : 0; J.enabled = g_user_enabled; }
int x86_jit_arm64_enabled(void) { return J.enabled && x86_jit_arm64_available(); }
void x86_jit_arm64_get_stats(TmnfJitArm64Stats *out) { if (out) *out = J.stats; }
void x86_jit_arm64_flush(void) { jit_flush_internal(); }

/* The interpreter is about to fault on a fetch at eip: dump the JIT trace
 * ring so the log shows the blocks that led there. */
void x86_jit_arm64_trace_bad_fetch(uint32_t eip, uint32_t last_eip) {
    jit_trace("bad fetch", eip, last_eip);
    jit_trace_guest_bytes(last_eip);
    jit_trace_dump_ring("ring end", eip, last_eip);
}

/* ------------------------------------------------------------- emitter -- */
typedef struct Asm {
    uint8_t *buf;
    uint32_t len;
    uint32_t cap;
    int err;
} Asm;

static void e32(Asm *a, uint32_t v) {
    if (a->len + 4u <= a->cap) {
        a->buf[a->len] = (uint8_t)(v & 0xFFu);
        a->buf[a->len + 1] = (uint8_t)((v >> 8) & 0xFFu);
        a->buf[a->len + 2] = (uint8_t)((v >> 16) & 0xFFu);
        a->buf[a->len + 3] = (uint8_t)((v >> 24) & 0xFFu);
        a->len += 4u;
    } else {
        a->err = 1;
    }
}

/* -- generic encoders ---------------------------------------------------- */
static uint32_t enc_addsub_imm(int is_sub, int setflags, int sf, int rd, int rn, uint32_t imm12, int shift12) {
    return (uint32_t)((sf ? 0x91000000u : 0x11000000u) |
                      (is_sub ? 0x40000000u : 0u) |
                      (setflags ? 0x20000000u : 0u) |
                      ((shift12 ? 1u : 0u) << 22) |
                      ((imm12 & 0xFFFu) << 10) | ((uint32_t)rn << 5) | (uint32_t)rd);
}
static uint32_t enc_addsub_reg(int is_sub, int setflags, int sf, int rd, int rn, int rm, int shift, int amount) {
    /* ADD/SUB (shifted register); shift: 0 LSL, 1 LSR, 2 ASR */
    return (uint32_t)((sf ? 0x80000000u : 0u) |
                      (is_sub ? 0x40000000u : 0u) |
                      (setflags ? 0x20000000u : 0u) |
                      0x0B000000u |
                      ((uint32_t)shift << 22) | ((uint32_t)(amount & 63) << 10) |
                      ((uint32_t)rm << 16) | ((uint32_t)rn << 5) | (uint32_t)rd);
}
static uint32_t enc_adc_reg(int is_sub, int setflags, int rd, int rn, int rm) {
    /* ADC/SBC/ADCS/SBCS 32-bit */
    return (uint32_t)((is_sub ? 0x5A000000u : 0x1A000000u) |
                      (setflags ? 0x20000000u : 0u) |
                      ((uint32_t)rm << 16) | ((uint32_t)rn << 5) | (uint32_t)rd);
}
static uint32_t enc_logical_reg(int opc, int n, int sf, int rd, int rn, int rm, int shift, int amount) {
    /* opc: 0 AND, 1 ORR, 2 EOR, 3 ANDS; n=1 gives BIC/ORN/EON/BICS */
    return (uint32_t)((sf ? 0x80000000u : 0u) | ((uint32_t)opc << 29) | 0x0A000000u |
                      ((uint32_t)n << 21) | ((uint32_t)shift << 22) |
                      ((uint32_t)(amount & 63) << 10) |
                      ((uint32_t)rm << 16) | ((uint32_t)rn << 5) | (uint32_t)rd);
}
static int enc_logical_imm32(int opc, int rd, int rn, uint32_t v) {
    /* 32-bit bitmask immediate: ROR32(Ones(k), immr) == v. Returns -1 if not encodable. */
    if (v == 0u || v == 0xFFFFFFFFu) return -1;
    int k = 0;
    for (uint32_t t = v; t; t &= t - 1u) k++;
    if (k >= 32) return -1;
    uint32_t base = (1u << k) - 1u;
    int rot = -1;
    for (int r = 0; r < 32; r++) {
        uint32_t t = r ? ((base >> r) | (base << (32 - r))) : base;
        if (t == v) { rot = r; break; }
    }
    if (rot < 0) return -1;
    return (int)(((uint32_t)opc << 29) | 0x12000000u | ((uint32_t)rot << 16) |
                 ((uint32_t)(k - 1) << 10) | ((uint32_t)rn << 5) | (uint32_t)rd);
}

static uint32_t enc_movz(int sf, int rd, uint32_t imm16, int hw) {
    return (uint32_t)((sf ? 0xD2800000u : 0x52800000u) | ((uint32_t)(hw & 3) << 21) |
                      ((imm16 & 0xFFFFu) << 5) | (uint32_t)rd);
}
static uint32_t enc_movk(int sf, int rd, uint32_t imm16, int hw) {
    return (uint32_t)((sf ? 0xF2800000u : 0x72800000u) | ((uint32_t)(hw & 3) << 21) |
                      ((imm16 & 0xFFFFu) << 5) | (uint32_t)rd);
}
static uint32_t enc_movn(int sf, int rd, uint32_t imm16, int hw) {
    return (uint32_t)((sf ? 0x92800000u : 0x12800000u) | ((uint32_t)(hw & 3) << 21) |
                      ((imm16 & 0xFFFFu) << 5) | (uint32_t)rd);
}

static uint32_t enc_ldst_uimm(int size, int opc, int rt, int rn, uint32_t off, int is64) {
    /* size: 0 byte,1 half,2 word,3 doubleword; opc: 0 store, 1 load */
    (void)is64;
    uint32_t imm12 = off >> (uint32_t)size;
    return (uint32_t)(((uint32_t)size << 30) | 0x39000000u | ((uint32_t)opc << 22) |
                      ((imm12 & 0xFFFu) << 10) | ((uint32_t)rn << 5) | (uint32_t)rt);
}
static uint32_t enc_ldr32_imm(int rt, int rn, uint32_t off) { return enc_ldst_uimm(2, 1, rt, rn, off, 0); }
static uint32_t enc_str32_imm(int rt, int rn, uint32_t off) { return enc_ldst_uimm(2, 0, rt, rn, off, 0); }
static uint32_t enc_ldrb_imm(int rt, int rn, uint32_t off) { return enc_ldst_uimm(0, 1, rt, rn, off, 0); }
static uint32_t enc_strb_imm(int rt, int rn, uint32_t off) { return enc_ldst_uimm(0, 0, rt, rn, off, 0); }
static uint32_t enc_ldr64_imm(int rt, int rn, uint32_t off) { return enc_ldst_uimm(3, 1, rt, rn, off, 1); }
static uint32_t enc_str64_imm(int rt, int rn, uint32_t off) { return enc_ldst_uimm(3, 0, rt, rn, off, 1); }

/* load/store with register offset: [rn, wm, extend=UXTW(2) or SXTW(6), shift] */
static uint32_t enc_ldst_reg(int size, int opc, int rt, int rn, int rm, int option, int shift) {
    return (uint32_t)(((uint32_t)size << 30) | 0x38200800u | ((uint32_t)option << 13) |
                      ((uint32_t)(shift & 1) << 12) | ((uint32_t)opc << 22) |
                      ((uint32_t)rm << 16) | ((uint32_t)rn << 5) | (uint32_t)rt);
}
#define OPT_UXTW 2
#define OPT_SXTW 6

/* -- scalar FP (x87) encoders ------------------------------------------- */
/* LDR/STR Dt|St, [Xn, #imm] (unsigned offset). */
static uint32_t enc_fp_ldst(int is_load, int is_double, int rt, int rn, uint32_t off) {
    return (uint32_t)((is_double ? 0xFD000000u : 0xBD000000u) |
                      (is_load ? 0x00400000u : 0u) |
                      (((off >> (is_double ? 3u : 2u)) & 0xFFFu) << 10) |
                      ((uint32_t)rn << 5) | (uint32_t)rt);
}
/* 128-bit LDR/STR Qt, [Xn, #imm] (unsigned offset, imm scaled by 16). */
static uint32_t enc_ldr_q_imm(int rt, int rn, uint32_t off) {
    return 0x3DC00000u | (((off >> 4) & 0xFFFu) << 10) |
           ((uint32_t)rn << 5) | (uint32_t)rt;
}
static uint32_t enc_str_q_imm(int rt, int rn, uint32_t off) {
    return 0x3D800000u | (((off >> 4) & 0xFFFu) << 10) |
           ((uint32_t)rn << 5) | (uint32_t)rt;
}
/* FP two-source arithmetic: FADD/FSUB/FMUL/FDIV/FCMP Dd, Dn, Dm */
#define FP_FADD 0x1E602800u
#define FP_FSUB 0x1E603800u
#define FP_FMUL 0x1E600800u
#define FP_FDIV 0x1E601800u
#define FP_FCMP 0x1E602000u
static uint32_t enc_fp3(uint32_t base, int rd, int rn, int rm) {
    return base | ((uint32_t)rm << 16) | ((uint32_t)rn << 5) | (uint32_t)rd;
}
static uint32_t enc_fmov_d(int rd, int rn) { return 0x1E604000u | ((uint32_t)rn << 5) | (uint32_t)rd; }
static uint32_t enc_fcvt_s_d(int rd, int rn) { return 0x1E624000u | ((uint32_t)rn << 5) | (uint32_t)rd; }
static uint32_t enc_fcvt_d_s(int rd, int rn) { return 0x1E22C000u | ((uint32_t)rn << 5) | (uint32_t)rd; }
static uint32_t enc_fcvt_d_w(int rd, int rn) { return 0x1E620000u | ((uint32_t)rn << 5) | (uint32_t)rd; }
static uint32_t enc_fcvt_d_x(int rd, int rn) { return 0x9E620000u | ((uint32_t)rn << 5) | (uint32_t)rd; }
static uint32_t enc_fcvtzs_w_d(int rd, int rn) { return 0x1E780000u | ((uint32_t)rn << 5) | (uint32_t)rd; }
static uint32_t enc_fcvtzs_x_d(int rd, int rn) { return 0x9E780000u | ((uint32_t)rn << 5) | (uint32_t)rd; }
static uint32_t enc_fsqrt_d(int rd, int rn) { return 0x1E61C000u | ((uint32_t)rn << 5) | (uint32_t)rd; }
static uint32_t enc_frintn_d(int rd, int rn) { return 0x1E644000u | ((uint32_t)rn << 5) | (uint32_t)rd; }
static uint32_t enc_frintm_d(int rd, int rn) { return 0x1E654000u | ((uint32_t)rn << 5) | (uint32_t)rd; }
static uint32_t enc_frintp_d(int rd, int rn) { return 0x1E64C000u | ((uint32_t)rn << 5) | (uint32_t)rd; }
static uint32_t enc_frintz_d(int rd, int rn) { return 0x1E65C000u | ((uint32_t)rn << 5) | (uint32_t)rd; }
static uint32_t enc_fmov_s_w(int sd, int wn) { return 0x1E270000u | ((uint32_t)wn << 5) | (uint32_t)sd; }
static uint32_t enc_fmov_w_s(int wd, int sn) { return 0x1E260000u | ((uint32_t)sn << 5) | (uint32_t)wd; }
static uint32_t enc_fmov_d_x(int dd, int xn) { return 0x9E670000u | ((uint32_t)xn << 5) | (uint32_t)dd; }
static uint32_t enc_fmov_x_d(int xd, int dn) { return 0x9E660000u | ((uint32_t)dn << 5) | (uint32_t)xd; }
static uint32_t enc_fneg_d(int rd, int rn) { return 0x1E614000u | ((uint32_t)rn << 5) | (uint32_t)rd; }
static uint32_t enc_fabs_d(int rd, int rn) { return 0x1E60C000u | ((uint32_t)rn << 5) | (uint32_t)rd; }

static uint32_t enc_b(uint32_t off_bytes) { return 0x14000000u | ((off_bytes >> 2) & 0x03FFFFFFu); }
static uint32_t enc_bcond(int cond, uint32_t off_bytes) {
    return 0x54000000u | ((((uint32_t)off_bytes >> 2) & 0x7FFFFu) << 5) | (uint32_t)(cond & 15);
}
static uint32_t enc_cbz(int sf, int is_cbnz, int rt, uint32_t off_bytes) {
    return (uint32_t)((sf ? 0xB4000000u : 0x34000000u) | (is_cbnz ? 0x01000000u : 0u) |
                      ((((uint32_t)off_bytes >> 2) & 0x7FFFFu) << 5) | (uint32_t)rt);
}
static uint32_t enc_tbz(int is_tbnz, int rt, int bit, uint32_t off_bytes) {
    return 0x36000000u | (is_tbnz ? 0x01000000u : 0u) | ((uint32_t)(bit >> 5) << 31) |
           (((uint32_t)bit & 31u) << 19) | ((((uint32_t)off_bytes >> 2) & 0x3FFFu) << 5) | (uint32_t)rt;
}
static uint32_t enc_ret(int rn) { return 0xD65F0000u | ((uint32_t)rn << 5); }

static uint32_t enc_mrs(int rt, int sysreg) { return 0xD5300000u | ((uint32_t)sysreg << 5) | (uint32_t)rt; }
#define SYS_NZCV 0xDA10
static uint32_t enc_cset(int rd, int cond, int sf) {
    int inv = cond ^ 1; /* CSINC rd, wzr, wzr, invert(cond) */
    return 0x1A9F07E0u | (sf ? 0x80000000u : 0u) | ((uint32_t)inv << 12) | (uint32_t)rd;
}
static uint32_t enc_csel(int op, int op2, int rd, int rn, int rm, int cond, int sf) {
    /* op: 0 CSEL, 1 CSINC, 2 CSINV, 3 CSNEG; op2 = 1 for CSINC/CSNEG "increment" */
    return (uint32_t)((sf ? 0x80000000u : 0u) | 0x1A800000u | ((uint32_t)op << 30) |
                      ((uint32_t)op2 << 10) | ((uint32_t)rm << 16) |
                      ((uint32_t)cond << 12) | ((uint32_t)rn << 5) | (uint32_t)rd);
}
static uint32_t enc_sbfm(int sf, int opc, int rd, int rn, uint32_t immr, uint32_t imms) {
    return (uint32_t)((sf ? 0x93400000u : 0x13000000u) | ((uint32_t)opc << 29) |
                      ((immr & 63u) << 16) | ((imms & 63u) << 10) |
                      ((uint32_t)rn << 5) | (uint32_t)rd);
}
static uint32_t enc_uxtb(int rd, int rn) { return enc_sbfm(0, 2, rd, rn, 0, 7); }
static uint32_t enc_uxth(int rd, int rn) { return enc_sbfm(0, 2, rd, rn, 0, 15); }
static uint32_t enc_sxtb(int rd, int rn) { return enc_sbfm(0, 0, rd, rn, 0, 7); }
static uint32_t enc_sxth(int rd, int rn) { return enc_sbfm(0, 0, rd, rn, 0, 15); }
static uint32_t enc_bfi(int rd, int rn, int lsb, int width) {
    return enc_sbfm(0, 1, rd, rn, (uint32_t)((32 - lsb) & 31), (uint32_t)(width - 1));
}
static uint32_t enc_lsl_imm(int rd, int rn, int amt) {
    /* LSL imm via UBFM: immr = 32-amt, imms = 31-amt */
    if (amt == 0) return enc_logical_reg(1, 0, 0, rd, 31, rn, 0, 0);
    return enc_sbfm(0, 2, rd, rn, (uint32_t)(32 - amt), (uint32_t)(31 - amt));
}
static uint32_t enc_lsl_imm64(int rd, int rn, int amt) {
    /* 64-bit LSL imm via UBFM: immr = 64-amt, imms = 63-amt */
    if (amt == 0) return enc_logical_reg(1, 0, 1, rd, 31, rn, 0, 0);
    return enc_sbfm(1, 2, rd, rn, (uint32_t)(64 - amt), (uint32_t)(63 - amt));
}
static uint32_t enc_lsr_imm(int rd, int rn, int amt) {
    if (amt == 0) return enc_logical_reg(1, 0, 0, rd, 31, rn, 0, 0);
    return enc_sbfm(0, 2, rd, rn, (uint32_t)amt, 31);
}
static uint32_t enc_asr_imm(int rd, int rn, int amt) {
    if (amt == 0) return enc_logical_reg(1, 0, 0, rd, 31, rn, 0, 0);
    return enc_sbfm(0, 0, rd, rn, (uint32_t)amt, 31);
}

static uint32_t enc_dp2(int opcode, int rd, int rn, int rm) {
    return 0x1AC00000u | ((uint32_t)opcode << 10) | ((uint32_t)rm << 16) |
           ((uint32_t)rn << 5) | (uint32_t)rd;
}
#define DP2_LSLV 8
#define DP2_LSRV 9
#define DP2_ASRV 10
#define DP2_RORV 11
#define DP2_UDIV 2
#define DP2_SDIV 3

static uint32_t enc_dp1(int opcode, int rd, int rn) {
    return 0x5AC00000u | ((uint32_t)opcode << 10) | ((uint32_t)rn << 5) | (uint32_t)rd;
}
#define DP1_RBIT 0
#define DP1_REV16 1
#define DP1_REV 2
#define DP1_CLZ 4

static uint32_t enc_madd(int rd, int rn, int rm, int ra, int is_sub) {
    return (is_sub ? 0x1B008000u : 0x1B000000u) | ((uint32_t)rm << 16) |
           ((uint32_t)ra << 10) | ((uint32_t)rn << 5) | (uint32_t)rd;
}
static uint32_t enc_smull(int xd, int wn, int wm) {
    return 0x9B207C00u | ((uint32_t)wm << 16) | ((uint32_t)wn << 5) | (uint32_t)xd;
}
static uint32_t enc_umull(int xd, int wn, int wm) {
    return 0x9BA07C00u | ((uint32_t)wm << 16) | ((uint32_t)wn << 5) | (uint32_t)xd;
}
static uint32_t enc_stp(int rt1, int rt2, int rn, int imm7_words, int is_load, int mode, int is64) {
    /* mode: STP_PRE 3, STP_POST 1, STP_SIGNED 2 (bits 24:23 = mode[1:0]) */
    return (uint32_t)((is64 ? 0xA8000000u : 0x28000000u) | ((uint32_t)is_load << 22) |
                      (((uint32_t)mode & 3u) << 23) |
                      (((uint32_t)imm7_words & 0x7Fu) << 15) | ((uint32_t)rt2 << 10) |
                      ((uint32_t)rn << 5) | (uint32_t)rt1);
}
static uint32_t enc_ldp(int rt1, int rt2, int rn, int imm7_words, int mode) {
    return enc_stp(rt1, rt2, rn, imm7_words, 1, mode, 1);
}
static uint32_t enc_stp_x(int rt1, int rt2, int rn, int imm7_words, int mode) {
    return enc_stp(rt1, rt2, rn, imm7_words, 0, mode, 1);
}
#define STP_PRE 3
#define STP_POST 1
#define STP_SIGNED 2

/* condition codes */
#define COND_EQ 0
#define COND_NE 1
#define COND_CS 2
#define COND_CC 3
#define COND_MI 4
#define COND_PL 5
#define COND_VS 6
#define COND_VC 7
#define COND_HI 8
#define COND_LS 9
#define COND_GE 10
#define COND_LT 11
#define COND_GT 12
#define COND_LE 13
#define COND_AL 14

/* ------------------------------------------------------ translate ctx ---- */
typedef struct JitFix {
    uint32_t at;
    int label;
    int kind; /* 0 = B imm26, 1 = BC/CBZ/TBZ imm19 at bit 5 */
} JitFix;

#define JIT_MAX_FIX    2048
#define JIT_MAX_LABELS 512
#define JIT_MAX_STUBS  128

typedef struct JitStub {
    int label;
    uint32_t eip;
    uint32_t count;
} JitStub;

typedef struct Ctx {
    Asm a;
    CpuState *c;
    uint8_t *gbase;
    uint32_t mem_limit;
    uint32_t entry_eip;
    uint32_t ip;          /* decode cursor */
    uint32_t insn_start;  /* eip of the current instruction */
    uint32_t insn_len;    /* byte length of the current instruction */
    uint32_t insn_index;  /* completed instructions before the current one */
    int op16, seg;
    int prefix_simd;      /* 0 none, 1 0x66, 2 F3, 3 F2, like exec_sse */
    int rep;              /* 0 none, 2 F2/REPNE, 3 F3/REP */
    int bad;              /* current instruction unsupported / decode error */
    int overrun;          /* emitter overflow */
    int fault_label;      /* current instruction fault stub label or -1 */
    int inval_label;      /* current instruction invalidation stub label or -1 */
    int did_store;        /* current instruction performed a checked memory store */
    int nfix;
    JitFix fix[JIT_MAX_FIX];
    int nlabels;
    int label_pos[JIT_MAX_LABELS];
    int epilogue;         /* per-block epilogue label */
    int loop_head;        /* label at the block body start for self-loops */
    int terminal;         /* current instruction ends the block */
    JitStub fault_stubs[JIT_MAX_STUBS];
    int nfault_stubs;
    JitStub inval_stubs[JIT_MAX_STUBS];
    int ninval_stubs;
} Ctx;

static int new_label(Ctx *x) {
    if (x->nlabels >= JIT_MAX_LABELS) { x->overrun = 1; return 0; }
    int id = x->nlabels++;
    x->label_pos[id] = -1;
    return id;
}
static void bind_label(Ctx *x, int id) {
    if (id >= 0 && id < x->nlabels) x->label_pos[id] = (int)x->a.len;
}
static void add_fix(Ctx *x, uint32_t at, int label, int kind) {
    if (x->nfix >= JIT_MAX_FIX) { x->overrun = 1; return; }
    x->fix[x->nfix].at = at;
    x->fix[x->nfix].label = label;
    x->fix[x->nfix].kind = kind;
    x->nfix++;
}
static void em_b_fix(Ctx *x, int label) {
    uint32_t at = x->a.len;
    e32(&x->a, 0x14000000u);
    add_fix(x, at, label, 0);
}
static void em_bc_fix(Ctx *x, int cond, int label) {
    uint32_t at = x->a.len;
    e32(&x->a, 0x54000000u | (uint32_t)(cond & 15));
    add_fix(x, at, label, 1);
}
static void em_cbz_fix(Ctx *x, int sf, int cbnz, int rt, int label) {
    uint32_t at = x->a.len;
    e32(&x->a, (sf ? 0xB4000000u : 0x34000000u) | (cbnz ? 0x01000000u : 0u) | (uint32_t)rt);
    add_fix(x, at, label, 1);
}
static void em_tbz_fix(Ctx *x, int tbnz, int rt, int bit, int label) {
    uint32_t at = x->a.len;
    e32(&x->a, 0x36000000u | (tbnz ? 0x01000000u : 0u) | ((uint32_t)(bit >> 5) << 31) |
                 (((uint32_t)bit & 31u) << 19) | (uint32_t)rt);
    add_fix(x, at, label, 1);
}
static int resolve_fixes(Ctx *x) {
    for (int i = 0; i < x->nfix; i++) {
        JitFix *f = &x->fix[i];
        if (f->label < 0 || f->label >= x->nlabels || x->label_pos[f->label] < 0) return 0;
        int32_t off = x->label_pos[f->label] - (int32_t)f->at;
        uint32_t w;
        __builtin_memcpy(&w, x->a.buf + f->at, 4);
        if (f->kind == 0) {
            if (off < -(1 << 27) || off >= (1 << 27)) return 0;
            w = (w & 0xFC000000u) | (((uint32_t)off >> 2) & 0x03FFFFFFu);
        } else {
            if (off < -(1 << 20) || off >= (1 << 20)) return 0;
            w = (w & ~(0x7FFFFu << 5)) | ((((uint32_t)off >> 2) & 0x7FFFFu) << 5);
        }
        __builtin_memcpy(x->a.buf + f->at, &w, 4);
    }
    return 1;
}

#define EM(x, w) e32(&(x)->a, (w))

static void em_const32(Ctx *x, int rd, uint32_t v) {
    if ((v >> 16) == 0u) {
        EM(x, enc_movz(0, rd, v & 0xFFFFu, 0));
    } else if ((v & 0xFFFFu) == 0u) {
        EM(x, enc_movz(0, rd, v >> 16, 1));
    } else {
        EM(x, enc_movz(0, rd, v & 0xFFFFu, 0));
        EM(x, enc_movk(0, rd, v >> 16, 1));
    }
}
static void em_const64(Ctx *x, int rd, uint64_t v) {
    uint32_t h0 = (uint32_t)(v & 0xFFFFu), h1 = (uint32_t)((v >> 16) & 0xFFFFu);
    uint32_t h2 = (uint32_t)((v >> 32) & 0xFFFFu), h3 = (uint32_t)((v >> 48) & 0xFFFFu);
    int hw = (h3 ? 3 : h2 ? 2 : h1 ? 1 : 0);
    uint32_t h[4] = { h0, h1, h2, h3 };
    EM(x, enc_movz(1, rd, h[hw], hw));
    for (int i = hw - 1; i >= 0; i--) {
        if (h[i]) EM(x, enc_movk(1, rd, h[i], i));
    }
}
static void em_mov(Ctx *x, int rd, int rm) { EM(x, enc_logical_reg(1, 0, 0, rd, 31, rm, 0, 0)); }

/* 0.16.48: the shared chain dispatcher is written once into the start of
 * chunk 0 at init and jumped to from compiled block exits (and from every
 * chained block). It keeps the current block's stack frame and cached guest
 * GPRs alive, looks the next guest eip up in the direct-mapped chain table,
 * checks the instruction budget/stop address/invalidation flag, and either
 * tail-jumps to the next block just after its prologue or restores the frame
 * and returns JEXIT_* to the C hook. */
static int jit_emit_dispatch_bytes(uint8_t *dst) {
    if (!dst) return 0;
    Ctx x;
    __builtin_memset(&x, 0, sizeof(x));
    x.a.buf = dst;
    x.a.cap = JIT_DISPATCH_RESERVE;
    x.a.len = 0;
    int miss = new_label(&x);
    int inval = new_label(&x);
    int restore = new_label(&x);
    EM(&x, enc_ldr32_imm(13, C_TAB, TBL_OFF_INVAL));
    em_cbz_fix(&x, 0, 1, 13, inval);
    EM(&x, enc_ldr32_imm(16, C_REGS, OFF_EIP));
    EM(&x, enc_ldr64_imm(15, C_TAB, TBL_OFF_CHAIN));
    EM(&x, enc_lsr_imm(13, 16, 4));
    EM(&x, enc_logical_reg(2, 0, 0, 13, 13, 16, 1, 16));
    EM(&x, enc_sbfm(0, 2, 13, 13, 0, 14));
    EM(&x, enc_addsub_reg(0, 0, 1, 15, 15, 13, 0, 4));
    EM(&x, enc_ldr32_imm(14, 15, 0));
    EM(&x, enc_addsub_reg(1, 1, 0, 31, 14, 16, 0, 0));
    em_bc_fix(&x, COND_NE, miss);
    EM(&x, enc_ldr32_imm(14, 15, 4));
    EM(&x, enc_ldr64_imm(9, C_REGS, OFF_INSNS));
    EM(&x, enc_addsub_reg(0, 0, 1, 10, 9, 14, 0, 0));
    EM(&x, enc_ldr64_imm(11, C_TAB, TBL_OFF_INSN_LIMIT));
    EM(&x, enc_addsub_reg(1, 1, 1, 31, 10, 11, 0, 0));
    em_bc_fix(&x, COND_HI, miss);
    EM(&x, enc_ldr32_imm(13, C_TAB, TBL_OFF_STOP_EIP));
    EM(&x, enc_addsub_reg(1, 1, 0, 31, 16, 13, 0, 0));
    em_bc_fix(&x, COND_EQ, miss);
    EM(&x, enc_addsub_reg(1, 1, 0, 31, 16, 29, 0, 0));
    em_bc_fix(&x, COND_EQ, miss);
    EM(&x, enc_ldr64_imm(12, C_TAB, TBL_OFF_CHAIN_BLOCKS));
    EM(&x, enc_addsub_imm(0, 0, 1, 12, 12, 1, 0));
    EM(&x, enc_str64_imm(12, C_TAB, TBL_OFF_CHAIN_BLOCKS));
    EM(&x, enc_ldr64_imm(9, 15, 8));
    EM(&x, enc_logical_reg(1, 0, 1, 29, 31, 16, 0, 0));
    EM(&x, 0xD61F0000u | (9u << 5));
    bind_label(&x, miss);
    EM(&x, enc_movz(0, 0, JEXIT_FALLTHROUGH, 0));
    em_b_fix(&x, restore);
    bind_label(&x, inval);
    EM(&x, enc_movz(0, 0, JEXIT_INVALIDATE, 0));
    bind_label(&x, restore);
    /* Returning to the C hook: store the cached guest GPRs before restoring
     * the caller's callee-saved frame (chained blocks skipped the epilogue). */
    for (int r = 0; r < 7; r++) EM(&x, enc_str32_imm(kGuestReg[r], C_REGS, OFF_GPR(r)));
    EM(&x, enc_ldp(29, 30, 31, 10, STP_SIGNED));
    EM(&x, enc_ldp(27, 28, 31, 8, STP_SIGNED));
    EM(&x, enc_ldp(25, 26, 31, 6, STP_SIGNED));
    EM(&x, enc_ldp(23, 24, 31, 4, STP_SIGNED));
    EM(&x, enc_ldp(21, 22, 31, 2, STP_SIGNED));
    EM(&x, enc_ldp(19, 20, 31, 14, STP_POST));
    EM(&x, enc_ret(30));
    if (x.a.err || !resolve_fixes(&x)) return 0;
    return (int)x.a.len;
}

static int jit_install_dispatch(void) {
    if (!J.chunks[0] || !J.xchunks[0]) return 0;
    if (J.chunk_rx) {
        if (x86_jit_os_rw(J.chunks[0], JIT_CHUNK_SIZE) != 0) return 0;
        J.chunk_rx = 0;
    }
    jit_os_write_begin();
    int len = jit_emit_dispatch_bytes(J.chunks[0]);
    if (len <= 0 || len > (int)JIT_DISPATCH_RESERVE) {
        jit_os_write_end();
        return 0;
    }
    jit_os_write_end();
    x86_jit_os_flush(J.xchunks[0], (size_t)len);
    if (!J.chunk_rx) {
        if (x86_jit_os_rx(J.chunks[0], JIT_CHUNK_SIZE) != 0) return 0;
        J.chunk_rx = 1;
    }
    J.cur_chunk = 0;
    J.chunk_used = ((uint32_t)len + 15u) & ~15u;
    J.dispatch_len = J.chunk_used;
    g_tables.chain_dispatch = J.xchunks[0];
    return 1;
}

/* guest GPR helpers: r is 0..7 (7 = EDI, kept in memory) */
static void ld_gpr(Ctx *x, int r, int rd) {
    if (r == 7) EM(x, enc_ldr32_imm(rd, C_REGS, OFF_EDI));
    else if (rd != kGuestReg[r]) EM(x, enc_logical_reg(1, 0, 0, rd, 31, kGuestReg[r], 0, 0));
}
static void st_gpr(Ctx *x, int r, int rs) {
    if (r == 7) EM(x, enc_str32_imm(rs, C_REGS, OFF_EDI));
    else if (rs != kGuestReg[r]) EM(x, enc_logical_reg(1, 0, 0, kGuestReg[r], 31, rs, 0, 0));
}
static void ld_r16(Ctx *x, int r, int rd) {
    ld_gpr(x, r, rd);
    EM(x, enc_uxth(rd, rd));
}
static void st_r16(Ctx *x, int r, int rs) {
    if (r == 7) {
        EM(x, enc_ldr32_imm(16, C_REGS, OFF_EDI));
        EM(x, enc_bfi(16, rs, 0, 16));
        EM(x, enc_str32_imm(16, C_REGS, OFF_EDI));
    } else {
        EM(x, enc_bfi(kGuestReg[r], rs, 0, 16));
    }
}
static void ld_r8(Ctx *x, int r, int rd) {
    if (r < 4) {
        EM(x, enc_uxtb(rd, kGuestReg[r]));
    } else {
        ld_gpr(x, r - 4, rd);
        EM(x, enc_lsr_imm(rd, rd, 8));
        EM(x, enc_uxtb(rd, rd));
    }
}
static void st_r8(Ctx *x, int r, int rs) {
    int lsb = (r < 4) ? 0 : 8;
    int base = (r < 4) ? r : (r - 4);
    if (base == 7) {
        EM(x, enc_ldr32_imm(16, C_REGS, OFF_EDI));
        EM(x, enc_bfi(16, rs, lsb, 8));
        EM(x, enc_str32_imm(16, C_REGS, OFF_EDI));
    } else {
        EM(x, enc_bfi(kGuestReg[base], rs, lsb, 8));
    }
}

/* --------------------------------------------------- compile-time fetch -- */
static int jfetch8(Ctx *x, uint8_t *out) {
    if (x->ip < 0x1000u || x->ip >= x->mem_limit) { x->bad = 1; return 0; }
    *out = x->gbase[x->ip];
    x->ip = x->ip + 1u;
    if ((x->ip - x->insn_start) > 15u) { x->bad = 1; return 0; }
    return 1;
}
static uint8_t fetch8v(Ctx *x) { uint8_t v = 0; (void)jfetch8(x, &v); return v; }
static uint16_t fetch16v(Ctx *x) {
    uint16_t lo = fetch8v(x);
    uint16_t hi = fetch8v(x);
    return (uint16_t)(lo | (uint16_t)(hi << 8));
}
static uint32_t fetch32v(Ctx *x) {
    uint32_t b0 = fetch8v(x), b1 = fetch8v(x), b2 = fetch8v(x), b3 = fetch8v(x);
    return b0 | (b1 << 8) | (b2 << 16) | (b3 << 24);
}

typedef struct JitModRM {
    int is_reg;
    int reg;
    int rm;
    int has_base;
    int base;
    int has_index;
    int index;
    int scale;
    uint32_t disp;
} JitModRM;

/* Mirrors decode_modrm() in x86_mem.h exactly (same byte consumption). */
static JitModRM decode_modrm_c(Ctx *x) {
    JitModRM m;
    __builtin_memset(&m, 0, sizeof(m));
    uint8_t b = fetch8v(x);
    int mod = (b >> 6) & 3;
    int reg = (b >> 3) & 7;
    int rm = b & 7;
    m.reg = reg;
    m.rm = rm;
    if (mod == 3) {
        m.is_reg = 1;
        return m;
    }
    if (rm == 4) {
        uint8_t sib = fetch8v(x);
        int scale = (sib >> 6) & 3;
        int idx = (sib >> 3) & 7;
        int base = sib & 7;
        if (base == 5 && mod == 0) {
            m.disp = fetch32v(x);
        } else {
            m.has_base = 1;
            m.base = base;
        }
        if (idx != 4) {
            m.has_index = 1;
            m.index = idx;
            m.scale = scale;
        }
    } else if (mod == 0 && rm == 5) {
        m.disp = fetch32v(x);
    } else {
        m.has_base = 1;
        m.base = rm;
    }
    if (mod == 1) {
        m.disp += (uint32_t)(int32_t)(int8_t)fetch8v(x);
    } else if (mod == 2) {
        m.disp += fetch32v(x);
    }
    return m;
}

/* ----------------------------------------------------- memory emission --- */
static int fault_stub_label(Ctx *x) {
    if (x->fault_label < 0) x->fault_label = new_label(x);
    return x->fault_label;
}
static int inval_stub_label(Ctx *x) {
    if (x->inval_label < 0) x->inval_label = new_label(x);
    return x->inval_label;
}

/* w17 = effective address from JitModRM (+ segment base when seg != 0). */
static void em_ea(Ctx *x, const JitModRM *m, int seg) {
    if (m->is_reg) {
        EM(x, enc_movz(0, TADDR, 0, 0));
        return;
    }
    if (m->has_base) {
        ld_gpr(x, m->base, TADDR);
    } else if (m->has_index) {
        if (m->index == 7) {
            ld_gpr(x, 7, TADDR);
            if (m->scale) EM(x, enc_lsl_imm(TADDR, TADDR, m->scale));
        } else {
            EM(x, enc_lsl_imm(TADDR, kGuestReg[m->index], m->scale)); /* scale 0 handled below */
        }
    } else {
        em_const32(x, TADDR, 0);
    }
    if (m->has_base && m->has_index) {
        int idxreg = m->index;
        if (idxreg == 7) {
            EM(x, enc_ldr32_imm(16, C_REGS, OFF_EDI));
            EM(x, enc_addsub_reg(0, 0, 0, TADDR, TADDR, 16, 0, m->scale));
        } else {
            EM(x, enc_addsub_reg(0, 0, 0, TADDR, TADDR, kGuestReg[idxreg], 0, m->scale));
        }
    }
    if (m->disp != 0u) {
        em_const32(x, 16, m->disp);
        EM(x, enc_addsub_reg(0, 0, 0, TADDR, TADDR, 16, 0, 0));
    }
    if (seg == 1) {
        EM(x, enc_ldr32_imm(16, C_REGS, OFF_FSBASE));
        EM(x, enc_addsub_reg(0, 0, 0, TADDR, TADDR, 16, 0, 0));
    } else if (seg == 2) {
        EM(x, enc_ldr32_imm(16, C_REGS, OFF_GSBASE));
        EM(x, enc_addsub_reg(0, 0, 0, TADDR, TADDR, 16, 0, 0));
    }
}

static int size_to_idx(uint32_t size) {
    switch (size) {
        case 1: return 0;
        case 2: return 1;
        case 4: return 2;
        case 8: return 3;
        default: return 4;
    }
}
/* Bounds-check [w17, +size) exactly like check_addr(); branch to fault stub on failure. */
static void em_check(Ctx *x, uint32_t size) {
    int fl = fault_stub_label(x);
    EM(x, enc_addsub_imm(1, 0, 0, 16, TADDR, 0x1000u >> 12, 1));
    EM(x, enc_ldr32_imm(15, C_TAB, TBL_OFF_LIM(size_to_idx(size))));
    EM(x, enc_addsub_reg(1, 1, 0, 31, 16, 15, 0, 0)); /* cmp w16, w15 */
    em_bc_fix(x, COND_HI, fl);
}

static void em_load_mem(Ctx *x, uint32_t size, int rd) {
    em_check(x, size);
    switch (size) {
        case 1: EM(x, enc_ldst_reg(0, 1, rd, C_BASE, TADDR, OPT_UXTW, 0)); break;
        case 2: EM(x, enc_ldst_reg(1, 1, rd, C_BASE, TADDR, OPT_UXTW, 0)); break;
        default: EM(x, enc_ldst_reg(2, 1, rd, C_BASE, TADDR, OPT_UXTW, 2)); break;
    }
}
/* self-modifying code check emitted after every checked guest store:
 * page_bitmap[addr >> 12] != 0 sets TBL_OFF_INVAL; the block then exits with
 * JEXIT_INVALIDATE at the end of the instruction. */
static void em_store_tail(Ctx *x) {
    x->did_store = 1;
    EM(x, enc_ldr64_imm(16, C_TAB, TBL_OFF_BITMAP));
    EM(x, enc_lsr_imm(15, TADDR, 12));
    EM(x, enc_ldst_reg(0, 1, 15, 16, 15, OPT_UXTW, 0));
    EM(x, enc_cbz(0, 0, 15, 12));           /* skip the two stores if not translated */
    EM(x, enc_movz(0, 15, 1, 0));
    EM(x, enc_str32_imm(15, C_TAB, TBL_OFF_INVAL));
}
static void em_store_mem(Ctx *x, uint32_t size, int rs) {
    em_check(x, size);
    switch (size) {
        case 1: EM(x, enc_ldst_reg(0, 0, rs, C_BASE, TADDR, OPT_UXTW, 0)); break;
        case 2: EM(x, enc_ldst_reg(1, 0, rs, C_BASE, TADDR, OPT_UXTW, 0)); break;
        default: EM(x, enc_ldst_reg(2, 0, rs, C_BASE, TADDR, OPT_UXTW, 2)); break;
    }
    em_store_tail(x);
}
static void em_store_mem64(Ctx *x, int rs) {
    em_check(x, 8);
    EM(x, enc_ldst_reg(3, 0, rs, C_BASE, TADDR, OPT_UXTW, 0));
    em_store_tail(x);
}

/* ------------------------------------------------ flag materialisation --- */
#define WA 4
#define WB 5
#define WR 6

static void em_li32(Ctx *x, int opc, int rd, int rn, uint32_t v) {
    int w = enc_logical_imm32(opc, rd, rn, v);
    if (w >= 0) {
        EM(x, (uint32_t)w);
    } else {
        em_const32(x, 16, v);
        EM(x, enc_logical_reg(opc, 0, 0, rd, rn, 16, 0, 0));
    }
}

/* ----------------------------------------------------- x87 FPU emission -- */
/* The interpreter keeps the x87 stack in double precision: fpu_st[8] with
 * fpu_top pointing at ST(0). These helpers emit the same updates so a block
 * holds the whole x87 sequence (the loader's mipmap loop is a per-byte
 * fild/fmul/fadd/fstp chain that the interpreter ran one instruction at a
 * time). They use w9..w16, w18 and d0..d7; w17 (TADDR) is preserved. */
#define OFF_FPU_ST  ((uint32_t)offsetof(CpuState, fpu_st))
#define OFF_FPU_TOP ((uint32_t)offsetof(CpuState, fpu_top))
#define OFF_FPU_CW  ((uint32_t)offsetof(CpuState, fpu_cw))
#define OFF_FPU_SW  ((uint32_t)offsetof(CpuState, fpu_sw))
#define OFF_FPU_TW  ((uint32_t)offsetof(CpuState, fpu_tw))

/* x14 = &c->fpu_st[(top + i) & 7] (byte address) */
static void em_fpu_slot(Ctx *x, int i) {
    EM(x, enc_ldr32_imm(14, C_REGS, OFF_FPU_TOP));
    if (i) EM(x, enc_addsub_imm(0, 0, 0, 14, 14, (uint32_t)i, 0));
    em_li32(x, 0, 14, 14, 7u);
    EM(x, enc_lsl_imm(14, 14, 3));
    EM(x, enc_addsub_reg(0, 0, 1, 14, C_REGS, 14, 0, 0));
}
static void em_fpu_get(Ctx *x, int vd, int i) {
    em_fpu_slot(x, i);
    EM(x, enc_fp_ldst(1, 1, vd, 14, OFF_FPU_ST));
}
static void em_fpu_put(Ctx *x, int i, int vs) {
    em_fpu_slot(x, i);
    EM(x, enc_fp_ldst(0, 1, vs, 14, OFF_FPU_ST));
}
/* top = (top +/- 1) & 7 */
static void em_fpu_top_add(Ctx *x, int d) {
    EM(x, enc_ldr32_imm(14, C_REGS, OFF_FPU_TOP));
    EM(x, enc_addsub_imm(d < 0 ? 1 : 0, 0, 0, 14, 14, 1, 0));
    em_li32(x, 0, 14, 14, 7u);
    EM(x, enc_str32_imm(14, C_REGS, OFF_FPU_TOP));
}
static void em_fpu_push(Ctx *x, int vs) {
    em_fpu_top_add(x, -1);
    EM(x, enc_ldr32_imm(14, C_REGS, OFF_FPU_TOP));
    EM(x, enc_lsl_imm(14, 14, 3));
    EM(x, enc_addsub_reg(0, 0, 1, 14, C_REGS, 14, 0, 0));
    EM(x, enc_fp_ldst(0, 1, vs, 14, OFF_FPU_ST));
}
static void em_fpu_pop(Ctx *x, int vd) {
    em_fpu_get(x, vd, 0);
    em_fpu_top_add(x, 1);
}
/* memory operand at w17 -> vd (as double) */
static void em_fpu_ld32(Ctx *x, int vd) {
    em_check(x, 4);
    EM(x, enc_ldst_reg(2, 1, 9, C_BASE, TADDR, OPT_UXTW, 0));
    EM(x, enc_fmov_s_w(0, 9));
    EM(x, enc_fcvt_d_s(vd, 0));
}
static void em_fpu_st32(Ctx *x, int vs) {
    em_check(x, 4);
    EM(x, enc_fcvt_s_d(0, vs));
    EM(x, enc_fmov_w_s(9, 0));
    EM(x, enc_ldst_reg(2, 0, 9, C_BASE, TADDR, OPT_UXTW, 0));
    em_store_tail(x);
}
static void em_fpu_ld64(Ctx *x, int vd) {
    em_check(x, 8);
    EM(x, enc_ldst_reg(3, 1, 9, C_BASE, TADDR, OPT_UXTW, 0));
    EM(x, enc_fmov_d_x(vd, 9));
}
static void em_fpu_st64(Ctx *x, int vs) {
    em_check(x, 8);
    EM(x, enc_fmov_x_d(9, vs));
    EM(x, enc_ldst_reg(3, 0, 9, C_BASE, TADDR, OPT_UXTW, 0));
    em_store_tail(x);
}
/* vd = round per fpu_cw bits 10..11 (nearest, floor, ceil, truncate) */
static void em_fpu_round(Ctx *x, int vd) {
    int l_lo = new_label(x), l_p = new_label(x), l_n = new_label(x), l_end = new_label(x);
    EM(x, enc_ldr32_imm(14, C_REGS, OFF_FPU_CW));
    EM(x, enc_lsr_imm(14, 14, 10));
    em_li32(x, 0, 14, 14, 3u);          /* w14 = rounding mode 0..3 */
    em_li32(x, 0, 15, 14, 2u);
    em_cbz_fix(x, 0, 0, 15, l_lo);      /* bit 1 clear: mode 0 or 1 */
    em_li32(x, 0, 15, 14, 1u);
    em_cbz_fix(x, 0, 0, 15, l_p);       /* mode 2 (up) */
    EM(x, enc_frintz_d(vd, vd));
    em_b_fix(x, l_end);
    bind_label(x, l_p);
    EM(x, enc_frintp_d(vd, vd));
    em_b_fix(x, l_end);
    bind_label(x, l_lo);
    em_li32(x, 0, 15, 14, 1u);
    em_cbz_fix(x, 0, 0, 15, l_n);       /* mode 0 (nearest even) */
    EM(x, enc_frintm_d(vd, vd));
    em_b_fix(x, l_end);
    bind_label(x, l_n);
    EM(x, enc_frintn_d(vd, vd));
    bind_label(x, l_end);
}
/* fpu_set_cc(a, b): C0 less, C2 unordered, C3 equal or unordered. */
static void em_fpu_set_cc(Ctx *x, int va, int vb) {
    EM(x, enc_fp3(FP_FCMP, 0, va, vb));
    EM(x, enc_cset(9, COND_MI, 0));     /* a < b */
    EM(x, enc_cset(10, COND_VS, 0));    /* unordered */
    EM(x, enc_cset(11, COND_EQ, 0));    /* equal */
    EM(x, enc_logical_reg(1, 0, 0, 9, 9, 10, 0, 0));
    EM(x, enc_logical_reg(1, 0, 0, 11, 11, 10, 0, 0));
    EM(x, enc_lsl_imm(9, 9, 8));        /* C0 = 0x100 */
    EM(x, enc_lsl_imm(10, 10, 10));     /* C2 = 0x400 */
    EM(x, enc_lsl_imm(11, 11, 14));     /* C3 = 0x4000 */
    EM(x, enc_ldr32_imm(12, C_REGS, OFF_FPU_SW));
    em_li32(x, 0, 15, 12, ~0x4500u & 0xFFFFFFFFu);
    EM(x, enc_logical_reg(0, 0, 0, 12, 12, 15, 0, 0));
    EM(x, enc_logical_reg(1, 0, 0, 12, 12, 9, 0, 0));
    EM(x, enc_logical_reg(1, 0, 0, 12, 12, 10, 0, 0));
    EM(x, enc_logical_reg(1, 0, 0, 12, 12, 11, 0, 0));
    EM(x, enc_str32_imm(12, C_REGS, OFF_FPU_SW));
}

/* 0.16.44: FCOMI/FUCOMI/FCOMIP/FUCOMIP write the comparison into EFLAGS
 * (ZF/PF/CF, unordered sets all three; OF/SF/AF cleared) exactly like
 * fpu_set_eflags_cmp(). The compiler uses these paired with jcc in the race
 * and physics math, so leaving them to the interpreter split every block. */
static void em_fpu_eflags_cmp(Ctx *x, int rm) {
    em_fpu_get(x, 0, 0);   /* d0 = ST(0) */
    em_fpu_get(x, 1, rm);  /* d1 = ST(rm) */
    EM(x, enc_fp3(FP_FCMP, 0, 0, 1));
    EM(x, enc_cset(9, COND_MI, 0));     /* ST0 < ST(rm) */
    EM(x, enc_cset(10, COND_VS, 0));    /* unordered */
    EM(x, enc_cset(11, COND_EQ, 0));    /* equal */
    EM(x, enc_logical_reg(1, 0, 0, 11, 11, 10, 0, 0)); /* ZF: equal or unordered */
    EM(x, enc_logical_reg(1, 0, 0, 9, 9, 10, 0, 0));   /* CF: less or unordered */
    EM(x, enc_ldr32_imm(12, C_REGS, OFF_EFLAGS));
    em_li32(x, 0, 15, 12, ~(ZF_MASK | PF_MASK | CF_MASK | OF_MASK | SF_MASK | AF_MASK));
    EM(x, enc_logical_reg(0, 0, 0, 12, 12, 15, 0, 0));
    EM(x, enc_logical_reg(1, 0, 0, 12, 12, 9, 0, 0));
    EM(x, enc_lsl_imm(11, 11, 6));
    EM(x, enc_logical_reg(1, 0, 0, 12, 12, 11, 0, 0));
    EM(x, enc_lsl_imm(10, 10, 2));
    EM(x, enc_logical_reg(1, 0, 0, 12, 12, 10, 0, 0));
    EM(x, enc_str32_imm(12, C_REGS, OFF_EFLAGS));
}

/* FCMOVcc ST(0), ST(rm): copy ST(rm) when (eflags & mask) != 0 for when_set,
 * or when (eflags & mask) == 0 otherwise. */
static void em_fpu_fcmov(Ctx *x, int rm, uint32_t mask, int when_set) {
    int skip = new_label(x);
    EM(x, enc_ldr32_imm(9, C_REGS, OFF_EFLAGS));
    em_li32(x, 0, 10, 9, mask);
    if (when_set) em_cbz_fix(x, 0, 0, 10, skip);
    else em_cbz_fix(x, 0, 1, 10, skip);
    em_fpu_get(x, 0, rm);
    em_fpu_put(x, 0, 0);
    bind_label(x, skip);
}

/* 0.16.53: the x87 constants below are emitted as their exact IEEE-754 bit
 * patterns, matching the double literals in x86_fpu.h. */
static uint64_t f64_bits(double v) {
    uint64_t u = 0u;
    __builtin_memcpy(&u, &v, sizeof(u));
    return u;
}

/* Translate one x87 instruction (op 0xD8..0xDF) exactly like exec_fpu() in
 * x86_fpu.h. Returns 1 when emitted, 0 to leave the instruction to the
 * interpreter, which ends the block before it. */
static int translate_x87(Ctx *x, uint8_t op) {
    JitModRM m = decode_modrm_c(x);
    if (x->bad) return 0;
    int reg = m.reg, rm = m.rm;

    /* arithmetic and compare with ST(0) as destination: the memory forms of
     * D8/DC/DE and the register form of D8. */
    if (op == 0xD8 || ((op == 0xDC || op == 0xDE) && !m.is_reg)) {
        if (!m.is_reg) {
            em_ea(x, &m, x->seg);
            if (op == 0xD8) {
                em_fpu_ld32(x, 0);
            } else if (op == 0xDC) {
                em_fpu_ld64(x, 0);
            } else {
                em_check(x, 2);
                EM(x, enc_ldst_reg(1, 1, 9, C_BASE, TADDR, OPT_UXTW, 0));
                EM(x, enc_sxth(9, 9));
                EM(x, enc_fcvt_d_w(0, 9));
            }
        } else {
            em_fpu_get(x, 0, rm);
        }
        em_fpu_get(x, 1, 0); /* d1 = ST(0) */
        switch (reg) {
            case 0: EM(x, enc_fp3(FP_FADD, 0, 1, 0)); break;
            case 1: EM(x, enc_fp3(FP_FMUL, 0, 1, 0)); break;
            case 2: em_fpu_set_cc(x, 1, 0); return 1;
            case 3: em_fpu_set_cc(x, 1, 0); em_fpu_top_add(x, 1); return 1;
            case 4: EM(x, enc_fp3(FP_FSUB, 0, 1, 0)); break; /* ST(0) - src */
            case 5: EM(x, enc_fp3(FP_FSUB, 0, 0, 1)); break; /* src - ST(0) */
            case 6: EM(x, enc_fp3(FP_FDIV, 0, 1, 0)); break;
            case 7: EM(x, enc_fp3(FP_FDIV, 0, 0, 1)); break;
        }
        em_fpu_put(x, 0, 0);
        return 1;
    }

    if (op == 0xD9) {
        if (!m.is_reg) {
            if (reg == 0 || reg == 2 || reg == 3) {
                em_ea(x, &m, x->seg);
                if (reg == 0) { em_fpu_ld32(x, 0); em_fpu_push(x, 0); return 1; } /* FLD m32 */
                em_fpu_get(x, 0, 0);
                if (reg == 3) em_fpu_top_add(x, 1);                             /* FSTP m32 */
                em_fpu_st32(x, 0);                                              /* FST m32 */
                return 1;
            }
            if (reg == 5) { /* FLDCW m16 */
                em_ea(x, &m, x->seg);
                em_check(x, 2);
                EM(x, enc_ldst_reg(1, 1, 9, C_BASE, TADDR, OPT_UXTW, 0));
                EM(x, enc_uxth(9, 9));
                EM(x, enc_str32_imm(9, C_REGS, OFF_FPU_CW));
                return 1;
            }
            if (reg == 7) { /* FNSTCW m16 */
                em_ea(x, &m, x->seg);
                em_check(x, 2);
                EM(x, enc_ldr32_imm(9, C_REGS, OFF_FPU_CW));
                EM(x, enc_ldst_reg(1, 0, 9, C_BASE, TADDR, OPT_UXTW, 0));
                em_store_tail(x);
                return 1;
            }
            return 0;
        }
        if (reg == 0) { em_fpu_get(x, 0, rm); em_fpu_push(x, 0); return 1; } /* FLD ST(i) */
        if (reg == 1) { /* FXCH ST(i) */
            if (rm == 0) return 1;
            em_fpu_get(x, 0, 0);
            em_fpu_get(x, 1, rm);
            em_fpu_put(x, 0, 1);
            em_fpu_put(x, rm, 0);
            return 1;
        }
        if (reg == 2 && rm == 0) return 1; /* FNOP */
        if (reg == 4) {
            if (rm == 0) { em_fpu_get(x, 0, 0); EM(x, enc_fneg_d(0, 0)); em_fpu_put(x, 0, 0); return 1; }
            if (rm == 1) { em_fpu_get(x, 0, 0); EM(x, enc_fabs_d(0, 0)); em_fpu_put(x, 0, 0); return 1; }
            if (rm == 4) { /* FTST: compare ST(0) with +0.0 */
                em_fpu_get(x, 0, 0);
                EM(x, enc_fmov_d_x(1, 31));
                em_fpu_set_cc(x, 0, 1);
                return 1;
            }
            return 0;
        }
        if (reg == 5) {
            if (rm == 0) {
                em_const64(x, 9, 0x3FF0000000000000ull); /* FLD1 */
                EM(x, enc_fmov_d_x(0, 9));
            } else if (rm == 6) {
                EM(x, enc_fmov_d_x(0, 31));             /* FLDZ */
            } else if (rm == 1) { /* FLDL2T */
                em_const64(x, 9, f64_bits(3.32192809488736234787));
                EM(x, enc_fmov_d_x(0, 9));
            } else if (rm == 2) { /* FLDL2E */
                em_const64(x, 9, f64_bits(1.44269504088896340736));
                EM(x, enc_fmov_d_x(0, 9));
            } else if (rm == 3) { /* FLDPI */
                em_const64(x, 9, f64_bits(3.14159265358979323846));
                EM(x, enc_fmov_d_x(0, 9));
            } else if (rm == 4) { /* FLDLG2 */
                em_const64(x, 9, f64_bits(0.30102999566398119521));
                EM(x, enc_fmov_d_x(0, 9));
            } else if (rm == 5) { /* FLDLN2 */
                em_const64(x, 9, f64_bits(0.69314718055994530942));
                EM(x, enc_fmov_d_x(0, 9));
            } else {
                return 0;
            }
            em_fpu_push(x, 0);
            return 1;
        }
        if (reg == 6) {
            if (rm == 6) { em_fpu_top_add(x, -1); return 1; } /* FDECSTP */
            if (rm == 7) { em_fpu_top_add(x, 1); return 1; }  /* FINCSTP */
            return 0;
        }
        if (reg == 7) {
            if (rm == 2) { /* FSQRT */
                em_fpu_get(x, 0, 0);
                EM(x, enc_fsqrt_d(0, 0));
                em_fpu_put(x, 0, 0);
                return 1;
            }
            if (rm == 4) { /* FRNDINT */
                em_fpu_get(x, 0, 0);
                em_fpu_round(x, 0);
                em_fpu_put(x, 0, 0);
                return 1;
            }
        }
        return 0;
    }

    if (op == 0xDA) {
        if (!m.is_reg) {
            /* FIADD/FIMUL/FICOM/FICOMP/FISUB/FISUBR/FIDIV/FIDIVR m32int */
            em_ea(x, &m, x->seg);
            em_check(x, 4);
            EM(x, enc_ldst_reg(2, 1, 9, C_BASE, TADDR, OPT_UXTW, 0));
            EM(x, enc_fcvt_d_w(0, 9));
            em_fpu_get(x, 1, 0);
            switch (reg) {
                case 0: EM(x, enc_fp3(FP_FADD, 0, 1, 0)); break;
                case 1: EM(x, enc_fp3(FP_FMUL, 0, 1, 0)); break;
                case 2: em_fpu_set_cc(x, 1, 0); return 1;
                case 3: em_fpu_set_cc(x, 1, 0); em_fpu_top_add(x, 1); return 1;
                case 4: EM(x, enc_fp3(FP_FSUB, 0, 1, 0)); break;
                case 5: EM(x, enc_fp3(FP_FSUB, 0, 0, 1)); break;
                case 6: EM(x, enc_fp3(FP_FDIV, 0, 1, 0)); break;
                case 7: EM(x, enc_fp3(FP_FDIV, 0, 0, 1)); break;
            }
            em_fpu_put(x, 0, 0);
            return 1;
        }
        if (reg <= 3) { /* FCMOVB / FCMOVE / FCMOVBE / FCMOVU */
            uint32_t mask = (reg == 0) ? CF_MASK : (reg == 1) ? ZF_MASK :
                            (reg == 2) ? (CF_MASK | ZF_MASK) : PF_MASK;
            em_fpu_fcmov(x, rm, mask, 1);
            return 1;
        }
        return 0;
    }

    if (op == 0xDB) {
        if (m.is_reg) {
            if (reg <= 3) { /* FCMOVNB / FCMOVNE / FCMOVNBE / FCMOVNU */
                uint32_t mask = (reg == 0) ? CF_MASK : (reg == 1) ? ZF_MASK :
                                (reg == 2) ? (CF_MASK | ZF_MASK) : PF_MASK;
                em_fpu_fcmov(x, rm, mask, 0);
                return 1;
            }
            if (reg == 4) {
                if (rm == 2) { /* FNCLEX */
                    EM(x, enc_ldr32_imm(9, C_REGS, OFF_FPU_SW));
                    em_li32(x, 0, 9, 9, 0x7F00u);
                    EM(x, enc_str32_imm(9, C_REGS, OFF_FPU_SW));
                    return 1;
                }
                if (rm == 3) { /* FNINIT */
                    em_const32(x, 9, 0x037Fu);
                    EM(x, enc_str32_imm(9, C_REGS, OFF_FPU_CW));
                    EM(x, enc_str32_imm(31, C_REGS, OFF_FPU_SW));
                    em_const32(x, 9, 0xFFFFu);
                    EM(x, enc_str32_imm(9, C_REGS, OFF_FPU_TW));
                    EM(x, enc_str32_imm(31, C_REGS, OFF_FPU_TOP));
                    return 1;
                }
                return 0;
            }
            if (reg == 5 || reg == 6) { /* FUCOMI / FCOMI */
                em_fpu_eflags_cmp(x, rm);
                return 1;
            }
            return 0;
        }
        if (reg <= 3) {
            em_ea(x, &m, x->seg);
            if (reg == 0) { /* FILD m32 */
                em_check(x, 4);
                EM(x, enc_ldst_reg(2, 1, 9, C_BASE, TADDR, OPT_UXTW, 0));
                EM(x, enc_fcvt_d_w(0, 9));
                em_fpu_push(x, 0);
                return 1;
            }
            /* FISTTP (/1), FIST (/2), FISTP (/3) m32 */
            if (reg == 3) em_fpu_pop(x, 0); else em_fpu_get(x, 0, 0);
            if (reg != 1) em_fpu_round(x, 0);
            EM(x, enc_fcvtzs_w_d(9, 0));
            em_check(x, 4);
            EM(x, enc_ldst_reg(2, 0, 9, C_BASE, TADDR, OPT_UXTW, 0));
            em_store_tail(x);
            return 1;
        }
        return 0;
    }

    if (op == 0xDC) { /* register form: ST(rm) op= ST(0) */
        if (!m.is_reg) return 0;
        if (reg == 2 || reg == 3) return 0;
        em_fpu_get(x, 0, rm); /* d0 = ST(rm) */
        em_fpu_get(x, 1, 0);  /* d1 = ST(0) */
        switch (reg) {
            case 0: EM(x, enc_fp3(FP_FADD, 0, 0, 1)); break; /* ST(i) + ST(0) */
            case 1: EM(x, enc_fp3(FP_FMUL, 0, 0, 1)); break;
            case 4: EM(x, enc_fp3(FP_FSUB, 0, 1, 0)); break; /* ST(0) - ST(i) */
            case 5: EM(x, enc_fp3(FP_FSUB, 0, 0, 1)); break; /* ST(i) - ST(0) */
            case 6: EM(x, enc_fp3(FP_FDIV, 0, 1, 0)); break; /* ST(0) / ST(i) */
            default: EM(x, enc_fp3(FP_FDIV, 0, 0, 1)); break; /* ST(i) / ST(0) */
        }
        em_fpu_put(x, rm, 0);
        return 1;
    }

    if (op == 0xDD) {
        if (!m.is_reg) {
            if (reg == 0) { /* FLD m64 */
                em_ea(x, &m, x->seg);
                em_fpu_ld64(x, 0);
                em_fpu_push(x, 0);
                return 1;
            }
            if (reg == 1) { /* FISTTP m64 */
                em_ea(x, &m, x->seg);
                em_fpu_pop(x, 0);
                EM(x, enc_fcvtzs_x_d(9, 0));
                em_check(x, 8);
                EM(x, enc_ldst_reg(3, 0, 9, C_BASE, TADDR, OPT_UXTW, 0));
                em_store_tail(x);
                return 1;
            }
            if (reg == 2 || reg == 3) { /* FST / FSTP m64 */
                em_ea(x, &m, x->seg);
                em_fpu_get(x, 0, 0);
                if (reg == 3) em_fpu_top_add(x, 1);
                em_fpu_st64(x, 0);
                return 1;
            }
            return 0;
        }
        if (reg == 2) { em_fpu_get(x, 0, 0); em_fpu_put(x, rm, 0); return 1; } /* FST ST(i) */
        if (reg == 3) { /* FSTP ST(i) */
            em_fpu_get(x, 0, 0);
            em_fpu_put(x, rm, 0);
            em_fpu_top_add(x, 1);
            return 1;
        }
        if (reg == 4 || reg == 5) { /* FUCOM / FUCOMP ST(i) */
            em_fpu_get(x, 0, rm);
            em_fpu_get(x, 1, 0);
            em_fpu_set_cc(x, 1, 0);
            if (reg == 5) em_fpu_top_add(x, 1);
            return 1;
        }
        return 0;
    }

    if (op == 0xDE) { /* register form: pop after the operation */
        if (!m.is_reg) return 0;
        if (reg == 3) { /* FCOMPP (rm == 1) */
            if (rm != 1) return 0;
            em_fpu_get(x, 0, 1);
            em_fpu_get(x, 1, 0);
            em_fpu_set_cc(x, 1, 0);
            em_fpu_top_add(x, 1);
            em_fpu_top_add(x, 1);
            return 1;
        }
        if (reg == 2) return 0;
        em_fpu_get(x, 0, rm); /* d0 = ST(rm) */
        em_fpu_get(x, 1, 0);  /* d1 = ST(0) */
        switch (reg) {
            case 0: EM(x, enc_fp3(FP_FADD, 0, 0, 1)); break; /* ST(i) + ST(0) */
            case 1: EM(x, enc_fp3(FP_FMUL, 0, 0, 1)); break;
            case 4: EM(x, enc_fp3(FP_FSUB, 0, 1, 0)); break; /* ST(0) - ST(i) */
            case 5: EM(x, enc_fp3(FP_FSUB, 0, 0, 1)); break; /* ST(i) - ST(0) */
            case 6: EM(x, enc_fp3(FP_FDIV, 0, 1, 0)); break; /* ST(0) / ST(i) */
            default: EM(x, enc_fp3(FP_FDIV, 0, 0, 1)); break; /* ST(i) / ST(0) */
        }
        em_fpu_put(x, rm, 0);
        em_fpu_top_add(x, 1);
        return 1;
    }

    if (op == 0xDF) {
        if (m.is_reg) {
            if (reg == 4 && rm == 0) { /* FNSTSW AX */
                EM(x, enc_ldr32_imm(9, C_REGS, OFF_FPU_SW));
                em_li32(x, 0, 9, 9, ~0x3800u & 0xFFFFFFFFu);
                EM(x, enc_ldr32_imm(10, C_REGS, OFF_FPU_TOP));
                EM(x, enc_lsl_imm(10, 10, 11));
                EM(x, enc_uxth(10, 10));
                EM(x, enc_logical_reg(1, 0, 0, 9, 9, 10, 0, 0));
                st_r16(x, 0, 9);
                return 1;
            }
            if (reg == 5 || reg == 6) { /* FUCOMIP / FCOMIP */
                em_fpu_eflags_cmp(x, rm);
                em_fpu_top_add(x, 1);
                return 1;
            }
            if (reg == 0) { /* FFREEP ST(i) */
                em_fpu_top_add(x, 1);
                return 1;
            }
            return 0;
        }
        em_ea(x, &m, x->seg);
        if (reg == 0) { /* FILD m16 */
            em_check(x, 2);
            EM(x, enc_ldst_reg(1, 1, 9, C_BASE, TADDR, OPT_UXTW, 0));
            EM(x, enc_sxth(9, 9));
            EM(x, enc_fcvt_d_w(0, 9));
            em_fpu_push(x, 0);
            return 1;
        }
        if (reg == 5) { /* FILD m64 */
            em_check(x, 8);
            EM(x, enc_ldst_reg(3, 1, 9, C_BASE, TADDR, OPT_UXTW, 0));
            EM(x, enc_fcvt_d_x(0, 9));
            em_fpu_push(x, 0);
            return 1;
        }
        if (reg == 1 || reg == 2 || reg == 3) { /* FISTTP/FIST/FISTP m16 */
            if (reg == 3 || reg == 1) em_fpu_pop(x, 0); else em_fpu_get(x, 0, 0);
            if (reg != 1) em_fpu_round(x, 0);
            EM(x, enc_fcvtzs_w_d(9, 0));
            em_check(x, 2);
            EM(x, enc_ldst_reg(1, 0, 9, C_BASE, TADDR, OPT_UXTW, 0));
            em_store_tail(x);
            return 1;
        }
        if (reg == 7) { /* FISTP m64 */
            em_fpu_pop(x, 0);
            em_fpu_round(x, 0);
            EM(x, enc_fcvtzs_x_d(9, 0));
            em_check(x, 8);
            EM(x, enc_ldst_reg(3, 0, 9, C_BASE, TADDR, OPT_UXTW, 0));
            em_store_tail(x);
            return 1;
        }
        return 0;
    }
    return 0;
}

/* Emit x86 flag state from the NZCV of the just-executed arm64 op.
 * WA/WB hold the operands, WR the (possibly shifted-left for 8/16-bit)
 * result. shift is 24/16/0. kind: 0 add, 1 sub, 2 logic, 3 inc/dec.
 * Leaves the unshifted result in WR. clear_off: TBL_OFF_CLEAR or KEEPCF. */
static void em_finish_alu(Ctx *x, int kind, uint32_t clear_off, int shift) {
    EM(x, enc_mrs(14, SYS_NZCV));            /* capture NZCV before shifting */
    EM(x, enc_lsr_imm(14, 14, 28));          /* index 0..15 */
    if (shift) EM(x, enc_lsr_imm(WR, WR, shift));
    if (kind == 0) {
        EM(x, enc_ldst_reg(2, 1, 15, C_TAB, 14, OPT_UXTW, 1));
    } else {
        uint32_t off = (kind == 1) ? TBL_OFF_SUB : (kind == 2 ? TBL_OFF_LOGIC : TBL_OFF_INCDEC);
        EM(x, enc_addsub_imm(0, 0, 1, 13, C_TAB, off, 0));
        EM(x, enc_ldst_reg(2, 1, 15, 13, 14, OPT_UXTW, 1));
    }
    /* parity of the low byte of the result */
    EM(x, enc_ldr64_imm(14, C_TAB, TBL_OFF_PARITY));
    EM(x, enc_uxtb(16, WR));
    EM(x, enc_ldst_reg(0, 1, 16, 14, 16, OPT_UXTW, 0));
    EM(x, enc_logical_reg(1, 0, 0, 15, 15, 16, 0, 0));
    if (kind != 2) {
        if (shift) {
            /* WA/WB are already left-shifted; align the unshifted result too */
            EM(x, enc_logical_reg(2, 0, 0, 13, WA, WB, 0, 0));
            EM(x, enc_lsl_imm(16, WR, shift));
            EM(x, enc_logical_reg(2, 0, 0, 13, 13, 16, 0, 0));
            EM(x, enc_lsr_imm(13, 13, shift));
        } else {
            EM(x, enc_logical_reg(2, 0, 0, 13, WA, WB, 0, 0));
            EM(x, enc_logical_reg(2, 0, 0, 13, 13, WR, 0, 0));
        }
        em_li32(x, 0, 13, 13, 0x10u);        /* and w13, w13, #0x10 (AF bit) */
        EM(x, enc_logical_reg(1, 0, 0, 15, 15, 13, 0, 0));
    }
    EM(x, enc_ldr32_imm(14, C_REGS, OFF_EFLAGS));
    EM(x, enc_ldr32_imm(13, C_TAB, clear_off));
    EM(x, enc_logical_reg(0, 0, 0, 14, 14, 13, 0, 0));
    EM(x, enc_logical_reg(1, 0, 0, 14, 14, 15, 0, 0));
    EM(x, enc_str32_imm(14, C_REGS, OFF_EFLAGS));
}

/* Evaluate x86 ALU op (0 ADD,1 OR,2 ADC,3 SBB,4 AND,5 SUB,6 XOR,7 CMP) on
 * zero-extended operands WA, WB at `width` bits. Result in WR, flags set. */
static void em_alu(Ctx *x, int op, int width) {
    int shift = (width == 8) ? 24 : (width == 16) ? 16 : 0;
    if (shift) {
        EM(x, enc_lsl_imm(WA, WA, shift));
        EM(x, enc_lsl_imm(WB, WB, shift));
    }
    switch (op) {
        case 0: /* ADD */
            EM(x, enc_addsub_reg(0, 1, 0, WR, WA, WB, 0, 0));
            em_finish_alu(x, 0, TBL_OFF_CLEAR, shift);
            break;
        case 1: /* OR */
            EM(x, enc_logical_reg(1, 0, 0, WR, WA, WB, 0, 0));
            EM(x, enc_logical_reg(3, 0, 0, WR, WR, WR, 0, 0)); /* ands w6, w6, w6 */
            em_finish_alu(x, 2, TBL_OFF_CLEAR, shift);
            break;
        case 2: /* ADC */
        case 3: /* SBB */
            EM(x, enc_ldr32_imm(3, C_REGS, OFF_EFLAGS));
            em_li32(x, 0, 3, 3, 1u);
            /* ARM SBC/SBCS subtracts 1-C, so SBB needs the inverted carry. */
            if (op == 3) EM(x, (uint32_t)enc_logical_imm32(2, 3, 3, 1u)); /* eor w3, w3, #1 */
            EM(x, enc_addsub_imm(1, 1, 0, 31, 3, 1, 0)); /* cmp w3, #1 -> C = CF */
            if (shift) {
                /* For 8/16-bit ops, do the arithmetic in 64-bit with the
                 * operands shifted to the top: the 64-bit carry/overflow then
                 * match the small width (ADCS adds its carry at bit 0, which
                 * is below the shifted value, so ADC adds CF at the width
                 * bit afterwards without touching NZCV). w8/w9 hold the
                 * shifted operands (WA/WB stay as the shift-left values
                 * em_finish_alu needs for AF). */
                EM(x, enc_logical_reg(1, 0, 0, 8, 31, WA, 0, 0)); /* w8 = WA */
                EM(x, enc_logical_reg(1, 0, 0, 9, 31, WB, 0, 0)); /* w9 = WB */
                EM(x, enc_lsl_imm64(8, 8, 32));
                EM(x, enc_lsl_imm64(9, 9, 32));
                EM(x, enc_adc_reg(op == 3 ? 1 : 0, 1, WR, 8, 9) | 0x80000000u);
                EM(x, enc_sbfm(1, 2, WR, WR, 32, 63)); /* lsr x6, x6, #32 */
                if (op == 2) {
                    EM(x, enc_addsub_reg(0, 0, 0, WR, WR, 3, 0, shift));
                }
            } else {
                EM(x, enc_adc_reg(op == 3 ? 1 : 0, 1, WR, WA, WB));
            }
            em_finish_alu(x, op == 3 ? 1 : 0, TBL_OFF_CLEAR, shift);
            break;
        case 4: /* AND */
            EM(x, enc_logical_reg(3, 0, 0, WR, WA, WB, 0, 0)); /* ands w6, w4, w5 */
            em_finish_alu(x, 2, TBL_OFF_CLEAR, shift);
            break;
        case 5: /* SUB */
        case 7: /* CMP */
            EM(x, enc_addsub_reg(1, 1, 0, WR, WA, WB, 0, 0)); /* subs w6, w4, w5 */
            em_finish_alu(x, 1, TBL_OFF_CLEAR, shift);
            break;
        case 6: /* XOR */
            EM(x, enc_logical_reg(2, 0, 0, WR, WA, WB, 0, 0));
            EM(x, enc_logical_reg(3, 0, 0, WR, WR, WR, 0, 0)); /* ands w6, w6, w6 */
            em_finish_alu(x, 2, TBL_OFF_CLEAR, shift);
            break;
    }
}

/* Read r/m operand into rd (zero-extended) for the given width. */
static void em_read_rm(Ctx *x, const JitModRM *m, int width, int rd) {
    if ((width == 32 && m->is_reg) || m->is_reg) {
        if (width == 32) ld_gpr(x, m->rm, rd);
        else if (width == 16) ld_r16(x, m->rm, rd);
        else ld_r8(x, m->rm, rd);
        return;
    }
    em_ea(x, m, x->seg);
    em_load_mem(x, (width == 32) ? 4u : (width == 16 ? 2u : 1u), rd);
}
/* Read the `reg` field operand into rd. */
static void em_read_reg_field(Ctx *x, int r, int width, int rd) {
    if (width == 32) ld_gpr(x, r, rd);
    else if (width == 16) ld_r16(x, r, rd);
    else ld_r8(x, r, rd);
}
/* Write rs to r/m operand at width. */
static void em_write_rm(Ctx *x, const JitModRM *m, int width, int rs) {
    if (m->is_reg) {
        if (width == 32) st_gpr(x, m->rm, rs);
        else if (width == 16) st_r16(x, m->rm, rs);
        else st_r8(x, m->rm, rs);
        return;
    }
    em_ea(x, m, x->seg);
    em_store_mem(x, (width == 32) ? 4u : (width == 16 ? 2u : 1u), rs);
}
/* Write rs to the `reg` field register at width. */
static void em_write_reg_field(Ctx *x, int r, int width, int rs) {
    if (width == 32) st_gpr(x, r, rs);
    else if (width == 16) st_r16(x, r, rs);
    else st_r8(x, r, rs);
}

/* Compute x86 condition `cc` (0..15) into w16 (0/1). Clobbers w13..w16. */
static void em_eval_cc(Ctx *x, int cc) {
    EM(x, enc_ldr32_imm(13, C_REGS, OFF_EFLAGS));
    switch (cc & 15) {
        case 0x0: /* O */
            em_li32(x, 3, 31, 13, OF_MASK); EM(x, enc_cset(16, COND_NE, 0)); break;
        case 0x1:
            em_li32(x, 3, 31, 13, OF_MASK); EM(x, enc_cset(16, COND_EQ, 0)); break;
        case 0x2: /* B */
            em_li32(x, 3, 31, 13, CF_MASK); EM(x, enc_cset(16, COND_NE, 0)); break;
        case 0x3:
            em_li32(x, 3, 31, 13, CF_MASK); EM(x, enc_cset(16, COND_EQ, 0)); break;
        case 0x4: /* E */
            em_li32(x, 3, 31, 13, ZF_MASK); EM(x, enc_cset(16, COND_NE, 0)); break;
        case 0x5:
            em_li32(x, 3, 31, 13, ZF_MASK); EM(x, enc_cset(16, COND_EQ, 0)); break;
        case 0x6: /* BE: CF|ZF */
            em_li32(x, 3, 31, 13, CF_MASK); EM(x, enc_cset(16, COND_NE, 0));
            em_li32(x, 3, 31, 13, ZF_MASK); EM(x, enc_cset(15, COND_NE, 0));
            EM(x, enc_logical_reg(1, 0, 0, 16, 16, 15, 0, 0)); break;
        case 0x7: /* A: !CF & !ZF */
            em_li32(x, 3, 31, 13, CF_MASK); EM(x, enc_cset(16, COND_EQ, 0));
            em_li32(x, 3, 31, 13, ZF_MASK); EM(x, enc_cset(15, COND_EQ, 0));
            EM(x, enc_logical_reg(0, 0, 0, 16, 16, 15, 0, 0)); break;
        case 0x8: /* S */
            em_li32(x, 3, 31, 13, SF_MASK); EM(x, enc_cset(16, COND_NE, 0)); break;
        case 0x9:
            em_li32(x, 3, 31, 13, SF_MASK); EM(x, enc_cset(16, COND_EQ, 0)); break;
        case 0xA: /* P */
            em_li32(x, 3, 31, 13, PF_MASK); EM(x, enc_cset(16, COND_NE, 0)); break;
        case 0xB:
            em_li32(x, 3, 31, 13, PF_MASK); EM(x, enc_cset(16, COND_EQ, 0)); break;
        case 0xC: /* L: SF != OF */
        case 0xD: /* GE: SF == OF */
        case 0xE: /* LE: ZF | (SF != OF) */
        case 0xF: { /* G: !ZF & (SF == OF) */
            /* bit 7 of (eflags ^ (eflags >> 4)) is SF ^ OF */
            EM(x, enc_logical_reg(2, 0, 0, 14, 13, 13, 1, 4)); /* eor w14, w13, w13, lsr #4 */
            em_li32(x, 3, 31, 14, 0x80u);
            if ((cc & 15) == 0xC) {
                EM(x, enc_cset(16, COND_NE, 0));
            } else if ((cc & 15) == 0xD) {
                EM(x, enc_cset(16, COND_EQ, 0));
            } else if ((cc & 15) == 0xE) {
                EM(x, enc_cset(16, COND_NE, 0));
                em_li32(x, 3, 31, 13, ZF_MASK);
                EM(x, enc_cset(15, COND_NE, 0));
                EM(x, enc_logical_reg(1, 0, 0, 16, 16, 15, 0, 0));
            } else {
                EM(x, enc_cset(16, COND_EQ, 0));
                em_li32(x, 3, 31, 13, ZF_MASK);
                EM(x, enc_cset(15, COND_EQ, 0));
                EM(x, enc_logical_reg(0, 0, 0, 16, 16, 15, 0, 0));
            }
            break;
        }
    }
}

/* push32 of value in wSrc: ESP -= 4; store; fault leaves ESP decremented. */
static void em_push32(Ctx *x, int src) {
    if (src != 3) EM(x, enc_logical_reg(1, 0, 0, 3, 31, src, 0, 0));
    EM(x, enc_addsub_imm(1, 0, 0, kGuestReg[REG_ESP], kGuestReg[REG_ESP], 4, 0));
    EM(x, enc_logical_reg(1, 0, 0, TADDR, 31, kGuestReg[REG_ESP], 0, 0));
    em_store_mem(x, 4, 3);
}
/* push16 of value in wSrc: ESP -= 2; store 16 bits. */
static void em_push16(Ctx *x, int src) {
    if (src != 3) EM(x, enc_logical_reg(1, 0, 0, 3, 31, src, 0, 0));
    EM(x, enc_addsub_imm(1, 0, 0, kGuestReg[REG_ESP], kGuestReg[REG_ESP], 2, 0));
    EM(x, enc_logical_reg(1, 0, 0, TADDR, 31, kGuestReg[REG_ESP], 0, 0));
    em_store_mem(x, 2, 3);
}
/* pop32 into wDst: ESP += 4 like pop32() in x86_mem.h, which increments ESP
 * whether or not the load faults. */
static void em_pop32(Ctx *x, int dst) {
    EM(x, enc_logical_reg(1, 0, 0, TADDR, 31, kGuestReg[REG_ESP], 0, 0));
    EM(x, enc_addsub_imm(0, 0, 0, kGuestReg[REG_ESP], kGuestReg[REG_ESP], 4, 0));
    em_load_mem(x, 4, dst);
}
static void em_pop16(Ctx *x, int dst) {
    EM(x, enc_logical_reg(1, 0, 0, TADDR, 31, kGuestReg[REG_ESP], 0, 0));
    EM(x, enc_addsub_imm(0, 0, 0, kGuestReg[REG_ESP], kGuestReg[REG_ESP], 2, 0));
    em_load_mem(x, 2, dst);
}

/* ---------------------------------------------------- exit / epilogue --- */
static int g_epilogue_label_dummy; /* not used; epilogue label is per-block ctx */

static void em_prologue(Ctx *x) {
    /* frame: [sp+0] x19,x20 ... [sp+32] x23,x24 ... [sp+80] x29,x30 */
    EM(x, enc_addsub_imm(1, 0, 1, 31, 31, JIT_FRAME_SIZE, 0)); /* sub sp, sp, #112 */
    EM(x, enc_stp_x(29, 30, 31, 10, STP_SIGNED));
    EM(x, enc_stp_x(27, 28, 31, 8, STP_SIGNED));
    EM(x, enc_stp_x(25, 26, 31, 6, STP_SIGNED));
    EM(x, enc_stp_x(23, 24, 31, 4, STP_SIGNED));
    EM(x, enc_stp_x(21, 22, 31, 2, STP_SIGNED));
    EM(x, enc_stp_x(19, 20, 31, 0, STP_SIGNED));
    /* x19 = CpuState*, x20 = guest base, x21 = &g_tables (arg2) */
    EM(x, enc_logical_reg(1, 0, 1, C_REGS, 31, 0, 0, 0));
    EM(x, enc_logical_reg(1, 0, 1, C_BASE, 31, 1, 0, 0));
    EM(x, enc_logical_reg(1, 0, 1, C_TAB, 31, 2, 0, 0));
    /* 0.16.48: x29 holds the current block entry eip for chained jump checks;
     * the C caller's x29 was saved above and is restored at exit. */
    em_const32(x, 29, x->entry_eip);
    for (int r = 0; r < 7; r++) EM(x, enc_ldr32_imm(kGuestReg[r], C_REGS, OFF_GPR(r)));
    /* no self-modifying store seen yet (flag lives in g_tables, not x18:
     * x18 is the reserved platform register on Apple arm64) */
    EM(x, enc_str32_imm(31, C_TAB, TBL_OFF_INVAL));
}

static void em_update_counts(Ctx *x, uint32_t n) {
    EM(x, enc_ldr64_imm(9, C_REGS, OFF_INSNS));
    EM(x, enc_addsub_imm(0, 0, 1, 9, 9, n, 0));
    EM(x, enc_str64_imm(9, C_REGS, OFF_INSNS));
    EM(x, enc_ldr64_imm(9, C_REGS, OFF_TSC));
    EM(x, enc_addsub_imm(0, 0, 1, 9, 9, n * 4u, 0));
    EM(x, enc_str64_imm(9, C_REGS, OFF_TSC));
}
static void em_store_cached(Ctx *x) {
    for (int r = 0; r < 7; r++) EM(x, enc_str32_imm(kGuestReg[r], C_REGS, OFF_GPR(r)));
}
static void em_exit_to(Ctx *x, int epilogue, uint32_t eip_const, uint32_t count, uint32_t code) {
    em_const32(x, 16, eip_const);
    EM(x, enc_str32_imm(16, C_REGS, OFF_EIP));
    em_update_counts(x, count);
    EM(x, enc_movz(0, 0, code, 0));
    em_b_fix(x, epilogue);
}

static void em_exit_dyn(Ctx *x, int epilogue, int src, uint32_t count, uint32_t code) {
    EM(x, enc_str32_imm(src, C_REGS, OFF_EIP));
    em_update_counts(x, count);
    EM(x, enc_movz(0, 0, code, 0));
    em_b_fix(x, epilogue);
}
static void em_chain_jump(Ctx *x) {
    EM(x, enc_ldr64_imm(16, C_TAB, TBL_OFF_CHAIN_DISPATCH));
    EM(x, 0xD61F0000u | (16u << 5)); /* br x16 */
}
static void em_exit_chain_to(Ctx *x, uint32_t eip_const, uint32_t count) {
    em_const32(x, 16, eip_const);
    EM(x, enc_str32_imm(16, C_REGS, OFF_EIP));
    em_update_counts(x, count);
    em_chain_jump(x);
}
static void em_exit_chain_dyn(Ctx *x, int src, uint32_t count) {
    EM(x, enc_str32_imm(src, C_REGS, OFF_EIP));
    em_update_counts(x, count);
    em_chain_jump(x);
}

/* Replace CF|OF in eflags with w14 (0/1 -> both bits). Clobbers w13, w14, w15. */
static void em_set_cfof(Ctx *x, int w14) {
    EM(x, enc_ldr32_imm(13, C_REGS, OFF_EFLAGS));
    em_const32(x, 15, ~(CF_MASK | OF_MASK) & 0xFFFFFFFFu);
    EM(x, enc_logical_reg(0, 0, 0, 13, 13, 15, 0, 0));
    EM(x, enc_lsl_imm(15, w14, 11));
    EM(x, enc_logical_reg(1, 0, 0, 13, 13, 15, 0, 0));
    EM(x, enc_logical_reg(1, 0, 0, 13, 13, w14, 0, 0));
    EM(x, enc_str32_imm(13, C_REGS, OFF_EFLAGS));
}

static uint32_t enc_sxtw_w(int xd, int wn) {
    return 0x93407C00u | ((uint32_t)wn << 5) | (uint32_t)xd; /* sxtw xd, wn */
}
static uint32_t enc_madd64(int xd, int xn, int xm, int xa) {
    return 0x9B000000u | ((uint32_t)xm << 16) | ((uint32_t)xa << 10) |
           ((uint32_t)xn << 5) | (uint32_t)xd;
}
static uint32_t enc_ccmp(int rn, int rm, int nzcv, int cond) {
    return 0x7A400000u | ((uint32_t)rm << 16) | ((uint32_t)cond << 12) |
           ((uint32_t)rn << 5) | (uint32_t)(nzcv & 15);
}
static uint32_t enc_ccmn(int rn, int rm, int nzcv, int cond) {
    return 0x3A400000u | ((uint32_t)rm << 16) | ((uint32_t)cond << 12) |
           ((uint32_t)rn << 5) | (uint32_t)(nzcv & 15);
}

/* ------------------------------------------------- instruction translate - */
static void em_incdec_reg(Ctx *x, int r, int width, int is_dec) {
    if (width == 32) ld_gpr(x, r, WA); else ld_r16(x, r, WA);
    em_const32(x, WB, 1);
    int shift = (width == 16) ? 16 : 0;
    if (shift) { EM(x, enc_lsl_imm(WA, WA, shift)); EM(x, enc_lsl_imm(WB, WB, shift)); }
    if (is_dec) EM(x, enc_addsub_reg(1, 1, 0, WR, WA, WB, 0, 0));
    else        EM(x, enc_addsub_reg(0, 1, 0, WR, WA, WB, 0, 0));
    em_finish_alu(x, 3, TBL_OFF_KEEPCF, shift);
    if (width == 32) st_gpr(x, r, WR); else st_r16(x, r, WR);
}

static void em_incdec_rm(Ctx *x, const JitModRM *m, int width, int is_dec) {
    em_read_rm(x, m, width, WA);
    em_const32(x, WB, 1);
    int shift = (width == 8) ? 24 : (width == 16 ? 16 : 0);
    if (shift) { EM(x, enc_lsl_imm(WA, WA, shift)); EM(x, enc_lsl_imm(WB, WB, shift)); }
    if (is_dec) EM(x, enc_addsub_reg(1, 1, 0, WR, WA, WB, 0, 0));
    else        EM(x, enc_addsub_reg(0, 1, 0, WR, WA, WB, 0, 0));
    em_finish_alu(x, 3, TBL_OFF_KEEPCF, shift);
    em_write_rm(x, m, width, WR);
}

static void do_alu_rm_reg(Ctx *x, int op, int width, const JitModRM *m, int dir) {
    if (dir == 0) {
        em_read_rm(x, m, width, WA);
        em_read_reg_field(x, m->reg, width, WB);
        em_alu(x, op, width);
        if (op != 7) em_write_rm(x, m, width, WR);
    } else {
        em_read_reg_field(x, m->reg, width, WA);
        em_read_rm(x, m, width, WB);
        em_alu(x, op, width);
        if (op != 7) em_write_reg_field(x, m->reg, width, WR);
    }
}

static void do_alu_rm_imm(Ctx *x, int op, int width, const JitModRM *m, uint32_t imm) {
    em_read_rm(x, m, width, WA);
    em_const32(x, WB, imm);
    em_alu(x, op, width);
    if (op != 7) em_write_rm(x, m, width, WR);
}

static void em_test_op(Ctx *x, int width) {
    /* WA & WB, flags only (logic flags), result ignored */
    int shift = (width == 8) ? 24 : (width == 16 ? 16 : 0);
    if (shift) { EM(x, enc_lsl_imm(WA, WA, shift)); EM(x, enc_lsl_imm(WB, WB, shift)); }
    EM(x, enc_logical_reg(3, 0, 0, WR, WA, WB, 0, 0)); /* ands w6, w4, w5 */
    em_finish_alu(x, 2, TBL_OFF_CLEAR, shift);
}

/* SETcc r/m8: write 0/1 to an 8-bit destination. */
static void em_setcc(Ctx *x, int cc, const JitModRM *m) {
    em_eval_cc(x, cc);
    int shift = 0; /* w16 is 0 or 1; write low byte */
    (void)shift;
    if (m->is_reg) {
        st_r8(x, m->rm, 16);
    } else {
        /* em_ea clobbers w16, so move the 0/1 result to WA first */
        EM(x, enc_logical_reg(1, 0, 0, WA, 31, 16, 0, 0));
        em_ea(x, m, x->seg);
        em_store_mem(x, 1, WA);
    }
}

static void em_and1(Ctx *x, int rd, int rn) {
    e32(&x->a, (uint32_t)enc_logical_imm32(0, rd, rn, 1u));
}

/* Emit a shift (op: 4/6 SHL, 5 SHR, 7 SAR) of the zero-extended WA by WB
 * (0..31). Result in WR; flags updated like exec_shift8/16/32. A count of 0
 * leaves both the value and the flags unchanged. */
static void em_shift(Ctx *x, int op, int width) {
    if (op == 6) op = 4;
    int done = new_label(x);
    EM(x, enc_logical_reg(1, 0, 0, WR, 31, WA, 0, 0)); /* w6 = w4 */
    em_cbz_fix(x, 0, 0, WB, done);
    em_const32(x, 7, 0);                               /* w7 = CF bit */
    if (width == 32) {
        if (op == 4) {
            EM(x, enc_dp2(DP2_LSLV, WR, WA, WB));
            EM(x, enc_addsub_reg(1, 1, 0, 13, 31, WB, 0, 0)); /* neg w13, w5 */
            EM(x, enc_dp2(DP2_LSRV, 7, WA, 13));
        } else {
            EM(x, enc_dp2(op == 5 ? DP2_LSRV : DP2_ASRV, WR, WA, WB));
            EM(x, enc_addsub_imm(1, 0, 0, 13, WB, 1, 0));     /* sub w13, w5, #1 */
            EM(x, enc_dp2(DP2_LSRV, 7, WA, 13));
        }
        em_and1(x, 7, 7);
    } else if (width == 16) {
        if (op == 4) {
            int cfdone = new_label(x);
            EM(x, enc_addsub_imm(1, 1, 0, 31, WB, 17, 0));    /* cmp w5, #17 */
            em_bc_fix(x, COND_CS, cfdone);
            em_const32(x, 13, 16);
            EM(x, enc_addsub_reg(1, 0, 0, 13, 13, WB, 0, 0)); /* w13 = 16 - cnt */
            EM(x, enc_dp2(DP2_LSRV, 7, WA, 13));
            em_and1(x, 7, 7);
            bind_label(x, cfdone);
            int rzero = new_label(x), rdone = new_label(x);
            EM(x, enc_addsub_imm(1, 1, 0, 31, WB, 16, 0));    /* cmp w5, #16 */
            em_bc_fix(x, COND_CS, rzero);
            EM(x, enc_dp2(DP2_LSLV, WR, WA, WB));
            EM(x, enc_uxth(WR, WR));
            em_b_fix(x, rdone);
            bind_label(x, rzero);
            em_const32(x, WR, 0);
            bind_label(x, rdone);
        } else if (op == 5) {
            int cfdone = new_label(x);
            EM(x, enc_addsub_imm(1, 1, 0, 31, WB, 17, 0));
            em_bc_fix(x, COND_CS, cfdone);
            EM(x, enc_addsub_imm(1, 0, 0, 13, WB, 1, 0));
            EM(x, enc_dp2(DP2_LSRV, 7, WA, 13));
            em_and1(x, 7, 7);
            bind_label(x, cfdone);
            int rzero = new_label(x), rdone = new_label(x);
            EM(x, enc_addsub_imm(1, 1, 0, 31, WB, 16, 0));
            em_bc_fix(x, COND_CS, rzero);
            EM(x, enc_dp2(DP2_LSRV, WR, WA, WB));
            em_b_fix(x, rdone);
            bind_label(x, rzero);
            em_const32(x, WR, 0);
            bind_label(x, rdone);
        } else { /* SAR */
            EM(x, enc_sxth(8, WA));
            int rbig = new_label(x), rdone = new_label(x);
            EM(x, enc_addsub_imm(1, 1, 0, 31, WB, 16, 0));
            em_bc_fix(x, COND_CS, rbig);
            EM(x, enc_dp2(DP2_ASRV, WR, 8, WB));
            EM(x, enc_uxth(WR, WR));
            EM(x, enc_addsub_imm(1, 0, 0, 13, WB, 1, 0));
            EM(x, enc_dp2(DP2_LSRV, 7, WA, 13));
            em_and1(x, 7, 7);
            em_b_fix(x, rdone);
            bind_label(x, rbig);
            EM(x, enc_asr_imm(WR, 8, 15));
            EM(x, enc_uxth(WR, WR));
            EM(x, enc_lsr_imm(7, WA, 15));
            em_and1(x, 7, 7);
            bind_label(x, rdone);
        }
    } else { /* 8-bit */
        if (op == 4) {
            int cfdone = new_label(x);
            EM(x, enc_addsub_imm(1, 1, 0, 31, WB, 9, 0));     /* cmp w5, #9 */
            em_bc_fix(x, COND_CS, cfdone);
            em_const32(x, 13, 8);
            EM(x, enc_addsub_reg(1, 0, 0, 13, 13, WB, 0, 0)); /* w13 = 8 - cnt */
            EM(x, enc_dp2(DP2_LSRV, 7, WA, 13));
            em_and1(x, 7, 7);
            bind_label(x, cfdone);
            int rzero = new_label(x), rdone = new_label(x);
            EM(x, enc_addsub_imm(1, 1, 0, 31, WB, 8, 0));     /* cmp w5, #8 */
            em_bc_fix(x, COND_CS, rzero);
            EM(x, enc_dp2(DP2_LSLV, WR, WA, WB));
            EM(x, enc_uxtb(WR, WR));
            em_b_fix(x, rdone);
            bind_label(x, rzero);
            em_const32(x, WR, 0);
            bind_label(x, rdone);
        } else if (op == 5) {
            int cfdone = new_label(x);
            EM(x, enc_addsub_imm(1, 1, 0, 31, WB, 9, 0));
            em_bc_fix(x, COND_CS, cfdone);
            EM(x, enc_addsub_imm(1, 0, 0, 13, WB, 1, 0));
            EM(x, enc_dp2(DP2_LSRV, 7, WA, 13));
            em_and1(x, 7, 7);
            bind_label(x, cfdone);
            int rzero = new_label(x), rdone = new_label(x);
            EM(x, enc_addsub_imm(1, 1, 0, 31, WB, 8, 0));
            em_bc_fix(x, COND_CS, rzero);
            EM(x, enc_dp2(DP2_LSRV, WR, WA, WB));
            em_b_fix(x, rdone);
            bind_label(x, rzero);
            em_const32(x, WR, 0);
            bind_label(x, rdone);
        } else { /* SAR */
            EM(x, enc_sxtb(8, WA));
            int rbig = new_label(x), rdone = new_label(x);
            EM(x, enc_addsub_imm(1, 1, 0, 31, WB, 8, 0));
            em_bc_fix(x, COND_CS, rbig);
            EM(x, enc_dp2(DP2_ASRV, WR, 8, WB));
            EM(x, enc_uxtb(WR, WR));
            EM(x, enc_addsub_imm(1, 0, 0, 13, WB, 1, 0));
            EM(x, enc_dp2(DP2_LSRV, 7, WA, 13));
            em_and1(x, 7, 7);
            em_b_fix(x, rdone);
            bind_label(x, rbig);
            EM(x, enc_asr_imm(WR, 8, 7));
            EM(x, enc_uxtb(WR, WR));
            EM(x, enc_lsr_imm(7, WA, 7));
            em_and1(x, 7, 7);
            bind_label(x, rdone);
        }
    }
    /* logic flags from the result, then CF and (count==1) OF */
    int shift = (width == 8) ? 24 : (width == 16) ? 16 : 0;
    if (shift) EM(x, enc_lsl_imm(WR, WR, shift));
    EM(x, enc_logical_reg(3, 0, 0, 14, WR, WR, 0, 0)); /* ands w14, w6, w6 */
    em_finish_alu(x, 2, TBL_OFF_CLEAR, shift);
    EM(x, enc_ldr32_imm(14, C_REGS, OFF_EFLAGS));
    EM(x, enc_logical_reg(1, 0, 0, 14, 14, 7, 0, 0));
    if (op != 7) {
        int hb = (op == 4) ? WR : WA;
        EM(x, enc_lsr_imm(13, hb, width - 1));
        if (op == 4) EM(x, enc_logical_reg(2, 0, 0, 13, 13, 7, 0, 0));
        em_and1(x, 13, 13);
        EM(x, enc_addsub_imm(1, 1, 0, 31, WB, 1, 0));     /* cmp w5, #1 */
        EM(x, enc_csel(0, 0, 13, 13, 31, COND_EQ, 0));    /* csel w13,w13,wzr,eq */
        EM(x, enc_lsl_imm(13, 13, 11));                   /* OF = 0x800 */
        EM(x, enc_logical_reg(1, 0, 0, 14, 14, 13, 0, 0));
    }
    EM(x, enc_str32_imm(14, C_REGS, OFF_EFLAGS));
    bind_label(x, done);
}

/* 0.16.46: the hottest SSE moves (MOVUPS/MOVAPS/MOVDQU/MOVDQA and the
 * MOVSS/MOVSD scalar forms) are emitted inline with 128-bit LDR/STR Q or
 * 32/64-bit loads instead of calling the C helper. A load zeroes the
 * destination before the fault check to match mem_r128/mem_rf32/64. */
static int jit_sse_emit_fast(Ctx *x, uint8_t op2, const JitModRM *m) {
    int p = x->prefix_simd;
    if (m->is_reg && op2 >= 0x54 && op2 <= 0x57) {
        if (op2 == 0x57 && m->rm == m->reg) {
            EM(x, enc_str64_imm(31, C_REGS, OFF_XMM(m->reg)));
            EM(x, enc_str64_imm(31, C_REGS, OFF_XMM(m->reg) + 8u));
            return 1;
        }
        EM(x, enc_ldr64_imm(9, C_REGS, OFF_XMM(m->reg)));
        EM(x, enc_ldr64_imm(10, C_REGS, OFF_XMM(m->reg) + 8u));
        EM(x, enc_ldr64_imm(11, C_REGS, OFF_XMM(m->rm)));
        EM(x, enc_ldr64_imm(12, C_REGS, OFF_XMM(m->rm) + 8u));
        if (op2 == 0x54) {
            EM(x, enc_logical_reg(0, 0, 1, 9, 9, 11, 0, 0));
            EM(x, enc_logical_reg(0, 0, 1, 10, 10, 12, 0, 0));
        } else if (op2 == 0x55) {
            EM(x, enc_logical_reg(0, 1, 1, 9, 11, 9, 0, 0));
            EM(x, enc_logical_reg(0, 1, 1, 10, 12, 10, 0, 0));
        } else if (op2 == 0x56) {
            EM(x, enc_logical_reg(1, 0, 1, 9, 9, 11, 0, 0));
            EM(x, enc_logical_reg(1, 0, 1, 10, 10, 12, 0, 0));
        } else {
            EM(x, enc_logical_reg(2, 0, 1, 9, 9, 11, 0, 0));
            EM(x, enc_logical_reg(2, 0, 1, 10, 10, 12, 0, 0));
        }
        EM(x, enc_str64_imm(9, C_REGS, OFF_XMM(m->reg)));
        EM(x, enc_str64_imm(10, C_REGS, OFF_XMM(m->reg) + 8u));
        return 1;
    }
    int full_load = (op2 == 0x10 && p != 2 && p != 3) || op2 == 0x28 ||
                    (op2 == 0x6F && (p == 1 || p == 2));
    int full_store = (op2 == 0x11 && p != 2 && p != 3) || op2 == 0x29 ||
                     (op2 == 0x7F && (p == 1 || p == 2));
    if (full_load) {
        if (m->is_reg) {
            EM(x, enc_ldr_q_imm(0, C_REGS, OFF_XMM(m->rm)));
            EM(x, enc_str_q_imm(0, C_REGS, OFF_XMM(m->reg)));
        } else {
            EM(x, enc_str64_imm(31, C_REGS, OFF_XMM(m->reg)));
            EM(x, enc_str64_imm(31, C_REGS, OFF_XMM(m->reg) + 8u));
            em_ea(x, m, x->seg);
            em_check(x, 16);
            EM(x, enc_addsub_reg(0, 0, 1, 16, C_BASE, TADDR, 0, 0));
            EM(x, enc_ldr_q_imm(0, 16, 0));
            EM(x, enc_str_q_imm(0, C_REGS, OFF_XMM(m->reg)));
        }
        return 1;
    }
    if (full_store) {
        if (m->is_reg) {
            EM(x, enc_ldr_q_imm(0, C_REGS, OFF_XMM(m->reg)));
            EM(x, enc_str_q_imm(0, C_REGS, OFF_XMM(m->rm)));
        } else {
            EM(x, enc_ldr_q_imm(0, C_REGS, OFF_XMM(m->reg)));
            em_ea(x, m, x->seg);
            em_check(x, 16);
            EM(x, enc_addsub_reg(0, 0, 1, 16, C_BASE, TADDR, 0, 0));
            EM(x, enc_str_q_imm(0, 16, 0));
            em_store_tail(x);
        }
        return 1;
    }
    if (op2 == 0x10 && p == 2) { /* MOVSS xmm, xmm/m32 */
        if (m->is_reg) {
            EM(x, enc_ldr32_imm(9, C_REGS, OFF_XMM(m->rm)));
            EM(x, enc_str32_imm(9, C_REGS, OFF_XMM(m->reg)));
        } else {
            EM(x, enc_str64_imm(31, C_REGS, OFF_XMM(m->reg)));
            EM(x, enc_str64_imm(31, C_REGS, OFF_XMM(m->reg) + 8u));
            em_ea(x, m, x->seg);
            em_check(x, 4);
            EM(x, enc_ldst_reg(2, 1, 9, C_BASE, TADDR, OPT_UXTW, 0));
            EM(x, enc_str32_imm(9, C_REGS, OFF_XMM(m->reg)));
        }
        return 1;
    }
    if (op2 == 0x11 && p == 2) { /* MOVSS xmm/m32, xmm */
        EM(x, enc_ldr32_imm(9, C_REGS, OFF_XMM(m->reg)));
        if (m->is_reg) {
            EM(x, enc_str32_imm(9, C_REGS, OFF_XMM(m->rm)));
        } else {
            em_ea(x, m, x->seg);
            em_store_mem(x, 4, 9);
        }
        return 1;
    }
    if (op2 == 0x10 && p == 3) { /* MOVSD xmm, xmm/m64 */
        if (m->is_reg) {
            EM(x, enc_ldr64_imm(9, C_REGS, OFF_XMM(m->rm)));
            EM(x, enc_str64_imm(9, C_REGS, OFF_XMM(m->reg)));
        } else {
            EM(x, enc_str64_imm(31, C_REGS, OFF_XMM(m->reg)));
            EM(x, enc_str64_imm(31, C_REGS, OFF_XMM(m->reg) + 8u));
            em_ea(x, m, x->seg);
            em_check(x, 8);
            EM(x, enc_ldst_reg(3, 1, 9, C_BASE, TADDR, OPT_UXTW, 0));
            EM(x, enc_str64_imm(9, C_REGS, OFF_XMM(m->reg)));
        }
        return 1;
    }
    if (op2 == 0x11 && p == 3) { /* MOVSD xmm/m64, xmm */
        EM(x, enc_ldr64_imm(9, C_REGS, OFF_XMM(m->reg)));
        if (m->is_reg) {
            EM(x, enc_str64_imm(9, C_REGS, OFF_XMM(m->rm)));
        } else {
            em_ea(x, m, x->seg);
            em_store_mem64(x, 9);
        }
        return 1;
    }
    return 0;
}

/* 0.16.77: inline the common SSE arithmetic, compare, square root,
 * reciprocal and conversion forms. Before this every one of these opcodes
 * ended in the C helper (save the guest registers, call x86_jit_sse_step,
 * reload them), even though arm64 has the same IEEE operations natively.
 * Min/max use FCMP/FCSEL (scalar) or FCMGT/BSL (vector) so NaN and signed
 * zero match the interpreter's C expressions exactly. */
static uint32_t enc_fp_single(uint32_t base_double, int is_double) {
    return is_double ? base_double : (base_double & ~0x00400000u);
}
static uint32_t enc_fp_scalar3(uint32_t base_double, int is_double, int rd, int rn, int rm) {
    return enc_fp3(enc_fp_single(base_double, is_double), rd, rn, rm);
}
static uint32_t enc_fp_fcmp_op(int is_double, int rn, int rm) {
    return enc_fp3(enc_fp_single(FP_FCMP, is_double), 0, rn, rm);
}
static uint32_t enc_fp_fsqrt_op(int is_double, int rd, int rn) {
    uint32_t base = is_double ? 0x1E61C000u : 0x1E21C000u;
    return base | ((uint32_t)rn << 5) | (uint32_t)rd;
}
static uint32_t enc_fp_fcsel_op(int is_double, int rd, int rn, int rm, int cond) {
    uint32_t base = is_double ? 0x1E600C00u : 0x1E200C00u;
    return base | ((uint32_t)rm << 16) | ((uint32_t)cond << 12) |
           ((uint32_t)rn << 5) | (uint32_t)rd;
}
/* NEON single-precision / double-precision vector two-source op. base_q0 has
 * Q=0 and sz=0 already; the x86 XMM destination is always the 128-bit form. */
static uint32_t enc_vec_fp3(uint32_t base_q0, int is_double, int rd, int rn, int rm) {
    return base_q0 | 0x40000000u | (is_double ? 0x00400000u : 0u) |
           ((uint32_t)rm << 16) | ((uint32_t)rn << 5) | (uint32_t)rd;
}
static uint32_t enc_vec_fp1(uint32_t base_q0, int is_double, int rd, int rn) {
    return base_q0 | 0x40000000u | (is_double ? 0x00400000u : 0u) |
           ((uint32_t)rn << 5) | (uint32_t)rd;
}
#define VEC_FADD_BASE 0x0E20D400u
#define VEC_FSUB_BASE 0x0EA0D400u
#define VEC_FMUL_BASE 0x2E20DC00u
#define VEC_FDIV_BASE 0x2E20FC00u
#define VEC_FSQRT_BASE 0x2EA1F800u
#define VEC_FCMGT_BASE 0x2EA0E400u
#define VEC_BSL_BASE 0x2E601C00u
#define VEC_DUP_4S_BASE 0x4E040C00u
static uint32_t enc_scvtf_s_w(int sd, int wn) { return 0x1E220000u | ((uint32_t)wn << 5) | (uint32_t)sd; }
static uint32_t enc_fcvtzs_w_s(int wd, int sn) { return 0x1E380000u | ((uint32_t)sn << 5) | (uint32_t)wd; }

/* A memory source for SSE: check the whole operand first and leave its host
 * address in x16. */
static void sse_mem_host(Ctx *x, const JitModRM *m, uint32_t size) {
    em_ea(x, m, x->seg);
    em_check(x, size);
    EM(x, enc_addsub_reg(0, 0, 1, 16, C_BASE, TADDR, 0, 0));
}
static void sse_load_scalar(Ctx *x, const JitModRM *m, int is_double, int fpreg) {
    if (m->is_reg) {
        EM(x, enc_fp_ldst(1, is_double, fpreg, C_REGS, OFF_XMM(m->rm)));
    } else {
        sse_mem_host(x, m, is_double ? 8u : 4u);
        EM(x, enc_fp_ldst(1, is_double, fpreg, 16, 0));
    }
}
static void sse_store_scalar_xmm(Ctx *x, int dst_reg, int is_double, int fpreg) {
    EM(x, enc_fp_ldst(0, is_double, fpreg, C_REGS, OFF_XMM(dst_reg)));
}
static void sse_load_vec(Ctx *x, const JitModRM *m, int q) {
    if (m->is_reg) {
        EM(x, enc_ldr_q_imm(q, C_REGS, OFF_XMM(m->rm)));
    } else {
        sse_mem_host(x, m, 16u);
        EM(x, enc_ldr_q_imm(q, 16, 0));
    }
}
/* UCOMISS/UCOMISD/COMISS/COMISD: compare into x86 EFLAGS. */
static void em_sse_compare_eflags(Ctx *x, int is_double, const JitModRM *m) {
    sse_load_scalar(x, m, is_double, 2);
    EM(x, enc_fp_ldst(1, is_double, 1, C_REGS, OFF_XMM(m->reg)));
    EM(x, enc_fp_fcmp_op(is_double, 1, 2));
    EM(x, enc_cset(9, COND_MI, 0));      /* a < b */
    EM(x, enc_cset(10, COND_VS, 0));     /* unordered */
    EM(x, enc_cset(11, COND_EQ, 0));     /* equal */
    EM(x, enc_logical_reg(1, 0, 0, 11, 11, 10, 0, 0)); /* ZF: equal or unordered */
    EM(x, enc_logical_reg(1, 0, 0, 9, 9, 10, 0, 0));   /* CF: less or unordered */
    EM(x, enc_ldr32_imm(12, C_REGS, OFF_EFLAGS));
    em_li32(x, 0, 15, 12, ~(ZF_MASK | PF_MASK | CF_MASK | OF_MASK | SF_MASK | AF_MASK));
    EM(x, enc_logical_reg(0, 0, 0, 12, 12, 15, 0, 0));
    EM(x, enc_logical_reg(1, 0, 0, 12, 12, 9, 0, 0));
    EM(x, enc_lsl_imm(11, 11, 6));
    EM(x, enc_logical_reg(1, 0, 0, 12, 12, 11, 0, 0));
    EM(x, enc_lsl_imm(10, 10, 2));
    EM(x, enc_logical_reg(1, 0, 0, 12, 12, 10, 0, 0));
    EM(x, enc_str32_imm(12, C_REGS, OFF_EFLAGS));
}

static int jit_sse_emit_arith(Ctx *x, uint8_t op2, const JitModRM *m) {
    int p = x->prefix_simd;
    if (op2 >= 0x54 && op2 <= 0x57) {
        /* Register forms were already emitted by jit_sse_emit_fast; the
         * memory source forms stay here and use 64-bit integer loads. */
        if (m->is_reg) return 0;
        EM(x, enc_ldr64_imm(9, C_REGS, OFF_XMM(m->reg)));
        EM(x, enc_ldr64_imm(10, C_REGS, OFF_XMM(m->reg) + 8u));
        sse_mem_host(x, m, 16u);
        EM(x, enc_ldst_uimm(3, 1, 11, 16, 0, 1));
        EM(x, enc_ldst_uimm(3, 1, 12, 16, 8, 1));
        if (op2 == 0x54) {
            EM(x, enc_logical_reg(0, 0, 1, 9, 9, 11, 0, 0));
            EM(x, enc_logical_reg(0, 0, 1, 10, 10, 12, 0, 0));
        } else if (op2 == 0x55) {
            EM(x, enc_logical_reg(0, 1, 1, 9, 11, 9, 0, 0));
            EM(x, enc_logical_reg(0, 1, 1, 10, 12, 10, 0, 0));
        } else if (op2 == 0x56) {
            EM(x, enc_logical_reg(1, 0, 1, 9, 9, 11, 0, 0));
            EM(x, enc_logical_reg(1, 0, 1, 10, 10, 12, 0, 0));
        } else {
            EM(x, enc_logical_reg(2, 0, 1, 9, 9, 11, 0, 0));
            EM(x, enc_logical_reg(2, 0, 1, 10, 10, 12, 0, 0));
        }
        EM(x, enc_str64_imm(9, C_REGS, OFF_XMM(m->reg)));
        EM(x, enc_str64_imm(10, C_REGS, OFF_XMM(m->reg) + 8u));
        return 1;
    }
    if (op2 == 0x2E || op2 == 0x2F) {
        em_sse_compare_eflags(x, p == 1, m);
        return 1;
    }
    if (op2 == 0x58 || op2 == 0x59 || op2 == 0x5C || op2 == 0x5E) {
        int scalar = (p == 2 || p == 3);
        int dbl = (p == 1 || p == 3);
        uint32_t sbase = (op2 == 0x58) ? FP_FADD :
                         (op2 == 0x59) ? FP_FMUL :
                         (op2 == 0x5C) ? FP_FSUB : FP_FDIV;
        uint32_t vbase = (op2 == 0x58) ? VEC_FADD_BASE :
                         (op2 == 0x59) ? VEC_FMUL_BASE :
                         (op2 == 0x5C) ? VEC_FSUB_BASE : VEC_FDIV_BASE;
        if (scalar) {
            EM(x, enc_fp_ldst(1, dbl, 1, C_REGS, OFF_XMM(m->reg)));
            sse_load_scalar(x, m, dbl, 2);
            EM(x, enc_fp_scalar3(sbase, dbl, 1, 1, 2));
            sse_store_scalar_xmm(x, m->reg, dbl, 1);
        } else {
            EM(x, enc_ldr_q_imm(0, C_REGS, OFF_XMM(m->reg)));
            sse_load_vec(x, m, 1);
            EM(x, enc_vec_fp3(vbase, dbl, 0, 0, 1));
            EM(x, enc_str_q_imm(0, C_REGS, OFF_XMM(m->reg)));
        }
        return 1;
    }
    if (op2 == 0x5D || op2 == 0x5F) { /* MIN / MAX */
        int scalar = (p == 2 || p == 3);
        int dbl = (p == 1 || p == 3);
        int is_max = (op2 == 0x5F);
        if (scalar) {
            EM(x, enc_fp_ldst(1, dbl, 1, C_REGS, OFF_XMM(m->reg)));
            sse_load_scalar(x, m, dbl, 2);
            EM(x, enc_fp_fcmp_op(dbl, 1, 2));
            EM(x, enc_fp_fcsel_op(dbl, 1, 1, 2, is_max ? COND_GT : COND_MI));
            sse_store_scalar_xmm(x, m->reg, dbl, 1);
        } else {
            sse_load_vec(x, m, 1);
            EM(x, enc_ldr_q_imm(0, C_REGS, OFF_XMM(m->reg)));
            /* mask = (a > b) for max, or (b > a) for min; comparisons are
             * false for NaN, so BSL then selects b like the C ternary. */
            if (is_max) EM(x, enc_vec_fp3(VEC_FCMGT_BASE, dbl, 2, 0, 1));
            else        EM(x, enc_vec_fp3(VEC_FCMGT_BASE, dbl, 2, 1, 0));
            EM(x, enc_vec_fp3(VEC_BSL_BASE, 0, 2, 0, 1));
            EM(x, enc_str_q_imm(2, C_REGS, OFF_XMM(m->reg)));
        }
        return 1;
    }
    if (op2 == 0x51) { /* SQRT */
        int scalar = (p == 2 || p == 3);
        int dbl = (p == 1 || p == 3);
        if (scalar) {
            sse_load_scalar(x, m, dbl, 1);
            EM(x, enc_fp_fsqrt_op(dbl, 1, 1));
            sse_store_scalar_xmm(x, m->reg, dbl, 1);
        } else {
            sse_load_vec(x, m, 1);
            EM(x, enc_vec_fp1(VEC_FSQRT_BASE, dbl, 1, 1));
            EM(x, enc_str_q_imm(1, C_REGS, OFF_XMM(m->reg)));
        }
        return 1;
    }
    if (op2 == 0x52 || op2 == 0x53) { /* RSQRT / RCP (single precision only) */
        if (p == 2) {
            sse_load_scalar(x, m, 0, 2);
            em_const32(x, 9, 0x3F800000u);
            EM(x, enc_fmov_s_w(3, 9));
            if (op2 == 0x52) EM(x, enc_fp_fsqrt_op(0, 2, 2));
            EM(x, enc_fp_scalar3(FP_FDIV, 0, 1, 3, 2));
            sse_store_scalar_xmm(x, m->reg, 0, 1);
        } else {
            sse_load_vec(x, m, 1);
            if (op2 == 0x52) EM(x, enc_vec_fp1(VEC_FSQRT_BASE, 0, 1, 1));
            em_const32(x, 9, 0x3F800000u);
            EM(x, VEC_DUP_4S_BASE | (9u << 5) | 2u); /* dup v2.4s, w9 */
            EM(x, enc_vec_fp3(VEC_FDIV_BASE, 0, 0, 2, 1));
            EM(x, enc_str_q_imm(0, C_REGS, OFF_XMM(m->reg)));
        }
        return 1;
    }
    if (op2 == 0x5A) { /* CVTPS2PD / CVTPD2PS / CVTSS2SD / CVTSD2SS */
        if (p == 0) { /* CVTPS2PD: 64-bit source -> two doubles */
            if (m->is_reg) {
                EM(x, enc_ldr64_imm(9, C_REGS, OFF_XMM(m->rm)));
            } else {
                sse_mem_host(x, m, 8u);
                EM(x, enc_ldst_uimm(3, 1, 9, 16, 0, 1));
            }
            EM(x, enc_sbfm(1, 2, 10, 9, 32, 63)); /* lsr x10, x9, #32 */
            EM(x, enc_fmov_s_w(0, 9));
            EM(x, enc_fmov_s_w(1, 10));
            EM(x, enc_fcvt_d_s(0, 0));
            EM(x, enc_fcvt_d_s(1, 1));
            EM(x, enc_fp_ldst(0, 1, 0, C_REGS, OFF_XMM(m->reg)));
            EM(x, enc_fp_ldst(0, 1, 1, C_REGS, OFF_XMM(m->reg) + 8u));
            return 1;
        }
        if (p == 1) { /* CVTPD2PS: two doubles -> two floats, upper half zero */
            if (m->is_reg) {
                EM(x, enc_fp_ldst(1, 1, 0, C_REGS, OFF_XMM(m->rm)));
                EM(x, enc_fp_ldst(1, 1, 1, C_REGS, OFF_XMM(m->rm) + 8u));
            } else {
                sse_mem_host(x, m, 16u);
                EM(x, enc_fp_ldst(1, 1, 0, 16, 0));
                EM(x, enc_fp_ldst(1, 1, 1, 16, 8));
            }
            EM(x, enc_fcvt_s_d(0, 0));
            EM(x, enc_fcvt_s_d(1, 1));
            EM(x, enc_fmov_w_s(9, 0));
            EM(x, enc_fmov_w_s(10, 1));
            EM(x, enc_str32_imm(9, C_REGS, OFF_XMM(m->reg)));
            EM(x, enc_str32_imm(10, C_REGS, OFF_XMM(m->reg) + 4u));
            EM(x, enc_str32_imm(31, C_REGS, OFF_XMM(m->reg) + 8u));
            EM(x, enc_str32_imm(31, C_REGS, OFF_XMM(m->reg) + 12u));
            return 1;
        }
        if (p == 2) { /* CVTSS2SD: low float -> low double, rest unchanged */
            sse_load_scalar(x, m, 0, 0);
            EM(x, enc_fcvt_d_s(0, 0));
            EM(x, enc_fp_ldst(0, 1, 0, C_REGS, OFF_XMM(m->reg)));
            return 1;
        }
        if (p == 3) { /* CVTSD2SS: low double -> low float, rest unchanged */
            sse_load_scalar(x, m, 1, 0);
            EM(x, enc_fcvt_s_d(0, 0));
            EM(x, enc_fp_ldst(0, 0, 0, C_REGS, OFF_XMM(m->reg)));
            return 1;
        }
        return 0;
    }
    if (op2 == 0x5B) { /* CVTDQ2PS / CVTTPS2DQ */
        if (p == 0) {
            if (m->is_reg) {
                for (uint32_t i = 0; i < 4u; i++) {
                    EM(x, enc_ldr32_imm(9, C_REGS, OFF_XMM(m->rm) + i * 4u));
                    EM(x, enc_scvtf_s_w(0, 9));
                    EM(x, enc_fp_ldst(0, 0, 0, C_REGS, OFF_XMM(m->reg) + i * 4u));
                }
            } else {
                sse_mem_host(x, m, 16u);
                for (uint32_t i = 0; i < 4u; i++) {
                    EM(x, enc_ldst_uimm(2, 1, 9, 16, i * 4u, 0));
                    EM(x, enc_scvtf_s_w(0, 9));
                    EM(x, enc_fp_ldst(0, 0, 0, C_REGS, OFF_XMM(m->reg) + i * 4u));
                }
            }
            return 1;
        }
        if (p == 2) {
            if (m->is_reg) {
                for (uint32_t i = 0; i < 4u; i++) {
                    EM(x, enc_fp_ldst(1, 0, 0, C_REGS, OFF_XMM(m->rm) + i * 4u));
                    EM(x, enc_fcvtzs_w_s(9, 0));
                    EM(x, enc_str32_imm(9, C_REGS, OFF_XMM(m->reg) + i * 4u));
                }
            } else {
                sse_mem_host(x, m, 16u);
                for (uint32_t i = 0; i < 4u; i++) {
                    EM(x, enc_fp_ldst(1, 0, 0, 16, i * 4u));
                    EM(x, enc_fcvtzs_w_s(9, 0));
                    EM(x, enc_str32_imm(9, C_REGS, OFF_XMM(m->reg) + i * 4u));
                }
            }
            return 1;
        }
        return 0;
    }
    return 0;
}

/* 0.16.46: hot SSE instructions are handed to exec_sse from inside the
 * compiled block through a small C helper. That keeps the block going across
 * the SSE opcode instead of ending it and bouncing through the interpreter,
 * while staying bit-exact with the interpreter's SSE implementation. */
static int jit_sse_supported(uint8_t op2, int p) {
    switch (op2) {
        case 0x10: case 0x11: case 0x12: case 0x13:
        case 0x14: case 0x15: case 0x16: case 0x17:
        case 0x28: case 0x29: case 0x2A: case 0x2B:
        case 0x2E: case 0x2F:
        case 0x50: case 0x51: case 0x52: case 0x53:
        case 0x54: case 0x55: case 0x56: case 0x57:
        case 0x58: case 0x59: case 0x5A: case 0x5B:
        case 0x5C: case 0x5D: case 0x5E: case 0x5F:
        case 0x62: case 0x6A: case 0x6E: case 0x6F:
        case 0x70: case 0x77: case 0x7E: case 0x7F:
        case 0xAE: case 0xC2: case 0xC6:
        case 0xD4: case 0xD7: case 0xDB: case 0xDF:
        case 0xE7: case 0xEB: case 0xEF: case 0xF4:
        case 0xFA: case 0xFB: case 0xFE:
            return 1;
        case 0x2C: case 0x2D:
            return p == 2 || p == 3;
        case 0xD6:
            return p == 1;
        case 0x71: case 0x72: case 0x73:
            return p == 1;
        case 0x60: case 0x61: case 0x64: case 0x65: case 0x66:
        case 0x68: case 0x69: case 0x6C: case 0x6D:
        case 0x74: case 0x75: case 0x76:
        case 0xD5: case 0xE5:
        case 0xF8: case 0xF9: case 0xFC: case 0xFD:
            return p == 1;
        default:
            return 0;
    }
}

static int jit_sse_stores_mem(uint8_t op2, int prefix_simd, const JitModRM *m) {
    if (op2 == 0x13 || op2 == 0x17 || op2 == 0x2B) return 1;
    if (m->is_reg) return 0;
    switch (op2) {
        case 0x11: case 0x29: case 0x7F: case 0xD6: case 0xE7:
            return 1;
        case 0x7E:
            return prefix_simd != 2;
        case 0xAE:
            return m->reg == 3;
        default:
            return 0;
    }
}

static void emit_sse_helper(Ctx *x, uint8_t op2, uint32_t op_after, const JitModRM *m) {
    int prefix = x->prefix_simd;
    em_store_cached(x);
    em_const32(x, 16, op_after);
    EM(x, enc_str32_imm(16, C_REGS, OFF_EIP));
    EM(x, enc_logical_reg(1, 0, 1, 0, 31, C_REGS, 0, 0)); /* x0 = CpuState* */
    em_const32(x, 1, (uint32_t)op2);
    em_const32(x, 2, (uint32_t)prefix);
    em_const32(x, 3, (uint32_t)x->seg);
    em_const64(x, 16, (uint64_t)(uintptr_t)&x86_jit_sse_step);
    EM(x, 0xD63F0000u | (16u << 5)); /* blr x16 */
    for (int r = 0; r < 7; r++) EM(x, enc_ldr32_imm(kGuestReg[r], C_REGS, OFF_GPR(r)));
    int handled = new_label(x);
    em_cbz_fix(x, 0, 1, 0, handled); /* cbnz w0, handled */
    em_exit_to(x, x->epilogue, x->insn_start, x->insn_index, JEXIT_FALLTHROUGH);
    bind_label(x, handled);
    int ok = new_label(x);
    EM(x, enc_ldr32_imm(9, C_REGS, OFF_STOP));
    em_cbz_fix(x, 0, 0, 9, ok); /* cbz w9, ok */
    em_exit_to(x, x->epilogue, x->insn_start, x->insn_index + 1u, JEXIT_FAULT);
    bind_label(x, ok);
    if (jit_sse_stores_mem(op2, prefix, m)) {
        em_ea(x, m, x->seg);
        em_store_tail(x);
    }
}

static void emit_string_helper(Ctx *x, uint8_t op, uint32_t after) {
    em_store_cached(x);
    em_const32(x, 16, after);
    EM(x, enc_str32_imm(16, C_REGS, OFF_EIP));
    EM(x, enc_logical_reg(1, 0, 1, 0, 31, C_REGS, 0, 0)); /* x0 = CpuState* */
    em_const32(x, 1, (uint32_t)op);
    em_const32(x, 2, (uint32_t)x->op16);
    em_const32(x, 3, (uint32_t)x->rep);
    em_const32(x, 4, (uint32_t)x->seg);
    em_const64(x, 16, (uint64_t)(uintptr_t)&x86_jit_string_step);
    EM(x, 0xD63F0000u | (16u << 5)); /* blr x16 */
    for (int r = 0; r < 7; r++) EM(x, enc_ldr32_imm(kGuestReg[r], C_REGS, OFF_GPR(r)));
    int ok = new_label(x);
    EM(x, enc_ldr32_imm(9, C_REGS, OFF_STOP));
    em_cbz_fix(x, 0, 0, 9, ok); /* cbz w9, ok */
    em_exit_to(x, x->epilogue, after, x->insn_index + 1u, JEXIT_FAULT);
    bind_label(x, ok);
}

/* 0.16.46: a conditional branch back to the block's own entry is a tight
 * guest loop. Stay inside the generated code: update the instruction/tsc
 * counts and branch to the block body while the next iteration fits in the
 * stop_insn budget, so no prologue/epilogue or C dispatch runs per iteration. */
static void em_jcc_taken(Ctx *x, uint32_t taken, uint32_t count) {
    if (taken == x->entry_eip && x->loop_head >= 0) {
        em_update_counts(x, count);
        EM(x, enc_ldr64_imm(9, C_REGS, OFF_INSNS));
        EM(x, enc_ldr64_imm(10, C_TAB, TBL_OFF_INSN_LIMIT));
        EM(x, enc_addsub_imm(0, 0, 1, 11, 9, count, 0)); /* x11 = insn_count + count */
        EM(x, enc_addsub_reg(1, 1, 1, 31, 11, 10, 0, 0)); /* cmp x11, x10 */
        em_bc_fix(x, COND_LS, x->loop_head);
        em_const32(x, 16, taken);
        EM(x, enc_str32_imm(16, C_REGS, OFF_EIP));
        EM(x, enc_movz(0, 0, JEXIT_FALLTHROUGH, 0));
        em_b_fix(x, x->epilogue);
    } else {
        em_exit_chain_to(x, taken, count);
    }
}

static void emit_div_helper(Ctx *x, uint8_t op, uint32_t op_after, uint32_t after) {
    em_store_cached(x);
    em_const32(x, 16, op_after);
    EM(x, enc_str32_imm(16, C_REGS, OFF_EIP));
    EM(x, enc_logical_reg(1, 0, 1, 0, 31, C_REGS, 0, 0)); /* x0 = CpuState* */
    em_const32(x, 1, (uint32_t)op);
    em_const32(x, 2, (uint32_t)x->op16);
    em_const32(x, 3, (uint32_t)x->seg);
    em_const64(x, 16, (uint64_t)(uintptr_t)&x86_jit_div_step);
    EM(x, 0xD63F0000u | (16u << 5)); /* blr x16 */
    for (int r = 0; r < 7; r++) EM(x, enc_ldr32_imm(kGuestReg[r], C_REGS, OFF_GPR(r)));
    int ok = new_label(x);
    EM(x, enc_ldr32_imm(9, C_REGS, OFF_STOP));
    em_cbz_fix(x, 0, 0, 9, ok); /* cbz w9, ok */
    em_exit_to(x, x->epilogue, after, x->insn_index + 1u, JEXIT_FAULT);
    bind_label(x, ok);
}

/* 0.16.58: when a CALL rel32 targets a fast-HLE patched function entry (the
 * patch is `E9 rel32` to a 32-byte aligned trampoline stub `0F 3F <id>`),
 * return the handler id and the address after the 0F 3F opcode. The caller
 * emits the handler call inside its own block instead of exiting to the
 * stub's block and back, which was three block transitions per HLE call.
 * Id 77 is excluded: its patch replaced a call instruction inside a function
 * (0x00561D3D) and its handler expects the pushed arguments without a return
 * address, so a call into it keeps the normal chain path. */
static int jit_hle_direct_id(Ctx *x, uint32_t target, uint32_t *stub_after) {
    const uint8_t *gb = x->gbase;
    if (!gb || target < 0x1000u) return -1;
    if ((uint64_t)target + 5u > (uint64_t)x->mem_limit) return -1;
    const uint8_t *p = gb + target;
    if (p[0] != 0xE9u) return -1;
    int32_t rel;
    __builtin_memcpy(&rel, p + 1u, 4u);
    uint32_t stub = target + 5u + (uint32_t)rel;
    /* TMNF_HLE_TRAMP_BASE 0x01911000, 32 bytes per stub (TMNFCore.c) */
    if ((stub & 31u) != 0u) return -1;
    if ((uint64_t)stub + 3u > (uint64_t)x->mem_limit) return -1;
    const uint8_t *q = gb + stub;
    if (q[0] != 0x0Fu || q[1] != 0x3Fu) return -1;
    uint8_t id = q[2];
    if (id == 77u) return -1;
    if (stub_after) *stub_after = stub + 3u;
    return (int)id;
}

/* Translate one x86 instruction at x->ip. Returns 1 on success, 0 if the
 * instruction is unsupported/bad (caller stops the block before it). */
static int translate_one(Ctx *x) {
    x->insn_start = x->ip;
    x->fault_label = -1;
    x->inval_label = -1;
    x->did_store = 0;
    x->terminal = 0;
    x->op16 = 0;
    x->seg = 0;
    x->prefix_simd = 0;
    x->rep = 0;
    x->bad = 0;

    uint8_t op = 0;
    for (;;) {
        if (!jfetch8(x, &op)) return 0;
        if (op == 0x66) { x->op16 = 1; if (x->prefix_simd == 0) x->prefix_simd = 1; continue; }
        if (op == 0xF3) { x->rep = 3; x->prefix_simd = 2; continue; }
        if (op == 0xF2) { x->rep = 2; x->prefix_simd = 3; continue; }
        if (op == 0x64) { x->seg = 1; continue; }
        if (op == 0x65) { x->seg = 2; continue; }
        if (op == 0xF0 || op == 0x2E || op == 0x3E || op == 0x26 || op == 0x36 || op == 0x67) continue;
        break;
    }
    int width = x->op16 ? 16 : 32;

    switch (op) {
        /* ---- 0x00..0x3D: ALU ---- */
        case 0x00: case 0x08: case 0x10: case 0x18: case 0x20: case 0x28: case 0x30: case 0x38:
        case 0x01: case 0x09: case 0x11: case 0x19: case 0x21: case 0x29: case 0x31: case 0x39:
        case 0x02: case 0x0A: case 0x12: case 0x1A: case 0x22: case 0x2A: case 0x32: case 0x3A:
        case 0x03: case 0x0B: case 0x13: case 0x1B: case 0x23: case 0x2B: case 0x33: case 0x3B: {
            int idx = op & 7;
            int aop = op >> 3;
            JitModRM m = decode_modrm_c(x);
            if (x->bad) return 0;
            if (idx == 0) do_alu_rm_reg(x, aop, 8, &m, 0);
            else if (idx == 1) do_alu_rm_reg(x, aop, width, &m, 0);
            else if (idx == 2) do_alu_rm_reg(x, aop, 8, &m, 1);
            else do_alu_rm_reg(x, aop, width, &m, 1);
            break;
        }
        case 0x04: case 0x0C: case 0x14: case 0x1C: case 0x24: case 0x2C: case 0x34: case 0x3C: {
            int aop = op >> 3;
            uint8_t imm = fetch8v(x);
            if (x->bad) return 0;
            ld_r8(x, 0, WA);
            em_const32(x, WB, imm);
            em_alu(x, aop, 8);
            if (aop != 7) st_r8(x, 0, WR);
            break;
        }
        case 0x05: case 0x0D: case 0x15: case 0x1D: case 0x25: case 0x2D: case 0x35: case 0x3D: {
            int aop = op >> 3;
            uint32_t imm = x->op16 ? fetch16v(x) : fetch32v(x);
            if (x->bad) return 0;
            if (x->op16) ld_r16(x, 0, WA); else ld_gpr(x, 0, WA);
            em_const32(x, WB, imm);
            em_alu(x, aop, width);
            if (aop != 7) { if (x->op16) st_r16(x, 0, WR); else st_gpr(x, 0, WR); }
            break;
        }

        /* ---- 0x40..0x4F: INC/DEC r ---- */
        case 0x40: case 0x41: case 0x42: case 0x43: case 0x44: case 0x45: case 0x46: case 0x47:
            em_incdec_reg(x, op & 7, width, 0);
            break;
        case 0x48: case 0x49: case 0x4A: case 0x4B: case 0x4C: case 0x4D: case 0x4E: case 0x4F:
            em_incdec_reg(x, op & 7, width, 1);
            break;

        /* ---- 0x50..0x5F: PUSH/POP r ---- */
        case 0x50: case 0x51: case 0x52: case 0x53: case 0x54: case 0x55: case 0x56: case 0x57: {
            int r = op & 7;
            if (x->op16) { ld_r16(x, r, 3); em_push16(x, 3); }
            else { ld_gpr(x, r, 3); em_push32(x, 3); }
            break;
        }
        case 0x58: case 0x59: case 0x5A: case 0x5B: case 0x5C: case 0x5D: case 0x5E: case 0x5F: {
            int r = op & 7;
            if (x->op16) { em_pop16(x, 3); st_r16(x, r, 3); }
            else { em_pop32(x, 3); st_gpr(x, r, 3); }
            break;
        }

        case 0x60: { /* PUSHAD: EAX ECX EDX EBX (old ESP) EBP ESI EDI */
            EM(x, enc_logical_reg(1, 0, 0, 9, 31, kGuestReg[REG_ESP], 0, 0));
            em_push32(x, kGuestReg[REG_EAX]);
            em_push32(x, kGuestReg[REG_ECX]);
            em_push32(x, kGuestReg[REG_EDX]);
            em_push32(x, kGuestReg[REG_EBX]);
            EM(x, enc_logical_reg(1, 0, 0, 3, 31, 9, 0, 0));
            em_push32(x, 3);
            em_push32(x, kGuestReg[REG_EBP]);
            em_push32(x, kGuestReg[REG_ESI]);
            ld_gpr(x, 7, 3);
            em_push32(x, 3);
            break;
        }
        case 0x61: { /* POPAD: EDI ESI EBP (skip ESP) EBX EDX ECX EAX */
            em_pop32(x, 3); st_gpr(x, 7, 3);
            em_pop32(x, 3); st_gpr(x, 6, 3);
            em_pop32(x, 3); st_gpr(x, 5, 3);
            em_pop32(x, 3); /* skipped ESP slot */
            em_pop32(x, 3); st_gpr(x, 3, 3);
            em_pop32(x, 3); st_gpr(x, 2, 3);
            em_pop32(x, 3); st_gpr(x, 1, 3);
            em_pop32(x, 3); st_gpr(x, 0, 3);
            break;
        }

        case 0x68: {
            if (x->op16) {
                uint16_t imm = fetch16v(x);
                if (x->bad) return 0;
                em_const32(x, 3, imm);
                em_push16(x, 3);
            } else {
                uint32_t imm = fetch32v(x);
                if (x->bad) return 0;
                em_const32(x, 3, imm);
                em_push32(x, 3);
            }
            break;
        }
        case 0x6A: {
            int8_t imm = (int8_t)fetch8v(x);
            if (x->bad) return 0;
            if (x->op16) { em_const32(x, 3, (uint16_t)(int16_t)imm); em_push16(x, 3); }
            else { em_const32(x, 3, (uint32_t)(int32_t)imm); em_push32(x, 3); }
            break;
        }

        /* ---- 0x69/0x6B: IMUL r, r/m, imm ---- */
        case 0x69: case 0x6B: {
            JitModRM m = decode_modrm_c(x);
            int64_t imm;
            if (op == 0x69) {
                if (x->op16) imm = (int16_t)fetch16v(x);
                else imm = (int32_t)fetch32v(x);
            } else {
                imm = (int8_t)fetch8v(x);
            }
            if (x->bad) return 0;
            em_read_rm(x, &m, width, WA);
            if (width == 16) { EM(x, enc_sxth(WA, WA)); }
            EM(x, enc_sxtw_w(4, WA));        /* x4 = sign-extended a */
            em_const64(x, 5, (uint64_t)(imm)); /* x5 = sign-extended imm (64-bit) */
            EM(x, enc_madd64(6, 4, 5, 31));   /* x6 = a * imm (64-bit) */
            if (width == 16) {
                EM(x, enc_sxth(7, WR));       /* w7 = sign-extended low 16 */
                EM(x, enc_sxtw_w(7, 7));      /* x7 = sign-extended 16-bit product */
            } else {
                EM(x, enc_sxtw_w(7, WR));     /* x7 = sign-extended 32-bit product */
            }
            /* CF|OF = (full product != sign-extended truncated product).
             * Compare x6 before the store truncates w6. */
            EM(x, enc_addsub_reg(1, 1, 1, 31, 6, 7, 0, 0)); /* cmp x6, x7 */
            EM(x, enc_cset(14, COND_NE, 0));
            if (width == 16) {
                EM(x, enc_sxth(8, WR));
                st_r16(x, m.reg, 8);
            } else {
                st_gpr(x, m.reg, WR);
            }
            EM(x, enc_ldr32_imm(13, C_REGS, OFF_EFLAGS));
            em_const32(x, 15, ~(CF_MASK | OF_MASK) & 0xFFFFFFFFu);
            EM(x, enc_logical_reg(0, 0, 0, 13, 13, 15, 0, 0));
            EM(x, enc_lsl_imm(15, 14, 11)); /* w15 = ovf << 11 (OF) */
            EM(x, enc_logical_reg(1, 0, 0, 13, 13, 15, 0, 0));
            EM(x, enc_logical_reg(1, 0, 0, 13, 13, 14, 0, 0)); /* | ovf (CF) */
            EM(x, enc_str32_imm(13, C_REGS, OFF_EFLAGS));
            break;
        }

        /* ---- 0x70..0x7F: Jcc rel8 ---- */
        case 0x70: case 0x71: case 0x72: case 0x73: case 0x74: case 0x75: case 0x76: case 0x77:
        case 0x78: case 0x79: case 0x7A: case 0x7B: case 0x7C: case 0x7D: case 0x7E: case 0x7F: {
            int8_t rel = (int8_t)fetch8v(x);
            if (x->bad) return 0;
            uint32_t fall = x->ip;
            uint32_t taken = fall + (uint32_t)(int32_t)rel;
            em_eval_cc(x, op & 15);
            int lbl = new_label(x);
            em_cbz_fix(x, 0, 0, 16, lbl);
            em_jcc_taken(x, taken, x->insn_index + 1);
            bind_label(x, lbl);
            em_exit_chain_to(x, fall, x->insn_index + 1);
            x->terminal = 1;
            break;
        }

        /* ---- 0x80/0x82, 0x81, 0x83: ALU r/m, imm ---- */
        case 0x80: case 0x82: {
            JitModRM m = decode_modrm_c(x);
            uint8_t imm = fetch8v(x);
            if (x->bad) return 0;
            do_alu_rm_imm(x, m.reg, 8, &m, imm);
            break;
        }
        case 0x81: {
            JitModRM m = decode_modrm_c(x);
            uint32_t imm = x->op16 ? fetch16v(x) : fetch32v(x);
            if (x->bad) return 0;
            do_alu_rm_imm(x, m.reg, width, &m, imm);
            break;
        }
        case 0x83: {
            JitModRM m = decode_modrm_c(x);
            int8_t imm = (int8_t)fetch8v(x);
            if (x->bad) return 0;
            uint32_t v = x->op16 ? (uint32_t)(uint16_t)(int16_t)imm : (uint32_t)(int32_t)imm;
            do_alu_rm_imm(x, m.reg, width, &m, v);
            break;
        }

        /* ---- 0x84/0x85 TEST, 0x86/0x87 XCHG ---- */
        case 0x84: {
            JitModRM m = decode_modrm_c(x);
            if (x->bad) return 0;
            em_read_rm(x, &m, 8, WA);
            em_read_reg_field(x, m.reg, 8, WB);
            em_test_op(x, 8);
            break;
        }
        case 0x85: {
            JitModRM m = decode_modrm_c(x);
            if (x->bad) return 0;
            em_read_rm(x, &m, width, WA);
            em_read_reg_field(x, m.reg, width, WB);
            em_test_op(x, width);
            break;
        }
        case 0x86: {
            JitModRM m = decode_modrm_c(x);
            if (x->bad) return 0;
            em_read_rm(x, &m, 8, WA);
            em_read_reg_field(x, m.reg, 8, WB);
            em_write_rm(x, &m, 8, WB);
            em_write_reg_field(x, m.reg, 8, WA);
            break;
        }
        case 0x87: {
            JitModRM m = decode_modrm_c(x);
            if (x->bad) return 0;
            em_read_rm(x, &m, width, WA);
            em_read_reg_field(x, m.reg, width, WB);
            em_write_rm(x, &m, width, WB);
            em_write_reg_field(x, m.reg, width, WA);
            break;
        }

        /* ---- 0x88..0x8B MOV ---- */
        case 0x88: {
            JitModRM m = decode_modrm_c(x);
            if (x->bad) return 0;
            em_read_reg_field(x, m.reg, 8, WA);
            em_write_rm(x, &m, 8, WA);
            break;
        }
        case 0x89: {
            JitModRM m = decode_modrm_c(x);
            if (x->bad) return 0;
            em_read_reg_field(x, m.reg, width, WA);
            em_write_rm(x, &m, width, WA);
            break;
        }
        case 0x8A: {
            JitModRM m = decode_modrm_c(x);
            if (x->bad) return 0;
            em_read_rm(x, &m, 8, WA);
            em_write_reg_field(x, m.reg, 8, WA);
            break;
        }
        case 0x8B: {
            JitModRM m = decode_modrm_c(x);
            if (x->bad) return 0;
            em_read_rm(x, &m, width, WA);
            em_write_reg_field(x, m.reg, width, WA);
            break;
        }
        case 0x8C: { /* MOV r/m16, Sreg */
            JitModRM m = decode_modrm_c(x);
            if (x->bad) return 0;
            em_const32(x, WA, (m.reg == 4) ? 0x003Bu : 0x0023u);
            em_write_rm(x, &m, 16, WA);
            break;
        }
        case 0x8D: { /* LEA */
            JitModRM m = decode_modrm_c(x);
            if (x->bad) return 0;
            em_ea(x, &m, 0);
            if (x->op16) st_r16(x, m.reg, TADDR); else st_gpr(x, m.reg, TADDR);
            break;
        }
        case 0x8E: { /* MOV Sreg, r/m16: decoded and ignored by the interpreter */
            JitModRM m = decode_modrm_c(x);
            (void)m;
            if (x->bad) return 0;
            break;
        }
        case 0x8F: { /* POP r/m32 */
            JitModRM m = decode_modrm_c(x);
            if (x->bad) return 0;
            em_pop32(x, 3);
            em_write_rm(x, &m, 32, 3);
            break;
        }

        /* ---- 0x90..0x9F ---- */
        case 0x90: break; /* NOP */
        case 0x91: case 0x92: case 0x93: case 0x94: case 0x95: case 0x96: case 0x97: {
            int r = op & 7;
            if (x->op16) {
                ld_r16(x, 0, WA); ld_r16(x, r, WB);
                st_r16(x, 0, WB); st_r16(x, r, WA);
            } else {
                ld_gpr(x, 0, WA); ld_gpr(x, r, WB);
                st_gpr(x, 0, WB); st_gpr(x, r, WA);
            }
            break;
        }
        case 0x98: /* CBW / CWDE */
            if (x->op16) {
                ld_r8(x, 0, WA); EM(x, enc_sxtb(WA, WA)); st_r16(x, 0, WA);
            } else {
                ld_r16(x, 0, WA); EM(x, enc_sxth(WA, WA)); st_gpr(x, 0, WA);
            }
            break;
        case 0x99: /* CWD / CDQ */
            if (x->op16) {
                ld_r16(x, 0, WA); EM(x, enc_asr_imm(WA, WA, 15)); st_r16(x, 2, WA);
            } else {
                ld_gpr(x, 0, WA); EM(x, enc_asr_imm(WA, WA, 31)); st_gpr(x, 2, WA);
            }
            break;
        case 0x9B: break; /* FWAIT */
        case 0x9C: /* PUSHFD */
            EM(x, enc_ldr32_imm(3, C_REGS, OFF_EFLAGS));
            em_push32(x, 3);
            break;
        case 0x9D: { /* POPFD */
            em_pop32(x, 3);
            em_li32(x, 0, 3, 3, 0x00254DD5u);
            em_const32(x, 16, 0x202u);
            EM(x, enc_logical_reg(1, 0, 0, 3, 3, 16, 0, 0));
            EM(x, enc_str32_imm(3, C_REGS, OFF_EFLAGS));
            break;
        }
        case 0x9E: { /* SAHF */
            ld_r8(x, 4, WA);
            em_li32(x, 0, WA, WA, 0xD5u);
            EM(x, enc_ldr32_imm(13, C_REGS, OFF_EFLAGS));
            em_const32(x, 14, ~0xD5u & 0xFFFFFFFFu);
            EM(x, enc_logical_reg(0, 0, 0, 13, 13, 14, 0, 0));
            EM(x, enc_logical_reg(1, 0, 0, 13, 13, WA, 0, 0));
            EM(x, enc_str32_imm(13, C_REGS, OFF_EFLAGS));
            break;
        }
        case 0x9F: { /* LAHF */
            EM(x, enc_ldr32_imm(WA, C_REGS, OFF_EFLAGS));
            em_li32(x, 0, WA, WA, 0xD5u);
            em_li32(x, 1, WA, WA, 0x02u);
            st_r8(x, 4, WA);
            break;
        }

        /* ---- 0xA0..0xA3: direct moffs (MOV AL/eAX, moffs) ---- */
        case 0xA0: case 0xA1: case 0xA2: case 0xA3: {
            uint32_t off = fetch32v(x);
            if (x->bad) return 0;
            uint32_t addr = off;
            (void)addr;
            int w = (op == 0xA0 || op == 0xA2) ? 8 : width;
            /* compute address with seg base into TADDR */
            em_const32(x, TADDR, off);
            if (x->seg == 1) { EM(x, enc_ldr32_imm(16, C_REGS, OFF_FSBASE)); EM(x, enc_addsub_reg(0,0,0,TADDR,TADDR,16,0,0)); }
            else if (x->seg == 2) { EM(x, enc_ldr32_imm(16, C_REGS, OFF_GSBASE)); EM(x, enc_addsub_reg(0,0,0,TADDR,TADDR,16,0,0)); }
            if (op == 0xA0 || op == 0xA1) {
                uint32_t size = (w == 8) ? 1 : (w == 16 ? 2 : 4);
                em_load_mem(x, size, WA);
                if (w == 32) st_gpr(x, 0, WA); else if (w == 16) st_r16(x, 0, WA); else st_r8(x, 0, WA);
            } else {
                if (w == 32) ld_gpr(x, 0, WA); else if (w == 16) ld_r16(x, 0, WA); else ld_r8(x, 0, WA);
                uint32_t size = (w == 8) ? 1 : (w == 16 ? 2 : 4);
                em_store_mem(x, size, WA);
            }
            break;
        }

        /* ---- 0xA4..0xAF: string instructions via the interpreter helper ---- */
        case 0xA4: case 0xA5: case 0xA6: case 0xA7:
        case 0xAA: case 0xAB: case 0xAC: case 0xAD:
        case 0xAE: case 0xAF: {
            emit_string_helper(x, op, x->ip);
            break;
        }

        /* ---- 0xA8/0xA9 TEST AL/eAX, imm ---- */
        case 0xA8: {
            uint8_t imm = fetch8v(x);
            if (x->bad) return 0;
            ld_r8(x, 0, WA);
            em_const32(x, WB, imm);
            em_test_op(x, 8);
            break;
        }
        case 0xA9: {
            uint32_t imm = x->op16 ? fetch16v(x) : fetch32v(x);
            if (x->bad) return 0;
            if (x->op16) ld_r16(x, 0, WA); else ld_gpr(x, 0, WA);
            em_const32(x, WB, imm);
            em_test_op(x, width);
            break;
        }

        /* ---- 0xB0..0xBF MOV reg, imm ---- */
        case 0xB0: case 0xB1: case 0xB2: case 0xB3: case 0xB4: case 0xB5: case 0xB6: case 0xB7: {
            uint8_t imm = fetch8v(x);
            if (x->bad) return 0;
            em_const32(x, WA, imm);
            st_r8(x, op & 7, WA);
            break;
        }
        case 0xB8: case 0xB9: case 0xBA: case 0xBB: case 0xBC: case 0xBD: case 0xBE: case 0xBF: {
            if (x->op16) {
                uint16_t imm = fetch16v(x);
                if (x->bad) return 0;
                em_const32(x, WA, imm);
                st_r16(x, op & 7, WA);
            } else {
                uint32_t imm = fetch32v(x);
                if (x->bad) return 0;
                em_const32(x, WA, imm);
                st_gpr(x, op & 7, WA);
            }
            break;
        }

        /* ---- 0xC0..0xD3: shifts (SHL/SAL/SHR/SAR only) ---- */
        case 0xC0: case 0xD0: case 0xD2: {
            JitModRM m = decode_modrm_c(x);
            uint8_t imm = 0;
            if (x->bad) return 0;
            if (m.reg < 4) return 0; /* ROL/ROR/RCL/RCR left to interpreter */
            if (op == 0xC0) { imm = fetch8v(x); if (x->bad) return 0; }
            if (op == 0xD0) imm = 1;
            em_read_rm(x, &m, 8, WA);
            if (op == 0xD2) { ld_r8(x, 1, WB); em_li32(x, 0, WB, WB, 31u); }
            else em_const32(x, WB, imm & 31u);
            em_shift(x, m.reg, 8);
            em_write_rm(x, &m, 8, WR);
            break;
        }
        case 0xC1: case 0xD1: case 0xD3: {
            JitModRM m = decode_modrm_c(x);
            uint8_t imm = 0;
            if (x->bad) return 0;
            if (m.reg < 4) return 0;
            if (op == 0xC1) { imm = fetch8v(x); if (x->bad) return 0; }
            if (op == 0xD1) imm = 1;
            em_read_rm(x, &m, width, WA);
            if (op == 0xD3) { ld_r8(x, 1, WB); em_li32(x, 0, WB, WB, 31u); }
            else em_const32(x, WB, imm & 31u);
            em_shift(x, m.reg, width);
            em_write_rm(x, &m, width, WR);
            break;
        }

        /* ---- 0xC2/0xC3: RET ---- */
        case 0xC2: {
            uint16_t n = fetch16v(x);
            if (x->bad) return 0;
            em_pop32(x, 3);
            EM(x, enc_addsub_imm(0, 0, 0, kGuestReg[REG_ESP], kGuestReg[REG_ESP], n, 0));
            em_exit_chain_dyn(x, 3, x->insn_index + 1);
            x->terminal = 1;
            break;
        }
        case 0xC3: {
            em_pop32(x, 3);
            em_exit_chain_dyn(x, 3, x->insn_index + 1);
            x->terminal = 1;
            break;
        }

        /* ---- 0xC6/0xC7: MOV r/m, imm ---- */
        case 0xC6: {
            JitModRM m = decode_modrm_c(x);
            uint8_t imm = fetch8v(x);
            if (x->bad) return 0;
            em_const32(x, WA, imm);
            em_write_rm(x, &m, 8, WA);
            break;
        }
        case 0xC7: {
            JitModRM m = decode_modrm_c(x);
            uint32_t imm = x->op16 ? fetch16v(x) : fetch32v(x);
            if (x->bad) return 0;
            em_const32(x, WA, imm);
            em_write_rm(x, &m, width, WA);
            break;
        }

        /* ---- 0xC9: LEAVE ---- */
        case 0xC9:
            EM(x, enc_logical_reg(1, 0, 0, kGuestReg[REG_ESP], 31, kGuestReg[REG_EBP], 0, 0));
            em_pop32(x, 3);
            st_gpr(x, 5, 3);
            break;

        /* ---- 0xD7: XLAT ---- */
        case 0xD7: {
            ld_gpr(x, 0, 9);                    /* EAX */
            EM(x, enc_uxtb(9, 9));              /* AL */
            ld_gpr(x, 3, TADDR);                /* EBX */
            EM(x, enc_addsub_reg(0, 0, 0, TADDR, TADDR, 9, 0, 0));
            if (x->seg == 1) {
                EM(x, enc_ldr32_imm(16, C_REGS, OFF_FSBASE));
                EM(x, enc_addsub_reg(0, 0, 0, TADDR, TADDR, 16, 0, 0));
            } else if (x->seg == 2) {
                EM(x, enc_ldr32_imm(16, C_REGS, OFF_GSBASE));
                EM(x, enc_addsub_reg(0, 0, 0, TADDR, TADDR, 16, 0, 0));
            }
            em_load_mem(x, 1, WA);
            st_r8(x, 0, WA);
            break;
        }

        /* ---- 0xE0..0xE3: LOOPNE/LOOPE/LOOP/JECXZ ---- */
        case 0xE0: case 0xE1: case 0xE2: case 0xE3: {
            int8_t rel = (int8_t)fetch8v(x);
            if (x->bad) return 0;
            uint32_t fall = x->ip;
            uint32_t taken = fall + (uint32_t)(int32_t)rel;
            int32_t ecx_reg = kGuestReg[REG_ECX];
            if (op == 0xE3) {
                EM(x, enc_addsub_imm(1, 1, 0, 31, ecx_reg, 0, 0)); /* cmp ecx,#0 */
                EM(x, enc_cset(16, COND_EQ, 0));
            } else {
                /* LOOP* decrements ECX without changing x86 EFLAGS; the ARM
                 * subs only feeds the branch condition below. */
                EM(x, enc_addsub_imm(1, 1, 0, ecx_reg, ecx_reg, 1, 0));
                EM(x, enc_cset(16, COND_NE, 0));
                if (op == 0xE0 || op == 0xE1) {
                    EM(x, enc_ldr32_imm(13, C_REGS, OFF_EFLAGS));
                    em_li32(x, 0, 14, 13, ZF_MASK);
                    EM(x, enc_logical_reg(3, 0, 0, 31, 14, 14, 0, 0)); /* tst ZF */
                    EM(x, enc_cset(15, op == 0xE1 ? COND_NE : COND_EQ, 0));
                    EM(x, enc_logical_reg(0, 0, 0, 16, 16, 15, 0, 0));
                }
            }
            int skip = new_label(x);
            em_cbz_fix(x, 0, 0, 16, skip);
            em_jcc_taken(x, taken, x->insn_index + 1);
            bind_label(x, skip);
            em_exit_chain_to(x, fall, x->insn_index + 1);
            x->terminal = 1;
            break;
        }

        /* ---- 0xE8: CALL rel32 ---- */
        case 0xE8: {
            int32_t rel = (int32_t)fetch32v(x);
            if (x->bad) return 0;
            uint32_t next = x->ip;
            uint32_t target = next + (uint32_t)rel;
            uint32_t stub_after = 0u;
            int hid = jit_hle_direct_id(x, target, &stub_after);
            if (hid >= 0) {
                /* 0.16.58: fast-HLE function entry: push the return address
                 * and run the handler in C from this block. The sentinel in
                 * CpuState.eip tells a handled call (eip set to the return
                 * address by the handler) from a declined one (eip left
                 * alone), which resumes at the trampoline's displaced
                 * prologue bytes like the guest's 0F 3F decline. */
                em_const32(x, 3, next);
                em_push32(x, 3);
                em_store_cached(x);
                em_const32(x, 16, 0xFFFFFFFEu);
                EM(x, enc_str32_imm(16, C_REGS, OFF_EIP));
                EM(x, enc_logical_reg(1, 0, 1, 0, 31, C_REGS, 0, 0)); /* x0 = CpuState* */
                em_const32(x, 1, (uint32_t)hid);
                em_const64(x, 16, (uint64_t)(uintptr_t)&x86_jit_hle_step);
                EM(x, 0xD63F0000u | (16u << 5)); /* blr x16 */
                for (int r = 0; r < 7; r++) EM(x, enc_ldr32_imm(kGuestReg[r], C_REGS, OFF_GPR(r)));
                EM(x, enc_ldr32_imm(9, C_REGS, OFF_STOP));
                int hnostop = new_label(x);
                em_cbz_fix(x, 0, 0, 9, hnostop);
                EM(x, enc_ldr32_imm(16, C_REGS, OFF_EIP));
                em_exit_dyn(x, x->epilogue, 16, x->insn_index + 1u, JEXIT_FALLTHROUGH);
                bind_label(x, hnostop);
                EM(x, enc_ldr32_imm(9, C_REGS, OFF_EIP));
                em_const32(x, 10, next);
                EM(x, enc_addsub_reg(1, 1, 0, 31, 9, 10, 0, 0)); /* cmp w9, w10 */
                int hcont = new_label(x);
                em_bc_fix(x, COND_EQ, hcont);
                em_const32(x, 10, 0xFFFFFFFEu);
                EM(x, enc_addsub_reg(1, 1, 0, 31, 9, 10, 0, 0));
                int hdecl = new_label(x);
                em_bc_fix(x, COND_EQ, hdecl);
                em_update_counts(x, x->insn_index + 1u);
                em_chain_jump(x);
                bind_label(x, hdecl);
                em_const32(x, 16, stub_after);
                EM(x, enc_str32_imm(16, C_REGS, OFF_EIP));
                em_update_counts(x, x->insn_index + 1u);
                em_chain_jump(x);
                bind_label(x, hcont);
                break;
            }
            em_const32(x, 3, next);
            em_push32(x, 3);
            em_exit_chain_to(x, target, x->insn_index + 1);
            x->terminal = 1;
            break;
        }
        /* ---- 0xE9/0xEB: JMP rel ---- */
        case 0xE9: case 0xEB: {
            int32_t rel = (op == 0xE9) ? (int32_t)fetch32v(x) : (int32_t)(int8_t)fetch8v(x);
            if (x->bad) return 0;
            em_exit_chain_to(x, x->ip + (uint32_t)rel, x->insn_index + 1);
            x->terminal = 1;
            break;
        }

        /* ---- 0xF5/F8/F9/FC/FD: flag ops ---- */
        case 0xF5: case 0xF8: case 0xF9: case 0xFC: case 0xFD: {
            EM(x, enc_ldr32_imm(13, C_REGS, OFF_EFLAGS));
            if (op == 0xF5)      em_li32(x, 2, 13, 13, CF_MASK);
            else if (op == 0xF8) em_li32(x, 0, 13, 13, ~CF_MASK & 0xFFFFFFFFu);
            else if (op == 0xF9) em_li32(x, 1, 13, 13, CF_MASK);
            else if (op == 0xFC) em_li32(x, 0, 13, 13, ~DF_MASK & 0xFFFFFFFFu);
            else                 em_li32(x, 1, 13, 13, DF_MASK);
            EM(x, enc_str32_imm(13, C_REGS, OFF_EFLAGS));
            break;
        }

        /* ---- 0xF6/0xF7: group 3 (TEST/NOT/NEG/MUL/IMUL; DIV/IDIV via helper) ---- */
        case 0xF6: {
            uint32_t op_after = x->ip;
            JitModRM m = decode_modrm_c(x);
            if (x->bad) return 0;
            if (m.reg >= 6) { emit_div_helper(x, 0xF6, op_after, x->ip); break; }
            if (m.reg <= 1) {
                em_read_rm(x, &m, 8, WA);
                uint8_t imm = fetch8v(x);
                if (x->bad) return 0;
                em_const32(x, WB, imm);
                em_test_op(x, 8);
            } else if (m.reg == 2) {
                em_read_rm(x, &m, 8, WA);
                em_const32(x, 14, 0xFFu);
                EM(x, enc_logical_reg(2, 0, 0, WR, WA, 14, 0, 0));
                em_write_rm(x, &m, 8, WR);
            } else if (m.reg == 3) {
                em_read_rm(x, &m, 8, WA);
                EM(x, enc_logical_reg(1, 0, 0, WB, 31, WA, 0, 0));
                em_const32(x, WA, 0);
                em_alu(x, 5, 8);
                em_write_rm(x, &m, 8, WR);
            } else if (m.reg == 4) { /* MUL r/m8 */
                em_read_rm(x, &m, 8, WA);
                ld_r8(x, 0, WB);
                EM(x, enc_madd(WR, WA, WB, 31, 0));
                EM(x, enc_uxth(WR, WR));
                st_r16(x, 0, WR);
                EM(x, enc_addsub_imm(1, 1, 0, 31, WR, 0x100u, 0));
                EM(x, enc_cset(14, COND_HI, 0));
                em_set_cfof(x, 14);
            } else { /* IMUL r/m8 */
                em_read_rm(x, &m, 8, WA);
                ld_r8(x, 0, WB);
                EM(x, enc_sxtb(WA, WA));
                EM(x, enc_sxtb(WB, WB));
                EM(x, enc_madd(WR, WA, WB, 31, 0));
                EM(x, enc_uxth(WR, WR));
                st_r16(x, 0, WR);
                EM(x, enc_sxth(13, WR));
                EM(x, enc_sxtb(14, WR));
                EM(x, enc_addsub_reg(1, 1, 0, 31, 13, 14, 0, 0));
                EM(x, enc_cset(14, COND_NE, 0));
                em_set_cfof(x, 14);
            }
            break;
        }
        case 0xF7: {
            uint32_t op_after = x->ip;
            JitModRM m = decode_modrm_c(x);
            if (x->bad) return 0;
            if (m.reg >= 6) { emit_div_helper(x, 0xF7, op_after, x->ip); break; }
            if (m.reg <= 1) {
                em_read_rm(x, &m, width, WA);
                uint32_t imm = x->op16 ? fetch16v(x) : fetch32v(x);
                if (x->bad) return 0;
                em_const32(x, WB, imm);
                em_test_op(x, width);
            } else if (m.reg == 2) {
                em_read_rm(x, &m, width, WA);
                EM(x, enc_logical_reg(1, 1, 0, WR, 31, WA, 0, 0)); /* ORN w6, wzr, w4 */
                em_write_rm(x, &m, width, WR);
            } else if (m.reg == 3) {
                em_read_rm(x, &m, width, WA);
                EM(x, enc_logical_reg(1, 0, 0, WB, 31, WA, 0, 0));
                em_const32(x, WA, 0);
                em_alu(x, 5, width);
                em_write_rm(x, &m, width, WR);
            } else if (m.reg == 4) {
                em_read_rm(x, &m, width, WA);
                if (width == 16) {
                    ld_r16(x, 0, WB);
                    EM(x, enc_madd(WR, WA, WB, 31, 0));
                    EM(x, enc_uxth(13, WR));
                    EM(x, enc_lsr_imm(14, WR, 16));
                    st_r16(x, 0, 13);
                    st_r16(x, 2, 14);
                    EM(x, enc_addsub_imm(1, 1, 0, 31, 14, 0, 0));
                    EM(x, enc_cset(14, COND_NE, 0));
                } else {
                    ld_gpr(x, 0, WB);
                    EM(x, enc_umull(6, WA, WB));
                    EM(x, enc_sbfm(1, 2, 7, 6, 32, 63)); /* lsr x7, x6, #32: high 32 bits */
                    st_gpr(x, 0, 6);
                    st_gpr(x, 2, 7);
                    EM(x, enc_addsub_imm(1, 1, 0, 31, 7, 0, 0));
                    EM(x, enc_cset(14, COND_NE, 0));
                }
                em_set_cfof(x, 14);
            } else { /* IMUL r/m16/32 */
                em_read_rm(x, &m, width, WA);
                if (width == 16) {
                    ld_r16(x, 0, WB);
                    EM(x, enc_sxth(WA, WA));
                    EM(x, enc_sxth(WB, WB));
                    EM(x, enc_madd(WR, WA, WB, 31, 0));
                    EM(x, enc_uxth(13, WR));
                    EM(x, enc_lsr_imm(14, WR, 16));
                    st_r16(x, 0, 13);
                    st_r16(x, 2, 14);
                    EM(x, enc_sxth(13, WR));
                    EM(x, enc_addsub_reg(1, 1, 0, 31, 13, WR, 0, 0));
                    EM(x, enc_cset(14, COND_NE, 0));
                } else {
                    ld_gpr(x, 0, WB);
                    EM(x, enc_smull(6, WA, WB));
                    EM(x, enc_sbfm(1, 2, 7, 6, 32, 63)); /* lsr x7, x6, #32: high 32 bits */
                    st_gpr(x, 0, 6);
                    st_gpr(x, 2, 7);
                    EM(x, enc_sxtw_w(13, 6));
                    EM(x, enc_addsub_reg(1, 1, 1, 31, 13, 6, 0, 0));
                    EM(x, enc_cset(14, COND_NE, 0));
                }
                em_set_cfof(x, 14);
            }
            break;
        }

        /* ---- 0xFE: INC/DEC r/m8 ---- */
        case 0xFE: {
            JitModRM m = decode_modrm_c(x);
            if (x->bad) return 0;
            if (m.reg > 1) return 0;
            em_incdec_rm(x, &m, 8, m.reg == 1);
            break;
        }

        /* ---- 0xFF: INC/DEC/CALL/JMP/PUSH r/m ---- */
        case 0xFF: {
            JitModRM m = decode_modrm_c(x);
            if (x->bad) return 0;
            switch (m.reg) {
                case 0: case 1:
                    em_incdec_rm(x, &m, width, m.reg == 1);
                    break;
                case 2: { /* CALL r/m32 */
                    uint32_t next = x->ip;
                    em_read_rm(x, &m, 32, 4);   /* target in w4: em_push32 uses w3 */
                    em_const32(x, 16, next);
                    em_push32(x, 16);
                    em_exit_chain_dyn(x, 4, x->insn_index + 1);
                    x->terminal = 1;
                    break;
                }
                case 4: /* JMP r/m32 */
                    em_read_rm(x, &m, 32, 3);
                    em_exit_chain_dyn(x, 3, x->insn_index + 1);
                    x->terminal = 1;
                    break;
                case 6:
                    if (x->op16) { em_read_rm(x, &m, 16, 3); em_push16(x, 3); }
                    else { em_read_rm(x, &m, 32, 3); em_push32(x, 3); }
                    break;
                default:
                    return 0;
            }
            break;
        }

        /* ---- 0x0F: two-byte opcodes ---- */
        case 0x0F: {
            uint8_t op2 = fetch8v(x);
            if (x->bad) return 0;
            switch (op2) {
                /* 0.16.54: 0F 3F <id>, the fast-HLE opcode its trampolines run.
                 * Call the same handler the interpreter uses from inside the
                 * block. When the handler handled the whole function it sets
                 * c->eip to the return address and the block leaves through
                 * the chain dispatcher; otherwise (declined) the block goes on
                 * with the displaced prologue bytes that follow the opcode. */
                case 0x3F: {
                    uint8_t hid = fetch8v(x);
                    if (x->bad) return 0;
                    uint32_t hafter = x->ip;
                    em_store_cached(x);
                    em_const32(x, 16, hafter);
                    EM(x, enc_str32_imm(16, C_REGS, OFF_EIP));
                    EM(x, enc_logical_reg(1, 0, 1, 0, 31, C_REGS, 0, 0)); /* x0 = CpuState* */
                    em_const32(x, 1, (uint32_t)hid);
                    em_const64(x, 16, (uint64_t)(uintptr_t)&x86_jit_hle_step);
                    EM(x, 0xD63F0000u | (16u << 5)); /* blr x16 */
                    for (int r = 0; r < 7; r++) EM(x, enc_ldr32_imm(kGuestReg[r], C_REGS, OFF_GPR(r)));
                    /* a handler that stopped the run (Present's STOP_YIELD, an
                     * unknown id's STOP_UNIMPL) exits with the eip the handler
                     * left in CpuState, not `hafter`: the interpreter's 0F 3F
                     * case keeps the handler's eip too, and Present set it to
                     * its guest return address. 0.16.54 exited at `hafter` here,
                     * so the yield resumed on the stub's trailing `ret` after
                     * the handler had already popped the call frame, and the
                     * ret jumped to the next word on the stack (0.16.54 crash:
                     * fault at eip=0xD4F12A2A right after Present #1). */
                    EM(x, enc_ldr32_imm(9, C_REGS, OFF_STOP));
                    int hrun = new_label(x);
                    em_cbz_fix(x, 0, 0, 9, hrun);
                    EM(x, enc_ldr32_imm(16, C_REGS, OFF_EIP));
                    em_exit_dyn(x, x->epilogue, 16, x->insn_index + 1u, JEXIT_FALLTHROUGH);
                    bind_label(x, hrun);
                    EM(x, enc_ldr32_imm(9, C_REGS, OFF_EIP));
                    em_const32(x, 10, hafter);
                    EM(x, enc_addsub_reg(1, 1, 0, 31, 9, 10, 0, 0)); /* cmp w9, w10 */
                    int hcont = new_label(x);
                    em_bc_fix(x, COND_EQ, hcont);
                    em_update_counts(x, x->insn_index + 1u);
                    em_chain_jump(x);
                    bind_label(x, hcont);
                    break;
                }
                case 0x18: case 0x19: case 0x1A: case 0x1B:
                case 0x1C: case 0x1D: case 0x1E: case 0x1F: {
                    JitModRM m = decode_modrm_c(x);
                    if (x->bad) return 0;
                    (void)m;
                    break;
                }
                case 0x31: { /* RDTSC: (insn_count + 1) * 4, matching the interpreter */
                    EM(x, enc_ldr64_imm(9, C_REGS, OFF_INSNS));
                    uint32_t add = x->insn_index + 1u;
                    if (add) EM(x, enc_addsub_imm(0, 0, 1, 9, 9, add, 0));
                    EM(x, enc_lsl_imm64(9, 9, 2));
                    st_gpr(x, 0, 9);
                    EM(x, enc_sbfm(1, 2, 10, 9, 32, 63)); /* lsr x10, x9, #32 */
                    st_gpr(x, 2, 10);
                    break;
                }
                case 0x40: case 0x41: case 0x42: case 0x43: case 0x44: case 0x45: case 0x46: case 0x47:
                case 0x48: case 0x49: case 0x4A: case 0x4B: case 0x4C: case 0x4D: case 0x4E: case 0x4F: {
                    JitModRM m = decode_modrm_c(x);
                    if (x->bad) return 0;
                    em_eval_cc(x, op2 & 15);
                    int skip = new_label(x);
                    em_cbz_fix(x, 0, 0, 16, skip);
                    em_read_rm(x, &m, width, WA);
                    em_write_reg_field(x, m.reg, width, WA);
                    bind_label(x, skip);
                    break;
                }
                case 0x80: case 0x81: case 0x82: case 0x83: case 0x84: case 0x85: case 0x86: case 0x87:
                case 0x88: case 0x89: case 0x8A: case 0x8B: case 0x8C: case 0x8D: case 0x8E: case 0x8F: {
                    int32_t rel = (int32_t)fetch32v(x);
                    if (x->bad) return 0;
                    uint32_t next = x->ip;
                    uint32_t taken = next + (uint32_t)rel;
                    em_eval_cc(x, op2 & 15);
                    int ft = new_label(x);
                    em_cbz_fix(x, 0, 0, 16, ft);
                    em_jcc_taken(x, taken, x->insn_index + 1);
                    bind_label(x, ft);
                    em_exit_chain_to(x, next, x->insn_index + 1);
                    x->terminal = 1;
                    break;
                }
                case 0x90: case 0x91: case 0x92: case 0x93: case 0x94: case 0x95: case 0x96: case 0x97:
                case 0x98: case 0x99: case 0x9A: case 0x9B: case 0x9C: case 0x9D: case 0x9E: case 0x9F: {
                    JitModRM m = decode_modrm_c(x);
                    if (x->bad) return 0;
                    em_setcc(x, op2 & 15, &m);
                    break;
                }
                case 0xA3: case 0xAB: case 0xB3: case 0xBB: { /* BT/BTS/BTR/BTC r/m32, r32 */
                    JitModRM m = decode_modrm_c(x);
                    if (x->bad) return 0;
                    /* bit index in ECX? no: c->gpr[m.reg] */
                    ld_gpr(x, m.reg, 9);                 /* w9 = bit (signed) */
                    em_const32(x, 10, 31);
                    EM(x, enc_logical_reg(0, 0, 0, 11, 9, 10, 0, 0)); /* w11 = bit & 31 */
                    em_const32(x, 12, 1);
                    EM(x, enc_dp2(DP2_LSLV, 12, 12, 11)); /* w12 = mask = 1 << (bit&31) */
                    if (!m.is_reg) {
                        /* effective address += (bit >> 5) * 4 (arithmetic) */
                        em_ea(x, &m, x->seg);
                        EM(x, enc_asr_imm(13, 9, 5));
                        EM(x, enc_addsub_reg(0, 0, 0, TADDR, TADDR, 13, 0, 2));
                        em_load_mem(x, 4, 14);
                    } else {
                        ld_gpr(x, m.rm, 14);
                    }
                    /* CF = (v & mask) != 0 */
                    EM(x, enc_ldr32_imm(13, C_REGS, OFF_EFLAGS));
                    EM(x, enc_logical_reg(3, 0, 0, 31, 14, 12, 0, 0)); /* tst w14, w12 */
                    EM(x, enc_cset(15, COND_NE, 0));
                    em_const32(x, 16, ~CF_MASK & 0xFFFFFFFFu);
                    EM(x, enc_logical_reg(0, 0, 0, 13, 13, 16, 0, 0));
                    EM(x, enc_logical_reg(1, 0, 0, 13, 13, 15, 0, 0));
                    EM(x, enc_str32_imm(13, C_REGS, OFF_EFLAGS));
                    if (op2 != 0xA3) {
                        if (op2 == 0xAB) EM(x, enc_logical_reg(1, 0, 0, 14, 14, 12, 0, 0));
                        else if (op2 == 0xB3) EM(x, enc_logical_reg(0, 1, 0, 14, 14, 12, 0, 0));
                        else EM(x, enc_logical_reg(2, 0, 0, 14, 14, 12, 0, 0));
                        if (m.is_reg) st_gpr(x, m.rm, 14);
                        else em_store_mem(x, 4, 14); /* w17/TADDR preserved by load + flag update */
                    }
                    break;
                }
                case 0xBA: { /* BT/BTS/BTR/BTC r/m32, imm8 */
                    JitModRM m = decode_modrm_c(x);
                    uint8_t bit = fetch8v(x) & 31u;
                    if (x->bad) return 0;
                    if (m.reg < 4) return 0;
                    em_read_rm(x, &m, 32, 14);
                    em_const32(x, 12, 1u << bit);
                    EM(x, enc_ldr32_imm(13, C_REGS, OFF_EFLAGS));
                    EM(x, enc_logical_reg(3, 0, 0, 31, 14, 12, 0, 0));
                    EM(x, enc_cset(15, COND_NE, 0));
                    em_const32(x, 16, ~CF_MASK & 0xFFFFFFFFu);
                    EM(x, enc_logical_reg(0, 0, 0, 13, 13, 16, 0, 0));
                    EM(x, enc_logical_reg(1, 0, 0, 13, 13, 15, 0, 0));
                    EM(x, enc_str32_imm(13, C_REGS, OFF_EFLAGS));
                    if (m.reg == 5) EM(x, enc_logical_reg(1, 0, 0, 14, 14, 12, 0, 0));
                    else if (m.reg == 6) EM(x, enc_logical_reg(0, 1, 0, 14, 14, 12, 0, 0));
                    else if (m.reg == 7) EM(x, enc_logical_reg(2, 0, 0, 14, 14, 12, 0, 0));
                    if (m.reg != 4) em_write_rm(x, &m, 32, 14);
                    break;
                }
                case 0xA4: case 0xA5: { /* SHLD r/m32, r32, imm8/CL */
                    JitModRM m = decode_modrm_c(x);
                    uint8_t cntimm = 0;
                    if (op2 == 0xA4) cntimm = fetch8v(x);
                    if (x->bad) return 0;
                    if (op2 == 0xA4) em_const32(x, 10, cntimm & 31u);
                    else { ld_r8(x, 1, 10); em_li32(x, 0, 10, 10, 31u); }
                    em_read_rm(x, &m, 32, WA);
                    em_read_reg_field(x, m.reg, 32, WB);
                    int done = new_label(x);
                    em_cbz_fix(x, 0, 0, 10, done);
                    EM(x, enc_addsub_reg(1, 1, 0, 13, 31, 10, 0, 0)); /* w13 = -cnt */
                    EM(x, enc_dp2(DP2_LSRV, 7, WA, 13));
                    em_and1(x, 7, 7);
                    EM(x, enc_dp2(DP2_LSLV, WR, WA, 10));
                    EM(x, enc_dp2(DP2_LSRV, 14, WB, 13));
                    EM(x, enc_logical_reg(1, 0, 0, WR, WR, 14, 0, 0));
                    EM(x, enc_logical_reg(3, 0, 0, 14, WR, WR, 0, 0));
                    em_finish_alu(x, 2, TBL_OFF_CLEAR, 0);
                    EM(x, enc_ldr32_imm(14, C_REGS, OFF_EFLAGS));
                    EM(x, enc_logical_reg(1, 0, 0, 14, 14, 7, 0, 0));
                    EM(x, enc_str32_imm(14, C_REGS, OFF_EFLAGS));
                    em_write_rm(x, &m, 32, WR);
                    bind_label(x, done);
                    break;
                }
                case 0xAC: case 0xAD: { /* SHRD r/m32, r32, imm8/CL */
                    JitModRM m = decode_modrm_c(x);
                    uint8_t cntimm = 0;
                    if (op2 == 0xAC) cntimm = fetch8v(x);
                    if (x->bad) return 0;
                    if (op2 == 0xAC) em_const32(x, 10, cntimm & 31u);
                    else { ld_r8(x, 1, 10); em_li32(x, 0, 10, 10, 31u); }
                    em_read_rm(x, &m, 32, WA);
                    em_read_reg_field(x, m.reg, 32, WB);
                    int done = new_label(x);
                    em_cbz_fix(x, 0, 0, 10, done);
                    EM(x, enc_addsub_imm(1, 0, 0, 13, 10, 1, 0)); /* w13 = cnt - 1 */
                    EM(x, enc_dp2(DP2_LSRV, 7, WA, 13));
                    em_and1(x, 7, 7);
                    EM(x, enc_dp2(DP2_LSRV, WR, WA, 10));
                    EM(x, enc_addsub_reg(1, 1, 0, 14, 31, 10, 0, 0)); /* w14 = -cnt */
                    EM(x, enc_dp2(DP2_LSLV, 15, WB, 14));
                    EM(x, enc_logical_reg(1, 0, 0, WR, WR, 15, 0, 0));
                    EM(x, enc_logical_reg(3, 0, 0, 14, WR, WR, 0, 0));
                    em_finish_alu(x, 2, TBL_OFF_CLEAR, 0);
                    EM(x, enc_ldr32_imm(14, C_REGS, OFF_EFLAGS));
                    EM(x, enc_logical_reg(1, 0, 0, 14, 14, 7, 0, 0));
                    EM(x, enc_str32_imm(14, C_REGS, OFF_EFLAGS));
                    em_write_rm(x, &m, 32, WR);
                    bind_label(x, done);
                    break;
                }
                case 0xAF: { /* IMUL r, r/m */
                    JitModRM m = decode_modrm_c(x);
                    if (x->bad) return 0;
                    em_read_rm(x, &m, width, WA);
                    em_read_reg_field(x, m.reg, width, WB);
                    if (width == 16) {
                        EM(x, enc_sxth(WA, WA));
                        EM(x, enc_sxth(WB, WB));
                        EM(x, enc_madd(WR, WA, WB, 31, 0));
                        EM(x, enc_uxth(13, WR));
                        EM(x, enc_sxth(14, WR));
                        EM(x, enc_addsub_reg(1, 1, 0, 31, 14, WR, 0, 0));
                        EM(x, enc_cset(14, COND_NE, 0));
                        st_r16(x, m.reg, 13);
                    } else {
                        EM(x, enc_sxtw_w(4, WA));
                        EM(x, enc_sxtw_w(5, WB));
                        EM(x, enc_madd64(6, 4, 5, 31));
                        EM(x, enc_sxtw_w(13, 6));
                        EM(x, enc_addsub_reg(1, 1, 1, 31, 13, 6, 0, 0));
                        EM(x, enc_cset(14, COND_NE, 0));
                        st_gpr(x, m.reg, 6);
                    }
                    em_set_cfof(x, 14);
                    break;
                }
                case 0xB0: { /* CMPXCHG r/m8, r8 */
                    JitModRM m = decode_modrm_c(x);
                    if (x->bad) return 0;
                    em_read_rm(x, &m, 8, 9);                          /* w9 = dst */
                    ld_r8(x, 0, WA);                                  /* w4 = AL */
                    EM(x, enc_logical_reg(1, 0, 0, WB, 31, 9, 0, 0)); /* w5 = dst */
                    em_alu(x, 7, 8);                                  /* flags from AL - dst */
                    EM(x, enc_addsub_reg(1, 1, 0, 31, WA, WB, 0, 0)); /* equal? (both << 24) */
                    EM(x, enc_cset(10, COND_EQ, 0));
                    int neq = new_label(x), done = new_label(x);
                    em_cbz_fix(x, 0, 0, 10, neq);
                    em_read_reg_field(x, m.reg, 8, WA);
                    em_write_rm(x, &m, 8, WA);
                    em_b_fix(x, done);
                    bind_label(x, neq);
                    st_r8(x, 0, 9);
                    bind_label(x, done);
                    break;
                }
                case 0xB1: { /* CMPXCHG r/m, r */
                    JitModRM m = decode_modrm_c(x);
                    if (x->bad) return 0;
                    em_read_rm(x, &m, width, 9);                       /* w9 = dst */
                    em_read_reg_field(x, 0, width, WA);                /* w4 = AX/EAX */
                    EM(x, enc_logical_reg(1, 0, 0, WB, 31, 9, 0, 0));  /* w5 = dst */
                    em_alu(x, 7, width);
                    EM(x, enc_addsub_reg(1, 1, 0, 31, WA, WB, 0, 0));
                    EM(x, enc_cset(10, COND_EQ, 0));
                    int neq = new_label(x), done = new_label(x);
                    em_cbz_fix(x, 0, 0, 10, neq);
                    em_read_reg_field(x, m.reg, width, WA);
                    em_write_rm(x, &m, width, WA);
                    em_b_fix(x, done);
                    bind_label(x, neq);
                    em_write_reg_field(x, 0, width, 9);
                    bind_label(x, done);
                    break;
                }
                case 0xB6: { /* MOVZX r, r/m8 */
                    JitModRM m = decode_modrm_c(x);
                    if (x->bad) return 0;
                    em_read_rm(x, &m, 8, WA);
                    if (x->op16) st_r16(x, m.reg, WA); else st_gpr(x, m.reg, WA);
                    break;
                }
                case 0xB7: { /* MOVZX r32, r/m16 (always 32-bit like the interpreter) */
                    JitModRM m = decode_modrm_c(x);
                    if (x->bad) return 0;
                    em_read_rm(x, &m, 16, WA);
                    st_gpr(x, m.reg, WA);
                    break;
                }
                case 0xBC: case 0xBD: { /* BSF / BSR */
                    JitModRM m = decode_modrm_c(x);
                    if (x->bad) return 0;
                    em_read_rm(x, &m, 32, WA);
                    int zero = new_label(x), done = new_label(x);
                    em_cbz_fix(x, 0, 0, WA, zero);
                    if (op2 == 0xBC) {
                        EM(x, enc_dp1(DP1_RBIT, 13, WA));
                        EM(x, enc_dp1(DP1_CLZ, 13, 13));
                    } else {
                        EM(x, enc_dp1(DP1_CLZ, 13, WA));
                        em_const32(x, 14, 31);
                        EM(x, enc_addsub_reg(1, 0, 0, 13, 14, 13, 0, 0));
                    }
                    st_gpr(x, m.reg, 13);
                    EM(x, enc_ldr32_imm(14, C_REGS, OFF_EFLAGS));
                    em_li32(x, 0, 14, 14, ~ZF_MASK & 0xFFFFFFFFu);
                    EM(x, enc_str32_imm(14, C_REGS, OFF_EFLAGS));
                    em_b_fix(x, done);
                    bind_label(x, zero);
                    EM(x, enc_ldr32_imm(14, C_REGS, OFF_EFLAGS));
                    em_li32(x, 1, 14, 14, ZF_MASK);
                    EM(x, enc_str32_imm(14, C_REGS, OFF_EFLAGS));
                    bind_label(x, done);
                    break;
                }
                case 0xBE: { /* MOVSX r, r/m8 */
                    JitModRM m = decode_modrm_c(x);
                    if (x->bad) return 0;
                    em_read_rm(x, &m, 8, WA);
                    EM(x, enc_sxtb(WA, WA));
                    if (x->op16) st_r16(x, m.reg, WA); else st_gpr(x, m.reg, WA);
                    break;
                }
                case 0xBF: { /* MOVSX r32, r/m16 */
                    JitModRM m = decode_modrm_c(x);
                    if (x->bad) return 0;
                    em_read_rm(x, &m, 16, WA);
                    EM(x, enc_sxth(WA, WA));
                    st_gpr(x, m.reg, WA);
                    break;
                }
                case 0xC0: { /* XADD r/m8, r8 */
                    JitModRM m = decode_modrm_c(x);
                    if (x->bad) return 0;
                    em_read_rm(x, &m, 8, WA);
                    em_read_reg_field(x, m.reg, 8, WB);
                    EM(x, enc_logical_reg(1, 0, 0, 9, 31, WA, 0, 0));
                    em_alu(x, 0, 8);
                    em_write_rm(x, &m, 8, WR);
                    st_r8(x, m.reg, 9);
                    break;
                }
                case 0xC1: { /* XADD r/m32, r32 (32-bit only like the interpreter) */
                    JitModRM m = decode_modrm_c(x);
                    if (x->bad) return 0;
                    em_read_rm(x, &m, 32, WA);
                    em_read_reg_field(x, m.reg, 32, WB);
                    EM(x, enc_logical_reg(1, 0, 0, 9, 31, WA, 0, 0));
                    em_alu(x, 0, 32);
                    em_write_rm(x, &m, 32, WR);
                    st_gpr(x, m.reg, 9);
                    break;
                }
                case 0xC8: case 0xC9: case 0xCA: case 0xCB:
                case 0xCC: case 0xCD: case 0xCE: case 0xCF: {
                    int r = op2 & 7;
                    ld_gpr(x, r, WA);
                    EM(x, enc_dp1(DP1_REV, WA, WA));
                    st_gpr(x, r, WA);
                    break;
                }
                default: {
                    if (!jit_sse_supported(op2, x->prefix_simd)) return 0;
                    uint32_t op_after = x->ip;
                    if (op2 == 0x77) {
                        /* EMMS (0F 77) is the one SSE/MMX opcode here with
                         * no ModRM byte. Decoding one ate the next byte and
                         * mis-decoded the instructions after it; the game
                         * crashed in bn_mul_mont when login first ran it. */
                        JitModRM none;
                        __builtin_memset(&none, 0, sizeof(none));
                        none.is_reg = 1;
                        emit_sse_helper(x, op2, op_after, &none);
                        break;
                    }
                    JitModRM m = decode_modrm_c(x);
                    if (x->bad) return 0;
                    if (op2 == 0x70 || op2 == 0xC2 || op2 == 0xC6 ||
                        op2 == 0x71 || op2 == 0x72 || op2 == 0x73) {
                        (void)fetch8v(x);
                        if (x->bad) return 0;
                    }
                    if (jit_sse_emit_fast(x, op2, &m)) break;
                    if (jit_sse_emit_arith(x, op2, &m)) break;
                    emit_sse_helper(x, op2, op_after, &m);
                    break;
                }
            }
            break;
        }

        /* ---- 0xD8..0xDF: x87 FPU (the subset the mipmap/loader code uses) ---- */
        case 0xD8: case 0xD9: case 0xDA: case 0xDB:
        case 0xDC: case 0xDD: case 0xDE: case 0xDF:
            if (!translate_x87(x, op)) return 0;
            break;

        default:
            return 0;
    }
    return !x->bad;
}


/* ------------------------------------------------------- block compile -- */
static JitBlock *jit_lookup(uint32_t eip) {
    uint32_t h = (eip * 2654435761u) & (JIT_TABLE_SIZE - 1u);
    for (JitBlock *b = J.table[h]; b; b = b->next) {
        if (b->guest_eip == eip) return b;
    }
    return NULL;
}

static void jit_chain_insert(uint32_t eip, uint32_t insn_count, uint8_t *entry) {
    uint32_t h = ((eip >> 4) ^ (eip >> 16)) & (JIT_CHAIN_SLOTS - 1u);
    g_jit_chain[h].eip = eip;
    g_jit_chain[h].insn_count = insn_count;
    g_jit_chain[h].entry = entry;
}

static void em_stub_exit(Ctx *x, uint32_t eip_const, uint32_t count, uint32_t code) {
    em_const32(x, 16, eip_const);
    EM(x, enc_str32_imm(16, C_REGS, OFF_EIP));
    em_update_counts(x, count);
    EM(x, enc_movz(0, 0, code, 0));
    em_b_fix(x, x->epilogue);
}

/* 0.16.45: count instructions that ended a compiled block because
 * translate_one cannot translate them yet, so the frame log can name the
 * opcodes that keep hot game code in the interpreter (SSE, x87, ...). */
static uint32_t g_jit_unsup_counts[512];

static void jit_note_unsupported(const Ctx *x) {
    if (!x || !x->gbase) return;
    uint32_t a = x->insn_start;
    if (a < 0x1000u || (uint64_t)a + 16ULL > (uint64_t)x->mem_limit) return;
    const uint8_t *p = (const uint8_t *)x->gbase + a;
    uint32_t k = 0u;
    while (k < 8u) {
        uint8_t b = p[k];
        if (b == 0x66 || b == 0x67 || b == 0xF2 || b == 0xF3 || b == 0xF0 ||
            b == 0x64 || b == 0x65 || b == 0x2E || b == 0x3E || b == 0x26 || b == 0x36) {
            k++;
            continue;
        }
        break;
    }
    uint8_t op = p[k];
    uint32_t idx = op;
    if (op == 0x0Fu) {
        idx = 0x100u + p[k + 1u];
    } else if (op >= 0xD8u && op <= 0xDFu) {
        idx = 0x200u + (uint32_t)(op - 0xD8u) * 8u + (uint32_t)((p[k + 1u] >> 3) & 7u);
    }
    if (idx < 512u) g_jit_unsup_counts[idx]++;
}

size_t x86_jit_arm64_unsup_summary(char *out, size_t cap) {
    if (!out || cap == 0u) return 0u;
    out[0] = '\0';
    size_t used = 0u;
    uint16_t picked[3] = { 0u, 0u, 0u };
    static const char hx[] = "0123456789ABCDEF";
    for (int n = 0; n < 3; n++) {
        int best = -1;
        for (int i = 0; i < 512; i++) {
            if (g_jit_unsup_counts[i] == 0u) continue;
            int skip = 0;
            for (int j = 0; j < n; j++) if (picked[j] == (uint16_t)i) skip = 1;
            if (skip) continue;
            if (best < 0 || g_jit_unsup_counts[i] > g_jit_unsup_counts[best]) best = i;
        }
        if (best < 0) break;
        picked[n] = (uint16_t)best;
        char tok[32];
        size_t tn = 0u;
        if (used > 0u) tok[tn++] = ',';
        if (best < 0x100) {
            tok[tn++] = 'o';
            tok[tn++] = hx[(best >> 4) & 15];
            tok[tn++] = hx[best & 15];
        } else if (best < 0x200) {
            tok[tn++] = '0';
            tok[tn++] = 'F';
            tok[tn++] = hx[((best - 0x100) >> 4) & 15];
            tok[tn++] = hx[(best - 0x100) & 15];
        } else {
            int g = best - 0x200;
            int op = 0xD8 + g / 8;
            tok[tn++] = 'X';
            tok[tn++] = hx[(op >> 4) & 15];
            tok[tn++] = hx[op & 15];
            tok[tn++] = '/';
            tok[tn++] = (char)('0' + (g % 8));
        }
        tok[tn++] = ':';
        uint32_t v = g_jit_unsup_counts[best];
        char dec[12];
        size_t dn = 0u;
        do { dec[dn++] = (char)('0' + (v % 10u)); v /= 10u; } while (v != 0u && dn < sizeof(dec));
        while (dn > 0u) tok[tn++] = dec[--dn];
        if (used + tn + 1u > cap) break;
        for (size_t i = 0u; i < tn; i++) out[used + i] = tok[i];
        used += tn;
        out[used] = '\0';
    }
    return used;
}

static int g_jit_last_unsupported = 0;

static JitBlock *compile_block(CpuState *c, uint32_t eip) {
    jit_trace("compile start", eip, 0);
    g_jit_last_unsupported = 0;
    if (!J.available || J.cur_chunk < 0) return NULL;
    if (J.nblocks >= JIT_BLOCK_SLOTS) {
        /* 0.16.46: the block table can fill before the code chunks do (the
         * extra split blocks around unsupported instructions make that more
         * likely). Recycle the cache instead of refusing every new block for
         * the rest of the run. 0.16.48 keeps the hot/dead tables. */
        jit_recycle_cache();
        if (J.cur_chunk < 0) return NULL;
    }
    if (!g_tmnf_guest_base) return NULL;
    if (eip < 0x1000u || eip >= c->mem_limit) return NULL;
    jit_tables_set_limits(c->mem_limit);

    uint8_t tmp[JIT_BLOCK_MAX_CODE];
    Ctx x;
    __builtin_memset(&x, 0, sizeof(x));
    x.a.buf = tmp;
    x.a.cap = JIT_BLOCK_MAX_CODE;
    x.a.len = 0;
    x.a.err = 0;
    x.c = c;
    x.gbase = g_tmnf_guest_base;
    x.mem_limit = c->mem_limit;
    x.entry_eip = eip;
    x.ip = eip;
    x.insn_start = eip;
    x.insn_index = 0;
    x.fault_label = -1;
    x.inval_label = -1;
    x.epilogue = new_label(&x);
    em_prologue(&x);
    if (x.a.err) return NULL;
    x.loop_head = new_label(&x);
    bind_label(&x, x.loop_head);

    int last_terminal = 0;
    int failed = 0;
    for (;;) {
        if (x.nfault_stubs >= JIT_MAX_STUBS || x.ninval_stubs >= JIT_MAX_STUBS) break;
        if (x.nlabels + 12 >= JIT_MAX_LABELS || x.nfix + 24 >= JIT_MAX_FIX) break;
        uint32_t len0 = x.a.len;
        int nfix0 = x.nfix, nlab0 = x.nlabels;
        x.overrun = 0;
        int k = (int)x.insn_index;
        int ok = translate_one(&x);
        if (!ok || x.a.err || x.overrun) {
            int hard_err = x.a.err;
            if (!ok) {
                jit_note_unsupported(&x);
                if (k == 0) g_jit_last_unsupported = 1;
            }
            x.a.len = len0;
            x.a.err = 0;
            x.nfix = nfix0;
            x.nlabels = nlab0;
            x.overrun = 0;
            x.ip = x.insn_start;
            failed = 1;
            if (hard_err && k == 0) return NULL;
            break;
        }
        uint32_t insn_start = x.insn_start;
        uint32_t after = x.ip;
        {
            int add_fault = (x.fault_label >= 0);
            int add_inval = (x.did_store && !x.terminal);
            uint32_t worst = x.a.len + (add_inval ? 4u : 0u) + 128u +
                             (uint32_t)(x.nfault_stubs + add_fault) * 64u +
                             (uint32_t)(x.ninval_stubs + add_inval) * 64u;
            if (worst > JIT_BLOCK_MAX_CODE) {
                x.a.len = len0;
                x.a.err = 0;
                x.nfix = nfix0;
                x.nlabels = nlab0;
                x.ip = x.insn_start;
                break;
            }
        }
        if (x.fault_label >= 0) {
            JitStub *s = &x.fault_stubs[x.nfault_stubs++];
            s->label = x.fault_label;
            s->eip = insn_start;
            s->count = (uint32_t)(k + 1);
        }
        if (x.did_store && !x.terminal) {
            int il = new_label(&x);
            EM(&x, enc_ldr32_imm(16, C_TAB, TBL_OFF_INVAL));
            em_cbz_fix(&x, 0, 1, 16, il); /* cbnz w16, inval stub */
            JitStub *s = &x.inval_stubs[x.ninval_stubs++];
            s->label = il;
            s->eip = after;
            s->count = (uint32_t)(k + 1);
        }
        x.insn_index = (uint32_t)(k + 1);
        last_terminal = x.terminal;
        if (x.terminal) break;
        if (x.insn_index >= JIT_BLOCK_MAX_INSNS) break;
        /* No progress means the translator did not consume an instruction;
         * stop the block here so compiling can never spin forever. */
        if (after == insn_start) break;
    }
    (void)failed;
    uint32_t n = x.insn_index;
    if (n == 0u || x.a.err || x.a.len == 0u) return NULL;
    uint32_t next_eip = x.ip;

    if (!last_terminal) {
        em_exit_chain_to(&x, next_eip, n);
    }
    for (int i = 0; i < x.ninval_stubs; i++) {
        bind_label(&x, x.inval_stubs[i].label);
        em_stub_exit(&x, x.inval_stubs[i].eip, x.inval_stubs[i].count, JEXIT_INVALIDATE);
    }
    for (int i = 0; i < x.nfault_stubs; i++) {
        bind_label(&x, x.fault_stubs[i].label);
        EM(&x, enc_str32_imm(TADDR, C_REGS, OFF_FAULTADR));
        em_stub_exit(&x, x.fault_stubs[i].eip, x.fault_stubs[i].count, JEXIT_FAULT);
    }
    bind_label(&x, x.epilogue);
    em_store_cached(&x);
    {
        int skip = new_label(&x), done = new_label(&x);
        EM(&x, enc_addsub_imm(1, 1, 0, 31, 0, JEXIT_FAULT, 0)); /* cmp w0, #2 */
        em_bc_fix(&x, COND_EQ, skip);
        EM(&x, enc_ldr32_imm(16, C_TAB, TBL_OFF_INVAL));
        em_cbz_fix(&x, 0, 0, 16, done);
        EM(&x, enc_movz(0, 0, JEXIT_INVALIDATE, 0));
        bind_label(&x, done);
        bind_label(&x, skip);
    }
    EM(&x, enc_ldp(29, 30, 31, 10, STP_SIGNED));
    EM(&x, enc_ldp(27, 28, 31, 8, STP_SIGNED));
    EM(&x, enc_ldp(25, 26, 31, 6, STP_SIGNED));
    EM(&x, enc_ldp(23, 24, 31, 4, STP_SIGNED));
    EM(&x, enc_ldp(21, 22, 31, 2, STP_SIGNED));
    EM(&x, enc_ldp(19, 20, 31, 14, STP_POST));
    EM(&x, enc_ret(30));

    jit_trace("compile translated", n, (uint32_t)x.a.len);
    if (x.a.err || !resolve_fixes(&x)) return NULL;
    uint32_t len = x.a.len;
    if (len == 0u || len > JIT_BLOCK_MAX_CODE) return NULL;
    uint8_t *dst = jit_chunk_take(len);
    if (!dst) {
        /* Code cache full: drop the translated blocks and reuse the chunks. */
        jit_recycle_cache();
        dst = jit_chunk_take(len);
    }
    if (!dst) { jit_trace("compile take failed", len, 0); return NULL; }
    uint32_t chunk_off = (uint32_t)(dst - J.chunks[J.cur_chunk]);
    jit_trace("compile take", (uint32_t)(uintptr_t)dst, len);
    __builtin_memcpy(dst, tmp, len);
    jit_trace("compile copied", 0, 0);
    g_test_last_code = dst;
    g_test_last_len = len;
    if (jit_chunk_seal(chunk_off, len) != 0) { jit_trace("compile seal failed", 0, 0); return NULL; }
    jit_trace("compile sealed", 0, 0);
    /* On iOS dst is in the writable alias; execute from the matching RX
     * address in the prepared chunk. */
    uint8_t *dst_rx = J.xchunks[J.cur_chunk] + (dst - J.chunks[J.cur_chunk]);

    uint32_t p0 = eip >> 12, p1 = (next_eip - 1u) >> 12;
    if (p1 < p0) p1 = p0;
    for (uint32_t p = p0; p <= p1 && p < JIT_MAX_GUEST_PAGES; p++) g_jit_page_bitmap[p] = 1;

    {
        uint32_t g0 = 0, g1 = 0, g2 = 0, g3 = 0;
        if (eip + 16u <= c->mem_limit) {
            g0 = *(const uint32_t *)(const void *)(g_tmnf_guest_base + eip);
            g1 = *(const uint32_t *)(const void *)(g_tmnf_guest_base + eip + 4u);
            g2 = *(const uint32_t *)(const void *)(g_tmnf_guest_base + eip + 8u);
            g3 = *(const uint32_t *)(const void *)(g_tmnf_guest_base + eip + 12u);
        } else if (eip + 8u <= c->mem_limit) {
            g0 = *(const uint32_t *)(const void *)(g_tmnf_guest_base + eip);
            g1 = *(const uint32_t *)(const void *)(g_tmnf_guest_base + eip + 4u);
        } else if (eip + 4u <= c->mem_limit) {
            g0 = *(const uint32_t *)(const void *)(g_tmnf_guest_base + eip);
        }
        jit_trace("guest bytes", g0, g1);
        if (g2 || g3) jit_trace("guest bytes2", g2, g3);
        uint32_t c0 = 0, c1 = 0;
        if (len >= 8u) {
            c0 = *(const uint32_t *)(const void *)dst;
            c1 = *(const uint32_t *)(const void *)(dst + 4u);
        } else if (len >= 4u) {
            c0 = *(const uint32_t *)(const void *)dst;
        }
        jit_trace("code head", c0, c1);
    }
    jit_trace("compile done", eip, x.insn_index);
    JitBlock *b = &g_jit_blocks[J.nblocks++];
    b->guest_eip = eip;
    b->next_eip = next_eip;
    b->insn_count = n;
    b->code = dst_rx;
    uint32_t h = (eip * 2654435761u) & (JIT_TABLE_SIZE - 1u);
    b->next = J.table[h];
    J.table[h] = b;
    if (x.loop_head >= 0 && x.label_pos[x.loop_head] >= 0 &&
        (uint32_t)x.label_pos[x.loop_head] < len) {
        jit_chain_insert(eip, n, dst_rx + (uint32_t)x.label_pos[x.loop_head]);
    }
    J.stats.blocks_compiled++;
    return b;
}

/* ------------------------------------------------------------ dispatcher - */
static int g_jit_test_threshold = 0;
int x86_jit_arm64_test_last_code(const uint8_t **out, uint32_t *len) {
    if (!g_test_last_code) return 0;
    if (out) *out = g_test_last_code;
    if (len) *len = g_test_last_len;
    return 1;
}

static int jit_hot_hit(uint32_t eip, uint16_t threshold) {
    uint32_t h = (eip * 2654435761u) & (JIT_HOT_SLOTS - 1u);
    for (uint32_t i = 0; i < 4u; i++) {
        uint32_t idx = (h + i) & (JIT_HOT_SLOTS - 1u);
        if (J.hot_eip[idx] == eip) {
            if (J.hot_count[idx] < threshold) {
                J.hot_count[idx]++;
                return 0;
            }
            return 1;
        }
        if (J.hot_eip[idx] == 0u) {
            J.hot_eip[idx] = eip;
            J.hot_count[idx] = 1;
            return threshold <= 1u;
        }
    }
    return 1;
}

/* 0.16.45: an entry whose first instruction the JIT cannot translate (HLE
 * stubs, SSE loop headers) used to retry compile_block on every visit. Once
 * its entry is dead it is skipped until the cache is flushed. 0.16.46: a
 * dedicated direct-mapped table replaces the 4-probe hot table slots, which
 * could not store a dead entry once a probe chain was full, so hot
 * unsupported entries kept retrying compile_block millions of times. */
static uint32_t jit_dead_slot(uint32_t eip) {
    return (eip * 2654435761u) & (JIT_DEAD_SLOTS - 1u);
}

static int jit_entry_dead(uint32_t eip) {
    uint32_t idx = jit_dead_slot(eip);
    for (uint32_t i = 0; i < 16u; i++) {
        uint32_t v = J.dead_eip[(idx + i) & (JIT_DEAD_SLOTS - 1u)];
        if (v == eip) return 1;
        if (v == 0u) return 0;
    }
    return 0;
}

static void jit_entry_mark_dead(uint32_t eip) {
    uint32_t idx = jit_dead_slot(eip);
    for (uint32_t i = 0; i < 64u; i++) {
        uint32_t *p = &J.dead_eip[(idx + i) & (JIT_DEAD_SLOTS - 1u)];
        if (*p == eip) return;
        if (*p == 0u) { *p = eip; return; }
    }
}

/* 0.16.54: 1 when eip points at a 0F 3F <id> fast-HLE opcode. */
static int jit_hle_peek(CpuState *c, uint32_t eip) {
    if (!g_tmnf_guest_base) return 0;
    if (eip < 0x1000u || (uint64_t)eip + 3ULL > (uint64_t)c->mem_limit) return 0;
    const uint8_t *p = (const uint8_t *)g_tmnf_guest_base + eip;
    return p[0] == 0x0Fu && p[1] == 0x3Fu;
}

/* 0.16.46: string instructions and SSE are executed by C helpers from inside
 * the compiled block. The helper receives the block's cached guest GPRs in
 * CpuState and they are reloaded afterwards, so control can stay in the JIT
 * across the instruction. */
static int jit_try_hle_inline(CpuState *c, uint32_t eip) {
    if (eip < 0x1000u || (uint64_t)eip + 3ULL > (uint64_t)c->mem_limit) return 0;
    const uint8_t *p = (const uint8_t *)g_tmnf_guest_base + eip;
    if (p[0] != 0x0Fu || p[1] != 0x3Fu) return 0;
    uint8_t id = p[2];
    c->last_eip = eip;
    c->eip = eip + 3u;
    c->tsc += 4u;
    c->insn_count++;
    x86_exec_hle(c, id);
    J.stats.guest_instructions++;
    return 1;
}

/* Upper bound on blocks run in one hook call, so a bad block or a tight
 * guest loop can never hold the game thread indefinitely. */
#define JIT_MAX_BLOCKS_PER_HOOK 1024

static int jit_hook_execute(void *context, CpuState *c, uint32_t stop_eip,
                            uint64_t stop_insn, int depth, uint16_t threshold) {
    (void)context;
    g_jit_hook_calls++;
    if (g_jit_hook_calls <= 24 || (g_jit_hook_calls % 512u) == 0u) {
        jit_trace("hook enter", c ? c->eip : 0, (uint32_t)c->insn_count);
    }
    if (!J.available || !J.enabled || !c) return 0;
    if (depth > 256) return 0; /* nested guest calls fall back to the interpreter */
    if (!g_tmnf_guest_base) return 0;
    if (c->mem_limit > (uint32_t)JIT_MAX_GUEST_PAGES * 4096u) return 0;
    if (g_jit_test_threshold) threshold = (uint16_t)g_jit_test_threshold;
    if (J.guest_base != g_tmnf_guest_base || J.mem_limit != c->mem_limit) {
        jit_flush_internal();
        J.guest_base = g_tmnf_guest_base;
        J.mem_limit = c->mem_limit;
    }
    jit_tables_set_limits(c->mem_limit);
    g_tables.stop_eip = stop_eip;
    g_tables.chain = (uint8_t *)g_jit_chain;
    g_tables.chain_dispatch = J.xchunks[0];

    int ran = 0;
    int blocks = 0;
    int stopped_no_block = 0;
    for (;;) {
        if (c->stop_reason != STOP_LIMIT) break;
        if (c->insn_count >= stop_insn) break;
        if (blocks >= JIT_MAX_BLOCKS_PER_HOOK) break;
        uint32_t eip = c->eip;
        /* The frame stop (where the interpreter must return to the host):
         * never run a block past it. */
        if (eip == stop_eip) break;
        if (eip == HOST_RETURN_ADDR) break;
        if (eip >= THUNK_BASE_ADDR && eip < THUNK_END_ADDR) {
            c->thunk_id = (eip - THUNK_BASE_ADDR) / THUNK_STRIDE;
#ifndef X86_JIT_HOST_FREESTANDING
            /* 0.16.59: hot kernel32 thunks are handled right here without the
             * generic thunk callbacks and stop-reason checks. */
            if (tmnf_win32_try_fast_thunk(c, c->thunk_id)) {
                blocks++;
                if (blocks >= JIT_MAX_BLOCKS_PER_HOOK) break;
                continue;
            }
#endif
            if (js_dispatch_thunk()) { c->stop_reason = STOP_YIELD; break; }
            if (c->stop_reason != STOP_LIMIT) break;
            blocks++;
            if (blocks >= JIT_MAX_BLOCKS_PER_HOOK) break;
            continue;
        }
        jit_skip_init_once();
        if (eip >= g_jit_skip_lo && eip < g_jit_skip_hi) break;
        if (g_jit_only_set && (eip < g_jit_only_lo || eip >= g_jit_only_hi)) break;
        JitBlock *b = jit_lookup(eip);
        if (!b) {
            /* 0.16.54: a hot fast-HLE stub becomes a compiled block that calls
             * the handler inline. Before this, every visit to a patched
             * function bounced to this hook and ran the handler in C, which
             * made per-call HLE far too slow for a function called from the
             * map-load inner loops. */
            int hle_here = jit_hle_peek(c, eip);
            if (hle_here && !jit_entry_dead(eip) && jit_hot_hit(eip, threshold)) {
                b = compile_block(c, eip);
                if (!b) jit_entry_mark_dead(eip);
            }
            if (!b) {
                if (hle_here && jit_try_hle_inline(c, eip)) {
                    ran = 1;
                    if (c->stop_reason != STOP_LIMIT) break;
                    if (c->insn_count >= stop_insn) break;
                    continue;
                }
                if (jit_entry_dead(eip)) {
                    x86_jit_retry_eip = eip;
                    stopped_no_block = 1;
                    break;
                }
                if (!jit_hot_hit(eip, threshold)) { stopped_no_block = 1; break; }
                b = compile_block(c, eip);
                if (!b) {
                    if (g_jit_last_unsupported) {
                        jit_entry_mark_dead(eip);
                        x86_jit_retry_eip = eip;
                    }
                    stopped_no_block = 1;
                    break;
                }
            }
        }
        if (c->insn_count + (uint64_t)b->insn_count > stop_insn) break;
        uint64_t before = c->insn_count;
        uint64_t chain_before = g_tables.chain_blocks;
        g_tables.insn_limit = stop_insn;
        if (g_jit_blocks_total < 16u || (g_jit_blocks_total % 512u) == 0u) {
            jit_trace("block call", eip, (uint32_t)b->insn_count);
        }
        blocks++;
        uint32_t r;
#ifndef X86_JIT_HOST_FREESTANDING
        if (g_jit_verify < 0) g_jit_verify = getenv("JIT_VERIFY") ? 1 : 0;
        if (g_jit_verify) {
            CpuState pre;
            __builtin_memcpy(&pre, c, sizeof pre);
            r = (uint32_t)((JitFn)b->code)(c, g_tmnf_guest_base, &g_tables);
            CpuState post;
            __builtin_memcpy(&post, c, sizeof post);
            __builtin_memcpy(c, &pre, sizeof pre);
            x86_set_recomp(0);
            x86_run(b->insn_count);
            x86_set_recomp(1);
            if (__builtin_memcmp(post.gpr, c->gpr, sizeof post.gpr) != 0 || post.eip != c->eip ||
                post.eflags != c->eflags) {
                fprintf(stderr, "JITVERIFY eip=0x%08X n=%u jit_eax=0x%08X interp_eax=0x%08X jit_eip=0x%08X interp_eip=0x%08X jit_fl=0x%08X interp_fl=0x%08X jit_esi=0x%08X interp_esi=0x%08X jit_ebx=0x%08X interp_ebx=0x%08X\n",
                        eip, (unsigned)b->insn_count, post.gpr[0], c->gpr[0], post.eip, c->eip, post.eflags, c->eflags, post.gpr[6], c->gpr[6], post.gpr[3], c->gpr[3]);
                fflush(stderr);
            }
            __builtin_memcpy(c, &post, sizeof post);
        } else {
            r = (uint32_t)((JitFn)b->code)(c, g_tmnf_guest_base, &g_tables);
        }
#else
        r = (uint32_t)((JitFn)b->code)(c, g_tmnf_guest_base, &g_tables);
#endif
        J.stats.guest_instructions += c->insn_count - before;
        J.stats.blocks_executed += 1u + (g_tables.chain_blocks - chain_before);
        g_jit_blocks_total++;
        if (g_jit_blocks_total <= 16u || (g_jit_blocks_total % 512u) == 0u) {
            jit_trace("block run", eip, c->insn_count);
        } else {
            jit_trace("block run", eip, r);
        }
        if (c->eip < 0x1000u) {
            /* A block handed back a wild next eip (0 or unmapped): dump the
             * ring so the log shows the last blocks before the fault. */
            jit_trace("bad next eip", eip, c->eip);
            jit_trace("bad block exit", r, (uint32_t)b->insn_count);
            jit_trace_guest_bytes(eip);
            jit_trace_guest_bytes(c->eip);
            jit_trace_dump_ring("ring end", eip, c->eip);
        }
        /* A block that made no instruction progress must not spin the hook
         * or the recomp loop: stop and let the interpreter run it. */
        if (c->insn_count <= before) {
            ran = 0;
            break;
        }
        ran = 1;
        if (r == JEXIT_FAULT) {
            c->stop_reason = STOP_FAULT;
            if (c->fault_kind != FAULT_DIV0) c->fault_kind = FAULT_DATA;
            J.stats.exit_fault++;
            break;
        }
        if (r == JEXIT_INVALIDATE) {
            J.stats.exit_invalidate++;
            jit_flush_internal();
            g_tables.chain = (uint8_t *)g_jit_chain;
            g_tables.chain_dispatch = J.xchunks[0];
            J.guest_base = g_tmnf_guest_base;
            J.mem_limit = c->mem_limit;
            break;
        }
        if (r == JEXIT_FALLTHROUGH) {
            J.stats.exit_fallthrough++;
            /* A block that jumps back to itself would spin here forever:
             * hand it back to the interpreter, which checks the budget and
             * the frame stop each instruction. */
            if (c->eip == eip) break;
            if (c->eip == stop_eip) break;
            continue;
        }
        break;
    }
    if (ran) {
        if (c->insn_count >= stop_insn && c->stop_reason == STOP_LIMIT) J.stats.exit_budget++;
    }
    /* 0.16.46: stopping at an instruction with no block hands control back to
     * the interpreter now; returning 0 avoids a second hook call at the same
     * eip from try_recomp. The retry marker makes the interpreter re-enter
     * the JIT as soon as that instruction has run. */
    return stopped_no_block ? 0 : ran;
}

static void jit_hook_clear(void *context) {
    (void)context;
    jit_flush_internal();
}

void x86_jit_arm64_install_default(void) {
    if (!jit_init()) { jit_trace("install skipped", 0, 0); return; }
    if (!x86_jit_arm64_available()) { jit_trace("install unavailable", 0, 0); return; }
    if (x86_jit_arm64_enabled()) {
        x86_set_jit_hook(NULL, jit_hook_execute, jit_hook_clear);
        jit_trace("install hook", 1, 0);
    } else {
        jit_trace("install hook skipped", 0, 0);
    }
}


/* ---- test helpers ---- */

#define JIT_TEST_TRACE_LOG 2048
static char g_test_trace_log[JIT_TEST_TRACE_LOG];
static int g_test_trace_len = 0;

static void test_trace_cb(const char *line) {
    if (!line) return;
    for (int i = 0; line[i] && g_test_trace_len < JIT_TEST_TRACE_LOG - 2; i++) {
        g_test_trace_log[g_test_trace_len++] = line[i];
    }
    g_test_trace_log[g_test_trace_len++] = '\n';
    g_test_trace_log[g_test_trace_len] = '\0';
}

void x86_jit_arm64_test_trace_start(void) {
    g_test_trace_len = 0;
    g_test_trace_log[0] = '\0';
    x86_jit_arm64_set_log(test_trace_cb);
}

int x86_jit_arm64_test_trace_contains(const char *needle) {
    if (!needle || !needle[0]) return 0;
    for (int i = 0; g_test_trace_log[i]; i++) {
        int j = 0;
        while (needle[j] && g_test_trace_log[i + j] == needle[j]) j++;
        if (!needle[j]) return 1;
    }
    return 0;
}

/* Simulate "no usable executable memory" (used by the unit tests). When set,
 * the JIT reports unavailable and its hook is never installed. */
void x86_jit_arm64_test_force_unavailable(int on) {
    J.force_unavailable = on ? 1 : 0;
    if (J.force_unavailable) J.available = 0;
}

/* Exercise the hook limits on a tiny guest program:
 *   mode 0: a counted loop with stop_insn budget (must not overshoot)
 *   mode 1: frame stop at the entry (must run 0 instructions)
 *   mode 2: a jump-to-self block (must yield to the interpreter, not spin)
 * Returns 1 when the hook behaved. */
int x86_jit_arm64_test_hook_limits(int mode, uint64_t stop_insn, uint64_t *out_insns) {
    if (!g_tmnf_guest_base) return 0;
    if (!jit_init() || !x86_jit_arm64_available()) return 0;
    uint8_t *code = g_tmnf_guest_base + 0x10000u;
    for (int i = 0; i < 32; i++) code[i] = 0x90;
    uint32_t stop_eip = 0xFFFFFFFFu;
    if (mode == 0) {
        /* mov ecx,20000; L: dec ecx; jnz L */
        static const uint8_t kLoop[] = { 0xB9, 0x20, 0x4E, 0x00, 0x00, 0x49, 0x75, 0xFC };
        for (unsigned i = 0; i < sizeof(kLoop); i++) code[i] = kLoop[i];
    } else if (mode == 1) {
        static const uint8_t kBody[] = { 0x40, 0x40, 0xEB, 0xFC }; /* inc eax; inc eax; jmp -4 */
        for (unsigned i = 0; i < sizeof(kBody); i++) code[i] = kBody[i];
        stop_eip = 0x10000u; /* frame stop at the first instruction */
    } else {
        static const uint8_t kSelf[] = { 0xEB, 0xFE }; /* jmp $ */
        for (unsigned i = 0; i < sizeof(kSelf); i++) code[i] = kSelf[i];
    }
    CpuState c;
    {
        uint8_t *zero = (uint8_t *)&c;
        for (unsigned i = 0; i < sizeof(c); i++) zero[i] = 0;
    }
    c.eflags = 0x202u;
    c.eip = 0x10000u;
    c.mem_limit = (uint32_t)g_tmnf_guest_size;
    c.stop_reason = STOP_LIMIT;
    J.enabled = 1;
    J.guest_base = g_tmnf_guest_base;
    J.mem_limit = c.mem_limit;
    jit_flush_internal();
    J.guest_base = g_tmnf_guest_base;
    J.mem_limit = c.mem_limit;
    jit_test_logf("JITTEST hook_limits mode=%d start", mode);
    (void)jit_hook_execute(NULL, &c, stop_eip, stop_insn, 0, 1u);
    if (out_insns) *out_insns = c.insn_count;
    jit_test_logf("JITTEST hook_limits mode=%d done insns=%llu eip=0x%08X", mode,
                  (unsigned long long)c.insn_count, c.eip);
    if (c.insn_count > stop_insn) return 0;
    if (mode == 1) return c.insn_count == 0;
    if (mode == 0) return c.insn_count > 0 && c.insn_count <= stop_insn;
    return c.eip == 0x10000u; /* self-loop yielded */
}

/* 0.16.55: a 0F 3F fast-HLE handler that stops the run with its own eip, like
 * D3D9 Present (STOP_YIELD and the guest return address). */
static int jit_test_hle_yield_handler(CpuState *c, uint8_t id) {
    if (id != 0xF0u || !c) return 0;
    uint32_t esp = c->gpr[REG_ESP];
    if (!g_tmnf_guest_base || esp < 0x1000u ||
        (uint64_t)esp + 12u > (uint64_t)g_tmnf_guest_size) return 0;
    uint32_t ret;
    __builtin_memcpy(&ret, g_tmnf_guest_base + esp, 4u);
    c->gpr[REG_EAX] = 0x11u;
    c->gpr[REG_ESP] = esp + 12u; /* stdcall: return address + 2 args */
    c->eip = ret;
    c->stop_reason = STOP_YIELD;
    return 1;
}

/* 0.16.55: calls a 0F 3F 0xF0 stub 20 times from a guest loop, so the last
 * calls run from the compiled stub block, and checks that every STOP_YIELD
 * reports the call's return address. Before 0.16.55 the compiled block's stop
 * exit wrote the byte after the opcode (the stub's `ret`) over the handler's
 * eip, so the resume ran the ret on the stack the handler had already popped.
 * Returns 1 when every yield kept the handler's eip and the loop finished. */
int x86_jit_arm64_test_hle_stop(uint32_t *out_yields) {
    if (!g_tmnf_guest_base) return 0;
    if (!jit_init() || !x86_jit_arm64_available()) return 0;
    enum { kBase = 0x10000, kStub = 0x10100, kAfterCall = kBase + 14, kEnd = kBase + 20 };
    /* mov ecx,20; L: push 0; push 0; call stub; add ebx,eax; dec ecx; jnz L; hlt */
    static const uint8_t kCode[] = {
        0xB9, 0x14, 0x00, 0x00, 0x00,
        0x6A, 0x00, 0x6A, 0x00,
        0xE8, 0x00, 0x00, 0x00, 0x00,
        0x01, 0xC3,
        0x49,
        0x75, 0xF2,
        0xF4
    };
    static const uint8_t kStubCode[] = { 0x0F, 0x3F, 0xF0, 0xC3 };
    uint8_t *mem = g_tmnf_guest_base;
    if ((uint64_t)g_tmnf_guest_size <= (uint64_t)kStub + 8u) return 0;
    int32_t rel = (int32_t)(kStub - kAfterCall);
    __builtin_memcpy(mem + kBase, kCode, sizeof(kCode));
    __builtin_memcpy(mem + kBase + 10u, &rel, 4u);
    __builtin_memcpy(mem + kStub, kStubCode, sizeof(kStubCode));

    x86_init((uint32_t)g_tmnf_guest_size);
    CpuState *c = CPU;
    c->gpr[REG_ESP] = 0x003FF000u;
    c->gpr[REG_EBX] = 0u;
    c->eip = (uint32_t)kBase;
    int saved_enabled = J.enabled;
    J.enabled = 1;
    g_x86_test_hle = jit_test_hle_yield_handler;
    int yields = 0;
    uint32_t stop = STOP_LIMIT;
    for (int round = 0; round < 64; round++) {
        stop = x86_run(100000u);
        if (stop != STOP_YIELD) break;
        yields++;
        if (c->eip != (uint32_t)kAfterCall) break;
    }
    g_x86_test_hle = NULL;
    J.enabled = saved_enabled;
    if (out_yields) *out_yields = (uint32_t)yields;
    jit_test_logf("JITTEST hle_stop yields=%d stop=%u eip=0x%08X ebx=0x%08X ecx=0x%08X",
                  yields, stop, c->eip, c->gpr[REG_EBX], c->gpr[REG_ECX]);
    return stop == STOP_HLT && c->eip == (uint32_t)kEnd && yields == 20 &&
           c->gpr[REG_EBX] == 20u * 0x11u && c->gpr[REG_ECX] == 0u &&
           c->gpr[REG_ESP] == 0x003FF000u;
}

/* 0.16.58: CALL rel32 into a fast-HLE patched entry runs the handler inline
 * from the caller's compiled block. Id 0x7E is a handled stdcall(1) function
 * (eax = arg + 100), id 0x7D declines (returns without touching state) so the
 * block continues at the trampoline's displaced prologue bytes. */
static uint32_t g_jit_test_inline_calls;
static uint32_t g_jit_test_inline_declines;
static int jit_test_hle_inline_handler(CpuState *c, uint8_t id) {
    if (!c || !g_tmnf_guest_base) return 0;
    uint32_t esp = c->gpr[REG_ESP];
    if (esp < 0x1000u || (uint64_t)esp + 8u > (uint64_t)g_tmnf_guest_size) return 0;
    if (id == 0x7Eu) {
        uint32_t ret, a1;
        __builtin_memcpy(&ret, g_tmnf_guest_base + esp, 4u);
        __builtin_memcpy(&a1, g_tmnf_guest_base + esp + 4u, 4u);
        if (c->eip == 0xFFFFFFFEu) g_jit_test_inline_calls++;
        c->gpr[REG_EAX] = a1 + 100u;
        c->gpr[REG_ESP] = esp + 8u;
        c->eip = ret;
        return 1;
    }
    if (id == 0x7Du) {
        if (c->eip == 0xFFFFFFFEu) g_jit_test_inline_declines++;
        return 1;
    }
    return 0;
}

static void jit_test_put_patched(uint32_t func, uint8_t id, uint32_t stub) {
    static const uint8_t body[7] = { 0x8B,0x44,0x24,0x04, 0x83,0xC0,0x01 };
    uint8_t *gb = g_tmnf_guest_base;
    __builtin_memcpy(gb + func, (const uint8_t[7]){ 0xE9,0,0,0,0, 0x90,0x90 }, 7);
    int32_t rel = (int32_t)(stub - (func + 5u));
    __builtin_memcpy(gb + func + 1u, &rel, 4u);
    gb[func + 7u] = 0xC3u;
    uint8_t *s = gb + stub;
    s[0] = 0x0Fu; s[1] = 0x3Fu; s[2] = id;
    __builtin_memcpy(s + 3u, body, 7u);
    int32_t back = (int32_t)((func + 7u) - (stub + 10u + 5u));
    s[10] = 0xE9u;
    __builtin_memcpy(s + 11u, &back, 4u);
}

/* Runs push 7 ; call func ; add eax,3 ; mov [mark],eax ; hlt once from the
 * compiled block and returns 1 when the handler ran inline and the guest
 * state shows its result (handled) or the displaced prologue result
 * (declined). */
static int jit_test_run_inline(uint32_t base, uint32_t func, uint8_t id,
                               uint32_t expect, uint32_t expect_esp,
                               uint32_t *out_inline) {
    const uint32_t stub = 0x000B0000u, mark = 0x000B3000u;
    uint8_t *gb = g_tmnf_guest_base;
    __builtin_memset(gb + 0x000B0000u, 0, 0x4000u);
    jit_test_put_patched(func, id, stub);
    uint8_t code[48];
    int o = 0;
    code[o++] = 0x6A; code[o++] = 0x07;                                   /* push 7 */
    uint32_t at_call = base + (uint32_t)o;
    code[o++] = 0xE8;
    int32_t rel = (int32_t)(func - (at_call + 5u));
    __builtin_memcpy(code + o, &rel, 4u); o += 4;
    code[o++] = 0x83; code[o++] = 0xC0; code[o++] = 0x03;                 /* add eax,3 */
    code[o++] = 0xA3;
    uint32_t ma = mark;
    __builtin_memcpy(code + o, &ma, 4u); o += 4;                           /* mov [mark],eax */
    code[o++] = 0xF4;                                                      /* hlt */
    __builtin_memcpy(gb + base, code, (size_t)o);

    x86_init((uint32_t)g_tmnf_guest_size);
    CpuState *c = CPU;
    c->gpr[REG_ESP] = 0x003FF000u;
    c->eip = base;
    int saved_enabled = J.enabled;
    J.enabled = 1;
    g_x86_test_hle = jit_test_hle_inline_handler;
    g_jit_test_threshold = 1;
    uint64_t compiled0 = J.stats.blocks_compiled;
    uint32_t stop = x86_run(10000u);
    uint64_t compiled = J.stats.blocks_compiled - compiled0;
    g_jit_test_threshold = 0;
    g_x86_test_hle = NULL;
    J.enabled = saved_enabled;
    uint32_t markv = 0;
    __builtin_memcpy(&markv, gb + mark, 4u);
    if (out_inline) *out_inline = (id == 0x7Eu) ? g_jit_test_inline_calls : g_jit_test_inline_declines;
    jit_test_logf("JITTEST hle_inline id=0x%02X stop=%u eip=0x%08X eax=0x%08X mark=0x%08X inline=%u compiled=%llu",
                  id, stop, c->eip, c->gpr[REG_EAX], markv,
                  id == 0x7Eu ? g_jit_test_inline_calls : g_jit_test_inline_declines,
                  (unsigned long long)compiled);
    return stop == STOP_HLT && c->eip == base + (uint32_t)o &&
           c->gpr[REG_EAX] == expect && markv == expect &&
           c->gpr[REG_ESP] == expect_esp && compiled > 0;
}

int x86_jit_arm64_test_hle_inline(uint32_t *out_calls, uint32_t *out_declines) {
    if (!g_tmnf_guest_base || g_tmnf_guest_size < 0x00420000u) return 0;
    if (!jit_init() || !x86_jit_arm64_available()) return 0;
    g_jit_test_inline_calls = 0;
    g_jit_test_inline_declines = 0;
    /* handled: the handler pops the return address and its argument; declined:
     * the guest body only does `ret`, leaving the pushed argument on the stack */
    int ok1 = jit_test_run_inline(0x000B2000u, 0x000B1000u, 0x7Eu, 110u, 0x003FF000u, NULL);
    int ok2 = jit_test_run_inline(0x000B2000u, 0x000B1000u, 0x7Du, 11u, 0x003FEFFCu, NULL);
    if (out_calls) *out_calls = g_jit_test_inline_calls;
    if (out_declines) *out_declines = g_jit_test_inline_declines;
    int ok = ok1 && ok2 && g_jit_test_inline_calls == 1u && g_jit_test_inline_declines == 1u;
    jit_test_logf("JITTEST hle_inline handled=%d declined=%d calls=%u declines=%u",
                  ok1, ok2, g_jit_test_inline_calls, g_jit_test_inline_declines);
    return ok;
}

/* -------------------------------------------------------------- logging -- */
static void jlog(char *log, size_t cap, int *pos, const char *s) {
    if (!log || cap == 0u || !pos) return;
    while (*s && (size_t)*pos + 1u < cap) log[(*pos)++] = *s++;
    log[*pos] = '\0';
}
static void jlog_hex(char *log, size_t cap, int *pos, const char *label, uint32_t v) {
    static const char hx[] = "0123456789ABCDEF";
    jlog(log, cap, pos, label);
    char b[11];
    b[0] = '0'; b[1] = 'x';
    for (int i = 0; i < 8; i++) b[2 + i] = hx[(v >> (28 - 4 * i)) & 15u];
    b[10] = '\0';
    jlog(log, cap, pos, b);
}
static void jlog_dec(char *log, size_t cap, int *pos, const char *label, uint64_t v) {
    char b[24];
    int i = 23;
    b[i] = '\0';
    if (v == 0u) b[--i] = '0';
    while (v > 0u && i > 0) { b[--i] = (char)('0' + (int)(v % 10u)); v /= 10u; }
    jlog(log, cap, pos, label);
    jlog(log, cap, pos, &b[i]);
}

/* ------------------------------------------------------------ self test -- */
#define JIT_TEST_CODE    0x00400000u
#define JIT_TEST_DATA    0x00408000u
#define JIT_TEST_STACK   0x003FF000u
#define JIT_TEST_LO      0x003F0000u
#define JIT_TEST_HI      0x00420000u
#define JIT_TEST_CMP_LO  0x003FE000u
#define JIT_TEST_CMP_HI  0x00401000u
#define JIT_TEST_DATA_CMP 0x800u

typedef struct JitTestWrite { uint32_t addr, val; } JitTestWrite;
typedef struct JitTestInit {
    uint32_t gpr[8];
    uint32_t eflags;
    uint32_t fs_base, gs_base;
    int nwrites;
    JitTestWrite writes[8];
} JitTestInit;
typedef struct JitTest {
    const char *name;
    const uint8_t *code;
    uint32_t len;
    const JitTestInit *init;
    uint32_t steps;
    int expect_jit;    /* at least one JIT block must run */
    int run_cold;      /* use real hook thresholds (hot loop through hook) */
    int expect_inval;  /* self-modifying store must flush the cache */
} JitTest;

static uint8_t g_t_cmp[2][(JIT_TEST_CMP_HI - JIT_TEST_CMP_LO) + JIT_TEST_DATA_CMP];
static CpuState g_t_state[2];

static void jit_test_setup_mem(const JitTest *t) {
    __builtin_memset(g_tmnf_guest_base + JIT_TEST_LO, 0, JIT_TEST_HI - JIT_TEST_LO);
    __builtin_memset(g_tmnf_guest_base + JIT_TEST_DATA, 0, JIT_TEST_DATA_CMP);
    if (t->code && t->len) __builtin_memcpy(g_tmnf_guest_base + JIT_TEST_CODE, t->code, t->len);
    if (t->init) {
        for (int i = 0; i < t->init->nwrites; i++) {
            uint32_t a = t->init->writes[i].addr;
            uint32_t v = t->init->writes[i].val;
            uint8_t *p = g_tmnf_guest_base + a;
            p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8);
            p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
        }
    }
}
static void jit_test_capture(int idx) {
    __builtin_memcpy(g_t_cmp[idx], g_tmnf_guest_base + JIT_TEST_CMP_LO, JIT_TEST_CMP_HI - JIT_TEST_CMP_LO);
    __builtin_memcpy(g_t_cmp[idx] + (JIT_TEST_CMP_HI - JIT_TEST_CMP_LO),
                     g_tmnf_guest_base + JIT_TEST_DATA, JIT_TEST_DATA_CMP);
    __builtin_memcpy(&g_t_state[idx], CPU, sizeof(CpuState));
}
static void jit_test_init_cpu(const JitTestInit *init) {
    CpuState *c = CPU;
    c->eflags = (init && init->eflags) ? init->eflags : 0x00000202u;
    c->fs_base = (init && init->fs_base) ? init->fs_base : TEB_DEFAULT_ADDR;
    c->gs_base = init ? init->gs_base : 0u;
    c->gpr[REG_ESP] = JIT_TEST_STACK;
    c->gpr[REG_EBP] = JIT_TEST_STACK + 0x400u;
    if (init) {
        for (int i = 0; i < 8; i++) if (init->gpr[i]) c->gpr[i] = init->gpr[i];
    }
    c->eip = JIT_TEST_CODE;
}

static const char *jit_cmp_state(const CpuState *a, const CpuState *b) {
    static const char *names[8] = { "eax", "ecx", "edx", "ebx", "esp", "ebp", "esi", "edi" };
    for (int i = 0; i < 8; i++) if (a->gpr[i] != b->gpr[i]) return names[i];
    if (a->eip != b->eip) return "eip";
    if (a->eflags != b->eflags) return "eflags";
    if (a->fs_base != b->fs_base) return "fs_base";
    if (a->gs_base != b->gs_base) return "gs_base";
    if (a->stop_reason != b->stop_reason) return "stop_reason";
    if (a->thunk_id != b->thunk_id) return "thunk_id";
    if (a->fault_addr != b->fault_addr) return "fault_addr";
    if (a->unimpl_opcode != b->unimpl_opcode) return "unimpl_opcode";
    if (a->insn_count != b->insn_count) return "insn_count";
    if (a->tsc != b->tsc) return "tsc";
    if (a->fault_kind != b->fault_kind) return "fault_kind";
    if (a->fpu_top != b->fpu_top || a->fpu_cw != b->fpu_cw ||
        a->fpu_sw != b->fpu_sw || a->fpu_tw != b->fpu_tw) return "fpu_ctrl";
    for (int i = 0; i < 8; i++) {
        uint64_t x, y;
        __builtin_memcpy(&x, &a->fpu_st[i], 8);
        __builtin_memcpy(&y, &b->fpu_st[i], 8);
        if (x != y) return "fpu_st";
    }
    if (__builtin_memcmp(a->xmm, b->xmm, sizeof(a->xmm)) != 0) return "xmm";
    if (a->mxcsr != b->mxcsr) return "mxcsr";
    for (int i = 0; i < 8; i++) if (a->mmx[i] != b->mmx[i]) return "mmx";
    return NULL;
}

static void jit_test_run_one(const JitTest *t, int use_jit) {
    jit_test_setup_mem(t);
    x86_init(g_tmnf_guest_size);
    if (use_jit) {
        x86_set_jit_hook(NULL, jit_hook_execute, jit_hook_clear);
        g_jit_test_threshold = t->run_cold ? 0 : 1;
    } else {
        x86_set_jit_hook(NULL, NULL, NULL);
        g_jit_test_threshold = 0;
    }
    jit_test_init_cpu(t->init);
    (void)x86_run(t->steps);
    g_jit_test_threshold = 0;
}

/* ---- guest code snippets ---- */
static const uint8_t kCodeArith[] = {
    0xB8,0x78,0x56,0x34,0x12,       /* mov eax,0x12345678 */
    0xBB,0x01,0x00,0x00,0x00,       /* mov ebx,1 */
    0x01,0xD8,                      /* add eax,ebx */
    0x83,0xD0,0x00,                 /* adc eax,0 */
    0x29,0xD8,                      /* sub eax,ebx */
    0x83,0xD8,0x00,                 /* sbb eax,0 */
    0x35,0x78,0x56,0x34,0x12,       /* xor eax,0x12345678 */
    0x0D,0xFF,0x00,0x00,0x00,       /* or eax,0xFF */
    0x25,0xF0,0x0F,0x00,0x00,       /* and eax,0xFF0 */
    0x40,                           /* inc eax */
    0x48,                           /* dec eax */
    0xA9,0x0F,0x00,0x00,0x00,       /* test eax,0xF */
    0x3D,0x00,0x01,0x00,0x00,       /* cmp eax,0x100 */
    0xF7,0xD0,                      /* not eax */
    0xF7,0xD8,                      /* neg eax */
    0xF5,                           /* cmc */
    0x9F,                           /* lahf */
    0x9C,                           /* pushfd */
    0x58,                           /* pop eax */
    0x9D,                           /* popfd */
    0x9E,                           /* sahf */
    0xF4                            /* hlt */
};
static const JitTestInit kInitArith = {
    { 0, 5, 0, 0, 0, 0, 0, 0 }, 0, 0, 0, 0, {{0,0}} };

static const uint8_t kCodeShifts[] = {
    0xB8,0x81,0x02,0x00,0x00,       /* mov eax,0x281 */
    0xC1,0xE0,0x03,                 /* shl eax,3 */
    0xC1,0xE8,0x02,                 /* shr eax,2 */
    0xC1,0xF8,0x01,                 /* sar eax,1 */
    0xB9,0x03,0x00,0x00,0x00,       /* mov ecx,3 */
    0xD3,0xE0,                      /* shl eax,cl */
    0xD3,0xE8,                      /* shr eax,cl */
    0xD3,0xF8,                      /* sar eax,cl */
    0x66,0xC1,0xE8,0x04,            /* shr ax,4 */
    0xC0,0xE8,0x03,                 /* shr al,3 */
    0xB8,0x00,0x00,0x00,0x80,       /* mov eax,0x80000000 */
    0xF9,                           /* stc */
    0x48,                           /* dec eax (keeps CF) */
    0xD1,0xE0,                      /* shl eax,1 */
    0xD1,0xF8,                      /* sar eax,1 */
    0xB1,0x01,                      /* mov cl,1 */
    0xD2,0xE0,                      /* shl al,cl */
    0xD2,0xF8,                      /* sar al,cl */
    0xF4                            /* hlt */
};
static const JitTestInit kInitShifts = {
    { 0, 0, 0, 0, 0, 0, 0, 0 }, 0, 0, 0, 0, {{0,0}} };

static const uint8_t kCodeMul[] = {
    0xB8,0x34,0x12,0x00,0x00,       /* mov eax,0x1234 */
    0xB9,0x56,0x78,0x00,0x00,       /* mov ecx,0x7856 */
    0xF7,0xE1,                      /* mul ecx */
    0xF7,0xE9,                      /* imul ecx */
    0x6B,0xC1,0x05,                 /* imul eax,ecx,5 */
    0x0F,0xAF,0xC1,                 /* imul eax,ecx */
    0x66,0xF7,0xE9,                 /* imul cx (16-bit one operand) */
    0x66,0x0F,0xAF,0xC1,            /* imul ax,cx */
    0xB8,0x05,0x00,0x00,0x00,       /* mov eax,5 */
    0x66,0xBB,0x03,0x00,            /* mov bx,3 */
    0x66,0x0F,0xAF,0xC3,            /* imul ax,bx */
    0xF6,0xE1,                      /* mul cl */
    0xF6,0xE9,                      /* imul cl */
    0xF6,0xD0,                      /* not al */
    0xF6,0xD8,                      /* neg al */
    0xF4                            /* hlt */
};
static const JitTestInit kInitMul = {
    { 0, 0, 0, 0, 0, 0, 0, 0 }, 0, 0, 0, 0, {{0,0}} };

static const uint8_t kCodeMem[] = {
    0x89,0x54,0x8B,0x10,            /* mov [ebx+ecx*4+0x10],edx */
    0x8B,0x44,0x8B,0x10,            /* mov eax,[ebx+ecx*4+0x10] */
    0x89,0x03,                      /* mov [ebx],eax */
    0x89,0x5C,0x24,0x04,            /* mov [esp+4],ebx */
    0x8B,0x74,0x24,0x04,            /* mov esi,[esp+4] */
    0xA1,0x10,0x80,0x40,0x00,       /* mov eax,[0x00408010] */
    0xA3,0x14,0x80,0x40,0x00,       /* mov [0x00408014],eax */
    0x64,0x89,0x15,0x08,0x00,0x00,0x00, /* mov fs:[8],edx */
    0x64,0x8B,0x05,0x08,0x00,0x00,0x00, /* mov eax,fs:[8] */
    0x65,0x89,0x13,                 /* mov gs:[ebx],edx */
    0x65,0x8B,0x03,                 /* mov eax,gs:[ebx] */
    0x88,0x13,                      /* mov [ebx],dl */
    0x8A,0x03,                      /* mov al,[ebx] */
    0x66,0x89,0x13,                 /* mov [ebx],dx */
    0x66,0x8B,0x03,                 /* mov ax,[ebx] */
    0xC7,0x03,0x78,0x56,0x34,0x12,  /* mov dword [ebx],0x12345678 */
    0xC6,0x03,0x99,                 /* mov byte [ebx],0x99 */
    0x0F,0xB6,0x03,                 /* movzx eax,byte [ebx] */
    0x0F,0xB7,0x03,                 /* movzx eax,word [ebx] */
    0x0F,0xBE,0x03,                 /* movsx eax,byte [ebx] */
    0x0F,0xBF,0x03,                 /* movsx eax,word [ebx] */
    0x66,0x0F,0xB6,0x03,            /* movzx ax,byte [ebx] */
    0x66,0x0F,0xBE,0x03,            /* movsx ax,byte [ebx] */
    0x8D,0x44,0x8B,0x10,            /* lea eax,[ebx+ecx*4+0x10] */
    0x8D,0x05,0x10,0x80,0x40,0x00,  /* lea eax,[0x00408010] */
    0x8B,0x04,0x25,0x10,0x80,0x40,0x00, /* mov eax,[0x00408010] (SIB abs) */
    0xF4                            /* hlt */
};
static const JitTestInit kInitMem = {
    { 0x55667788u, 2u, 0x11223344u, 0x00408000u, 0, 0, 0, 0 },
    0x202u, 0x00408000u, 0x00408000u, 2,
    {{ 0x00408010u, 0xCAFEBABEu }, { 0x00408018u, 0x0BADF00Du }} };

static const uint8_t kCodeBranch[0x104] = {
    0xB8,0x00,0x00,0x00,0x00,       /* mov eax,0 */
    0xE8,0xF6,0x00,0x00,0x00,       /* call 0x00400100 */
    0xB9,0x05,0x00,0x00,0x00,       /* mov ecx,5 */
    0x49,                           /* L: dec ecx */
    0x75,0xFD,                      /* jnz L */
    0x83,0xF8,0x08,                 /* cmp eax,8 */
    0x7C,0x02,                      /* jl +2 */
    0x40,                           /* inc eax */
    0x40,                           /* inc eax */
    0x70,0xFE,                      /* jo -2 */
    0x0F,0x84,0x02,0x00,0x00,0x00,  /* jz +2 */
    0x48,                           /* dec eax */
    0x48,                           /* dec eax */
    0x50,                           /* push eax */
    0x5A,                           /* pop edx */
    0x52,                           /* push edx */
    0x5F,                           /* pop edi */
    0x57,                           /* push edi */
    0x5E,                           /* pop esi */
    0xE8,0x01,0x00,0x00,0x00,       /* call +1 (to the ret 8) */
    0xF4,                           /* hlt */
    0xC2,0x08,0x00,                 /* ret 8 */
    [0x100] = 0x40, 0x40, 0xC3, 0xF4 /* func: inc eax; inc eax; ret; hlt */
};
static const JitTestInit kInitBranch = {
    { 0, 0, 0, 0, 0, 0, 0, 0 }, 0, 0, 0, 0, {{0,0}} };

static const uint8_t kCodeSetcc[] = {
    0xB8,0x05,0x00,0x00,0x00,       /* mov eax,5 */
    0xBB,0x03,0x00,0x00,0x00,       /* mov ebx,3 */
    0x39,0xD8,                      /* cmp eax,ebx */
    0x0F,0x94,0xC1,                 /* sete cl */
    0x0F,0x95,0xC2,                 /* setne dl */
    0x0F,0x9C,0xC3,                 /* setl bl */
    0x0F,0x4F,0xC3,                 /* cmovg eax,ebx */
    0x0F,0x42,0xC8,                 /* cmovb ecx,eax */
    0x0F,0x44,0xD3,                 /* cmove edx,ebx */
    0xBE,0x00,0x80,0x40,0x00,       /* mov esi,0x00408000 */
    0x0F,0x94,0x06,                 /* sete [esi] */
    0x0F,0x95,0x46,0x01,            /* setne [esi+1] */
    0x0F,0x44,0x06,                 /* cmove eax,[esi] */
    0xF4                            /* hlt */
};
static const JitTestInit kInitSetcc = {
    { 0, 0, 0, 0, 0, 0, 0, 0 }, 0, 0, 0, 1, {{ 0x00408000u, 0x11223344u }} };

static const uint8_t kCodeBitops[] = {
    0xB8,0x01,0x00,0x00,0x80,       /* mov eax,0x80000001 */
    0xBB,0x07,0x00,0x00,0x00,       /* mov ebx,7 */
    0x0F,0xA3,0xD8,                 /* bt eax,ebx */
    0x0F,0xAB,0xD8,                 /* bts eax,ebx */
    0x0F,0xBB,0xD8,                 /* btc eax,ebx */
    0x0F,0xB3,0xD8,                 /* btr eax,ebx */
    0x0F,0xBA,0xE8,0x1F,            /* bts eax,31 */
    0x0F,0xBA,0xF0,0x00,            /* btr eax,0 */
    0x0F,0xBA,0xF8,0x01,            /* btc eax,1 */
    0x0F,0xBA,0xE0,0x02,            /* bt eax,2 */
    0xBE,0x00,0x80,0x40,0x00,       /* mov esi,0x00408000 */
    0xB9,0x14,0x00,0x00,0x00,       /* mov ecx,20 */
    0x0F,0xA3,0x0E,                 /* bt [esi],ecx */
    0x0F,0xAB,0x0E,                 /* bts [esi],ecx */
    0x0F,0xBB,0x0E,                 /* btc [esi],ecx */
    0x0F,0xB3,0x0E,                 /* btr [esi],ecx */
    0xB9,0x80,0x00,0x00,0x00,       /* mov ecx,0x80 */
    0x0F,0xAB,0x0E,                 /* bts [esi],ecx (next dword) */
    0x0F,0xBA,0x2E,0x0F,            /* bts dword [esi],15 */
    0x0F,0xBA,0x36,0x08,            /* btr dword [esi],8 */
    0x0F,0xBA,0x3E,0x00,            /* btc dword [esi],0 */
    0x0F,0xBA,0x26,0x02,            /* bt dword [esi],2 */
    0x0F,0xBC,0xC3,                 /* bsf eax,ebx */
    0x0F,0xBD,0xC3,                 /* bsr eax,ebx */
    0xBB,0x00,0x00,0x00,0x00,       /* mov ebx,0 */
    0x0F,0xBC,0xC3,                 /* bsf eax,ebx (ZF=1) */
    0x0F,0xBD,0xC3,                 /* bsr eax,ebx (ZF=1) */
    0x0F,0xC8,                      /* bswap eax */
    0x0F,0xCB,                      /* bswap ebx */
    0x92,                           /* xchg eax,edx */
    0x87,0xD8,                      /* xchg eax,ebx */
    0x6A,0x20,                      /* push 0x20 */
    0x59,                           /* pop ecx */
    0x0F,0xA4,0xD8,0x04,            /* shld eax,ebx,4 */
    0x0F,0xA5,0xD8,                 /* shld eax,ebx,cl */
    0x0F,0xAC,0xD8,0x04,            /* shrd eax,ebx,4 */
    0x0F,0xAD,0xD8,                 /* shrd eax,ebx,cl */
    0x0F,0xC1,0x1E,                 /* xadd [esi],ebx */
    0x0F,0xC1,0xD8,                 /* xadd eax,ebx */
    0x0F,0xB1,0x1E,                 /* cmpxchg [esi],ebx */
    0x0F,0xB0,0x0E,                 /* cmpxchg [esi],cl */
    0xF4                            /* hlt */
};
static const JitTestInit kInitBitops = {
    { 0, 0, 0xDEADBEEFu, 0, 0, 0, 0, 0 }, 0, 0, 0, 1, {{ 0x00408000u, 0x0000F0F0u }} };

static const uint8_t kCodeFpuSse[] = {
    0xB8,0x05,0x00,0x00,0x00,       /* mov eax,5 */
    0xD9,0xE8,                      /* fld1 */
    0xD9,0xE8,                      /* fld1 */
    0xDE,0xC1,                      /* faddp st(1),st */
    0x40,                           /* inc eax */
    0x0F,0x57,0xC0,                 /* xorps xmm0,xmm0 */
    0xF3,0x0F,0x2A,0xC0,            /* cvtsi2ss xmm0,eax */
    0xBB,0x00,0x80,0x40,0x00,       /* mov ebx,0x00408000 */
    0xF3,0x0F,0x11,0x03,            /* movss [ebx],xmm0 */
    0xF3,0x0F,0x10,0x0B,            /* movss xmm1,[ebx] */
    0x40,                           /* inc eax */
    0xF4                            /* hlt */
};
static const JitTestInit kInitFpuSse = {
    { 0, 0, 0, 0, 0, 0, 0, 0 }, 0, 0, 0, 0, {{0,0}} };

/* 0.16.46: SSE and string instructions executed by the JIT's C helpers must
 * match the interpreter exactly, including GPR/xmm/flag updates and memory. */
static const uint8_t kCodeSseHelper[] = {
    0xBF,0x00,0x80,0x40,0x00,       /* mov edi,0x00408000 */
    0xB8,0x05,0x00,0x00,0x00,       /* mov eax,5 */
    0xF3,0x0F,0x2A,0xC0,            /* cvtsi2ss xmm0,eax */
    0x0F,0x11,0x07,                 /* movups [edi],xmm0 */
    0x0F,0x57,0xC9,                 /* xorps xmm1,xmm1 */
    0x0F,0x10,0x0F,                 /* movups xmm1,[edi] */
    0xF3,0x0F,0x2C,0xC9,            /* cvttss2si ecx,xmm1 */
    0x66,0x0F,0x7E,0xC2,            /* movd edx,xmm0 */
    0x0F,0x2E,0xC8,                 /* ucomiss xmm1,xmm0 */
    0x40,                           /* inc eax */
    0xF4                            /* hlt */
};
static const JitTestInit kInitSseHelper = {
    { 0, 0, 0, 0, 0, 0, 0, 0 }, 0, 0, 0, 0, {{0,0}} };

static const uint8_t kCodeStringRep[] = {
    0xBE,0x00,0x80,0x40,0x00,       /* mov esi,0x00408000 */
    0xBF,0x20,0x80,0x40,0x00,       /* mov edi,0x00408020 */
    0xB9,0x04,0x00,0x00,0x00,       /* mov ecx,4 */
    0xF3,0xA5,                      /* rep movsd */
    0xB8,0x44,0x33,0x22,0x11,       /* mov eax,0x11223344 */
    0xBF,0x30,0x80,0x40,0x00,       /* mov edi,0x00408030 */
    0xB9,0x02,0x00,0x00,0x00,       /* mov ecx,2 */
    0xF3,0xAB,                      /* rep stosd */
    0xBF,0x10,0x80,0x40,0x00,       /* mov edi,0x00408010 */
    0xB9,0x04,0x00,0x00,0x00,       /* mov ecx,4 */
    0xF3,0xA5,                      /* rep movsd */
    0xFC,                           /* cld */
    0xF4                            /* hlt */
};
static const JitTestInit kInitStringRep = {
    { 0, 0, 0, 0, 0, 0, 0, 0 }, 0, 0, 0, 4,
    { { 0x00408000u, 0x11111111u }, { 0x00408004u, 0x22222222u },
      { 0x00408008u, 0x33333333u }, { 0x0040800Cu, 0x44444444u } } };

static const uint8_t kCodeDivHelper[] = {
    0xB8,0x64,0x00,0x00,0x00,       /* mov eax,100 */
    0x31,0xD2,                      /* xor edx,edx */
    0xBB,0x07,0x00,0x00,0x00,       /* mov ebx,7 */
    0xF7,0xF3,                      /* div ebx */
    0xB8,0x85,0xFF,0xFF,0xFF,       /* mov eax,-123 */
    0x99,                           /* cdq */
    0xF7,0xFB,                      /* idiv ebx */
    0xF4                            /* hlt */
};
static const JitTestInit kInitDivHelper = {
    { 0, 0, 0, 0, 0, 0, 0, 0 }, 0, 0, 0, 0, {{0,0}} };

/* 0.16.43: the loader's mipmap inner loop: per byte fild/fmul/fadd/fstp in a
 * loop, plus the fcomp/fnstsw and fstp st(i) around it. Both runs must leave
 * the same fpu_st/fpu_top/fpu_sw and the same output floats. */
static const uint8_t kCodeFpuMip[] = {
    0xB8,0x00,0x80,0x40,0x00,       /* mov eax,0x00408000 */
    0xBA,0x00,0x81,0x40,0x00,       /* mov edx,0x00408100 */
    0xB9,0x00,0x00,0x00,0x00,       /* mov ecx,0 */
    0xD9,0xE8,                      /* L: fld1 */
    0xD9,0xE8,                      /* fld1 */
    0xDB,0x04,0x88,                 /* fild dword [eax+ecx*4] */
    0xD8,0xC9,                      /* fmul st(1) */
    0xD8,0x04,0x8A,                 /* fadd dword [edx+ecx*4] */
    0xD9,0x1C,0x8A,                 /* fstp dword [edx+ecx*4] */
    0xDD,0xD8,                      /* fstp st(0) */
    0x41,                           /* inc ecx */
    0x83,0xF9,0x04,                 /* cmp ecx,4 */
    0x72,0xE9,                      /* jb L */
    0xD9,0xE8,                      /* fld1 */
    0xD9,0xE8,                      /* fld1 */
    0xDE,0xC1,                      /* faddp st(1),st */
    0xD9,0x12,                      /* fst dword [edx] */
    0xD9,0xE8,                      /* fld1 */
    0xD8,0xD1,                      /* fcom st(1) */
    0x9B,                           /* wait */
    0xDF,0xE0,                      /* fnstsw ax */
    0x25,0x00,0x45,0x00,0x00,       /* and eax,0x4500 */
    0xD9,0x5A,0x04,                 /* fstp dword [edx+4] */
    0xDD,0xD8,                      /* fstp st(0) */
    0xD9,0x05,0x20,0x80,0x40,0x00,  /* fld dword [0x00408020] (3.5f) */
    0xDB,0x5A,0x08,                 /* fistp dword [edx+8] (nearest -> 4) */
    0xD9,0x2D,0x30,0x80,0x40,0x00,  /* fldcw word [0x00408030] (RC = trunc) */
    0xD9,0x05,0x20,0x80,0x40,0x00,  /* fld dword [0x00408020] (3.5f) */
    0xDB,0x5A,0x0C,                 /* fistp dword [edx+12] (trunc -> 3) */
    0xD9,0xE8,                      /* fld1 */
    0xDD,0x5A,0x10,                 /* fstp qword [edx+16] */
    0xF4                            /* hlt */
};
static const JitTestInit kInitFpuMip = {
    { 0, 0, 0, 0, 0, 0, 0, 0 }, 0, 0, 0, 6,
    { { 0x00408000u, 3u }, { 0x00408004u, 0xFFFFFFFBu },
      { 0x00408008u, 1000u }, { 0x0040800Cu, 7u },
      { 0x00408020u, 0x40600000u }, { 0x00408030u, 0x00000F7Fu } } };

/* 0.16.44: x87 compare-into-EFLAGS and FCMOV: FUCOMIP 3 vs 5 sets CF, pops;
 * FCMOVB copies ST(1) while FCMOVNB does not when CF=1; FCOMI 5 vs 5 sets ZF.
 * Results: EAX=3, [0x00408020]=5, [0x00408024]=7. */
static const uint8_t kCodeFpuCmp[] = {
    0xB8,0x00,0x00,0x00,0x00,          /* mov eax,0 */
    0xDB,0x05,0x10,0x80,0x40,0x00,     /* fild dword [0x00408010] (5) */
    0xDB,0x05,0x14,0x80,0x40,0x00,     /* fild dword [0x00408014] (3) */
    0xDF,0xE9,                         /* fucomip st(0), st(1) */
    0x73,0x05,                         /* jnc +5 */
    0xB8,0x01,0x00,0x00,0x00,          /* mov eax,1 (CF was set) */
    0xDB,0x05,0x18,0x80,0x40,0x00,     /* fild dword [0x00408018] (7) */
    0xDA,0xC1,                         /* fcmovb st(0), st(1) -> 5 */
    0xDB,0x1D,0x20,0x80,0x40,0x00,     /* fistp dword [0x00408020] (5) */
    0xDB,0x05,0x18,0x80,0x40,0x00,     /* fild dword [0x00408018] (7) */
    0xDB,0xC1,                         /* fcmovnb st(0), st(1) -> stays 7 */
    0xDB,0x1D,0x24,0x80,0x40,0x00,     /* fistp dword [0x00408024] (7) */
    0xDB,0x05,0x10,0x80,0x40,0x00,     /* fild dword [0x00408010] (5) */
    0xDF,0xF1,                         /* fcomi st(0), st(1): equal */
    0x75,0x03,                         /* jnz +3 */
    0x83,0xC8,0x02,                    /* or eax,2 */
    0xF4                               /* hlt */
};
static const JitTestInit kInitFpuCmp = {
    { 0, 0, 0, 0, 0, 0, 0, 0 }, 0, 0, 0, 3,
    { { 0x00408010u, 5u }, { 0x00408014u, 3u }, { 0x00408018u, 7u } } };

static const uint8_t kCodeHotLoop[] = {
    0xB8,0x00,0x00,0x00,0x00,       /* mov eax,0 */
    0xB9,0x00,0x04,0x00,0x00,       /* mov ecx,1024 */
    0x01,0xC8,                      /* L: add eax,ecx */
    0x49,                           /* dec ecx */
    0x75,0xFB,                      /* jnz L */
    0xF4                            /* hlt */
};
static const JitTestInit kInitHotLoop = {
    { 0, 0, 0, 0, 0, 0, 0, 0 }, 0, 0, 0, 0, {{0,0}} };

static const uint8_t kCodeUnsupported[] = {
    0xB8,0x01,0x00,0x00,0x00,       /* mov eax,1 */
    0x0F,0x31,                      /* rdtsc */
    0x40,                           /* inc eax */
    0xB9,0x02,0x00,0x00,0x00,       /* mov ecx,2 */
    0x0F,0xA2,                      /* cpuid */
    0x40,                           /* inc eax */
    0x90,                           /* nop */
    0xF4                            /* hlt */
};
static const JitTestInit kInitUnsupported = {
    { 0, 0, 0, 0, 0, 0, 0, 0 }, 0, 0, 0, 0, {{0,0}} };

static const uint8_t kCodeUnsupportedEntry[] = {
    0x0F,0x31,                      /* rdtsc */
    0x40,                           /* inc eax */
    0xF4                            /* hlt */
};
static const JitTestInit kInitUnsupportedEntry = {
    { 0, 0, 0, 0, 0, 0, 0, 0 }, 0, 0, 0, 0, {{0,0}} };

static const uint8_t kCodeFaultStore[] = {
    0x89,0x05,0xF0,0xFF,0xFF,0xFF,  /* mov [0xFFFFFFF0],eax */
    0xF4
};
static const JitTestInit kInitFaultStore = {
    { 0x12345678u, 0, 0, 0, 0, 0, 0, 0 }, 0, 0, 0, 0, {{0,0}} };

static const uint8_t kCodeFaultPush[] = {
    0x50,                           /* push eax */
    0xF4
};
static const JitTestInit kInitFaultPush = {
    { 0x12345678u, 0, 0, 0, 0x00000100u, 0, 0, 0 }, 0, 0, 0, 0, {{0,0}} };

static const uint8_t kCodeSmc[] = {
    0xB8,0x00,0x01,0x40,0x00,       /* mov eax,0x00400100 */
    0xC6,0x00,0x90,                 /* mov byte [eax],0x90 */
    0x40,                           /* inc eax */
    0xF4                            /* hlt */
};
static const JitTestInit kInitSmc = {
    { 0, 0, 0, 0, 0, 0, 0, 0 }, 0, 0, 0, 0, {{0,0}} };

static const uint8_t kCodeCmpx[] = {
    0xB8,0x44,0x33,0x22,0x11,       /* mov eax,0x11223344 */
    0xBB,0x88,0x77,0x66,0x55,       /* mov ebx,0x55667788 */
    0xB9,0x20,0x00,0x00,0x00,       /* mov ecx,0x20 */
    0xBE,0x00,0x80,0x40,0x00,       /* mov esi,0x00408000 */
    0xC7,0x06,0x44,0x33,0x22,0x11,  /* mov dword [esi],0x11223344 */
    0x0F,0xB1,0x1E,                 /* cmpxchg [esi],ebx */
    0x0F,0xB0,0x0E,                 /* cmpxchg [esi],cl */
    0xF4
};
static const JitTestInit kInitCmpx = {
    { 0, 0, 0, 0, 0, 0, 0, 0 }, 0, 0, 0, 1, {{ 0x00408000u, 0xAAAAAAAAu }} };

static const uint8_t kCodeXadd[] = {
    0xBE,0x00,0x80,0x40,0x00,       /* mov esi,0x00408000 */
    0xBB,0x88,0x77,0x66,0x55,       /* mov ebx,0x55667788 */
    0x0F,0xC1,0x1E,                 /* xadd [esi],ebx */
    0xF4
};
static const JitTestInit kInitXadd = {
    { 0, 0, 0, 0, 0, 0, 0, 0 }, 0, 0, 0, 1, {{ 0x00408000u, 0x11223344u }} };

static const uint8_t kCodeStackArgs[] = {
    0x8B,0x54,0x24,0x04,             /* mov edx,[esp+4] */
    0x8B,0x4C,0x24,0x08,             /* mov ecx,[esp+8] */
    0x8B,0x44,0x24,0x0C,             /* mov eax,[esp+0Ch] */
    0xC3                             /* ret */
};
static const JitTestInit kInitStackArgs = {
    { 0, 0, 0, 0, 0, 0, 0, 0 }, 0, 0, 0, 5,
    { { 0x003FF000u, 0x00408000u }, { 0x003FF004u, 0x11111111u },
      { 0x003FF008u, 0x22222222u }, { 0x003FF00Cu, 0x33333333u },
      { 0x00408000u, 0x000000F4u } } };

static uint8_t kCodeTestJne[0x4D] = {
    0x8B,0x54,0x24,0x04,             /* mov edx,[esp+4] */
    0x8B,0x4C,0x24,0x08,             /* mov ecx,[esp+8] */
    0xF7,0xC2,0x03,0x00,0x00,0x00,   /* test edx,3 */
    0x75,0x3C,                       /* jne +0x3C */
    /* rest zero except a HLT at +0x4C below */
};
static const uint8_t kCodeTestJneEnd[1] = { 0xF4 };
static const JitTestInit kInitTestJne = {
    { 0, 0, 0, 0, 0, 0, 0, 0 }, 0, 0, 0, 3,
    { { 0x003FF004u, 0xFFFFFFFFu }, { 0x003FF008u, 0x12345678u },
      { 0x0040004Cu, 0x000000F4u } } };

/* The TMNF startup block 0x404EEA: mov [esp+8],eax; mov eax,[esp+8];
 * pop esi; ret. On the phone the compiled ret handed back eip=0. */
static const uint8_t kCodeEspAliasRet[] = {
    0x89,0x44,0x24,0x08,             /* mov [esp+8],eax */
    0x8B,0x44,0x24,0x08,             /* mov eax,[esp+8] */
    0x5E,                            /* pop esi */
    0xC3                             /* ret */
};
static const JitTestInit kInitEspAliasRet = {
    { 0x67C884B6u, 0, 0, 0, 0x003FF000u, 0, 0, 0 }, 0, 0, 0, 4,
    { { 0x003FF000u, 0x11111111u }, { 0x003FF004u, 0x00400040u },
      { 0x003FF008u, 0x00000000u }, { 0x00400040u, 0x000000F4u } } };

/* Indirect call: FF /2 must push the return address and jump to the target,
 * not fall through. */
static const uint8_t kCodeCallReg[] = {
    0xB8,0x00,0x10,0x40,0x00,       /* mov eax,0x00401000 */
    0xFF,0xD0,                      /* call eax */
    0x90,                           /* nop */
    0xF4                            /* hlt */
};
static const JitTestInit kInitCallReg = {
    { 0, 0, 0, 0, 0, 0, 0, 0 }, 0, 0, 0, 1,
    { { 0x00401000u, 0xF4C34040u } } }; /* inc eax; inc eax; ret; hlt */

/* Fuzz find: shl ecx,cl leaves cl=0, then sar edx,cl (count 0) must keep
 * the flags (CF stays 0) before the following sbb. */
static const uint8_t kCodeShiftCl0[] = {
    0xB9,0x9A,0x60,0x0A,0x01,       /* mov ecx,0x010A609A */
    0xBA,0x37,0xED,0xFF,0xFF,       /* mov edx,0xFFFFED37 */
    0xBB,0x07,0x00,0x00,0x00,       /* mov ebx,7 */
    0xD3,0xF1,                      /* shl ecx,cl */
    0xD3,0xFA,                      /* sar edx,cl */
    0x19,0xD9,                      /* sbb ecx,ebx */
    0xF4                            /* hlt */
};
static const JitTestInit kInitShiftCl0 = {
    { 0, 0, 0, 0, 0, 0, 0, 0 }, 0x202u, 0, 0, 0, {{0,0}} };
static const uint8_t kCodeSarCl0[] = {
    0xB9,0x00,0x00,0x00,0x00,       /* mov ecx,0 */
    0xBA,0x37,0xED,0xFF,0xFF,       /* mov edx,0xFFFFED37 */
    0xBB,0x07,0x00,0x00,0x00,       /* mov ebx,7 */
    0xD3,0xFA,                      /* sar edx,cl (count 0) */
    0x19,0xD9,                      /* sbb ecx,ebx */
    0xF4                            /* hlt */
};
static const JitTestInit kInitSarCl0 = {
    { 0, 0, 0, 0, 0, 0, 0, 0 }, 0x202u, 0, 0, 0, {{0,0}} };


static const uint8_t kCodeAdcBp16[] = { 0x66,0x83,0xD5,0x9B, 0xF4 }; /* adc bp,-0x65 */
static const JitTestInit kInitAdcBp16 = {
    { 0, 0, 0, 0, 0, 0x1234u, 0, 0 }, 0x201u, 0, 0, 0, {{0,0}} };


static const uint8_t kCodeMovzxWMem[] = { 0x0F,0xB7,0x06, 0xF4 };
static const JitTestInit kInitMovzxWMem = {
    { 0,0,0,0,0,0, 0x00408000u, 0 }, 0, 0, 0, 1, {{ 0x00408000u, 0x12345678u }} };

/* EMMS (0F 77) has no ModRM; the following jmp must decode from the byte
 * right after 0F 77, not one byte later. */
static const uint8_t kCodeEmms[] = {
    0x0F,0x77,                         /* emms */
    0xE9,0x05,0x00,0x00,0x00,          /* jmp +5 */
    0x90,0x90,0x90,0x90,0x90,          /* skipped nops */
    0x40,                              /* inc eax */
    0xF4                               /* hlt */
};
static const JitTestInit kInitEmms = {
    { 7, 0, 0, 0, 0, 0, 0, 0 }, 0, 0, 0, 0, {{0,0}} };

/* 0.16.77: inline SSE arithmetic, min/max, compare, square root and
 * conversions must match the interpreter bit for bit, including the scalar
 * upper-lane preservation, NaN/signed-zero min/max rules and EFLAGS bits. */
static const uint8_t kCodeSseArith[] = {
    0xBF,0x00,0x80,0x40,0x00,       /* mov edi,0x00408000 */
    0x0F,0x10,0x07,                 /* movups xmm0,[edi] */
    0x0F,0x10,0x4F,0x10,            /* movups xmm1,[edi+0x10] */
    0x0F,0x58,0xC1,                 /* addps xmm0,xmm1 */
    0x0F,0x58,0x47,0x10,            /* addps xmm0,[edi+0x10] */
    0x0F,0x5C,0xC1,                 /* subps xmm0,xmm1 */
    0x0F,0x59,0xC1,                 /* mulps xmm0,xmm1 */
    0x0F,0x5E,0xC1,                 /* divps xmm0,xmm1 */
    0x0F,0x11,0x47,0x20,            /* movups [edi+0x20],xmm0 */
    0x0F,0x10,0x07,                 /* movups xmm0,[edi] */
    0xF3,0x0F,0x58,0xC1,            /* addss xmm0,xmm1 */
    0xF3,0x0F,0x59,0x47,0x10,       /* mulss xmm0,[edi+0x10] */
    0xF3,0x0F,0x5E,0xC1,            /* divss xmm0,xmm1 */
    0x0F,0x51,0xD0,                 /* sqrtps xmm2,xmm0 */
    0xF3,0x0F,0x51,0x5F,0x10,       /* sqrtss xmm3,[edi+0x10] */
    0x0F,0x5F,0xE1,                 /* maxps xmm4,xmm1 */
    0xF3,0x0F,0x5D,0xE9,            /* minss xmm5,xmm1 */
    0xF3,0x0F,0x5C,0x2F,            /* subss xmm5,[edi] */
    0x0F,0x54,0x67,0x10,            /* andps xmm4,[edi+0x10] */
    0x0F,0x56,0x6F,0x00,            /* orps xmm5,[edi] */
    0xF4
};
static const JitTestInit kInitSseArith = {
    { 0, 0, 0, 0, 0, 0, 0, 0 }, 0, 0, 0, 8,
    { { 0x00408000u, 0x3F800000u }, { 0x00408004u, 0x40000000u },
      { 0x00408008u, 0x40800000u }, { 0x0040800Cu, 0x41000000u },
      { 0x00408010u, 0x3F000000u }, { 0x00408014u, 0x40000000u },
      { 0x00408018u, 0x3E800000u }, { 0x0040801Cu, 0x3F800000u } } };

static const uint8_t kCodeSseMinMaxCmp[] = {
    0xBF,0x00,0x80,0x40,0x00,       /* mov edi,0x00408000 */
    0x0F,0x10,0x07,                 /* movups xmm0,[edi] */
    0x0F,0x10,0x4F,0x10,            /* movups xmm1,[edi+0x10] */
    0x0F,0x5F,0xC1,                 /* maxps xmm0,xmm1 */
    0x0F,0x11,0x47,0x20,            /* movups [edi+0x20],xmm0 */
    0x0F,0x10,0x17,                 /* movups xmm2,[edi] */
    0x0F,0x5D,0xD1,                 /* minps xmm2,xmm1 */
    0x0F,0x11,0x57,0x30,            /* movups [edi+0x30],xmm2 */
    0xF3,0x0F,0x10,0x47,0x04,       /* movss xmm0,[edi+4] (-0) */
    0x0F,0x2E,0x47,0x10,            /* ucomiss xmm0,[edi+0x10] (-1): greater */
    0x9C,0x58,                      /* pushfd; pop eax */
    0x89,0x87,0x40,0x00,0x00,0x00,  /* mov [edi+0x40],eax */
    0xF3,0x0F,0x10,0x47,0x04,       /* movss xmm0,[edi+4] (-0) */
    0x0F,0x2E,0x47,0x08,            /* ucomiss xmm0,[edi+8] (+0): equal */
    0x9C,0x58,
    0x89,0x87,0x44,0x00,0x00,0x00,
    0xF3,0x0F,0x10,0x47,0x10,       /* movss xmm0,[edi+0x10] (-1) */
    0x0F,0x2E,0x47,0x14,            /* ucomiss xmm0,[edi+0x14] (2): less */
    0x9C,0x58,
    0x89,0x87,0x48,0x00,0x00,0x00,
    0xF3,0x0F,0x10,0x07,            /* movss xmm0,[edi] (NaN) */
    0x0F,0x2E,0x47,0x10,            /* ucomiss xmm0,[edi+0x10]: unordered */
    0x9C,0x58,
    0x89,0x87,0x4C,0x00,0x00,0x00,
    0xF3,0x0F,0x10,0x47,0x10,       /* movss xmm0,[edi+0x10] (-1) */
    0xF3,0x0F,0x5D,0x07,            /* minss xmm0,[edi] (-> NaN) */
    0xF3,0x0F,0x11,0x47,0x50,       /* movss [edi+0x50],xmm0 */
    0xF4
};
static const JitTestInit kInitSseMinMaxCmp = {
    { 0, 0, 0, 0, 0, 0, 0, 0 }, 0, 0, 0, 8,
    { { 0x00408000u, 0x7FC00001u }, { 0x00408004u, 0x80000000u },
      { 0x00408008u, 0x00000000u }, { 0x0040800Cu, 0x42C80000u },
      { 0x00408010u, 0xBF800000u }, { 0x00408014u, 0x40000000u },
      { 0x00408018u, 0x3F000000u }, { 0x0040801Cu, 0x3F800000u } } };

static const uint8_t kCodeSseConvert[] = {
    0xBF,0x00,0x80,0x40,0x00,       /* mov edi,0x00408000 */
    0x0F,0x10,0x07,                 /* movups xmm0,[edi] (two doubles) */
    0x66,0x0F,0x5A,0xC8,            /* cvtpd2ps xmm1,xmm0 */
    0x0F,0x11,0x4F,0x20,            /* movups [edi+0x20],xmm1 */
    0x0F,0x5A,0xD1,                 /* cvtps2pd xmm2,xmm1 */
    0x0F,0x11,0x57,0x30,            /* movups [edi+0x30],xmm2 */
    0xF3,0x0F,0x5A,0xD9,            /* cvtss2sd xmm3,xmm1 */
    0xF2,0x0F,0x5A,0xE0,            /* cvtsd2ss xmm4,xmm0 */
    0x0F,0x5A,0x6F,0x20,            /* cvtps2pd xmm5,[edi+0x20] */
    0x0F,0x5B,0x77,0x10,            /* cvtdq2ps xmm6,[edi+0x10] */
    0xF3,0x0F,0x5B,0x7F,0x20,       /* cvttps2dq xmm7,[edi+0x20] */
    0x0F,0x11,0x77,0x40,            /* movups [edi+0x40],xmm6 */
    0x0F,0x11,0x7F,0x50,            /* movups [edi+0x50],xmm7 */
    0x0F,0x11,0x5F,0x60,            /* movups [edi+0x60],xmm3 */
    0x0F,0x11,0x67,0x70,            /* movups [edi+0x70],xmm4 */
    0x0F,0x11,0xAF,0x80,0x00,0x00,0x00, /* movups [edi+0x80],xmm5 */
    0x66,0x0F,0x2E,0xC0,            /* ucomisd xmm0,xmm0 */
    0x9C,0x58,                      /* pushfd; pop eax */
    0x89,0x87,0x90,0x00,0x00,0x00,  /* mov [edi+0x90],eax */
    0xF4
};
static const JitTestInit kInitSseConvert = {
    { 0, 0, 0, 0, 0, 0, 0, 0 }, 0, 0, 0, 8,
    { { 0x00408000u, 0x00000000u }, { 0x00408004u, 0x3FF80000u },
      { 0x00408008u, 0x00000000u }, { 0x0040800Cu, 0xC0020000u },
      { 0x00408010u, 0xFFFFFFF9u }, { 0x00408014u, 0x0000000Cu },
      { 0x00408018u, 0x00000000u }, { 0x0040801Cu, 0x00000064u } } };

static const uint8_t kCodeLegacyOps[] = {
    0xB8,0x11,0x11,0x11,0x11,       /* mov eax,0x11111111 */
    0xB9,0x22,0x22,0x22,0x22,       /* mov ecx,0x22222222 */
    0xBA,0x33,0x33,0x33,0x33,       /* mov edx,0x33333333 */
    0xBB,0x44,0x44,0x44,0x44,       /* mov ebx,0x44444444 */
    0xBD,0x55,0x55,0x55,0x55,       /* mov ebp,0x55555555 */
    0xBE,0x66,0x66,0x66,0x66,       /* mov esi,0x66666666 */
    0xBF,0x77,0x77,0x77,0x77,       /* mov edi,0x77777777 */
    0x60,                           /* pushad */
    0x61,                           /* popad */
    0xB9,0x03,0x00,0x00,0x00,       /* mov ecx,3 */
    0xE2,0xFE,                      /* L: loop L */
    0xE3,0x02,                      /* jecxz +2 (skip inc eax; inc eax) */
    0x40,0x40,
    0xB9,0x01,0x00,0x00,0x00,       /* mov ecx,1 */
    0xE3,0x02,                      /* jecxz +2 (not taken) */
    0x40,0x40,                      /* inc eax; inc eax */
    0xB8,0x00,0x80,0x40,0x00,       /* mov eax,0x00408000 */
    0xBB,0x20,0x00,0x00,0x00,       /* mov ebx,0x20 */
    0xD7,                           /* xlat */
    0xF4                            /* hlt */
};
static const JitTestInit kInitLegacyOps = {
    { 0, 0, 0, 0, 0, 0, 0, 0 }, 0, 0, 0, 1, {{ 0x00408020u, 0x0000005Au }} };

static const JitTest kTests[] = {
    { "cmpx-mini", kCodeCmpx, sizeof(kCodeCmpx), &kInitCmpx, 32, 1, 0, 0 },
    { "xadd-mini", kCodeXadd, sizeof(kCodeXadd), &kInitXadd, 16, 1, 0, 0 },
    { "arith-flags", kCodeArith, sizeof(kCodeArith), &kInitArith, 64, 1, 0, 0 },
    { "shifts", kCodeShifts, sizeof(kCodeShifts), &kInitShifts, 64, 1, 0, 0 },
    { "mul-imul", kCodeMul, sizeof(kCodeMul), &kInitMul, 64, 1, 0, 0 },
    { "mem-forms", kCodeMem, sizeof(kCodeMem), &kInitMem, 128, 1, 0, 0 },
    { "call-ret-jcc", kCodeBranch, sizeof(kCodeBranch), &kInitBranch, 256, 1, 0, 0 },
    { "setcc-cmov", kCodeSetcc, sizeof(kCodeSetcc), &kInitSetcc, 64, 1, 0, 0 },
    { "bitops", kCodeBitops, sizeof(kCodeBitops), &kInitBitops, 128, 1, 0, 0 },
    { "fpu-sse-mix", kCodeFpuSse, sizeof(kCodeFpuSse), &kInitFpuSse, 64, 1, 0, 0 },
    { "x87-mipmap-loop", kCodeFpuMip, sizeof(kCodeFpuMip), &kInitFpuMip, 200, 1, 0, 0 },
    { "x87-compare-fcmov", kCodeFpuCmp, sizeof(kCodeFpuCmp), &kInitFpuCmp, 128, 1, 0, 0 },
    { "hot-loop-hook", kCodeHotLoop, sizeof(kCodeHotLoop), &kInitHotLoop, 100000, 1, 1, 0 },
    { "unsupported-mid", kCodeUnsupported, sizeof(kCodeUnsupported), &kInitUnsupported, 64, 1, 0, 0 },
    { "unsupported-entry", kCodeUnsupportedEntry, sizeof(kCodeUnsupportedEntry), &kInitUnsupportedEntry, 64, 0, 0, 0 },
    { "fault-store", kCodeFaultStore, sizeof(kCodeFaultStore), &kInitFaultStore, 16, 1, 0, 0 },
    { "fault-push-esp", kCodeFaultPush, sizeof(kCodeFaultPush), &kInitFaultPush, 16, 1, 0, 0 },
    { "smc-invalidate", kCodeSmc, sizeof(kCodeSmc), &kInitSmc, 32, 1, 0, 1 },
    { "stack-args-ret", kCodeStackArgs, sizeof(kCodeStackArgs), &kInitStackArgs, 16, 1, 0, 0 },
    { "test-jne", kCodeTestJne, sizeof(kCodeTestJne), &kInitTestJne, 16, 1, 0, 0 },
    { "esp-alias-ret", kCodeEspAliasRet, sizeof(kCodeEspAliasRet), &kInitEspAliasRet, 16, 1, 0, 0 },
    { "call-reg", kCodeCallReg, sizeof(kCodeCallReg), &kInitCallReg, 16, 1, 0, 0 },
    { "sar-cl-zero", kCodeSarCl0, sizeof(kCodeSarCl0), &kInitSarCl0, 32, 1, 0, 0 },
    { "shift-cl-zero", kCodeShiftCl0, sizeof(kCodeShiftCl0), &kInitShiftCl0, 32, 1, 0, 0 },
    { "adc-bp-16", kCodeAdcBp16, sizeof(kCodeAdcBp16), &kInitAdcBp16, 8, 1, 0, 0 },
    { "movzx-wmem", kCodeMovzxWMem, sizeof(kCodeMovzxWMem), &kInitMovzxWMem, 8, 1, 0, 0 },
    { "emms", kCodeEmms, sizeof(kCodeEmms), &kInitEmms, 16, 1, 0, 0 },
    { "sse-helper", kCodeSseHelper, sizeof(kCodeSseHelper), &kInitSseHelper, 64, 1, 0, 0 },
    { "string-rep", kCodeStringRep, sizeof(kCodeStringRep), &kInitStringRep, 64, 1, 0, 0 },
    { "div-helper", kCodeDivHelper, sizeof(kCodeDivHelper), &kInitDivHelper, 32, 1, 0, 0 },
    { "sse-arith", kCodeSseArith, sizeof(kCodeSseArith), &kInitSseArith, 256, 1, 0, 0 },
    { "sse-minmax-cmp", kCodeSseMinMaxCmp, sizeof(kCodeSseMinMaxCmp), &kInitSseMinMaxCmp, 256, 1, 0, 0 },
    { "sse-convert", kCodeSseConvert, sizeof(kCodeSseConvert), &kInitSseConvert, 256, 1, 0, 0 },
    { "legacy-ops", kCodeLegacyOps, sizeof(kCodeLegacyOps), &kInitLegacyOps, 128, 1, 0, 0 },
};

int tmnf_jit_arm64_self_test(char *log, size_t log_cap) {
    int pos = 0;
    if (log && log_cap) log[0] = '\0';
    int pass = 0;
    const char *fail_name = NULL;
    const char *fail_field = NULL;
    int fail_case = -1;
    int ncases = (int)(sizeof(kTests) / sizeof(kTests[0]));
    int jit_cases = 0;
    const char *reason = NULL;

    if (!g_tmnf_guest_base) {
        jlog(log, log_cap, &pos, "JIT arm64 self-test FAIL: guest memory not set up\n");
        return 0;
    }
    if (g_tmnf_guest_size < JIT_TEST_HI) {
        jlog(log, log_cap, &pos, "JIT arm64 self-test FAIL: guest memory too small\n");
        return 0;
    }
    (void)jit_init();
    if (!J.available) {
        jlog(log, log_cap, &pos, "JIT arm64 self-test SKIP: no executable memory (JIT unavailable)");
        return 0;
    }

    /* save previous hook */
    void *saved_ctx = NULL;
    TmnfJitExecuteFn saved_exec = NULL;
    TmnfJitClearFn saved_clear = NULL;
    x86_get_jit_hook(&saved_ctx, &saved_exec, &saved_clear);
    int saved_enabled = J.enabled;
    J.enabled = 1;
    jit_flush_internal();

    pass = 1;
    for (int ti = 0; ti < ncases && pass; ti++) {
        const JitTest *t = &kTests[ti];
        TmnfJitArm64Stats s0 = J.stats;

        jit_test_logf("JITTEST self-test case %s interp", t->name);
        jit_test_run_one(t, 0);
        jit_test_capture(0);

        jit_test_logf("JITTEST self-test case %s jit", t->name);
        jit_test_run_one(t, 1);
        jit_test_capture(1);

        TmnfJitArm64Stats s1 = J.stats;
        if (t->expect_jit) {
            if (s1.blocks_executed <= s0.blocks_executed) {
                pass = 0; fail_name = t->name; fail_field = "jit-not-used"; fail_case = ti;
                break;
            }
            jit_cases++;
        }
        if (t->expect_inval && s1.exit_invalidate <= s0.exit_invalidate) {
            pass = 0; fail_name = t->name; fail_field = "no-invalidation"; fail_case = ti;
            break;
        }
        const char *f = jit_cmp_state(&g_t_state[0], CPU);
        if (f) {
            pass = 0; fail_name = t->name; fail_field = f; fail_case = ti;
            break;
        }
        if (__builtin_memcmp(g_t_cmp[0], g_t_cmp[1], sizeof(g_t_cmp[0])) != 0) {
            pass = 0; fail_name = t->name; fail_field = "memory"; fail_case = ti;
            break;
        }
    }

    J.enabled = saved_enabled;
    jit_flush_internal();
    x86_set_jit_hook(saved_ctx, saved_exec, saved_clear);

    if (pass) {
        jlog(log, log_cap, &pos, "JIT arm64 self-test PASS: cases=");
        jlog_dec(log, log_cap, &pos, "", (uint64_t)ncases);
        jlog(log, log_cap, &pos, " jit_cases=");
        jlog_dec(log, log_cap, &pos, "", (uint64_t)jit_cases);
        jlog(log, log_cap, &pos, " blocks_compiled=");
        jlog_dec(log, log_cap, &pos, "", J.stats.blocks_compiled);
        jlog(log, log_cap, &pos, " guest_insns=");
        jlog_dec(log, log_cap, &pos, "", J.stats.guest_instructions);
    } else {
        jlog(log, log_cap, &pos, "JIT arm64 self-test FAIL: case=");
        jlog(log, log_cap, &pos, fail_name ? fail_name : "?");
        jlog(log, log_cap, &pos, " field=");
        jlog(log, log_cap, &pos, fail_field ? fail_field : "?");
        if (fail_case >= 0 && fail_case < ncases) {
            /* g_t_state[0] holds the interpreter state; CPU is the JIT state */
            const JitTest *t = &kTests[fail_case];
            jlog_hex(log, log_cap, &pos, " interp_eip=", g_t_state[0].eip);
            jlog_hex(log, log_cap, &pos, " jit_eip=", CPU->eip);
            jlog_hex(log, log_cap, &pos, " interp_eflags=", g_t_state[0].eflags);
            jlog_hex(log, log_cap, &pos, " jit_eflags=", CPU->eflags);
            jlog_hex(log, log_cap, &pos, " interp_eax=", g_t_state[0].gpr[0]);
            jlog_hex(log, log_cap, &pos, " jit_eax=", CPU->gpr[0]);
            jlog_dec(log, log_cap, &pos, " interp_stop=", g_t_state[0].stop_reason);
            jlog_dec(log, log_cap, &pos, " jit_stop=", CPU->stop_reason);
            jlog_dec(log, log_cap, &pos, " interp_insns=", g_t_state[0].insn_count);
            jlog_dec(log, log_cap, &pos, " jit_insns=", CPU->insn_count);
            (void)t;
        }
    }
    (void)reason;
    return pass;
}

/* ------------------------------------------------------------------ bench */
#if defined(X86_JIT_HOST_FREESTANDING)
extern double x86_jit_host_now_seconds(void);
#else
#include <time.h>
#endif
static double jit_now_seconds(void) {
#if defined(X86_JIT_HOST_FREESTANDING)
    return x86_jit_host_now_seconds();
#else
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0.0;
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
#endif
}

static const uint8_t kBenchCode[] = {
    0xB9,0x00,0x00,0x00,0x00,       /* 0:  mov ecx,iters (patched) */
    0xBB,0x78,0x56,0x34,0x12,       /* 5:  mov ebx,0x12345678 */
    0xBA,0xF1,0xDE,0xBC,0x9A,       /* 10: mov edx,0x9ABCDEF1 */
    0x01,0xC8,                      /* 15: L: add eax,ecx */
    0x31,0xD8,                      /* 17: xor eax,ebx */
    0xC1,0xE0,0x03,                 /* 19: shl eax,3 */
    0x83,0xC0,0x0F,                 /* 22: add eax,0xF */
    0x21,0xD0,                      /* 25: and eax,edx */
    0xD1,0xE8,                      /* 27: shr eax,1 */
    0x0D,0x01,0x00,0x00,0x00,       /* 29: or eax,1 */
    0x40,                           /* 34: inc eax */
    0xF7,0xD8,                      /* 35: neg eax */
    0xF7,0xD0,                      /* 37: not eax */
    0x01,0xD8,                      /* 39: add eax,ebx */
    0x89,0xC6,                      /* 41: mov esi,eax */
    0xC1,0xE6,0x04,                 /* 43: shl esi,4 */
    0x09,0xF0,                      /* 46: or eax,esi */
    0xA9,0xF0,0x00,0x00,0x00,       /* 48: test eax,0xF0 */
    0x0F,0xAF,0xC1,                 /* 53: imul eax,ecx */
    0x29,0xD0,                      /* 56: sub eax,edx */
    0x39,0xD3,                      /* 58: cmp ebx,edx */
    0x0F,0x4F,0xC3,                 /* 60: cmovg eax,ebx */
    0x49,                           /* 63: dec ecx */
    0x75,0xCD,                      /* 64: jnz 15 */
    0xF4                            /* 66: hlt */
};

#define JIT_BENCH_BODY_INSNS 21u

static int jit_bench_run(uint8_t *mem, uint32_t mem_size, uint32_t iters, int use_jit,
                         double *out_secs, uint64_t *out_insns) {
    (void)mem;
    (void)mem_size;
    jit_test_setup_mem(&kTests[0]); /* zero scratch area (code+data windows) */
    __builtin_memset(g_tmnf_guest_base + JIT_TEST_LO, 0, JIT_TEST_HI - JIT_TEST_LO);
    __builtin_memcpy(g_tmnf_guest_base + JIT_TEST_CODE, kBenchCode, sizeof(kBenchCode));
    uint8_t *p = g_tmnf_guest_base + JIT_TEST_CODE + 1u;
    p[0] = (uint8_t)iters; p[1] = (uint8_t)(iters >> 8);
    p[2] = (uint8_t)(iters >> 16); p[3] = (uint8_t)(iters >> 24);
    x86_init(g_tmnf_guest_size);
    if (use_jit) {
        x86_set_jit_hook(NULL, jit_hook_execute, jit_hook_clear);
        g_jit_test_threshold = 1;
    } else {
        x86_set_jit_hook(NULL, NULL, NULL);
        g_jit_test_threshold = 0;
    }
    CpuState *c = CPU;
    c->eflags = 0x202u;
    c->fs_base = TEB_DEFAULT_ADDR;
    c->gpr[REG_ESP] = JIT_TEST_STACK;
    c->gpr[REG_EAX] = 1u;
    c->eip = JIT_TEST_CODE;
    uint64_t steps = (uint64_t)iters * (JIT_BENCH_BODY_INSNS + 1u) + 16u;
    if (steps > 0xF0000000u) steps = 0xF0000000u;
    double t0 = jit_now_seconds();
    jit_test_logf("JITTEST bench %s start steps=%llu", use_jit ? "jit" : "interp",
                  (unsigned long long)steps);
    uint32_t stop = x86_run((uint32_t)steps);
    jit_test_logf("JITTEST bench %s done stop=%u insns=%llu", use_jit ? "jit" : "interp",
                  stop, (unsigned long long)c->insn_count);
    double t1 = jit_now_seconds();
    g_jit_test_threshold = 0;
    *out_insns = c->insn_count;
    *out_secs = (t1 > t0) ? (t1 - t0) : 0.000001;
    return stop == STOP_HLT;
}


int tmnf_jit_arm64_bench(uint32_t iters, double *out_ips_interp,
                         double *out_ips_jit, uint64_t *out_insns) {
    if (out_ips_interp) *out_ips_interp = 0.0;
    if (out_ips_jit) *out_ips_jit = 0.0;
    if (out_insns) *out_insns = 0;
    if (!J.available || !g_tmnf_guest_base || g_tmnf_guest_size < JIT_TEST_HI) return 0;
    if (iters == 0u) iters = 100000u;
    void *saved_ctx = NULL;
    TmnfJitExecuteFn saved_exec = NULL;
    TmnfJitClearFn saved_clear = NULL;
    x86_get_jit_hook(&saved_ctx, &saved_exec, &saved_clear);

    double secs_i = 0.0, secs_j = 0.0;
    uint64_t ins_i = 0, ins_j = 0;
    int ok_i = jit_bench_run(g_tmnf_guest_base, g_tmnf_guest_size, iters, 0, &secs_i, &ins_i);
    int ok_j = jit_bench_run(g_tmnf_guest_base, g_tmnf_guest_size, iters, 1, &secs_j, &ins_j);
    x86_set_jit_hook(saved_ctx, saved_exec, saved_clear);
    if (!ok_i || !ok_j || secs_i <= 0.0 || secs_j <= 0.0) return 0;
    if (out_ips_interp) *out_ips_interp = (double)ins_i / secs_i;
    if (out_ips_jit) *out_ips_jit = (double)ins_j / secs_j;
    if (out_insns) *out_insns = ins_j;
    return 1;
}

/* --------------------------------------------------- differential fuzz --- */
static uint32_t g_fuzz_seed = 1u;
static uint32_t fz(void) {
    g_fuzz_seed = g_fuzz_seed * 1664525u + 1013904223u;
    return g_fuzz_seed >> 8;
}
/* random register 0..7 but never ESP (4) as a store target */
static int fzr(void) {
    int r = (int)(fz() % 7u);
    return r >= 4 ? r + 1 : r;
}
static void fz_w32(uint8_t *p, int *n, uint32_t v) {
    p[(*n)++] = (uint8_t)v; p[(*n)++] = (uint8_t)(v >> 8);
    p[(*n)++] = (uint8_t)(v >> 16); p[(*n)++] = (uint8_t)(v >> 24);
}

static int fuzz_gen(uint8_t *p, int cap) {
    static const uint8_t alu32[6] = { 0x01, 0x09, 0x21, 0x29, 0x31, 0x39 };
    static const uint8_t alu8[6]  = { 0x00, 0x08, 0x20, 0x28, 0x30, 0x38 };
    int n = 0;
    int cnt = 8 + (int)(fz() % 24u);
    for (int i = 0; i < cnt && n + 40 < cap; i++) {
        uint32_t k = fz() % 80u;
        int a = fzr(), b = fzr();
        uint8_t modrm = (uint8_t)(0xC0 | (b << 3) | a);
        uint32_t imm = fz();
        uint8_t disp = (uint8_t)(fz() % 32u);
        switch (k) {
            case 0: p[n++] = (uint8_t)(0xB8 + a); fz_w32(p, &n, imm); break;
            case 1: p[n++] = 0x89; p[n++] = modrm; break;
            case 2: p[n++] = 0x8B; p[n++] = modrm; break;
            case 3: p[n++] = alu32[fz() % 6u]; p[n++] = modrm; break;
            case 4: p[n++] = alu8[fz() % 6u]; p[n++] = modrm; break;
            case 5: p[n++] = (uint8_t)((fz() & 1u) ? (0x40 + a) : (0x48 + a)); break;
            case 6: p[n++] = (uint8_t)(0x50 + a); p[n++] = (uint8_t)(0x58 + b); break;
            case 7: p[n++] = 0x85; p[n++] = modrm; break;
            case 8: p[n++] = 0xF7; p[n++] = (uint8_t)(0xC0 | a); fz_w32(p, &n, imm); break;
            case 9: p[n++] = 0xC1; p[n++] = (uint8_t)(0xC0 | ((4u + (fz() % 4u)) << 3) | (uint32_t)a);
                    p[n++] = (uint8_t)(fz() % 33u); break;
            case 10: p[n++] = 0xD1; p[n++] = (uint8_t)(0xC0 | ((4u + (fz() % 4u)) << 3) | (uint32_t)a); break;
            case 11: p[n++] = 0xD3; p[n++] = (uint8_t)(0xC0 | ((4u + (fz() % 4u)) << 3) | (uint32_t)a); break;
            case 12: p[n++] = 0x0F; p[n++] = 0xB6; p[n++] = modrm; break;
            case 13: p[n++] = 0x0F; p[n++] = 0xB7; p[n++] = modrm; break;
            case 14: p[n++] = 0x0F; p[n++] = 0xBE; p[n++] = modrm; break;
            case 15: p[n++] = 0x0F; p[n++] = 0xBF; p[n++] = modrm; break;
            case 16: p[n++] = 0x0F; p[n++] = 0xAF; p[n++] = modrm; break;
            case 17: p[n++] = 0x69; p[n++] = modrm; fz_w32(p, &n, imm); break;
            case 18: p[n++] = 0x6B; p[n++] = modrm; p[n++] = (uint8_t)fz(); break;
            case 19: p[n++] = 0x0F; p[n++] = (uint8_t)(0x90 + (fz() % 16u)); p[n++] = modrm; break;
            case 20: p[n++] = 0x0F; p[n++] = (uint8_t)(0x40 + (fz() % 16u)); p[n++] = modrm; break;
            case 21: p[n++] = 0x87; p[n++] = modrm; break;
            case 22: p[n++] = 0x8D; p[n++] = (uint8_t)(0x40 | (a << 3) | 4); p[n++] = 0x24; p[n++] = disp; break;
            case 23: p[n++] = 0x8D; p[n++] = (uint8_t)(0x44 | (a << 3));
                     p[n++] = (uint8_t)(((fz() % 3u) << 6) | ((uint32_t)b << 3) | (uint32_t)a);
                     p[n++] = disp; break;
            case 24: p[n++] = 0x89; p[n++] = (uint8_t)(0x44 | (b << 3) | 4); p[n++] = 0x24; p[n++] = disp; break;
            case 25: p[n++] = 0x8B; p[n++] = (uint8_t)(0x44 | (a << 3) | 4); p[n++] = 0x24; p[n++] = disp; break;
            case 26: p[n++] = (uint8_t)((fz() & 1u) ? 0x11 : 0x19); p[n++] = modrm; break;
            case 27: p[n++] = 0xF7; p[n++] = (uint8_t)(0xC0 | ((2u + (fz() % 2u)) << 3) | (uint32_t)a); break;
            case 28: p[n++] = (uint8_t)(0xB0 + a); p[n++] = (uint8_t)fz(); break;
            case 29: p[n++] = 0x99; break; /* cdq */
            case 30: p[n++] = (uint8_t)(0x70 + (fz() % 16u)); p[n++] = 0x00; break; /* jcc +0 */
            case 31: p[n++] = 0x0F; p[n++] = (uint8_t)(0x80 + (fz() % 16u));
                     p[n++] = 0; p[n++] = 0; p[n++] = 0; p[n++] = 0; break;      /* jcc rel32 +0 */
            case 32: p[n++] = alu32[fz() % 6u];
                     p[n++] = (uint8_t)(0x44 | ((uint32_t)b << 3));
                     p[n++] = 0x24; p[n++] = disp; break;                        /* alu [esp+disp], r32 */
            case 33: {
                static const uint8_t alu32r[6] = { 0x03, 0x0B, 0x23, 0x2B, 0x33, 0x3B };
                p[n++] = alu32r[fz() % 6u];
                p[n++] = (uint8_t)(0x44 | ((uint32_t)a << 3));
                p[n++] = 0x24; p[n++] = disp; break;                        /* alu r32, [esp+disp] */
            }
            case 34: p[n++] = 0x83; p[n++] = (uint8_t)(0xC0 | ((fz() % 8u) << 3) | (uint32_t)a);
                     p[n++] = (uint8_t)fz(); break;                             /* alu r32, imm8 */
            case 35: p[n++] = 0x81; p[n++] = (uint8_t)(0xC0 | ((fz() % 8u) << 3) | (uint32_t)a);
                     fz_w32(p, &n, imm); break;                                 /* alu r32, imm32 */
            case 36: if (fz() & 1u) { p[n++] = 0x6A; p[n++] = (uint8_t)fz(); }
                     else { p[n++] = 0x68; fz_w32(p, &n, imm); } break;         /* push imm */
            case 37: p[n++] = 0xC7; p[n++] = 0x44; p[n++] = 0x24; p[n++] = disp;
                     fz_w32(p, &n, imm); break;                                 /* mov [esp+disp], imm32 */
            case 38: p[n++] = 0xFF; p[n++] = (uint8_t)(0x44 | ((fz() & 1u) << 3));
                     p[n++] = 0x24; p[n++] = disp; break;                       /* inc/dec [esp+disp] */
            case 39: p[n++] = 0x0F; p[n++] = 0xB6; p[n++] = (uint8_t)(0x44 | ((uint32_t)a << 3));
                     p[n++] = 0x24; p[n++] = disp; break;                       /* movzx r32, byte [esp+disp] */
            case 40: p[n++] = 0x88; p[n++] = (uint8_t)(0x44 | ((uint32_t)a << 3));
                     p[n++] = 0x24; p[n++] = disp; break;                       /* mov [esp+disp], r8 */
            case 41: p[n++] = 0x0F; p[n++] = (uint8_t)(0x40 + (fz() % 16u));
                     p[n++] = (uint8_t)(0x44 | ((uint32_t)a << 3)); p[n++] = 0x24; p[n++] = disp; break;
            case 42: p[n++] = 0xC7; p[n++] = (uint8_t)(0xC0 | (uint32_t)a);
                     fz_w32(p, &n, imm); break;                                 /* mov r32, imm32 */
            case 43: {
                /* Keep the base/index registers in range so the access stays
                 * inside the reset guest window instead of faulting. */
                uint32_t vbase = JIT_TEST_LO + 0x1000u + (fz() & 0x1FFFu);
                uint32_t vidx = fz() & 0xFFu;
                p[n++] = (uint8_t)(0xB8 + a); fz_w32(p, &n, vbase);
                p[n++] = (uint8_t)(0xB8 + b); fz_w32(p, &n, vidx);
                p[n++] = alu32[fz() % 6u];
                p[n++] = (uint8_t)(0x44 | ((uint32_t)b << 3));
                p[n++] = (uint8_t)(((fz() % 3u) << 6) | ((uint32_t)b << 3) | (uint32_t)a);
                p[n++] = disp; break;                  /* alu [base+index*scale+disp], r32 */
            }
            case 44: {
                static const uint8_t alu32r2[6] = { 0x03, 0x0B, 0x23, 0x2B, 0x33, 0x3B };
                uint32_t vbase = JIT_TEST_LO + 0x1000u + (fz() & 0x1FFFu);
                uint32_t vidx = fz() & 0xFFu;
                p[n++] = (uint8_t)(0xB8 + a); fz_w32(p, &n, vbase);
                p[n++] = (uint8_t)(0xB8 + b); fz_w32(p, &n, vidx);
                p[n++] = alu32r2[fz() % 6u];
                p[n++] = (uint8_t)(0x44 | ((uint32_t)a << 3));
                p[n++] = (uint8_t)(((fz() % 3u) << 6) | ((uint32_t)b << 3) | (uint32_t)a);
                p[n++] = disp; break;                  /* alu r32, [base+index*scale+disp] */
            }
            case 45: p[n++] = 0x66; p[n++] = alu32[fz() % 6u]; p[n++] = modrm; break; /* 16-bit alu */
            case 46: p[n++] = 0x66; p[n++] = (uint8_t)((fz() & 1u) ? 0x89 : 0x8B);
                     p[n++] = modrm; break;                                      /* 16-bit mov */
            case 47: { uint16_t v16 = (uint16_t)fz();
                     p[n++] = 0x66; p[n++] = (uint8_t)(0xB8 + a);
                     p[n++] = (uint8_t)v16; p[n++] = (uint8_t)(v16 >> 8); break; } /* mov r16, imm16 */
            case 48: p[n++] = 0x66; p[n++] = 0x83;
                     p[n++] = (uint8_t)(0xC0 | ((fz() % 8u) << 3) | (uint32_t)a);
                     p[n++] = (uint8_t)fz(); break;                              /* 16-bit alu, imm8 */
            case 49: p[n++] = (uint8_t)((fz() & 1u) ? 0x11 : 0x19);
                     p[n++] = (uint8_t)(0x44 | ((uint32_t)b << 3));
                     p[n++] = 0x24; p[n++] = disp; break;                        /* adc/sbb [esp+disp], r32 */
            case 50: p[n++] = 0xF7; p[n++] = (uint8_t)(0x44 | ((2u + (fz() % 2u)) << 3));
                     p[n++] = 0x24; p[n++] = disp; break;                        /* neg/not [esp+disp] */
            case 51: p[n++] = 0x87; p[n++] = (uint8_t)(0x44 | ((uint32_t)b << 3));
                     p[n++] = 0x24; p[n++] = disp; break;                        /* xchg [esp+disp], r32 */
            case 52: p[n++] = 0xC1; p[n++] = (uint8_t)(0x44 | ((4u + (fz() % 4u)) << 3));
                     p[n++] = 0x24; p[n++] = disp; p[n++] = (uint8_t)(fz() % 33u); break; /* shift [esp+disp],imm */
            case 53: p[n++] = 0x85; p[n++] = (uint8_t)(0x44 | ((uint32_t)b << 3));
                     p[n++] = 0x24; p[n++] = disp; break;                        /* test [esp+disp], r32 */
            case 54: if (fz() & 1u) { p[n++] = 0xFF; p[n++] = 0x74; }
                     else { p[n++] = 0x8F; p[n++] = 0x44; }
                     p[n++] = 0x24; p[n++] = disp; break;                        /* push/pop [esp+disp] */
            case 55: p[n++] = 0x0F; p[n++] = (uint8_t)(0xC8 + a); break;        /* bswap r32 */
            case 56: p[n++] = 0x0F; p[n++] = (uint8_t)((fz() & 1u) ? 0xBC : 0xBD);
                     p[n++] = modrm; break;                                      /* bsf/bsr */
            case 57: { static const uint8_t bt[4] = { 0xA3, 0xAB, 0xB3, 0xBB };
                     p[n++] = 0x0F; p[n++] = bt[fz() % 4u]; p[n++] = modrm; break; } /* bt group r,r */
            case 58: p[n++] = 0x0F; p[n++] = 0xBA;
                     p[n++] = (uint8_t)(0xC0 | ((4u + (fz() % 4u)) << 3) | (uint32_t)a);
                     p[n++] = (uint8_t)fz(); break;                              /* bt group r,imm */
            case 59: p[n++] = 0x0F; p[n++] = (uint8_t)((fz() & 1u) ? 0xA4 : 0xAC);
                     p[n++] = modrm; p[n++] = (uint8_t)fz(); break;              /* shld/shrd imm8 */
            case 60: p[n++] = 0x0F; p[n++] = 0xC1; p[n++] = modrm; break;       /* xadd */
            case 61: p[n++] = 0x0F; p[n++] = 0xB1; p[n++] = modrm; break;       /* cmpxchg */
            case 62: p[n++] = 0xC0; p[n++] = (uint8_t)(0xC0 | ((4u + (fz() % 4u)) << 3) | (uint32_t)a);
                     p[n++] = (uint8_t)fz(); break;                              /* 8-bit shift imm */
            case 63: p[n++] = 0xD2; p[n++] = (uint8_t)(0xC0 | ((4u + (fz() % 4u)) << 3) | (uint32_t)a); break;
            case 64: p[n++] = (uint8_t)((fz() & 1u) ? 0x9E : 0x9F); break;      /* sahf / lahf */
            case 65: p[n++] = (uint8_t)((fz() & 1u) ? 0x9C : 0x9D); break;      /* pushfd / popfd */
            case 66: p[n++] = 0x98; break;                                      /* cwde */
            case 67: p[n++] = (uint8_t)(0x90 + a); break;                       /* xchg eax, r */
            case 68: p[n++] = 0xE8; p[n++] = 0; p[n++] = 0; p[n++] = 0; p[n++] = 0; break; /* call +0 */
            /* 0.16.43: x87 FPU forms handled by translate_x87 */
            case 69: p[n++] = 0xD9; p[n++] = 0x44; p[n++] = 0x24; p[n++] = disp; break; /* fld m32 */
            case 70: p[n++] = 0xD9; p[n++] = 0x5C; p[n++] = 0x24; p[n++] = disp; break; /* fstp m32 */
            case 71: p[n++] = 0xDB; p[n++] = 0x44; p[n++] = 0x24; p[n++] = disp; break; /* fild m32 */
            case 72: p[n++] = 0xD8; p[n++] = (uint8_t)(0xC0 | ((uint32_t)a << 3) | (uint32_t)b); break;
            case 73: p[n++] = 0xD9; p[n++] = (uint8_t)(0xC8 + a); break;        /* fxch st(i) */
            case 74: p[n++] = 0xDD; p[n++] = (uint8_t)(0xD8 + a); break;        /* fstp st(i) */
            case 75: p[n++] = 0xDF; p[n++] = 0xE0; break;                       /* fnstsw ax */
            case 76: p[n++] = 0xDC; p[n++] = (uint8_t)(0xC0 | ((uint32_t)a << 3) | (uint32_t)b); break;
            case 77: p[n++] = 0xDE; p[n++] = (uint8_t)(0xC0 | ((uint32_t)a << 3) | (uint32_t)b); break;
            case 78: p[n++] = 0xDD; p[n++] = 0x44; p[n++] = 0x24; p[n++] = disp; break; /* fld m64 */
            case 79: p[n++] = 0xDD; p[n++] = 0x5C; p[n++] = 0x24; p[n++] = disp; break; /* fstp m64 */
        }
    }
    p[n++] = 0xF4;
    return n;
}

/* Run random programs through the interpreter and the JIT from identical
 * state and report the first difference. Host diagnostics only. */
int tmnf_jit_arm64_fuzz_test(char *log, size_t log_cap, int iters, uint32_t seed) {
    int pos = 0;
    if (log && log_cap) log[0] = '\0';
    if (!g_tmnf_guest_base || g_tmnf_guest_size < JIT_TEST_HI) {
        jlog(log, log_cap, &pos, "fuzz SKIP: no guest memory");
        return 0;
    }
    (void)jit_init();
    if (!J.available) { jlog(log, log_cap, &pos, "fuzz SKIP: no JIT memory"); return 0; }
    void *saved_ctx = NULL; TmnfJitExecuteFn saved_exec = NULL; TmnfJitClearFn saved_clear = NULL;
    x86_get_jit_hook(&saved_ctx, &saved_exec, &saved_clear);
    int saved_enabled = J.enabled;
    J.enabled = 1;
    jit_flush_internal();
    g_fuzz_seed = seed ? seed : 1u;
    int ok = 1;
    for (int it = 0; it < iters && ok; it++) {
        uint8_t prog[1024];
        int plen = fuzz_gen(prog, (int)sizeof(prog));
        JitTestInit init;
        __builtin_memset(&init, 0, sizeof(init));
        for (int r = 0; r < 8; r++) init.gpr[r] = fz() & 0x7FFFFFFFu;
        init.gpr[REG_ESP] = JIT_TEST_STACK;
        init.gpr[REG_EBP] = JIT_TEST_STACK + 0x200u;
        init.eflags = 0x202u | (fz() & 0xCD5u);
        init.nwrites = 8;
        for (int w = 0; w < 8; w++) {
            init.writes[w].addr = JIT_TEST_STACK - 0x40u + (uint32_t)w * 4u;
            init.writes[w].val = fz();
        }
        JitTest t;
        t.name = "fuzz"; t.code = prog; t.len = (uint32_t)plen; t.init = &init;
        t.steps = 512; t.expect_jit = 1; t.run_cold = 0; t.expect_inval = 0;
        jit_test_run_one(&t, 0);
        jit_test_capture(0);
        jit_test_run_one(&t, 1);
        jit_test_capture(1);
        /* A faulting instruction stops the run; the interpreter and the JIT
         * may leave different flag side effects after the fault. Skip those. */
        if (g_t_state[0].stop_reason == STOP_FAULT || CPU->stop_reason == STOP_FAULT) continue;
        const char *f = jit_cmp_state(&g_t_state[0], CPU);
        int memdiff = __builtin_memcmp(g_t_cmp[0], g_t_cmp[1], sizeof(g_t_cmp[0])) != 0;
        if (f || memdiff) {
            ok = 0;
            jlog(log, log_cap, &pos, "fuzz FAIL iter="); jlog_dec(log, log_cap, &pos, "", (uint64_t)it);
            jlog(log, log_cap, &pos, " field="); jlog(log, log_cap, &pos, f ? f : "memory");
            jlog_hex(log, log_cap, &pos, " prog=", JIT_TEST_CODE);
            jlog_hex(log, log_cap, &pos, " len=", (uint32_t)plen);
            jlog(log, log_cap, &pos, "\n  bytes:");
            for (int i = 0; i < plen && i < 200; i++) {
                static const char hx[] = "0123456789ABCDEF";
                char hb[4] = { ' ', hx[prog[i] >> 4], hx[prog[i] & 15], 0 };
                jlog(log, log_cap, &pos, hb);
            }
            jlog(log, log_cap, &pos, "\n");
            jlog_hex(log, log_cap, &pos, "  interp_eip=", g_t_state[0].eip);
            jlog_hex(log, log_cap, &pos, " jit_eip=", CPU->eip);
            jlog_hex(log, log_cap, &pos, " interp_eax=", g_t_state[0].gpr[0]);
            jlog_hex(log, log_cap, &pos, " jit_eax=", CPU->gpr[0]);
            jlog_hex(log, log_cap, &pos, " interp_ecx=", g_t_state[0].gpr[1]);
            jlog_hex(log, log_cap, &pos, " jit_ecx=", CPU->gpr[1]);
            jlog_hex(log, log_cap, &pos, " interp_edx=", g_t_state[0].gpr[2]);
            jlog_hex(log, log_cap, &pos, " jit_edx=", CPU->gpr[2]);
            jlog_hex(log, log_cap, &pos, " interp_ebx=", g_t_state[0].gpr[3]);
            jlog_hex(log, log_cap, &pos, " jit_ebx=", CPU->gpr[3]);
            jlog_hex(log, log_cap, &pos, " interp_eflags=", g_t_state[0].eflags);
            jlog_hex(log, log_cap, &pos, " jit_eflags=", CPU->eflags);
            jlog_hex(log, log_cap, &pos, "\n  init_eax=", init.gpr[0]);
            jlog_hex(log, log_cap, &pos, " init_ecx=", init.gpr[1]);
            jlog_hex(log, log_cap, &pos, " init_edx=", init.gpr[2]);
            jlog_hex(log, log_cap, &pos, " init_ebx=", init.gpr[3]);
            jlog_hex(log, log_cap, &pos, " init_esi=", init.gpr[6]);
            jlog_hex(log, log_cap, &pos, " init_edi=", init.gpr[7]);
            jlog_hex(log, log_cap, &pos, " init_eflags=", init.eflags);
            jlog_hex(log, log_cap, &pos, "\n  w0=", init.writes[0].val);
            jlog_hex(log, log_cap, &pos, " w1=", init.writes[1].val);
            jlog_hex(log, log_cap, &pos, " w2=", init.writes[2].val);
            jlog_hex(log, log_cap, &pos, " w3=", init.writes[3].val);
            jlog_hex(log, log_cap, &pos, " w4=", init.writes[4].val);
            jlog_hex(log, log_cap, &pos, " w5=", init.writes[5].val);
            jlog_hex(log, log_cap, &pos, " w6=", init.writes[6].val);
            jlog_hex(log, log_cap, &pos, " w7=", init.writes[7].val);
        }
    }
    J.enabled = saved_enabled;
    jit_flush_internal();
    x86_set_jit_hook(saved_ctx, saved_exec, saved_clear);
    if (ok) {
        jlog(log, log_cap, &pos, "fuzz PASS iters=");
        jlog_dec(log, log_cap, &pos, "", (uint64_t)iters);
    }
    return ok;
}

#else /* !X86_JIT_ARM64 */

uint32_t x86_jit_retry_eip = 0u;

int tmnf_jit_arm64_self_test(char *log, size_t log_cap) {
    if (log && log_cap) {
        static const char m[] = "JIT arm64 self-test SKIP: not compiled for this architecture";
        size_t i = 0;
        for (; m[i] && i + 1u < log_cap; i++) log[i] = m[i];
        log[i] = '\0';
    }
    return 0;
}
int tmnf_jit_arm64_bench(uint32_t iters, double *a, double *b, uint64_t *n) {
    (void)iters;
    if (a) *a = 0.0;
    if (b) *b = 0.0;
    if (n) *n = 0;
    return 0;
}
int tmnf_jit_arm64_fuzz_test(char *log, size_t log_cap, int iters, uint32_t seed) {
    (void)log; (void)log_cap; (void)iters; (void)seed;
    return 0;
}
void x86_jit_arm64_install_default(void) {}
int x86_jit_arm64_available(void) { return 0; }
void x86_jit_arm64_set_enabled(int enabled) { (void)enabled; }
int x86_jit_arm64_enabled(void) { return 0; }
void x86_jit_arm64_flush(void) {}
void x86_jit_arm64_trace_bad_fetch(uint32_t eip, uint32_t last_eip) {
    (void)eip;
    (void)last_eip;
}
void x86_jit_arm64_get_stats(TmnfJitArm64Stats *out) {
    if (out) *out = (TmnfJitArm64Stats){ 0 };
}
size_t x86_jit_arm64_unsup_summary(char *out, size_t cap) {
    if (out && cap > 0u) out[0] = '\0';
    return 0u;
}

#endif /* X86_JIT_ARM64 */
