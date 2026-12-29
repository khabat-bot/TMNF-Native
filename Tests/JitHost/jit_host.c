/* Freestanding aarch64 Linux host for the x86 JIT tests.
 * Built by Tests/JitHost/run.sh and run under qemu-aarch64-static. Provides
 * raw syscalls, a guest memory block, executable-memory helpers for the JIT,
 * a monotonic clock and stubs for the host seam the interpreter headers use.
 */
#include <stdint.h>
#include <stddef.h>

#define SYS_write 64
#define SYS_exit 93
#define SYS_mmap 222
#define SYS_mprotect 226
#define SYS_clock_gettime 113
#define CLOCK_MONOTONIC 1

static inline long sys_call(long n, long a0, long a1, long a2, long a3, long a4, long a5) {
    register long x8 __asm__("x8") = n;
    register long x0 __asm__("x0") = a0;
    register long x1 __asm__("x1") = a1;
    register long x2 __asm__("x2") = a2;
    register long x3 __asm__("x3") = a3;
    register long x4 __asm__("x4") = a4;
    register long x5 __asm__("x5") = a5;
    __asm__ volatile("svc #0"
                     : "+r"(x0)
                     : "r"(x8), "r"(x1), "r"(x2), "r"(x3), "r"(x4), "r"(x5)
                     : "memory");
    return x0;
}

static size_t hstrlen(const char *s) { size_t n = 0; while (s[n]) n++; return n; }
void *memcpy(void *d, const void *s, size_t n) {
    uint8_t *dp = (uint8_t *)d; const uint8_t *sp = (const uint8_t *)s;
    for (size_t i = 0; i < n; i++) dp[i] = sp[i];
    return d;
}
void *memset(void *d, int c, size_t n) {
    uint8_t *dp = (uint8_t *)d;
    for (size_t i = 0; i < n; i++) dp[i] = (uint8_t)c;
    return d;
}
void *memmove(void *d, const void *s, size_t n) {
    uint8_t *dp = (uint8_t *)d; const uint8_t *sp = (const uint8_t *)s;
    if (dp < sp) { for (size_t i = 0; i < n; i++) dp[i] = sp[i]; }
    else { for (size_t i = n; i > 0; i--) dp[i - 1] = sp[i - 1]; }
    return d;
}
int memcmp(const void *a, const void *b, size_t n) {
    const uint8_t *x = (const uint8_t *)a, *y = (const uint8_t *)b;
    for (size_t i = 0; i < n; i++) if (x[i] != y[i]) return (int)x[i] - (int)y[i];
    return 0;
}

static void out(const char *s) { sys_call(SYS_write, 1, (long)s, (long)hstrlen(s), 0, 0, 0); }
static void out_u64(uint64_t v) {
    char b[24]; int i = 23; b[i] = 0;
    if (!v) b[--i] = '0';
    while (v && i > 0) { b[--i] = (char)('0' + v % 10u); v /= 10u; }
    out(&b[i]);
}
static void out_fixed(double v) {
    if (v < 0) { out("-"); v = -v; }
    uint64_t whole = (uint64_t)v;
    uint64_t frac = (uint64_t)((v - (double)whole) * 100.0 + 0.5);
    if (frac >= 100) { whole++; frac = 0; }
    out_u64(whole); out(".");
    if (frac < 10) out("0");
    out_u64(frac);
}

/* ---- host seam required by x86_mem.h / tmnf_guest.h ---- */
uint8_t *g_tmnf_guest_base = NULL;
uint32_t g_tmnf_guest_size = 0u;
uint32_t g_tmnf_image_base = 0x00400000u;
int js_dispatch_thunk(void) { return 0; }
int tmnf_core_dispatch_hle(void *cpu, uint8_t id) { (void)cpu; (void)id; return 0; }
int tmnf_core_dispatch_thunk(void *cpu, uint32_t thunk_id) { (void)cpu; (void)thunk_id; return 0; }
double js_sin(double x) { return x; }
double js_cos(double x) { return x; }
double js_tan(double x) { return x; }
double js_atan2(double y, double x) { (void)x; return y; }
double js_pow(double b, double e) { (void)e; return b; }
double js_log2(double x) { return x; }
double js_fmod(double x, double y) { (void)y; return x; }
double x86_jit_host_now_seconds(void);
double js_now(void) { return x86_jit_host_now_seconds() * 1000.0; }
double sqrt(double x) {
    if (!(x > 0.0)) return x == 0.0 ? 0.0 : x;
    double r = x > 1.0 ? x : 1.0;
    for (int i = 0; i < 60; i++) r = 0.5 * (r + x / r);
    return r;
}
float sqrtf(float x) { return (float)sqrt((double)x); }

/* ---- executable memory for the JIT ---- */
void *x86_jit_os_alloc(size_t len) {
    long r = sys_call(SYS_mmap, 0, (long)len, 3 /* RW */, 0x22 /* PRIVATE|ANON */, -1, 0);
    if (r < 0 && r > -4096) return NULL;
    return (void *)r;
}
int x86_jit_os_rx(void *p, size_t len) {
    return sys_call(SYS_mprotect, (long)p, (long)len, 5 /* R|X */, 0, 0, 0) == 0 ? 0 : -1;
}
int x86_jit_os_rw(void *p, size_t len) {
    return sys_call(SYS_mprotect, (long)p, (long)len, 3 /* RW */, 0, 0, 0) == 0 ? 0 : -1;
}
void __clear_cache(void *start, void *end) {
    uintptr_t a = (uintptr_t)start & ~(uintptr_t)63, b = (uintptr_t)end;
    for (uintptr_t p = a; p < b; p += 64) __asm__ volatile("dc cvau, %0" :: "r"(p) : "memory");
    __asm__ volatile("dsb ish" ::: "memory");
    for (uintptr_t p = a; p < b; p += 64) __asm__ volatile("ic ivau, %0" :: "r"(p) : "memory");
    __asm__ volatile("dsb ish\nisb" ::: "memory");
}
void x86_jit_os_flush(void *p, size_t len) {
    __clear_cache(p, (uint8_t *)p + len);
}

double x86_jit_host_now_seconds(void) {
    struct { int64_t sec; int64_t nsec; } ts = { 0, 0 };
    sys_call(SYS_clock_gettime, CLOCK_MONOTONIC, (long)&ts, 0, 0, 0, 0);
    return (double)ts.sec + (double)ts.nsec * 1e-9;
}

static void out_hex(uint64_t v) {
    static const char hx[] = "0123456789abcdef";
    char b[19]; b[0] = '0'; b[1] = 'x';
    for (int i = 0; i < 16; i++) b[2 + i] = hx[(v >> (60 - 4 * i)) & 15u];
    b[18] = 0; out(b);
}
static void segv_handler(int sig, void *si, void *uc) {
    (void)sig; (void)si;
    uint64_t *u = (uint64_t *)uc;
    /* kernel ucontext: flags, link, stack(24), sigmask(8), fault_address, regs[31], sp, pc */
    out("\nSIGSEGV uc:\n");
    for (int i = 0; i < 46; i++) {
        out("u"); out_u64((uint64_t)i); out("="); out_hex(u[i]); out(" ");
        if ((i & 3) == 3) out("\n");
    }
    sys_call(SYS_exit, 139, 0, 0, 0, 0, 0);
    for (;;) {}
}
static void install_segv(void) {
    struct { void *handler; unsigned long flags; void *restorer; uint64_t mask; } act;
    act.handler = (void *)segv_handler;
    act.flags = 4 /* SA_SIGINFO */ | 0x04000000 /* SA_NODEFER? not needed */;
    act.flags = 4;
    act.restorer = 0;
    act.mask = 0;
    sys_call(134 /* rt_sigaction */, 11, (long)&act, 0, 8, 0, 0);
}

int tmnf_jit_arm64_self_test(char *log, size_t log_cap);
int tmnf_jit_arm64_bench(uint32_t iters, double *ips_i, double *ips_j, uint64_t *insns);
int tmnf_jit_arm64_fuzz_test(char *log, size_t log_cap, int iters, uint32_t seed);
int x86_jit_arm64_available(void);

void _start(void) {
    install_segv();
    const uint32_t mem_size = 16u * 1024u * 1024u;
    long m = sys_call(SYS_mmap, 0, (long)mem_size, 3, 0x22, -1, 0);
    if (m < 0 && m > -4096) { out("mmap guest failed\n"); sys_call(SYS_exit, 1, 0, 0, 0, 0, 0); }
    g_tmnf_guest_base = (uint8_t *)m;
    g_tmnf_guest_size = mem_size;

    static char log[4096];
    int x86_jit_arm64_test_last_code(const uint8_t **out, uint32_t *len);
    int ok = tmnf_jit_arm64_self_test(log, sizeof(log));
    {
        const uint8_t *code = NULL; uint32_t clen = 0;
        if (x86_jit_arm64_test_last_code(&code, &clen)) {
            for (uint32_t i = 0; i < clen; i++) {
                static const char hx[] = "0123456789abcdef";
                char b[3] = { hx[code[i] >> 4], hx[code[i] & 15], 0 };
                out(b);
            }
            out("\n");
        }
    }
    out(log);
    out("\n");

    double ips_i = 0.0, ips_j = 0.0;
    uint64_t insns = 0;
    int bok = tmnf_jit_arm64_bench(300000u, &ips_i, &ips_j, &insns);
    if (bok) {
        out("BENCH interp_ips="); out_fixed(ips_i);
        out(" jit_ips="); out_fixed(ips_j);
        if (ips_i > 0.0) {
            out(" speedup=");
            out_fixed(ips_j / ips_i);
        }
        out(" insns="); out_u64(insns);
        out("\n");
    } else {
        out("BENCH failed\n");
    }
    {
        static char flog[2048];
        int fok = tmnf_jit_arm64_fuzz_test(flog, sizeof(flog), 2000, 12345u);
        out("FUZZ "); out(fok ? "PASS " : "FAIL "); out(flog); out("\n");
        if (!fok) ok = 0;
    }
    sys_call(SYS_exit, ok ? 0 : 1, 0, 0, 0, 0, 0);
    for (;;) {}
}
