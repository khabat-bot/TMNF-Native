#include "TMNFCore.h"
#include "tmnf_guest.h"
#include "x86_core.h"
#include "x86_mem.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* Plain C entry points implemented in x86_core.c (no WebAssembly exports). */
void x86_init(uint32_t mem_limit);
uint32_t x86_run(uint32_t max_steps);

#define TMNF_SELF_TEST_CODE_ADDR  0x00401000u
#define TMNF_SELF_TEST_STACK_TOP  0x003FF000u
#define TMNF_SELF_TEST_MEMORY     (32u * 1024u * 1024u)

uint8_t *g_tmnf_guest_base = NULL;
uint32_t g_tmnf_guest_size = 0u;

static TmnfCoreCallbacks g_callbacks;

static int self_test_hle(void *context, void *cpu_ptr, uint8_t id) {
    int *hle_calls = (int *)context;
    CpuState *c = (CpuState *)cpu_ptr;
    if (id != 0x80u) return 0;
    *hle_calls += 1;
    c->gpr[REG_EDX] = 0x5A5A5A5Au;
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
    static uint8_t *memory = NULL;
    static uint32_t memory_size = 0u;

    memset(&result, 0, sizeof(result));
    result.code_bytes = (uint32_t)sizeof(kSelfTestBlob);

    if (!memory) {
        memory = (uint8_t *)calloc(1u, TMNF_SELF_TEST_MEMORY);
        if (!memory) return &result;
        memory_size = TMNF_SELF_TEST_MEMORY;
    } else {
        memset(memory, 0, memory_size);
    }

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
