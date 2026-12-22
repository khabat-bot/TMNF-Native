#include "TMNFCore.h"
#include "tmnf_guest.h"
#include "x86_core.h"
#include "x86_mem.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* Plain C entry points implemented in x86_core.c (no WebAssembly exports). */
void x86_init(uint32_t mem_limit);
uint32_t x86_run(uint32_t max_steps);

#define TMNF_SELF_TEST_CODE_ADDR  0x00401000u
#define TMNF_SELF_TEST_STACK_TOP  0x003FF000u
#define TMNF_SELF_TEST_MEMORY     (32u * 1024u * 1024u)
#define TMNF_PE_TEST_LOAD_BASE    0x00500000u

uint8_t *g_tmnf_guest_base = NULL;
uint32_t g_tmnf_guest_size = 0u;

static TmnfCoreCallbacks g_callbacks;
static uint8_t *g_test_memory = NULL;
static uint32_t g_test_memory_size = 0u;
static char g_pe_log[2048];
static TmnfPeSelfTestResult g_pe_result;

static uint8_t *ensure_test_memory(void) {
    if (!g_test_memory) {
        g_test_memory = (uint8_t *)calloc(1u, TMNF_SELF_TEST_MEMORY);
        if (g_test_memory) g_test_memory_size = TMNF_SELF_TEST_MEMORY;
    }
    return g_test_memory;
}

static int self_test_hle(void *context, void *cpu_ptr, uint8_t id) {
    int *hle_calls = (int *)context;
    CpuState *c = (CpuState *)cpu_ptr;
    if (id != 0x80u) return 0;
    *hle_calls += 1;
    c->gpr[REG_EDX] = 0x5A5A5A5Au;
    return 1;
}

typedef struct {
    int called;
    uint32_t number;
    uint32_t eax;
    uint32_t ebx;
    uint32_t ecx;
    uint32_t edx;
    uint32_t esp;
    uint32_t return_eip;
} PeThunkEvent;

static int pe_self_test_thunk(void *context, void *cpu_ptr, uint32_t thunk_id) {
    PeThunkEvent *ev = (PeThunkEvent *)context;
    CpuState *c = (CpuState *)cpu_ptr;
    ev->called = 1;
    ev->number = thunk_id;
    ev->eax = c->gpr[REG_EAX];
    ev->ebx = c->gpr[REG_EBX];
    ev->ecx = c->gpr[REG_ECX];
    ev->edx = c->gpr[REG_EDX];
    ev->esp = c->gpr[REG_ESP];
    ev->return_eip = mem_r32(c, c->gpr[REG_ESP]);
    return 1;
}

/* Hand-assembled x86-32 blob: 32 bytes.
 * 00401000  B8 03 00 00 00       mov eax, 3
 * 00401005  BB 04 00 00 00       mov ebx, 4
 * 0040100A  01 D8                add eax, ebx
 * 0040100C  83 F8 07             cmp eax, 7
 * 0040100F  74 06                je  00401017
 * 00401011  B9 AD 0B 00 00       mov ecx, 0x0BAD   ; failure path
 * 00401016  F4                   hlt
 * 00401017  B9 0D 60 00 00       mov ecx, 0x600D   ; success path
 * 0040101C  0F 3F 80             HLE stub (host callback id 0x80)
 * 0040101F  F4                   hlt
 */
static const uint8_t kSelfTestBlob[] = {
    0xB8, 0x03, 0x00, 0x00, 0x00,
    0xBB, 0x04, 0x00, 0x00, 0x00,
    0x01, 0xD8,
    0x83, 0xF8, 0x07,
    0x74, 0x06,
    0xB9, 0xAD, 0x0B, 0x00, 0x00,
    0xF4,
    0xB9, 0x0D, 0x60, 0x00, 0x00,
    0x0F, 0x3F, 0x80,
    0xF4
};

/* Plain C implementations of the x87 helper calls that were JS imports. */
double js_sin(double x) { return sin(x); }
double js_cos(double x) { return cos(x); }
double js_tan(double x) { return tan(x); }
double js_atan2(double y, double x) { return atan2(y, x); }
double js_pow(double b, double e) { return pow(b, e); }
double js_log2(double x) { return log2(x); }
double js_fmod(double x, double y) { return fmod(x, y); }

double js_now(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0.0;
    return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1000000.0;
}

int tmnf_core_dispatch_hle(void *cpu, uint8_t id) {
    if (!g_callbacks.hle) return 0;
    return g_callbacks.hle(g_callbacks.context, cpu, id);
}

int tmnf_core_dispatch_thunk(void *cpu, uint32_t thunk_id) {
    if (!g_callbacks.thunk) return 0;
    return g_callbacks.thunk(g_callbacks.context, cpu, thunk_id);
}

int js_dispatch_thunk(void) {
    if (!g_tmnf_guest_base) return 0;
    CpuState *c = (CpuState *)(g_tmnf_guest_base + CPU_STATE_ADDR);
    return tmnf_core_dispatch_thunk(c, c->thunk_id);
}

void tmnf_core_set_callbacks(const TmnfCoreCallbacks *callbacks) {
    if (callbacks) {
        g_callbacks = *callbacks;
    } else {
        memset(&g_callbacks, 0, sizeof(g_callbacks));
    }
}

int tmnf_core_init(uint8_t *memory, uint32_t size) {
    if (!memory || size < TMNF_SELF_TEST_CODE_ADDR + 0x10000u) return 0;
    g_tmnf_guest_base = memory;
    g_tmnf_guest_size = size;
    x86_init(size);
    return 1;
}

const TmnfSelfTestResult *tmnf_self_test_run(void) {
    static TmnfSelfTestResult result;
    memset(&result, 0, sizeof(result));
    result.code_bytes = (uint32_t)sizeof(kSelfTestBlob);

    uint8_t *memory = ensure_test_memory();
    uint32_t memory_size = g_test_memory_size;
    if (!memory) return &result;
    memset(memory, 0, memory_size);

    if (!tmnf_core_init(memory, memory_size)) return &result;

    const uint32_t code_addr = TMNF_SELF_TEST_CODE_ADDR;
    const uint32_t code_len = (uint32_t)sizeof(kSelfTestBlob);
    if (code_addr + code_len > memory_size) return &result;
    memcpy(memory + code_addr, kSelfTestBlob, code_len);

    int hle_calls = 0;
    TmnfCoreCallbacks callbacks;
    memset(&callbacks, 0, sizeof(callbacks));
    callbacks.context = &hle_calls;
    callbacks.hle = self_test_hle;
    tmnf_core_set_callbacks(&callbacks);

    CpuState *c = (CpuState *)(memory + CPU_STATE_ADDR);
    c->gpr[REG_ESP] = TMNF_SELF_TEST_STACK_TOP;
    c->gpr[REG_EBP] = TMNF_SELF_TEST_STACK_TOP;
    c->eip = code_addr;

    uint32_t stop = x86_run(64u);
    result.hle_called = hle_calls;
    result.stop_reason = stop;
    result.final_eax = c->gpr[REG_EAX];
    result.final_ebx = c->gpr[REG_EBX];
    result.final_ecx = c->gpr[REG_ECX];
    result.final_edx = c->gpr[REG_EDX];
    result.final_eip = c->eip;
    result.final_eflags = c->eflags;
    result.instructions = c->insn_count;
    result.memory_bytes = memory_size;

    result.passed = (
        stop == STOP_HLT &&
        hle_calls == 1 &&
        c->gpr[REG_EAX] == 7u &&
        c->gpr[REG_EBX] == 4u &&
        c->gpr[REG_ECX] == 0x600Du &&
        c->gpr[REG_EDX] == 0x5A5A5A5Au &&
        c->insn_count == 8u
    ) ? 1 : 0;

    tmnf_core_set_callbacks(NULL);
    return &result;
}

const char *tmnf_pe_last_log(void) {
    return g_pe_log;
}

const TmnfPeSelfTestResult *tmnf_pe_self_test_run(void) {
    memset(&g_pe_result, 0, sizeof(g_pe_result));
    g_pe_log[0] = 0;

    uint8_t *memory = ensure_test_memory();
    uint32_t memory_size = g_test_memory_size;
    if (!memory) {
        snprintf(g_pe_log, sizeof(g_pe_log), "PE self-test FAIL: no guest memory\n");
        return &g_pe_result;
    }

    uint8_t pe[0x800];
    uint32_t pe_size = 0u;
    if (!tmnf_pe_build_test_image(pe, (uint32_t)sizeof(pe), &pe_size) || pe_size == 0u) {
        snprintf(g_pe_log, sizeof(g_pe_log), "PE self-test FAIL: could not build synthetic PE\n");
        return &g_pe_result;
    }
    g_pe_result.pe_bytes = pe_size;

    memset(memory, 0, memory_size);
    if (!tmnf_core_init(memory, memory_size)) {
        snprintf(g_pe_log, sizeof(g_pe_log), "PE self-test FAIL: core init failed\n");
        return &g_pe_result;
    }

    TmnfPeInfo info;
    if (!tmnf_pe_load(memory, memory_size, pe, pe_size, TMNF_PE_TEST_LOAD_BASE,
                      &info, g_pe_log, sizeof(g_pe_log))) {
        g_pe_result.preferred_base = info.preferred_base;
        g_pe_result.pe_bytes = pe_size;
        return &g_pe_result;
    }
    g_pe_result.loaded = 1;
    g_pe_result.preferred_base = info.preferred_base;
    g_pe_result.image_base = info.image_base;
    g_pe_result.entry_point = info.entry_point;
    g_pe_result.section_count = info.section_count;
    g_pe_result.relocations_applied = info.relocations_applied;

    PeThunkEvent event;
    memset(&event, 0, sizeof(event));
    TmnfCoreCallbacks callbacks;
    memset(&callbacks, 0, sizeof(callbacks));
    callbacks.context = &event;
    callbacks.thunk = pe_self_test_thunk;
    tmnf_core_set_callbacks(&callbacks);

    CpuState *c = (CpuState *)(memory + CPU_STATE_ADDR);
    c->gpr[REG_ESP] = TMNF_SELF_TEST_STACK_TOP;
    c->gpr[REG_EBP] = TMNF_SELF_TEST_STACK_TOP;
    c->eip = info.entry_point;

    uint32_t stop = x86_run(256u);
    tmnf_core_set_callbacks(NULL);

    g_pe_result.hle_called = event.called;
    g_pe_result.entry_reached = event.called;
    g_pe_result.hle_number = event.number;
    g_pe_result.call_eax = event.eax;
    g_pe_result.call_ebx = event.ebx;
    g_pe_result.call_ecx = event.ecx;
    g_pe_result.call_edx = event.edx;
    g_pe_result.call_return_eip = event.return_eip;
    g_pe_result.stop_reason = stop;
    g_pe_result.final_eip = c->eip;
    g_pe_result.instructions = c->insn_count;

    if (event.called) {
        size_t used = strlen(g_pe_log);
        snprintf(g_pe_log + used, sizeof(g_pe_log) - used,
                 "HLE call #%u (unimplemented): eax=0x%08X ebx=0x%08X ecx=0x%08X edx=0x%08X return=0x%08X esp=0x%08X\n",
                 event.number, event.eax, event.ebx, event.ecx, event.edx,
                 event.return_eip, event.esp);
    } else if (stop == STOP_UNIMPL || stop == STOP_INT3) {
        size_t used = strlen(g_pe_log);
        snprintf(g_pe_log + used, sizeof(g_pe_log) - used,
                 "HLE call #%u (unimplemented) stopped cleanly: stop=%u eip=0x%08X eax=0x%08X\n",
                 0u, stop, c->eip, c->gpr[REG_EAX]);
    }

    int valid = (
        info.ok &&
        event.called &&
        event.number == 0u &&
        stop == STOP_YIELD &&
        event.eax == 0x1111u &&
        event.ebx == 0x2222u &&
        event.ecx == 0x3333u &&
        event.edx == 0x4444u &&
        c->insn_count == 5u
    ) ? 1 : 0;

    uint8_t bad[0x60];
    memset(bad, 0, sizeof(bad));
    bad[0] = 'M';
    bad[1] = 'Z';
    bad[0x3C] = 0x40u;
    memcpy(bad + 0x40, "NOPE", 4u);

    TmnfPeInfo bad_info;
    int bad_ok = tmnf_pe_load(memory, memory_size, bad, (uint32_t)sizeof(bad), 0u,
                              &bad_info, g_pe_log, sizeof(g_pe_log));
    int refused = (!bad_ok && bad_info.refused) ? 1 : 0;
    g_pe_result.refused_bad_pe = refused;
    g_pe_result.passed = (valid && refused) ? 1 : 0;

    size_t used = strlen(g_pe_log);
    snprintf(g_pe_log + used, sizeof(g_pe_log) - used,
             "PE self-test %s: loaded=%d entry=%s HLE=#%u args=(0x%08X,0x%08X,0x%08X,0x%08X) stop=%u instructions=%llu\n",
             g_pe_result.passed ? "PASS" : "FAIL",
             g_pe_result.loaded,
             g_pe_result.entry_reached ? "reached" : "not reached",
             g_pe_result.hle_number,
             g_pe_result.call_eax, g_pe_result.call_ebx,
             g_pe_result.call_ecx, g_pe_result.call_edx,
             g_pe_result.stop_reason,
             (unsigned long long)g_pe_result.instructions);
    used = strlen(g_pe_log);
    snprintf(g_pe_log + used, sizeof(g_pe_log) - used,
             "Bad PE refused: %s\n",
             refused ? "yes (missing PE\\0\\0 signature logged above)" : "NO");
    return &g_pe_result;
}
