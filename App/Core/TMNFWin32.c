#include "TMNFWin32.h"
#include "TMNFD3D9.h"
#include "tmnf_guest.h"
#include "x86_core.h"
#include "x86_mem.h"

#include <ctype.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define WIN32_MAX_IMPORTS 512
#define WIN32_MAX_FILES 32
#define WIN32_MAX_MODULES 32
#define WIN32_HEAP_START 0x01000000u
#define WIN32_HEAP_END   0x01F00000u
#define WIN32_CMD_A       0x00030000u
#define WIN32_ENV_A       0x00031000u
#define WIN32_CMD_W       0x00032000u
#define WIN32_ENV_W       0x00033000u
#define WIN32_MAIN_HWND   0x00100001u

typedef struct Win32Def Win32Def;
typedef int (*Win32Handler)(CpuState *c);
struct Win32Def {
    const char *dll;
    const char *name;
    uint8_t nargs;
    uint32_t ret;
    Win32Handler fn;
};

typedef struct {
    char dll[48];
    char name[96];
    uint32_t thunk_addr;
    const Win32Def *def;
} Win32Import;

static char *g_log = NULL;
static size_t g_log_cap = 0u;
static size_t g_log_len = 0u;
static char g_game_root[512];
static uint32_t g_image_base = 0x00400000u;
static Win32Import g_imports[WIN32_MAX_IMPORTS];
static int g_import_count = 0;
static int g_implemented_imports = 0;
static int g_call_count = 0;
static int g_missing_calls = 0;
static char g_last20[20][256];
static int g_last20_count = 0;
static int g_last20_next = 0;
static uint32_t g_last_error = 0;
static uint8_t g_tls_used[64];
static uint32_t g_tls[64];
static uint32_t g_heap_next = WIN32_HEAP_START;
static FILE *g_files[WIN32_MAX_FILES];
static char g_modules[WIN32_MAX_MODULES][128];
static uint32_t g_next_module_handle = 0x70000000u;
static uint32_t g_main_hwnd = WIN32_MAIN_HWND;
static uint64_t g_perf_base_us = 0u;
static int g_quit_posted = 0;

static int gw_valid(uint32_t addr, uint32_t len) {
    return g_tmnf_guest_base && addr < g_tmnf_guest_size &&
           len <= g_tmnf_guest_size - addr;
}

static uint8_t gr8(uint32_t a) { return gw_valid(a, 1u) ? g_tmnf_guest_base[a] : 0u; }
static uint16_t gr16(uint32_t a) {
    if (!gw_valid(a, 2u)) return 0u;
    return (uint16_t)(gr8(a) | ((uint16_t)gr8(a + 1u) << 8));
}
static uint32_t gr32(uint32_t a) {
    if (!gw_valid(a, 4u)) return 0u;
    return (uint32_t)gr8(a) | ((uint32_t)gr8(a + 1u) << 8) |
           ((uint32_t)gr8(a + 2u) << 16) | ((uint32_t)gr8(a + 3u) << 24);
}
static uint64_t gr64(uint32_t a) {
    return (uint64_t)gr32(a) | ((uint64_t)gr32(a + 4u) << 32);
}
static void gw8(uint32_t a, uint8_t v) { if (gw_valid(a, 1u)) g_tmnf_guest_base[a] = v; }
static void gw16(uint32_t a, uint16_t v) { gw8(a, (uint8_t)v); gw8(a + 1u, (uint8_t)(v >> 8)); }
static void gw32(uint32_t a, uint32_t v) {
    gw8(a, (uint8_t)v); gw8(a + 1u, (uint8_t)(v >> 8));
    gw8(a + 2u, (uint8_t)(v >> 16)); gw8(a + 3u, (uint8_t)(v >> 24));
}
static void gw64(uint32_t a, uint64_t v) { gw32(a, (uint32_t)v); gw32(a + 4u, (uint32_t)(v >> 32)); }
static void gzero(uint32_t a, uint32_t n) {
    if (!gw_valid(a, n)) return;
    memset(g_tmnf_guest_base + a, 0, n);
}

static void log_append(const char *fmt, ...) {
    if (!g_log || g_log_cap == 0u || g_log_len >= g_log_cap - 1u) return;
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(g_log + g_log_len, g_log_cap - g_log_len, fmt, ap);
    va_end(ap);
    if (n < 0) return;
    if ((size_t)n >= g_log_cap - g_log_len) g_log_len = g_log_cap - 1u;
    else g_log_len += (size_t)n;
}

static int guest_cstr(uint32_t addr, char *out, size_t cap) {
    if (!out || cap == 0u) return 0;
    for (size_t i = 0u; i < cap; i++) {
        uint8_t ch = gr8(addr + (uint32_t)i);
        out[i] = (char)ch;
        if (ch == 0u) return 1;
        if (!gw_valid(addr, (uint32_t)i + 1u)) break;
    }
    out[cap - 1u] = '\0';
    return 1;
}

static int guest_wstr(uint32_t addr, char *out, size_t cap) {
    if (!out || cap == 0u) return 0;
    for (size_t i = 0u; i < cap; i++) {
        uint16_t ch = gr16(addr + (uint32_t)i * 2u);
        out[i] = (char)(ch & 0xFFu);
        if (ch == 0u) return 1;
        if (!gw_valid(addr + (uint32_t)i * 2u, 2u)) break;
    }
    out[cap - 1u] = '\0';
    return 1;
}

static void guest_write_cstr(uint32_t addr, const char *s, uint32_t cap) {
    if (!s || cap == 0u) return;
    for (uint32_t i = 0u; i < cap - 1u && s[i]; i++) gw8(addr + i, (uint8_t)s[i]);
    gw8(addr + cap - 1u, 0u);
}

static void guest_write_wstr(uint32_t addr, const char *s, uint32_t cap) {
    if (!s || cap == 0u) return;
    uint32_t i = 0u;
    for (; i < cap - 1u && s[i]; i++) gw16(addr + i * 2u, (uint16_t)(uint8_t)s[i]);
    gw16(addr + i * 2u, 0u);
}

static uint32_t arg(CpuState *c, int i) {
    return gr32(c->gpr[REG_ESP] + 4u + (uint32_t)i * 4u);
}

static int win_ret(CpuState *c, uint32_t nargs, uint32_t eax) {
    uint32_t esp = c->gpr[REG_ESP];
    uint32_t ret = gr32(esp);
    c->gpr[REG_EAX] = eax;
    c->gpr[REG_ESP] = esp + 4u + nargs * 4u;
    c->eip = ret;
    return 1;
}

static int win_ret_noargs(CpuState *c, uint32_t eax) {
    return win_ret(c, 0u, eax);
}

static double now_ms(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0.0;
    return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1000000.0;
}

static uint64_t filetime_now(void) {
    time_t t = time(NULL);
    return ((uint64_t)t + 11644473600ULL) * 10000000ULL;
}

static void write_system_time(uint32_t p) {
    time_t t = time(NULL);
    struct tm tmv;
    gmtime_r(&t, &tmv);
    if (!gw_valid(p, 16u)) return;
    gw16(p + 0u, (uint16_t)(tmv.tm_year + 1900));
    gw16(p + 2u, (uint16_t)(tmv.tm_mon + 1));
    gw16(p + 4u, (uint16_t)tmv.tm_wday);
    gw16(p + 6u, (uint16_t)tmv.tm_mday);
    gw16(p + 8u, (uint16_t)tmv.tm_hour);
    gw16(p + 10u, (uint16_t)tmv.tm_min);
    gw16(p + 12u, (uint16_t)tmv.tm_sec);
    gw16(p + 14u, 0u);
}

static int win_processor_feature(CpuState *c) {
    uint32_t f = arg(c, 0);
    uint32_t r = (f == 3u || f == 6u || f == 10u || f == 12u) ? 1u : 0u;
    return win_ret(c, 1u, r);
}
static int win_last_error(CpuState *c) { return win_ret_noargs(c, g_last_error); }
static int win_set_last_error(CpuState *c) { g_last_error = arg(c, 0); return win_ret(c, 1u, 0u); }

static int win_version(CpuState *c) { return win_ret_noargs(c, 0x0A280105u); }
static int win_version_ex_a(CpuState *c) {
    uint32_t p = arg(c, 0);
    if (!gw_valid(p, 148u)) return win_ret(c, 1u, 0u);
    gw32(p + 4u, 5u); gw32(p + 8u, 1u); gw32(p + 12u, 2600u); gw32(p + 16u, 2u);
    guest_write_cstr(p + 20u, "Service Pack 3", 128u);
    return win_ret(c, 1u, 1u);
}
static int win_version_ex_w(CpuState *c) {
    uint32_t p = arg(c, 0);
    if (!gw_valid(p, 148u)) return win_ret(c, 1u, 0u);
    gw32(p + 4u, 5u); gw32(p + 8u, 1u); gw32(p + 12u, 2600u); gw32(p + 16u, 2u);
    guest_write_wstr(p + 20u, "Service Pack 3", 128u);
    return win_ret(c, 1u, 1u);
}
static int win_system_info(CpuState *c) {
    uint32_t p = arg(c, 0);
    gzero(p, 36u);
    gw32(p + 4u, 4096u); gw32(p + 8u, 0x00010000u);
    gw32(p + 12u, 0x7FFEFFFFu); gw32(p + 16u, 1u);
    gw32(p + 20u, 1u); gw32(p + 24u, 586u);
    gw32(p + 28u, 65536u); gw16(p + 32u, 6u);
    return win_ret(c, 1u, 0u);
}
static int win_global_memory_status(CpuState *c) {
    uint32_t p = arg(c, 0);
    gzero(p, 32u);
    uint32_t total = g_tmnf_guest_size;
    uint32_t avail = g_tmnf_guest_size > WIN32_HEAP_START ? g_tmnf_guest_size - g_heap_next : 0u;
    if (avail < 16u * 1024u * 1024u) avail = 16u * 1024u * 1024u;
    gw32(p + 0u, 32u); gw32(p + 4u, 1u);
    gw32(p + 8u, total); gw32(p + 12u, avail);
    gw32(p + 16u, total); gw32(p + 20u, avail);
    gw32(p + 24u, total); gw32(p + 28u, avail);
    return win_ret(c, 1u, 0u);
}
static int win_global_memory_status_ex(CpuState *c) {
    uint32_t p = arg(c, 0);
    if (!gw_valid(p, 64u)) return win_ret(c, 1u, 0u);
    gzero(p, 64u);
    uint64_t total = (uint64_t)g_tmnf_guest_size;
    uint64_t avail = g_tmnf_guest_size > WIN32_HEAP_START ? (uint64_t)(g_tmnf_guest_size - g_heap_next) : 0u;
    if (avail < 16ULL * 1024ULL * 1024ULL) avail = 16ULL * 1024ULL * 1024ULL;
    gw32(p + 0u, 64u); gw32(p + 4u, 1u);
    gw64(p + 8u, total); gw64(p + 16u, avail);
    gw64(p + 24u, total); gw64(p + 32u, avail);
    gw64(p + 40u, total); gw64(p + 48u, avail);
    gw64(p + 56u, 0u);
    return win_ret(c, 1u, 1u);
}

static uint32_t heap_alloc_size(uint32_t size, int zero) {
    if (size == 0u) size = 16u;
    uint32_t total = (size + 15u) & ~15u;
    if (total > WIN32_HEAP_END - g_heap_next - 16u) return 0u;
    uint32_t hdr = (g_heap_next + 15u) & ~15u;
    if (hdr + 16u + total > WIN32_HEAP_END) return 0u;
    g_heap_next = hdr + 16u + total;
    gw32(hdr, size);
    uint32_t ptr = hdr + 16u;
    if (zero) gzero(ptr, total);
    return ptr;
}
static uint32_t heap_size_of(uint32_t ptr) {
    if (ptr < WIN32_HEAP_START + 16u || ptr >= WIN32_HEAP_END) return 0u;
    return gr32(ptr - 16u);
}
static int win_heap_alloc(CpuState *c) {
    uint32_t flags = arg(c, 1), size = arg(c, 2);
    return win_ret(c, 3u, heap_alloc_size(size, (flags & 8u) != 0u));
}
static int win_heap_realloc(CpuState *c) {
    uint32_t flags = arg(c, 1), ptr = arg(c, 2), size = arg(c, 3);
    if (!ptr) return win_ret(c, 4u, heap_alloc_size(size, (flags & 8u) != 0u));
    uint32_t old = heap_size_of(ptr);
    uint32_t np = heap_alloc_size(size, (flags & 8u) != 0u);
    if (!np) return win_ret(c, 4u, 0u);
    uint32_t copy = old < size ? old : size;
    if (gw_valid(ptr, copy) && gw_valid(np, copy) && copy > 0u) {
        memmove(g_tmnf_guest_base + np, g_tmnf_guest_base + ptr, copy);
    }
    return win_ret(c, 4u, np);
}
static int win_heap_free(CpuState *c) { (void)arg(c, 2); return win_ret(c, 3u, 1u); }
static int win_heap_size(CpuState *c) { return win_ret(c, 3u, heap_size_of(arg(c, 2))); }
static int win_virtual_alloc(CpuState *c) {
    uint32_t addr = arg(c, 0), size = arg(c, 1);
    if (addr && gw_valid(addr, size)) { gzero(addr, size); return win_ret(c, 4u, addr); }
    return win_ret(c, 4u, heap_alloc_size(size, 1));
}
static int win_virtual_free(CpuState *c) { return win_ret(c, 3u, 1u); }
static int win_global_alloc(CpuState *c) {
    uint32_t flags = arg(c, 0), size = arg(c, 1);
    return win_ret(c, 2u, heap_alloc_size(size, (flags & 0x40u) != 0u));
}
static int win_global_lock(CpuState *c) { return win_ret(c, 1u, arg(c, 0)); }
static int win_global_free(CpuState *c) { return win_ret(c, 1u, 0u); }
static int win_local_alloc(CpuState *c) {
    uint32_t flags = arg(c, 0), size = arg(c, 1);
    return win_ret(c, 2u, heap_alloc_size(size, (flags & 0x40u) != 0u));
}
static int win_local_free(CpuState *c) { return win_ret(c, 1u, 0u); }
static int win_isbad(CpuState *c) {
    uint32_t p = arg(c, 0);
    return win_ret(c, 2u, (!gw_valid(p, 1u) || p < 0x1000u) ? 1u : 0u);
}
static int win_isbad_code(CpuState *c) {
    uint32_t p = arg(c, 0);
    return win_ret(c, 1u, (!gw_valid(p, 1u) || p < 0x1000u) ? 1u : 0u);
}
static int win_tls_alloc(CpuState *c) {
    for (uint32_t i = 0u; i < 64u; i++) {
        if (!g_tls_used[i]) { g_tls_used[i] = 1; g_tls[i] = 0; return win_ret_noargs(c, i); }
    }
    return win_ret_noargs(c, 0xFFFFFFFFu);
}
static int win_tls_free(CpuState *c) {
    uint32_t i = arg(c, 0);
    if (i < 64u) { g_tls_used[i] = 0; g_tls[i] = 0; }
    return win_ret(c, 1u, 1u);
}
static int win_tls_get(CpuState *c) {
    uint32_t i = arg(c, 0);
    return win_ret(c, 1u, i < 64u ? g_tls[i] : 0u);
}
static int win_tls_set(CpuState *c) {
    uint32_t i = arg(c, 0), v = arg(c, 1);
    if (i < 64u) { g_tls[i] = v; gw32(TEB_DEFAULT_ADDR + 0xE10u + i * 4u, v); }
    return win_ret(c, 2u, 1u);
}
static int win_interlocked_inc(CpuState *c) {
    uint32_t p = arg(c, 0); uint32_t v = gr32(p) + 1u; gw32(p, v); return win_ret(c, 1u, v);
}
static int win_interlocked_dec(CpuState *c) {
    uint32_t p = arg(c, 0); uint32_t v = gr32(p) - 1u; gw32(p, v); return win_ret(c, 1u, v);
}
static int win_interlocked_xchg(CpuState *c) {
    uint32_t p = arg(c, 0), nv = arg(c, 1), old = gr32(p); gw32(p, nv); return win_ret(c, 2u, old);
}
static int win_interlocked_cmpxchg(CpuState *c) {
    uint32_t p = arg(c, 0), exch = arg(c, 1), comp = arg(c, 2), old = gr32(p);
    if (old == comp) gw32(p, exch);
    return win_ret(c, 3u, old);
}
static int win_create_thread(CpuState *c) {
    uint32_t start = arg(c, 2), param = arg(c, 3), tid_ptr = arg(c, 5);
    uint32_t h = 0x00020003u;
    if (tid_ptr) gw32(tid_ptr, h);
    log_append("CreateThread start=0x%08X param=0x%08X\n", start, param);
    return win_ret(c, 6u, h);
}
static int win_get_exit_code_thread(CpuState *c) {
    uint32_t p = arg(c, 1);
    if (p) gw32(p, 0u);
    return win_ret(c, 2u, 1u);
}

static int win_get_tick_count(CpuState *c) {
    return win_ret_noargs(c, (uint32_t)now_ms());
}
static int win_time_get_time(CpuState *c) {
    return win_ret_noargs(c, (uint32_t)now_ms());
}
static int win_qpc_freq(CpuState *c) {
    uint32_t p = arg(c, 0);
    if (p) gw64(p, 1000000ULL);
    return win_ret(c, 1u, 1u);
}
static int win_qpc(CpuState *c) {
    uint32_t p = arg(c, 0);
    if (p) gw64(p, (uint64_t)(now_ms() * 1000.0) + 1ULL);
    return win_ret(c, 1u, 1u);
}
static int win_system_time_as_filetime(CpuState *c) {
    uint32_t p = arg(c, 0);
    if (p) gw64(p, filetime_now());
    return win_ret(c, 1u, 0u);
}
static int win_system_time(CpuState *c) {
    write_system_time(arg(c, 0));
    return win_ret(c, 1u, 0u);
}
static int win_system_time_to_filetime(CpuState *c) {
    uint32_t p = arg(c, 1);
    if (p) gw64(p, filetime_now());
    return win_ret(c, 2u, 1u);
}
static int win_filetime_to_localfiletime(CpuState *c) {
    uint32_t src = arg(c, 0), dst = arg(c, 1);
    if (dst) gw64(dst, gr64(src));
    return win_ret(c, 2u, 1u);
}
static int win_filetime_to_systemtime(CpuState *c) {
    write_system_time(arg(c, 1));
    return win_ret(c, 2u, 1u);
}
static int win_compare_filetime(CpuState *c) {
    uint64_t a = gr64(arg(c, 0)), b = gr64(arg(c, 1));
    int32_t r = a < b ? -1 : (a > b ? 1 : 0);
    return win_ret(c, 2u, (uint32_t)r);
}
static int win_timezone(CpuState *c) {
    gzero(arg(c, 0), 172u);
    return win_ret(c, 1u, 0u);
}

static int win_startup_info_a(CpuState *c) {
    uint32_t p = arg(c, 0);
    gzero(p, 68u); gw32(p, 68u);
    return win_ret(c, 1u, 0u);
}
static int win_startup_info_w(CpuState *c) {
    uint32_t p = arg(c, 0);
    gzero(p, 68u); gw32(p, 68u);
    return win_ret(c, 1u, 0u);
}
static int win_cmdline_a(CpuState *c) { return win_ret_noargs(c, WIN32_CMD_A); }
static int win_cmdline_w(CpuState *c) { return win_ret_noargs(c, WIN32_CMD_W); }
static int win_env_a(CpuState *c) { return win_ret_noargs(c, WIN32_ENV_A); }
static int win_env_w(CpuState *c) { return win_ret_noargs(c, WIN32_ENV_W); }
static int win_std_handle(CpuState *c) {
    int32_t n = (int32_t)arg(c, 0);
    uint32_t r = n == -10 ? 0x10u : (n == -11 ? 0x11u : (n == -12 ? 0x12u : 0xFFFFFFFFu));
    return win_ret(c, 1u, r);
}
static int win_set_handle_count(CpuState *c) { return win_ret(c, 1u, arg(c, 0)); }
static int win_console_mode(CpuState *c) {
    uint32_t p = arg(c, 1);
    if (p) gw32(p, 0u);
    return win_ret(c, 2u, 1u);
}
static int win_write_console_a(CpuState *c) {
    uint32_t buf = arg(c, 1), n = arg(c, 2), written = arg(c, 3);
    char s[256]; size_t cap = n < sizeof(s) - 1u ? n : sizeof(s) - 1u;
    for (size_t i = 0u; i < cap; i++) s[i] = (char)gr8(buf + (uint32_t)i);
    s[cap] = '\0';
    log_append("Console: %s\n", s);
    if (written) gw32(written, n);
    return win_ret(c, 5u, 1u);
}
static int win_write_console_w(CpuState *c) {
    uint32_t buf = arg(c, 1), n = arg(c, 2), written = arg(c, 3);
    char s[256]; size_t cap = n < sizeof(s) - 1u ? n : sizeof(s) - 1u;
    for (size_t i = 0u; i < cap; i++) s[i] = (char)gr16(buf + (uint32_t)i * 2u);
    s[cap] = '\0';
    log_append("Console: %s\n", s);
    if (written) gw32(written, n);
    return win_ret(c, 5u, 1u);
}
static int win_output_debug_string(CpuState *c) {
    char s[256]; guest_cstr(arg(c, 0), s, sizeof(s));
    log_append("Debug: %s\n", s);
    return win_ret(c, 1u, 0u);
}
static int win_exit_process(CpuState *c) {
    c->gpr[REG_EAX] = arg(c, 0);
    c->eip = HOST_RETURN_ADDR;
    return 1;
}
static int win_terminate_process(CpuState *c) {
    c->gpr[REG_EAX] = arg(c, 1);
    c->eip = HOST_RETURN_ADDR;
    return 1;
}

static const char *find_case(const char *haystack, const char *needle) {
    size_t n = strlen(needle);
    if (n == 0u) return haystack;
    for (const char *p = haystack; *p; p++) {
        if (strncasecmp(p, needle, n) == 0) return p;
    }
    return NULL;
}

static const char *module_base_name(const char *name) {
    const char *base = name;
    for (const char *p = name; *p; p++) if (*p == '\\' || *p == '/') base = p + 1;
    return base;
}
static uint32_t module_handle_for(const char *name, int create) {
    if (!name || !*name) return g_image_base;
    const char *base = module_base_name(name);
    for (int i = 0; i < WIN32_MAX_MODULES; i++) {
        if (g_modules[i][0] && strcasecmp(g_modules[i], base) == 0) {
            return g_next_module_handle + (uint32_t)i * 0x10000u;
        }
    }
    if (!create) return 0u;
    for (int i = 0; i < WIN32_MAX_MODULES; i++) {
        if (!g_modules[i][0]) {
            snprintf(g_modules[i], sizeof(g_modules[i]), "%s", base);
            return g_next_module_handle + (uint32_t)i * 0x10000u;
        }
    }
    return 0u;
}
static const char *module_name_for_handle(uint32_t handle) {
    for (int i = 0; i < WIN32_MAX_MODULES; i++) {
        if (g_modules[i][0] && handle == g_next_module_handle + (uint32_t)i * 0x10000u) {
            return g_modules[i];
        }
    }
    return "kernel32.dll";
}
static int win_get_module_handle_a(CpuState *c) {
    uint32_t p = arg(c, 0); char name[256];
    if (!p) return win_ret(c, 1u, g_image_base);
    guest_cstr(p, name, sizeof(name));
    return win_ret(c, 1u, module_handle_for(name, 0));
}
static int win_get_module_handle_w(CpuState *c) {
    uint32_t p = arg(c, 0); char name[256];
    if (!p) return win_ret(c, 1u, g_image_base);
    guest_wstr(p, name, sizeof(name));
    return win_ret(c, 1u, module_handle_for(name, 0));
}
static int win_load_library_a(CpuState *c) {
    char name[256]; guest_cstr(arg(c, 0), name, sizeof(name));
    return win_ret(c, 1u, module_handle_for(name, 1));
}
static int win_load_library_w(CpuState *c) {
    char name[256]; guest_wstr(arg(c, 0), name, sizeof(name));
    return win_ret(c, 1u, module_handle_for(name, 1));
}
static int win_get_proc_address(CpuState *c) {
    uint32_t hmod = arg(c, 0), p = arg(c, 1);
    char proc[128];
    if (p < 0x10000u) snprintf(proc, sizeof(proc), "#%u", p);
    else guest_cstr(p, proc, sizeof(proc));
    const char *dll = module_name_for_handle(hmod);
    uint32_t thunk = tmnf_win32_register_import(dll, proc);
    log_append("import resolved (GetProcAddress): %s!%s -> thunk 0x%08X\n", dll, proc, thunk);
    return win_ret(c, 2u, thunk);
}
static int win_get_module_filename_a(CpuState *c) {
    uint32_t buf = arg(c, 1), cap = arg(c, 2);
    const char *path = "C:\\TrackMania\\TmForever.exe";
    guest_write_cstr(buf, path, cap);
    uint32_t n = (uint32_t)strlen(path);
    return win_ret(c, 3u, n < cap ? n : cap);
}
static int win_get_module_filename_w(CpuState *c) {
    uint32_t buf = arg(c, 1), cap = arg(c, 2);
    const char *path = "C:\\TrackMania\\TmForever.exe";
    guest_write_wstr(buf, path, cap);
    uint32_t n = (uint32_t)strlen(path);
    return win_ret(c, 3u, n < cap ? n : cap);
}
static int win_get_cp_info(CpuState *c) {
    uint32_t p = arg(c, 1);
    gzero(p, 20u); gw32(p, 1u); gw8(p + 4u, '?');
    return win_ret(c, 2u, 1u);
}
static int win_locale_info_a(CpuState *c) {
    uint32_t buf = arg(c, 2), cap = arg(c, 3);
    const char *val = "en-US";
    if (cap == 0u) return win_ret(c, 4u, (uint32_t)strlen(val) + 1u);
    guest_write_cstr(buf, val, cap);
    return win_ret(c, 4u, (uint32_t)strlen(val) + 1u);
}
static int win_locale_info_w(CpuState *c) {
    uint32_t buf = arg(c, 2), cap = arg(c, 3);
    const char *val = "en-US";
    if (cap == 0u) return win_ret(c, 4u, (uint32_t)strlen(val) + 1u);
    guest_write_wstr(buf, val, cap);
    return win_ret(c, 4u, (uint32_t)strlen(val) + 1u);
}
static int win_mb_to_wc(CpuState *c) {
    uint32_t src = arg(c, 2), cb = (uint32_t)(int32_t)arg(c, 3), dst = arg(c, 4), cch = (uint32_t)(int32_t)arg(c, 5);
    char s[512]; size_t n = 0u;
    if ((int32_t)cb == -1) { guest_cstr(src, s, sizeof(s)); n = strlen(s) + 1u; }
    else { n = cb < sizeof(s) ? cb : sizeof(s) - 1u; for (size_t i = 0u; i < n; i++) s[i] = (char)gr8(src + (uint32_t)i); s[n] = 0; }
    if (cch == 0u) return win_ret(c, 6u, (uint32_t)n);
    uint32_t m = n < cch ? (uint32_t)n : cch;
    for (uint32_t i = 0u; i < m; i++) gw16(dst + i * 2u, (uint16_t)(uint8_t)s[i]);
    return win_ret(c, 6u, m);
}
static int win_wc_to_mb(CpuState *c) {
    uint32_t src = arg(c, 2), cch = (uint32_t)(int32_t)arg(c, 3), dst = arg(c, 4), cb = (uint32_t)(int32_t)arg(c, 5);
    char s[512]; size_t n = 0u;
    if ((int32_t)cch == -1) { guest_wstr(src, s, sizeof(s)); n = strlen(s) + 1u; }
    else { n = cch < sizeof(s) ? cch : sizeof(s) - 1u; for (size_t i = 0u; i < n; i++) s[i] = (char)(gr16(src + (uint32_t)i * 2u) & 0xFFu); s[n] = 0; }
    if (cb == 0u) return win_ret(c, 8u, (uint32_t)n);
    uint32_t m = n < cb ? (uint32_t)n : cb;
    for (uint32_t i = 0u; i < m; i++) gw8(dst + i, (uint8_t)s[i]);
    return win_ret(c, 8u, m);
}
static int win_lstrcmp_w(CpuState *c) {
    char a[256], b[256]; guest_wstr(arg(c, 0), a, sizeof(a)); guest_wstr(arg(c, 1), b, sizeof(b));
    int r = strcmp(a, b);
    return win_ret(c, 2u, (uint32_t)(r < 0 ? -1 : (r > 0 ? 1 : 0)));
}
static int win_get_current_directory_w(CpuState *c) {
    uint32_t buf = arg(c, 0), cap = arg(c, 1);
    const char *path = "C:\\TrackMania";
    guest_write_wstr(buf, path, cap);
    return win_ret(c, 2u, (uint32_t)strlen(path));
}

static void resolve_game_path(const char *winpath, char *out, size_t out_cap) {
    char norm[512];
    size_t n = 0u;
    if (winpath) {
        for (size_t i = 0u; winpath[i] && n < sizeof(norm) - 1u; i++) {
            char ch = winpath[i];
            if (ch == '\\') ch = '/';
            norm[n++] = ch;
        }
    }
    norm[n] = '\0';
    const char *rel = norm;
    const char *game_prefix = find_case(norm, "TrackMania Nations Forever/");
    if (game_prefix) rel = game_prefix + strlen("TrackMania Nations Forever/");
    const char *folder_markers[] = {
        "Config/", "Packs/", "GameData/", "Skins/", "Videos/", NULL
    };
    for (int i = 0; folder_markers[i]; i++) {
        const char *p = find_case(norm, folder_markers[i]);
        if (p) { rel = p; break; }
    }
    if (rel == norm && (norm[0] == '/' || (isalpha((unsigned char)norm[0]) && norm[1] == ':'))) {
        const char *base = module_base_name(norm);
        rel = base;
    }
    if (g_game_root[0]) {
        snprintf(out, out_cap, "%s/%s", g_game_root, rel);
    } else {
        snprintf(out, out_cap, "%s", rel);
    }
}

static uint32_t file_open_handle(const char *winpath, uint32_t access, uint32_t creation) {
    char path[1024]; resolve_game_path(winpath, path, sizeof(path));
    int writable = (access & 0x40000000u) != 0u;
    const char *mode = "rb";
    if (writable) mode = (creation == 2u) ? "wb+" : ((creation == 4u) ? "a+b" : "rb+");
    FILE *fp = fopen(path, mode);
    if (!fp && writable && creation != 3u) fp = fopen(path, "wb+");
    if (!fp) return 0xFFFFFFFFu;
    for (int i = 0; i < WIN32_MAX_FILES; i++) {
        if (!g_files[i]) {
            g_files[i] = fp;
            log_append("file open: %s (%s)\n", path, mode);
            return 0x100u + (uint32_t)i;
        }
    }
    fclose(fp);
    return 0xFFFFFFFFu;
}
static FILE *file_for_handle(uint32_t h) {
    if (h < 0x100u) return NULL;
    uint32_t i = h - 0x100u;
    return i < WIN32_MAX_FILES ? g_files[i] : NULL;
}
static int win_create_file_a(CpuState *c) {
    char name[512]; guest_cstr(arg(c, 0), name, sizeof(name));
    uint32_t h = file_open_handle(name, arg(c, 1), arg(c, 4));
    return win_ret(c, 7u, h);
}
static int win_create_file_w(CpuState *c) {
    char name[512]; guest_wstr(arg(c, 0), name, sizeof(name));
    uint32_t h = file_open_handle(name, arg(c, 1), arg(c, 4));
    return win_ret(c, 7u, h);
}
static int win_read_file(CpuState *c) {
    FILE *fp = file_for_handle(arg(c, 0));
    uint32_t buf = arg(c, 1), n = arg(c, 2), read_ptr = arg(c, 3);
    if (!fp) return win_ret(c, 5u, 0u);
    uint8_t tmp[4096]; uint32_t total = 0u; uint32_t want = n < sizeof(tmp) ? n : sizeof(tmp);
    size_t got = fread(tmp, 1u, want, fp);
    if (got > 0u && gw_valid(buf, (uint32_t)got)) {
        memcpy(g_tmnf_guest_base + buf, tmp, got);
        total = (uint32_t)got;
    }
    if (read_ptr) gw32(read_ptr, total);
    return win_ret(c, 5u, 1u);
}
static int win_write_file(CpuState *c) {
    FILE *fp = file_for_handle(arg(c, 0));
    uint32_t buf = arg(c, 1), n = arg(c, 2), wrote_ptr = arg(c, 3);
    if (!fp) return win_ret(c, 5u, 0u);
    uint32_t total = 0u;
    for (uint32_t i = 0u; i < n; i++) {
        uint8_t b = gr8(buf + i);
        if (fwrite(&b, 1u, 1u, fp) == 1u) total++; else break;
    }
    if (wrote_ptr) gw32(wrote_ptr, total);
    return win_ret(c, 5u, 1u);
}
static int win_set_file_pointer(CpuState *c) {
    FILE *fp = file_for_handle(arg(c, 0)); int32_t dist = (int32_t)arg(c, 1);
    uint32_t high = arg(c, 3);
    if (!fp) return win_ret(c, 4u, 0xFFFFFFFFu);
    int whence = SEEK_SET;
    if (high == 1u) whence = SEEK_CUR;
    else if (high == 2u) whence = SEEK_END;
    fseek(fp, dist, whence);
    long pos = ftell(fp);
    return win_ret(c, 4u, (uint32_t)(pos < 0 ? 0 : pos));
}
static int win_get_file_size(CpuState *c) {
    FILE *fp = file_for_handle(arg(c, 0)); uint32_t high = arg(c, 1);
    if (!fp) return win_ret(c, 2u, 0xFFFFFFFFu);
    long cur = ftell(fp); fseek(fp, 0, SEEK_END); long end = ftell(fp); fseek(fp, cur, SEEK_SET);
    if (high) gw32(high, 0u);
    return win_ret(c, 2u, (uint32_t)(end < 0 ? 0 : end));
}
static int win_set_end_of_file(CpuState *c) {
    FILE *fp = file_for_handle(arg(c, 0));
    if (fp) { fflush(fp); }
    return win_ret(c, 1u, 1u);
}
static int win_close_handle(CpuState *c) {
    uint32_t h = arg(c, 0);
    FILE *fp = file_for_handle(h);
    if (fp) { fclose(fp); g_files[h - 0x100u] = NULL; }
    return win_ret(c, 1u, 1u);
}
static int win_get_file_attributes_w(CpuState *c) {
    char name[512]; guest_wstr(arg(c, 0), name, sizeof(name));
    char path[1024]; resolve_game_path(name, path, sizeof(path));
    struct stat st;
    uint32_t r = 0xFFFFFFFFu;
    if (stat(path, &st) == 0) r = S_ISDIR(st.st_mode) ? 0x10u : 0x80u;
    return win_ret(c, 1u, r);
}
static int win_get_file_attributes_a(CpuState *c) {
    char name[512]; guest_cstr(arg(c, 0), name, sizeof(name));
    char path[1024]; resolve_game_path(name, path, sizeof(path));
    struct stat st;
    uint32_t r = 0xFFFFFFFFu;
    if (stat(path, &st) == 0) r = S_ISDIR(st.st_mode) ? 0x10u : 0x80u;
    return win_ret(c, 1u, r);
}
static int win_create_directory_w(CpuState *c) {
    char name[512]; guest_wstr(arg(c, 0), name, sizeof(name));
    char path[1024]; resolve_game_path(name, path, sizeof(path));
    mkdir(path, 0755);
    return win_ret(c, 2u, 1u);
}
static int win_delete_file_w(CpuState *c) {
    char name[512]; guest_wstr(arg(c, 0), name, sizeof(name));
    char path[1024]; resolve_game_path(name, path, sizeof(path));
    return win_ret(c, 1u, remove(path) == 0 ? 1u : 0u);
}
static int win_get_file_time(CpuState *c) {
    uint32_t p = arg(c, 1);
    if (p) { gw64(p, 0u); gw64(p + 8u, 0u); gw64(p + 16u, 0u); }
    return win_ret(c, 4u, 1u);
}
static int win_set_file_time(CpuState *c) { return win_ret(c, 4u, 1u); }

static int win_register_class(CpuState *c) {
    uint32_t p = arg(c, 0);
    uint32_t wndproc = gr32(p + 8u);
    uint32_t nameptr = gr32(p + 40u);
    char name[128];
    if (nameptr > 0xFFFFu) guest_wstr(nameptr, name, sizeof(name));
    else snprintf(name, sizeof(name), "#%u", nameptr);
    log_append("USER32 RegisterClassW(\"%s\", wndProc=0x%08X)\n", name, wndproc);
    return win_ret(c, 1u, 0xC001u);
}
static int win_create_window(CpuState *c) {
    uint32_t cls = arg(c, 1), title = arg(c, 2);
    char clsname[128], t[256];
    if (cls > 0xFFFFu) guest_wstr(cls, clsname, sizeof(clsname)); else snprintf(clsname, sizeof(clsname), "#%u", cls);
    if (title) guest_wstr(title, t, sizeof(t)); else t[0] = '\0';
    log_append("USER32 CreateWindowW(\"%s\", \"%s\")\n", clsname, t);
    return win_ret(c, 12u, g_main_hwnd);
}
static int win_get_window_rect(CpuState *c) {
    uint32_t p = arg(c, 1);
    if (p) { gw32(p, 0u); gw32(p + 4u, 0u); gw32(p + 8u, 800u); gw32(p + 12u, 600u); }
    return win_ret(c, 2u, 1u);
}
static int win_get_client_rect(CpuState *c) {
    uint32_t p = arg(c, 1);
    if (p) { gw32(p, 0u); gw32(p + 4u, 0u); gw32(p + 8u, 800u); gw32(p + 12u, 600u); }
    return win_ret(c, 2u, 1u);
}
static int win_peek_message_w(CpuState *c) {
    return win_ret(c, 5u, 0u);
}
static int win_post_quit(CpuState *c) {
    g_quit_posted = 1;
    return win_ret(c, 1u, 0u);
}
static int win_message_box_w(CpuState *c) {
    char text[256], caption[128];
    guest_wstr(arg(c, 1), text, sizeof(text));
    guest_wstr(arg(c, 2), caption, sizeof(caption));
    log_append("MessageBoxW(\"%s\", \"%s\")\n", caption, text);
    return win_ret(c, 4u, 1u);
}
static int win_message_box_a(CpuState *c) {
    char text[256], caption[128];
    guest_cstr(arg(c, 1), text, sizeof(text));
    guest_cstr(arg(c, 2), caption, sizeof(caption));
    log_append("MessageBoxA(\"%s\", \"%s\")\n", caption, text);
    return win_ret(c, 4u, 1u);
}
static int win_get_system_metrics(CpuState *c) {
    uint32_t idx = arg(c, 0);
    uint32_t r = idx == 0u ? 800u : (idx == 1u ? 600u : 0u);
    return win_ret(c, 1u, r);
}

static int win_direct3d_create9(CpuState *c) {
    uint32_t sdk = arg(c, 0);
    uint32_t obj = tmnf_d3d9_direct3d_create9(sdk);
    log_append("d3d9.dll!Direct3DCreate9(sdk=0x%08X) -> object 0x%08X\n", sdk, obj);
    return win_ret(c, 1u, obj);
}

#define K_SIMPLE(name, nargs, ret) { "kernel32.dll", name, nargs, ret, NULL }
#define K_FN(name, nargs, fn) { "kernel32.dll", name, nargs, 0u, fn }
#define U_SIMPLE(name, nargs, ret) { "user32.dll", name, nargs, ret, NULL }
#define U_FN(name, nargs, fn) { "user32.dll", name, nargs, 0u, fn }
#define A_SIMPLE(name, nargs, ret) { "advapi32.dll", name, nargs, ret, NULL }
#define W_SIMPLE(name, nargs, ret) { "winmm.dll", name, nargs, ret, NULL }
#define W_FN(name, nargs, fn) { "winmm.dll", name, nargs, 0u, fn }

static const Win32Def g_defs[] = {
    K_SIMPLE("GetCurrentProcess", 0, 0xFFFFFFFFu),
    K_SIMPLE("GetCurrentProcessId", 0, 1000u),
    K_SIMPLE("GetCurrentThread", 0, 0xFFFFFFFEu),
    K_SIMPLE("GetCurrentThreadId", 0, 1004u),
    K_FN("GetLastError", 0, win_last_error),
    K_FN("SetLastError", 1, win_set_last_error),
    K_SIMPLE("IsDebuggerPresent", 0, 0u),
    K_SIMPLE("DisableThreadLibraryCalls", 1, 1u),
    K_FN("IsProcessorFeaturePresent", 1, win_processor_feature),
    K_FN("GetVersion", 0, win_version),
    K_FN("GetVersionExA", 1, win_version_ex_a),
    K_FN("GetVersionExW", 1, win_version_ex_w),
    K_FN("GetSystemInfo", 1, win_system_info),
    K_FN("GlobalMemoryStatus", 1, win_global_memory_status),
    K_FN("GlobalMemoryStatusEx", 1, win_global_memory_status_ex),
    K_SIMPLE("GetProcessHeap", 0, 0x00010001u),
    K_SIMPLE("HeapCreate", 3, 0x00010001u),
    K_SIMPLE("HeapDestroy", 1, 1u),
    K_FN("HeapAlloc", 3, win_heap_alloc),
    K_FN("HeapReAlloc", 4, win_heap_realloc),
    K_FN("HeapFree", 3, win_heap_free),
    K_FN("HeapSize", 3, win_heap_size),
    K_FN("VirtualAlloc", 4, win_virtual_alloc),
    K_FN("VirtualFree", 3, win_virtual_free),
    K_FN("GlobalAlloc", 2, win_global_alloc),
    K_FN("GlobalLock", 1, win_global_lock),
    K_SIMPLE("GlobalUnlock", 1, 1u),
    K_FN("GlobalFree", 1, win_global_free),
    K_FN("LocalAlloc", 2, win_local_alloc),
    K_FN("LocalFree", 1, win_local_free),
    K_FN("IsBadReadPtr", 2, win_isbad),
    K_FN("IsBadWritePtr", 2, win_isbad),
    K_FN("IsBadCodePtr", 1, win_isbad_code),
    K_FN("TlsAlloc", 0, win_tls_alloc),
    K_FN("TlsFree", 1, win_tls_free),
    K_FN("TlsGetValue", 1, win_tls_get),
    K_FN("TlsSetValue", 2, win_tls_set),
    K_SIMPLE("InitializeCriticalSection", 1, 0u),
    K_SIMPLE("InitializeCriticalSectionAndSpinCount", 2, 1u),
    K_SIMPLE("DeleteCriticalSection", 1, 0u),
    K_SIMPLE("EnterCriticalSection", 1, 0u),
    K_SIMPLE("LeaveCriticalSection", 1, 0u),
    K_FN("InterlockedIncrement", 1, win_interlocked_inc),
    K_FN("InterlockedDecrement", 1, win_interlocked_dec),
    K_FN("InterlockedExchange", 2, win_interlocked_xchg),
    K_FN("InterlockedCompareExchange", 3, win_interlocked_cmpxchg),
    K_SIMPLE("CreateEventA", 4, 0x00020001u),
    K_SIMPLE("CreateEventW", 4, 0x00020001u),
    K_SIMPLE("SetEvent", 1, 1u),
    K_SIMPLE("ResetEvent", 1, 1u),
    K_SIMPLE("CreateMutexA", 3, 0x00020002u),
    K_SIMPLE("CreateMutexW", 3, 0x00020002u),
    K_SIMPLE("WaitForSingleObject", 2, 0u),
    K_SIMPLE("WaitForSingleObjectEx", 3, 0u),
    K_SIMPLE("Sleep", 1, 0u),
    K_SIMPLE("SleepEx", 2, 0u),
    K_FN("CreateThread", 6, win_create_thread),
    K_SIMPLE("ResumeThread", 1, 1u),
    K_SIMPLE("SuspendThread", 1, 0u),
    K_SIMPLE("TerminateThread", 2, 1u),
    K_FN("GetExitCodeThread", 2, win_get_exit_code_thread),
    K_SIMPLE("GetThreadPriority", 1, 0u),
    K_SIMPLE("SetThreadPriority", 2, 1u),
    K_SIMPLE("GetPriorityClass", 1, 0x20u),
    K_SIMPLE("SetPriorityClass", 2, 1u),
    K_SIMPLE("SetThreadAffinityMask", 2, 1u),
    K_FN("GetTickCount", 0, win_get_tick_count),
    K_FN("QueryPerformanceFrequency", 1, win_qpc_freq),
    K_FN("QueryPerformanceCounter", 1, win_qpc),
    K_FN("GetSystemTimeAsFileTime", 1, win_system_time_as_filetime),
    K_FN("GetSystemTime", 1, win_system_time),
    K_FN("GetLocalTime", 1, win_system_time),
    K_FN("SystemTimeToFileTime", 2, win_system_time_to_filetime),
    K_FN("FileTimeToLocalFileTime", 2, win_filetime_to_localfiletime),
    K_FN("FileTimeToSystemTime", 2, win_filetime_to_systemtime),
    K_FN("CompareFileTime", 2, win_compare_filetime),
    K_FN("GetTimeZoneInformation", 1, win_timezone),
    K_FN("GetStartupInfoA", 1, win_startup_info_a),
    K_FN("GetStartupInfoW", 1, win_startup_info_w),
    K_FN("GetCommandLineA", 0, win_cmdline_a),
    K_FN("GetCommandLineW", 0, win_cmdline_w),
    K_FN("GetEnvironmentStrings", 0, win_env_a),
    K_FN("GetEnvironmentStringsA", 0, win_env_a),
    K_FN("GetEnvironmentStringsW", 0, win_env_w),
    K_SIMPLE("FreeEnvironmentStringsA", 1, 1u),
    K_SIMPLE("FreeEnvironmentStringsW", 1, 1u),
    K_SIMPLE("SetEnvironmentVariableA", 2, 1u),
    K_FN("GetStdHandle", 1, win_std_handle),
    K_SIMPLE("SetStdHandle", 2, 1u),
    K_SIMPLE("GetFileType", 1, 2u),
    K_FN("SetHandleCount", 1, win_set_handle_count),
    K_SIMPLE("GetConsoleCP", 0, 1252u),
    K_SIMPLE("GetConsoleOutputCP", 0, 1252u),
    K_FN("GetConsoleMode", 2, win_console_mode),
    K_SIMPLE("AllocConsole", 0, 1u),
    K_SIMPLE("FreeConsole", 0, 1u),
    K_FN("WriteConsoleA", 5, win_write_console_a),
    K_FN("WriteConsoleW", 5, win_write_console_w),
    K_SIMPLE("ReadConsoleW", 5, 0u),
    K_FN("OutputDebugStringA", 1, win_output_debug_string),
    K_FN("OutputDebugStringW", 1, win_output_debug_string),
    K_FN("ExitProcess", 1, win_exit_process),
    K_FN("TerminateProcess", 2, win_terminate_process),
    K_SIMPLE("SetUnhandledExceptionFilter", 1, 0u),
    K_SIMPLE("UnhandledExceptionFilter", 1, 1u),
    K_FN("GetModuleHandleA", 1, win_get_module_handle_a),
    K_FN("GetModuleHandleW", 1, win_get_module_handle_w),
    K_FN("LoadLibraryA", 1, win_load_library_a),
    K_FN("LoadLibraryW", 1, win_load_library_w),
    K_SIMPLE("FreeLibrary", 1, 1u),
    K_FN("GetProcAddress", 2, win_get_proc_address),
    K_FN("GetModuleFileNameA", 3, win_get_module_filename_a),
    K_FN("GetModuleFileNameW", 3, win_get_module_filename_w),
    K_SIMPLE("GetACP", 0, 1252u),
    K_SIMPLE("GetOEMCP", 0, 437u),
    K_SIMPLE("IsValidCodePage", 1, 1u),
    K_SIMPLE("IsValidLocale", 2, 1u),
    K_SIMPLE("GetUserDefaultLCID", 0, 0x0409u),
    K_SIMPLE("GetSystemDefaultLangID", 0, 0x0409u),
    K_SIMPLE("EnumSystemLocalesA", 2, 1u),
    K_FN("GetCPInfo", 2, win_get_cp_info),
    K_FN("GetLocaleInfoA", 4, win_locale_info_a),
    K_FN("GetLocaleInfoW", 4, win_locale_info_w),
    K_FN("MultiByteToWideChar", 6, win_mb_to_wc),
    K_FN("WideCharToMultiByte", 8, win_wc_to_mb),
    K_FN("lstrcmpW", 2, win_lstrcmp_w),
    K_FN("GetCurrentDirectoryW", 2, win_get_current_directory_w),
    K_FN("CreateFileA", 7, win_create_file_a),
    K_FN("CreateFileW", 7, win_create_file_w),
    K_FN("ReadFile", 5, win_read_file),
    K_FN("WriteFile", 5, win_write_file),
    K_FN("SetFilePointer", 4, win_set_file_pointer),
    K_FN("GetFileSize", 2, win_get_file_size),
    K_FN("SetEndOfFile", 1, win_set_end_of_file),
    K_SIMPLE("FlushFileBuffers", 1, 1u),
    K_SIMPLE("CancelIo", 1, 1u),
    K_FN("GetFileTime", 4, win_get_file_time),
    K_FN("SetFileTime", 4, win_set_file_time),
    K_FN("CloseHandle", 1, win_close_handle),
    K_FN("GetFileAttributesW", 1, win_get_file_attributes_w),
    K_FN("GetFileAttributesA", 1, win_get_file_attributes_a),
    K_SIMPLE("SetFileAttributesA", 2, 1u),
    K_SIMPLE("SetFileAttributesW", 2, 1u),
    K_FN("CreateDirectoryW", 2, win_create_directory_w),
    K_FN("DeleteFileW", 1, win_delete_file_w),
    K_SIMPLE("DeleteFileA", 1, 1u),
    K_SIMPLE("FindClose", 1, 1u),
    K_SIMPLE("GetDriveTypeW", 1, 3u),
    A_SIMPLE("RegOpenKeyExA", 5, 2u),
    A_SIMPLE("RegOpenKeyExW", 5, 2u),
    A_SIMPLE("RegOpenKeyA", 3, 2u),
    A_SIMPLE("RegQueryValueExA", 6, 2u),
    A_SIMPLE("RegQueryValueExW", 6, 2u),
    A_SIMPLE("RegSetValueExA", 6, 0u),
    A_SIMPLE("RegSetValueExW", 6, 0u),
    A_SIMPLE("RegCloseKey", 1, 0u),
    W_FN("timeGetTime", 0, win_time_get_time),
    U_FN("GetSystemMetrics", 1, win_get_system_metrics),
    U_FN("RegisterClassExW", 1, win_register_class),
    U_SIMPLE("UnregisterClassW", 2, 1u),
    U_FN("CreateWindowExW", 12, win_create_window),
    U_SIMPLE("ShowWindow", 2, 1u),
    U_SIMPLE("UpdateWindow", 1, 1u),
    U_SIMPLE("SetWindowPos", 7, 1u),
    U_SIMPLE("SetWindowTextW", 2, 1u),
    U_FN("GetWindowRect", 2, win_get_window_rect),
    U_FN("GetClientRect", 2, win_get_client_rect),
    U_SIMPLE("ClientToScreen", 2, 1u),
    U_SIMPLE("GetDesktopWindow", 0, 0x00010010u),
    U_SIMPLE("GetFocus", 0, WIN32_MAIN_HWND),
    U_SIMPLE("SetFocus", 1, WIN32_MAIN_HWND),
    U_SIMPLE("SetForegroundWindow", 1, 1u),
    U_SIMPLE("BringWindowToTop", 1, 1u),
    U_SIMPLE("IsIconic", 1, 0u),
    U_SIMPLE("GetDC", 1, 0x00200001u),
    U_SIMPLE("ReleaseDC", 2, 1u),
    U_SIMPLE("ShowCursor", 1, 0u),
    U_SIMPLE("SetCursorPos", 2, 1u),
    U_SIMPLE("GetCursor", 0, 0x00300001u),
    U_SIMPLE("LoadCursorW", 2, 0x00300001u),
    U_SIMPLE("LoadIconW", 2, 0x00300002u),
    U_SIMPLE("LoadImageW", 6, 0x00300003u),
    U_SIMPLE("LoadAcceleratorsW", 2, 0u),
    U_SIMPLE("GetIconInfo", 2, 0u),
    U_SIMPLE("SetTimer", 4, 1u),
    U_SIMPLE("KillTimer", 2, 1u),
    U_SIMPLE("GetWindowLongW", 2, 0u),
    U_SIMPLE("SetWindowLongW", 3, 0u),
    U_FN("PeekMessageW", 5, win_peek_message_w),
    U_SIMPLE("PeekMessageA", 5, 0u),
    U_SIMPLE("GetMessageA", 4, 0u),
    U_SIMPLE("GetMessageW", 4, 0u),
    U_SIMPLE("TranslateMessage", 1, 0u),
    U_SIMPLE("TranslateAcceleratorW", 3, 0u),
    U_SIMPLE("DispatchMessageW", 1, 0u),
    U_SIMPLE("DispatchMessageA", 1, 0u),
    U_SIMPLE("SendMessageW", 4, 0u),
    U_SIMPLE("DefWindowProcW", 4, 0u),
    U_FN("PostQuitMessage", 1, win_post_quit),
    U_SIMPLE("PostThreadMessageA", 4, 1u),
    U_SIMPLE("MsgWaitForMultipleObjects", 5, 0u),
    U_SIMPLE("GetAsyncKeyState", 1, 0u),
    U_SIMPLE("CharUpperW", 1, 0u),
    U_FN("MessageBoxW", 4, win_message_box_w),
    U_FN("MessageBoxA", 4, win_message_box_a),
    U_SIMPLE("DialogBoxParamW", 5, 1u),
    U_SIMPLE("EndDialog", 2, 1u),
    U_SIMPLE("GetDlgItem", 2, 0u),
    U_SIMPLE("EnableWindow", 2, 1u),
    U_SIMPLE("FindWindowExW", 4, 0u),
    U_SIMPLE("GetProcessWindowStation", 0, 0x00400001u),
    U_SIMPLE("GetUserObjectInformationW", 5, 0u),
    U_SIMPLE("OpenClipboard", 1, 0u),
    U_SIMPLE("CloseClipboard", 0, 1u),
    U_SIMPLE("EmptyClipboard", 0, 1u),
    U_SIMPLE("GetClipboardData", 1, 0u),
    U_SIMPLE("SetClipboardData", 2, 0u),
    U_SIMPLE("IsClipboardFormatAvailable", 1, 0u),
    { "d3d9.dll", "Direct3DCreate9", 1, 0u, win_direct3d_create9 },
    { "d3d9.dll", "D3DPERF_SetOptions", 1, 0u, NULL },
    { NULL, NULL, 0, 0, NULL }
};

static const Win32Def *find_def(const char *dll, const char *name) {
    for (int i = 0; g_defs[i].name; i++) {
        if (strcasecmp(g_defs[i].dll, dll) == 0 && strcmp(g_defs[i].name, name) == 0) {
            return &g_defs[i];
        }
    }
    return NULL;
}

void tmnf_win32_reset(const char *game_root) {
    memset(g_imports, 0, sizeof(g_imports));
    g_import_count = 0;
    g_implemented_imports = 0;
    g_call_count = 0;
    g_missing_calls = 0;
    memset(g_last20, 0, sizeof(g_last20));
    g_last20_count = 0; g_last20_next = 0;
    g_last_error = 0;
    memset(g_tls_used, 0, sizeof(g_tls_used));
    memset(g_tls, 0, sizeof(g_tls));
    g_heap_next = WIN32_HEAP_START;
    for (int i = 0; i < WIN32_MAX_FILES; i++) {
        if (g_files[i]) { fclose(g_files[i]); g_files[i] = NULL; }
    }
    memset(g_modules, 0, sizeof(g_modules));
    snprintf(g_modules[0], sizeof(g_modules[0]), "kernel32.dll");
    snprintf(g_modules[1], sizeof(g_modules[1]), "user32.dll");
    snprintf(g_modules[2], sizeof(g_modules[2]), "advapi32.dll");
    snprintf(g_modules[3], sizeof(g_modules[3]), "winmm.dll");
    snprintf(g_modules[4], sizeof(g_modules[4]), "d3d9.dll");
    snprintf(g_modules[5], sizeof(g_modules[5]), "d3dx9_30.dll");
    g_next_module_handle = 0x70000000u;
    g_main_hwnd = WIN32_MAIN_HWND;
    g_quit_posted = 0;
    g_perf_base_us = (uint64_t)(now_ms() * 1000.0);
    g_game_root[0] = '\0';
    if (game_root) snprintf(g_game_root, sizeof(g_game_root), "%s", game_root);
    g_image_base = 0x00400000u;
    if (g_tmnf_guest_base) {
        guest_write_cstr(WIN32_CMD_A, "C:\\TrackMania\\TmForever.exe", 256u);
        guest_write_wstr(WIN32_CMD_W, "C:\\TrackMania\\TmForever.exe", 256u);
        gw8(WIN32_ENV_A, 0u); gw8(WIN32_ENV_A + 1u, 0u);
        gw16(WIN32_ENV_W, 0u); gw16(WIN32_ENV_W + 2u, 0u);
    }
}

void tmnf_win32_set_image_base(uint32_t image_base) {
    g_image_base = image_base ? image_base : 0x00400000u;
}

void tmnf_win32_set_log(char *buf, size_t cap) {
    g_log = buf;
    g_log_cap = cap;
    g_log_len = 0u;
    if (buf && cap > 0u) {
        buf[cap - 1u] = '\0';
        g_log_len = strlen(buf);
    }
}

uint32_t tmnf_win32_register_import(const char *dll, const char *name) {
    if (!dll || !name) return 0u;
    for (int i = 0; i < g_import_count; i++) {
        if (strcasecmp(g_imports[i].dll, dll) == 0 && strcmp(g_imports[i].name, name) == 0) {
            return g_imports[i].thunk_addr;
        }
    }
    if (g_import_count >= WIN32_MAX_IMPORTS) return 0u;
    int id = g_import_count++;
    Win32Import *imp = &g_imports[id];
    snprintf(imp->dll, sizeof(imp->dll), "%s", dll);
    snprintf(imp->name, sizeof(imp->name), "%s", name);
    imp->thunk_addr = THUNK_BASE_ADDR + (uint32_t)id * THUNK_STRIDE;
    imp->def = find_def(dll, name);
    if (imp->def) g_implemented_imports++;
    return imp->thunk_addr;
}

void tmnf_win32_get_stats(TmnfWin32Stats *out) {
    if (!out) return;
    out->imports = g_import_count;
    out->implemented_imports = g_implemented_imports;
    out->calls = g_call_count;
    out->missing_calls = g_missing_calls;
}

void tmnf_win32_log_line(const char *line) {
    if (line) log_append("%s", line);
}

static void remember_call(const char *line) {
    snprintf(g_last20[g_last20_next], sizeof(g_last20[0]), "%s", line);
    g_last20_next = (g_last20_next + 1) % 20;
    if (g_last20_count < 20) g_last20_count++;
}

static void log_args(CpuState *c, uint32_t nargs, char *buf, size_t cap) {
    size_t used = 0u;
    buf[0] = '\0';
    uint32_t show = nargs < 8u ? nargs : 8u;
    for (uint32_t i = 0u; i < show; i++) {
        int n = snprintf(buf + used, cap - used, "%s0x%08X", i ? "," : "", gr32(c->gpr[REG_ESP] + 4u + i * 4u));
        if (n < 0 || (size_t)n >= cap - used) break;
        used += (size_t)n;
    }
}

int tmnf_win32_thunk(void *context, void *cpu_ptr, uint32_t thunk_id) {
    (void)context;
    CpuState *c = (CpuState *)cpu_ptr;
    if (thunk_id >= (uint32_t)g_import_count) {
        log_append("missing Win32 thunk #%u (not registered)\n", thunk_id);
        c->stop_reason = STOP_UNIMPL;
        return 0;
    }
    Win32Import *imp = &g_imports[thunk_id];
    g_call_count++;
    char argbuf[160];
    log_args(c, imp->def ? imp->def->nargs : 8u, argbuf, sizeof(argbuf));
    char line[256];
    snprintf(line, sizeof(line), "#%d %s!%s args=(%s) eax=0x%08X", g_call_count, imp->dll, imp->name, argbuf, c->gpr[REG_EAX]);
    remember_call(line);
    log_append("Win32 call %s\n", line);

    if (!imp->def) {
        g_missing_calls++;
        log_append("missing Win32 call: %s!%s args=(%s) eax=0x%08X\n", imp->dll, imp->name, argbuf, c->gpr[REG_EAX]);
        log_append("last 20 calls:\n");
        int start = g_last20_count < 20 ? 0 : g_last20_next;
        for (int i = 0; i < g_last20_count; i++) {
            log_append("  %s\n", g_last20[(start + i) % 20]);
        }
        c->stop_reason = STOP_UNIMPL;
        return 0;
    }
    if (imp->def->fn) {
        int r = imp->def->fn(c);
        return r;
    }
    return win_ret(c, imp->def->nargs, imp->def->ret);
}
