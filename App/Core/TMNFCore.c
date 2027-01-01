#include "TMNFCore.h"
#include "TMNFD3D9.h"
#include "TMNFD3DX.h"
#include "TMNFDInput8.h"
#include "TMNFMetalRenderer.h"
#include "TMNFWin32.h"
#include "../Audio/TMNFAudio.h"
#include "tmnf_guest.h"
#include "x86_core.h"
#include "x86_jit_arm64.h"
#include "x86_mem.h"

#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* Plain C entry points implemented in x86_core.c (no WebAssembly exports). */
void x86_init(uint32_t mem_limit);
uint32_t x86_run(uint32_t max_steps);

#define TMNF_SELF_TEST_CODE_ADDR  0x00401000u
#define TMNF_SELF_TEST_STACK_TOP  0x003FF000u
#define TMNF_SELF_TEST_MEMORY     (512u * 1024u * 1024u)
#define TMNF_PE_TEST_LOAD_BASE    0x00500000u

uint8_t *g_tmnf_guest_base = NULL;
uint32_t g_tmnf_guest_size = 0u;
uint32_t g_tmnf_image_base = 0x00400000u;

static TmnfCoreCallbacks g_callbacks;
static uint8_t *g_test_memory = NULL;
static uint32_t g_test_memory_size = 0u;
static char g_pe_log[2048];
static TmnfPeSelfTestResult g_pe_result;
/* 0.16.34: 2 MB so a long frame's diagnostics still fit after the startup log
 * and the skin-scan trace (1 MB was close to full on the phone).
 * 0.16.47: 4 MB so the per-60-frame diagnostics outlast gameplay audio logs. */
static char g_startup_log[4u * 1024u * 1024u];
static TmnfStartupResult g_startup_result;
static int g_frame_stop_requested = 0;
static uint64_t g_guest_call_max_insns = 50000000ULL;
static double g_guest_call_timeout_s = 2.0;

/* 0.16.71: suspendable guest callbacks. The launcher's dialog handlers run a
 * nested modal message loop inside DispatchMessageW. When the loop has no
 * message to pump, the callback is parked and control returns to the app's
 * frame loop; a later frame step resumes it. Without this the nested callback
 * spun until its instruction/time budget ran out and its C++ dialog object was
 * left on an abandoned stack frame. */
#define TMNF_CALL_STACK_MAX 16
typedef struct {
    CpuState state;
    uint32_t seh;
    int waiting;
} TmnfSuspendedCall;
static TmnfSuspendedCall g_suspended_calls[TMNF_CALL_STACK_MAX];
static int g_suspended_call_count = 0;
static TmnfSuspendedCall g_unwind_chain[TMNF_CALL_STACK_MAX];
static int g_unwind_chain_count = 0;
static int g_guest_call_suspending = 0;
static int g_guest_call_yield_request = 0;
static int g_guest_call_yieldable_depth = 0;
static int g_guest_call_blocking_depth = 0;

/* 0.16.5: frame runner state. The CPU state stays in guest memory at
 * CPU_STATE_ADDR; the runner resumes it at the frame boundary until the next
 * Present, the per-frame budget, Stop, or a fault. */
static int g_frame_ready = 0;
static int g_frame_running = 0;
static int g_frame_faulted = 0;
static volatile int g_frame_abort = 0;
static uint32_t g_frame_image_base = 0u;
static uint32_t g_frame_image_size = 0u;
static uint64_t g_frame_frames = 0u;
static uint64_t g_frame_start_insn = 0u;
static uint32_t g_frame_last_result = TMNF_FRAME_RESULT_STOPPED;
static uint32_t g_frame_last_stop = 0u;
static uint32_t g_frame_last_eip = 0u;
static double g_run_start_seconds = 0.0;
static int (*g_frame_thunk_fn)(void *, void *, uint32_t) = NULL;
static double core_now_seconds(void);
/* 0.16.47: per-frame timing breakdown for the 60-frame diagnostics. `guest_us`
 * is the time inside tmnf_game_frame_step (guest execution, HLE, Win32 thunks
 * and D3D9 Present); `outside_us` is the rest of the frame (Swift log drain,
 * display link scheduling and other app work between frame steps). D3D9 HLE
 * time includes Present; draw_us is the vertex conversion subset. */
typedef struct {
    uint64_t present_us;
    uint64_t pace_us;
    uint64_t metal_us;
    uint64_t hle_us;
    uint64_t draw_us;
    uint64_t thunk_us;
    uint64_t view_us;
    uint64_t guest_us;
} FrameLogTotals;

typedef struct {
    uint64_t frame_us;
    uint64_t guest_us;
    uint64_t outside_us;
    uint64_t present_us;
    uint64_t pace_us;
    uint64_t metal_us;
    uint64_t hle_us;
    uint64_t draw_us;
    uint64_t thunk_us;
    uint64_t view_us;
    uint64_t insns;
    uint64_t calls;
    unsigned jit_pct;
    uint32_t eip;
    /* 0.16.48: guest eips sampled once per 100k-instruction batch during the
     * slowest frame, so the next log names the loop behind long frames. */
    uint32_t hot_eip[3];
    uint32_t hot_n[3];
} FrameLogSlowest;

/* 0.16.48: 2-way set-associative sample table (128 sets) for the current
 * frame's batch-boundary eips. */
#define FRAME_SAMPLE_SETS 128u
typedef struct {
    uint32_t eip;
    uint32_t count;
} FrameSampleSlot;
static FrameSampleSlot g_frame_samples[FRAME_SAMPLE_SETS * 2u];

static void frame_samples_reset(void) {
    memset(g_frame_samples, 0, sizeof(g_frame_samples));
}

static void frame_sample_eip(uint32_t eip) {
    if (eip == 0u) return;
    uint32_t set = ((eip >> 2) * 2654435761u) >> 25;
    FrameSampleSlot *a = &g_frame_samples[(set & (FRAME_SAMPLE_SETS - 1u)) * 2u];
    FrameSampleSlot *b = a + 1u;
    if (a->eip == eip) {
        if (a->count != 0xFFFFFFFFu) a->count++;
        return;
    }
    if (b->eip == eip) {
        if (b->count != 0xFFFFFFFFu) b->count++;
        return;
    }
    if (a->count == 0u) { a->eip = eip; a->count = 1u; return; }
    if (b->count == 0u) { b->eip = eip; b->count = 1u; return; }
    FrameSampleSlot *victim = (a->count <= b->count) ? a : b;
    victim->eip = eip;
    victim->count = 1u;
}

static void frame_samples_top3(FrameLogSlowest *s) {
    for (int k = 0; k < 3; k++) {
        int best = -1;
        for (unsigned i = 0; i < FRAME_SAMPLE_SETS * 2u; i++) {
            if (g_frame_samples[i].count == 0u) continue;
            if (best < 0 || g_frame_samples[i].count > g_frame_samples[best].count) best = (int)i;
        }
        if (best < 0) break;
        s->hot_eip[k] = g_frame_samples[best].eip;
        s->hot_n[k] = g_frame_samples[best].count;
        g_frame_samples[best].count = 0u;
    }
}

/* 0.16.53: eip samples over a whole 60-frame log window (one per 100k
 * instruction batch), separate from the single slowest frame's table above.
 * The 0.16.52 log showed map loading burning billions of guest instructions
 * in frames that were each too short to report "frame running long"; this
 * table names the eips that dominate any busy window in the 60-frame log. */
static FrameSampleSlot g_prof_samples[FRAME_SAMPLE_SETS * 2u];

static void prof_samples_reset(void) {
    memset(g_prof_samples, 0, sizeof(g_prof_samples));
}

static void prof_sample_eip(uint32_t eip) {
    if (eip == 0u) return;
    uint32_t set = ((eip >> 2) * 2654435761u) >> 25;
    FrameSampleSlot *a = &g_prof_samples[(set & (FRAME_SAMPLE_SETS - 1u)) * 2u];
    FrameSampleSlot *b = a + 1u;
    if (a->eip == eip) {
        if (a->count != 0xFFFFFFFFu) a->count++;
        return;
    }
    if (b->eip == eip) {
        if (b->count != 0xFFFFFFFFu) b->count++;
        return;
    }
    if (a->count == 0u) { a->eip = eip; a->count = 1u; return; }
    if (b->count == 0u) { b->eip = eip; b->count = 1u; return; }
    FrameSampleSlot *victim = (a->count <= b->count) ? a : b;
    victim->eip = eip;
    victim->count = 1u;
}

static void prof_samples_report(char *out, size_t cap, int max_n) {
    if (!out || cap == 0u) return;
    out[0] = '\0';
    size_t used = 0u;
    for (int k = 0; k < max_n; k++) {
        int best = -1;
        for (unsigned i = 0; i < FRAME_SAMPLE_SETS * 2u; i++) {
            if (g_prof_samples[i].count == 0u) continue;
            if (best < 0 || g_prof_samples[i].count > g_prof_samples[best].count) best = (int)i;
        }
        if (best < 0) break;
        int n = snprintf(out + used, used < cap ? cap - used : 0u, "%s0x%08X:%u",
                         k ? "," : "", g_prof_samples[best].eip, g_prof_samples[best].count);
        if (n < 0) break;
        used += (size_t)n;
        g_prof_samples[best].count = 0u;
        if (used + 1u >= cap) break;
    }
    if (used == 0u) snprintf(out, cap, "none");
}

static uint32_t g_frame_log_d9_forms[256];
/* 0.16.54: last PrecalcLighting_Spot HLE counters reported, for the window
 * deltas of the frame log. */
static uint32_t g_frame_log_pls[6];
/* 0.16.56: leaf fast-HLE and BlowfishCBC_Read counter baselines. */
static uint32_t g_frame_log_leaf[6];
static uint32_t g_frame_log_bcbc[5];
/* 0.16.58: fid/leaf getter and zlib inflate counter baselines. */
static uint32_t g_frame_log_fid[8];
static uint32_t g_frame_log_zlib[6];

static void frame_log_d9_forms(char *out, size_t cap, int max_n) {
    if (!out || cap == 0u) return;
    out[0] = '\0';
    uint32_t cur[256], delta[256];
    x86_x87_d9_profile_snapshot(cur);
    for (int i = 0; i < 256; i++) {
        delta[i] = cur[i] - g_frame_log_d9_forms[i];
        g_frame_log_d9_forms[i] = cur[i];
    }
    size_t used = 0u;
    for (int k = 0; k < max_n; k++) {
        int best = -1;
        uint32_t bestv = 0u;
        for (int i = 0; i < 256; i++) {
            if (delta[i] > bestv) { bestv = delta[i]; best = i; }
        }
        if (best < 0) break;
        int n = snprintf(out + used, used < cap ? cap - used : 0u, "%s0x%02X:%u",
                         k ? "," : "", (unsigned)best, (unsigned)bestv);
        if (n < 0) break;
        used += (size_t)n;
        delta[best] = 0u;
        if (used + 1u >= cap) break;
    }
    if (used == 0u) snprintf(out, cap, "none");
}

/* 0.16.45: per-60-frame performance counters for the frame log. */
static uint64_t g_guest_us_total = 0u;
static uint64_t g_thunk_us_total = 0u;
static double g_frame_log_seconds = 0.0;
static uint64_t g_frame_log_insns = 0u;
static uint64_t g_frame_log_jit_insns = 0u;
static uint64_t g_frame_log_win32_calls = 0u;
static uint64_t g_frame_log_jit_blocks = 0u;
static uint64_t g_frame_log_jit_compiled = 0u;
static uint64_t g_frame_log_jit_flushes = 0u;
static uint64_t g_frame_log_jit_unsup = 0u;
static uint64_t g_frame_log_jit_inval = 0u;
static uint64_t g_frame_log_jit_budget = 0u;
static uint64_t g_frame_log_interp_ops[X86_INTERP_OP_PROFILE_SIZE];
static FrameLogTotals g_frame_log_totals;
static FrameLogTotals g_pf_totals;
static double g_frame_last_present_s = 0.0;
static uint64_t g_pf_insns = 0u;
static uint64_t g_pf_jit_insns = 0u;
static uint64_t g_pf_win32_calls = 0u;
/* 0.16.49: audio churn counters (source start/stop, backend connects and
 * engine restarts) per diagnostic window. */
static uint64_t g_audio_diag_starts = 0u;
static uint64_t g_audio_diag_stops = 0u;
static uint32_t g_audio_diag_connects = 0u;
static uint32_t g_audio_diag_restarts = 0u;
static FrameLogSlowest g_frame_max_sample;

static uint64_t frame_log_delta(uint64_t now, uint64_t before) {
    return now >= before ? now - before : 0u;
}

static void frame_log_read_totals(FrameLogTotals *out) {
    if (!out) return;
    out->present_us = tmnf_d3d9_present_us_total();
    out->pace_us = tmnf_d3d9_pace_us_total();
    out->metal_us = tmnf_metal_render_us_total();
    out->hle_us = tmnf_d3d9_hle_us_total();
    out->draw_us = tmnf_d3d9_draw_us_total();
    out->thunk_us = g_thunk_us_total;
    out->view_us = tmnf_metal_view_present_us_total();
    out->guest_us = g_guest_us_total;
}

static void frame_log_profile_reset(const CpuState *c) {
    TmnfJitArm64Stats js;
    memset(&js, 0, sizeof(js));
    x86_jit_arm64_get_stats(&js);
    TmnfWin32Stats ws;
    memset(&ws, 0, sizeof(ws));
    tmnf_win32_get_stats(&ws);
    double now_s = core_now_seconds();
    g_frame_log_seconds = now_s;
    g_frame_last_present_s = now_s;
    g_frame_log_insns = c ? c->insn_count : 0u;
    g_frame_log_jit_insns = js.guest_instructions;
    g_frame_log_win32_calls = ws.calls;
    g_frame_log_jit_blocks = js.blocks_executed;
    g_frame_log_jit_compiled = js.blocks_compiled;
    g_frame_log_jit_flushes = js.cache_flushes;
    g_frame_log_jit_unsup = js.exit_unsupported;
    g_frame_log_jit_inval = js.exit_invalidate;
    g_frame_log_jit_budget = js.exit_budget;
    frame_log_read_totals(&g_frame_log_totals);
    g_pf_totals = g_frame_log_totals;
    g_pf_insns = g_frame_log_insns;
    g_pf_jit_insns = g_frame_log_jit_insns;
    g_pf_win32_calls = (uint64_t)(uint32_t)ws.calls;
    tmnf_audio_get_diag(&g_audio_diag_starts, &g_audio_diag_stops,
                        &g_audio_diag_connects, &g_audio_diag_restarts);
    memset(&g_frame_max_sample, 0, sizeof(g_frame_max_sample));
    frame_samples_reset();
    prof_samples_reset();
    x86_interp_op_profile_snapshot(g_frame_log_interp_ops);
    x86_x87_d9_profile_snapshot(g_frame_log_d9_forms);
    x86_hle_plspot_stats(g_frame_log_pls);
    x86_hle_leaf_stats(g_frame_log_leaf);
    x86_hle_bcbc_stats(g_frame_log_bcbc);
    x86_hle_fid_stats(g_frame_log_fid);
    x86_hle_zlib_stats(g_frame_log_zlib);
}

static void frame_runner_reset_state(void);
static void frame_runner_mark_ready(uint32_t image_base, uint32_t image_size, const CpuState *c);
static void frame_report_reset(const CpuState *c);
static void prof_samples_reset(void);

void tmnf_core_request_frame_stop(void) { g_frame_stop_requested = 1; }
void tmnf_core_clear_frame_stop(void) { g_frame_stop_requested = 0; }
int tmnf_core_frame_stop_requested(void) { return g_frame_stop_requested; }

static double core_now_seconds(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0.0;
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1000000000.0;
}

uint64_t tmnf_core_elapsed_ms(void) {
    if (g_run_start_seconds <= 0.0) return 0u;
    double now = core_now_seconds();
    if (now <= g_run_start_seconds) return 0u;
    return (uint64_t)((now - g_run_start_seconds) * 1000.0);
}

static uint8_t *ensure_test_memory(void) {
    if (!g_test_memory) {
        /* 0.16.33: the browser port gives the guest 1 GB and the phone log
         * showed frame 0 already spending 223 MB of the guest heap on the
         * skin/resource scan. Use a 512 MB guest (479 MB heap window); fall
         * back to 256 MB if the device cannot allocate it. */
        const uint32_t sizes[5] = {
            TMNF_SELF_TEST_MEMORY,
            256u * 1024u * 1024u,
            128u * 1024u * 1024u,
            64u * 1024u * 1024u,
            32u * 1024u * 1024u
        };
        for (int i = 0; i < 5; i++) {
            uint8_t *p = (uint8_t *)calloc(1u, sizes[i]);
            if (p) {
                g_test_memory = p;
                g_test_memory_size = sizes[i];
                break;
            }
        }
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

/* Little-endian guest dword read that never touches CpuState (so the fault
 * report cannot overwrite the fault it is reporting). */
static int startup_guest_read32(uint32_t addr, uint32_t *out) {
    if (!out || !g_tmnf_guest_base || addr < 0x1000u || addr > g_tmnf_guest_size) return 0;
    if (g_tmnf_guest_size - addr < 4u) return 0;
    const uint8_t *p = g_tmnf_guest_base + addr;
    *out = (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
    return 1;
}

int tmnf_core_dispatch_hle(void *cpu, uint8_t id) {
    CpuState *c = (CpuState *)cpu;
    if (tmnf_d3d9_dispatch_hle(cpu, id)) {
        /* 0.15.8: remember D3D9 calls with their guest ret address so the
         * fault report shows the last 4 Win32 or D3D9 calls. The note stores
         * raw fields; no string is formatted on this hot path. */
        if (c && id >= 0x80u) {
            uint32_t esp = c->gpr[REG_ESP];
            uint32_t ret_addr = 0u, this_ptr = 0u, obj_type = 0xFFFFFFFFu;
            int have_ret = startup_guest_read32(esp, &ret_addr);
            if (have_ret && startup_guest_read32(esp + 4u, &this_ptr)) {
                (void)startup_guest_read32(this_ptr + 8u, &obj_type);
            }
            if (have_ret) tmnf_win32_note_d3d9_call(obj_type, (uint32_t)id - 0x80u, ret_addr);
        }
        return 1;
    }
    if (tmnf_dinput8_dispatch_hle(cpu, id)) return 1;
    if (tmnf_d3dx_dispatch_hle(cpu, id)) return 1;
    if (!g_callbacks.hle) return 0;
    return g_callbacks.hle(g_callbacks.context, cpu, id);
}

int tmnf_core_dispatch_thunk(void *cpu, uint32_t thunk_id) {
    if (!g_callbacks.thunk) return 0;
    /* 0.16.47: time one call in eight and scale the estimate: level loads run
     * millions of HeapAlloc/HeapFree thunks, and two clocks per call would
     * cost more than the diagnostic is worth. */
    static uint32_t thunk_profile_tick = 0u;
    if ((thunk_profile_tick++ & 7u) != 0u)
        return g_callbacks.thunk(g_callbacks.context, cpu, thunk_id);
    double started_s = core_now_seconds();
    int result = g_callbacks.thunk(g_callbacks.context, cpu, thunk_id);
    double ended_s = core_now_seconds();
    if (ended_s > started_s)
        g_thunk_us_total += (uint64_t)((ended_s - started_s) * 8000000.0);
    return result;
}

int js_dispatch_thunk(void) {
    if (!g_tmnf_guest_base) return 0;
    CpuState *c = (CpuState *)(g_tmnf_guest_base + CPU_STATE_ADDR);
    /* 0.16.49: tmnf_win32_thunk returns 1 when the import was handled, not
     * when the host should yield. Treating "handled" as a yield forced every
     * HeapAlloc/OpenAL/Win32 call out of the JIT and interpreter loop to the
     * frame runner, then re-entered through try_recomp and the JIT hook. A
     * yield is requested when the thunk sets STOP_YIELD (D3D9 Present, thread
     * exit), or when a handled thunk left eip on the thunk itself (test
     * callbacks that do not emulate a return; continuing would dispatch the
     * same thunk forever and never advance the instruction count). Other
     * non-limit reasons (STOP_UNIMPL) are inspected by the caller. */
    uint32_t eip_before = c->eip;
    (void)tmnf_core_dispatch_thunk(c, c->thunk_id);
    if (g_guest_call_suspending) return 1;
    if (c->stop_reason == STOP_YIELD) return 1;
    if (c->stop_reason != STOP_LIMIT) return 0;
    return c->eip == eip_before ? 1 : 0;
}

/* Re-entrant x86 call from a host callback (WndProc, qsort, timer, ...). */
void tmnf_core_set_guest_call_budget(uint64_t max_instructions, double timeout_seconds) {
    g_guest_call_max_insns = max_instructions ? max_instructions : 50000000ULL;
    g_guest_call_timeout_s = timeout_seconds > 0.0 ? timeout_seconds : 2.0;
}

static int core_fs_valid(CpuState *c) {
    return g_tmnf_guest_base && g_tmnf_guest_size >= 4u && c->fs_base &&
           c->fs_base < g_tmnf_guest_size - 3u;
}

static uint32_t core_read_seh(CpuState *c) {
    return core_fs_valid(c) ? mem_r32(c, c->fs_base) : 0u;
}

static void core_write_seh(CpuState *c, uint32_t seh) {
    if (core_fs_valid(c)) mem_w32(c, c->fs_base, seh);
}

static void core_reset_suspended_calls(void) {
    g_suspended_call_count = 0;
    g_unwind_chain_count = 0;
    g_guest_call_suspending = 0;
    g_guest_call_yield_request = 0;
    g_guest_call_yieldable_depth = 0;
    g_guest_call_blocking_depth = 0;
}

int tmnf_core_callback_can_yield(void) {
    return g_guest_call_yieldable_depth > 0 && g_guest_call_blocking_depth == 0 &&
           !g_guest_call_suspending && g_unwind_chain_count == 0 &&
           g_suspended_call_count + 3 <= TMNF_CALL_STACK_MAX;
}

void tmnf_core_request_callback_yield(void) {
    if (!tmnf_core_callback_can_yield()) return;
    g_guest_call_yield_request = 1;
    if (g_tmnf_guest_base) {
        CpuState *c = (CpuState *)(g_tmnf_guest_base + CPU_STATE_ADDR);
        c->stop_reason = STOP_YIELD;
    }
}

/* Adds a parent context in front of the chain collected while unwinding a
 * nested callback suspension (bottom-to-top order). */
static void core_unwind_add_parent(const CpuState *state, uint32_t seh) {
    if (g_unwind_chain_count >= TMNF_CALL_STACK_MAX) return;
    if (g_unwind_chain_count > 0) {
        memmove(&g_unwind_chain[1], &g_unwind_chain[0],
                (size_t)g_unwind_chain_count * sizeof(g_unwind_chain[0]));
    }
    g_unwind_chain[0].state = *state;
    g_unwind_chain[0].state.stop_reason = STOP_LIMIT;
    g_unwind_chain[0].seh = seh;
    g_unwind_chain[0].waiting = 1;
    g_unwind_chain_count++;
}

static void core_commit_unwind_chain(void) {
    for (int i = 0; i < g_unwind_chain_count &&
                    g_suspended_call_count < TMNF_CALL_STACK_MAX; i++) {
        g_suspended_calls[g_suspended_call_count++] = g_unwind_chain[i];
    }
    g_unwind_chain_count = 0;
    g_guest_call_suspending = 0;
}

/* The callback at the top level (a frame step or startup) is now paused after
 * the HLE call that invoked the nested callback. */
static void core_commit_parent_suspension(CpuState *c) {
    core_unwind_add_parent(c, core_read_seh(c));
    core_commit_unwind_chain();
}

static void core_append_suspended_callee(CpuState *c) {
    if (g_suspended_call_count >= TMNF_CALL_STACK_MAX) return;
    TmnfSuspendedCall *slot = &g_suspended_calls[g_suspended_call_count++];
    slot->state = *c;
    slot->state.stop_reason = STOP_LIMIT;
    slot->seh = core_read_seh(c);
    slot->waiting = 0;
}

/* Resumes parked callbacks. Returns 0 when the whole chain finished and the
 * top-level state is back in guest CPU state, 1 when a callback parked again
 * (bottom state restored for the app), 2 when the guest stopped and 3 on a
 * fault. */
static int core_resume_suspended(uint32_t budget, uint64_t *used_out) {
    CpuState *c = (CpuState *)(g_tmnf_guest_base + CPU_STATE_ADDR);
    uint64_t used = 0;
    if (g_suspended_call_count <= 0) {
        if (used_out) *used_out = 0;
        return 0;
    }
    TmnfSuspendedCall active = g_suspended_calls[--g_suspended_call_count];
    *c = active.state;
    c->stop_reason = STOP_LIMIT;
    core_write_seh(c, active.seh);
    g_guest_call_yieldable_depth++;
    int result = 1;
    while (1) {
        int completed = 0;
        uint32_t ret = 0;
        int status = 0;
        uint32_t guard = 0;
        while (used < budget) {
            if (++guard > 4000000u) { status = 11; break; }
            uint64_t before = c->insn_count;
            uint32_t batch = (budget - used) > 100000ULL ? 100000u : (uint32_t)(budget - used);
            if (batch == 0u) break;
            uint32_t reason = x86_run(batch);
            uint64_t delta = c->insn_count - before;
            if (delta > 0) used += delta;
            if (reason == STOP_RET_HOST || c->eip == HOST_RETURN_ADDR) {
                completed = 1;
                ret = c->gpr[REG_EAX];
                break;
            }
            if (reason == STOP_YIELD) {
                if (g_guest_call_suspending) {
                    core_commit_parent_suspension(c);
                    status = 10;
                    break;
                }
                if (g_guest_call_yield_request) {
                    g_guest_call_yield_request = 0;
                    core_append_suspended_callee(c);
                    status = 10; /* parked: whole callback stays suspended */
                    break;
                }
                c->stop_reason = STOP_LIMIT;
                continue;
            }
            if (reason == STOP_LIMIT) {
                c->stop_reason = STOP_LIMIT;
                continue;
            }
            if (reason == STOP_THUNK) {
                (void)tmnf_core_dispatch_thunk(c, c->thunk_id);
                if (g_guest_call_suspending) {
                    core_commit_parent_suspension(c);
                    status = 10;
                    break;
                }
                if (c->stop_reason == STOP_UNIMPL) { status = 11; break; }
                c->stop_reason = STOP_LIMIT;
                continue;
            }
            if (reason == STOP_FAULT) { status = 12; break; }
            status = 13;
            break;
        }
        if (status == 10) { result = 1; break; }
        if (status == 12) { result = 3; break; }
        if (status >= 11) { result = 2; break; }
        if (!completed) {
            core_append_suspended_callee(c);
            result = 1;
            break;
        }
        if (g_suspended_call_count == 0) {
            result = 0;
            break;
        }
        TmnfSuspendedCall parent = g_suspended_calls[--g_suspended_call_count];
        parent.state.gpr[REG_EAX] = ret;
        parent.state.insn_count = c->insn_count;
        parent.state.tsc = c->tsc;
        parent.state.stop_reason = STOP_LIMIT;
        if (g_suspended_call_count == 0) {
            *c = parent.state;
            core_write_seh(c, parent.seh);
            result = 0;
            break;
        }
        *c = parent.state;
        core_write_seh(c, parent.seh);
    }
    g_guest_call_yieldable_depth--;
    if (result == 1) {
        if (g_suspended_call_count > 0) {
            *c = g_suspended_calls[0].state;
            c->stop_reason = STOP_LIMIT;
            core_write_seh(c, g_suspended_calls[0].seh);
        }
    } else if (result >= 2) {
        g_suspended_call_count = 0;
        g_unwind_chain_count = 0;
        g_guest_call_suspending = 0;
        g_guest_call_yield_request = 0;
    }
    if (used_out) *used_out = used;
    return result;
}

static uint32_t core_call_guest_impl(uint32_t addr, const uint32_t *args, int nargs, int yieldable) {
    if (!g_tmnf_guest_base || addr < 0x1000u) return 0u;
    CpuState *c = (CpuState *)(g_tmnf_guest_base + CPU_STATE_ADDR);
    CpuState saved = *c;
    uint32_t saved_seh = core_read_seh(c);

    uint32_t esp = c->gpr[REG_ESP];
    if (nargs < 0) nargs = 0;
    if (nargs > 32) nargs = 32;
    for (int i = nargs - 1; i >= 0; i--) {
        esp -= 4u;
        mem_w32(c, esp, args ? args[i] : 0u);
    }
    esp -= 4u;
    mem_w32(c, esp, HOST_RETURN_ADDR);
    c->gpr[REG_ESP] = esp;
    c->eip = addr;
    c->stop_reason = STOP_LIMIT;

    if (yieldable) g_guest_call_yieldable_depth++;
    else g_guest_call_blocking_depth++;

    const uint64_t max_insns = g_guest_call_max_insns;
    uint64_t start_insn = c->insn_count;
    double deadline = core_now_seconds() + g_guest_call_timeout_s;
    int completed = 0;
    int suspended = 0;
    while (c->insn_count - start_insn < max_insns && core_now_seconds() < deadline) {
        uint32_t reason = x86_run(2000000u);
        if (reason == STOP_RET_HOST) { completed = 1; break; }
        if (reason == STOP_YIELD || reason == STOP_LIMIT) {
            if (c->eip == HOST_RETURN_ADDR) { completed = 1; break; }
            if (yieldable && reason == STOP_YIELD && g_guest_call_suspending) {
                core_unwind_add_parent(c, core_read_seh(c));
                suspended = 1;
                break;
            }
            if (yieldable && reason == STOP_YIELD && g_guest_call_yield_request) {
                g_guest_call_yield_request = 0;
                g_unwind_chain_count = 1;
                g_unwind_chain[0].state = *c;
                g_unwind_chain[0].state.stop_reason = STOP_LIMIT;
                g_unwind_chain[0].seh = core_read_seh(c);
                g_unwind_chain[0].waiting = 0;
                g_guest_call_suspending = 1;
                suspended = 1;
                break;
            }
            c->stop_reason = STOP_LIMIT;
            continue;
        }
        if (reason == STOP_THUNK) {
            (void)tmnf_core_dispatch_thunk(c, c->thunk_id);
            if (g_guest_call_suspending && yieldable) {
                core_unwind_add_parent(c, core_read_seh(c));
                suspended = 1;
                break;
            }
            if (c->stop_reason == STOP_YIELD) { c->stop_reason = STOP_LIMIT; continue; }
            c->stop_reason = STOP_LIMIT;
            continue;
        }
        break;
    }
    (void)completed;
    uint32_t ret = suspended ? 0u : c->gpr[REG_EAX];
    *c = saved;
    core_write_seh(c, saved_seh);
    if (yieldable) g_guest_call_yieldable_depth--;
    else g_guest_call_blocking_depth--;
    return ret;
}

uint32_t tmnf_core_call_guest(uint32_t addr, const uint32_t *args, int nargs) {
    return core_call_guest_impl(addr, args, nargs, 0);
}

uint32_t tmnf_core_call_guest_yieldable(uint32_t addr, const uint32_t *args, int nargs) {
    return core_call_guest_impl(addr, args, nargs, 1);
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


static uint32_t startup_resolve_import(void *context, const char *dll, const char *name) {
    (void)context;
    return tmnf_win32_register_import(dll, name);
}

static void startup_log_append(const char *fmt, ...) {
    /* 0.16.44: the log length is tracked on every write below, so this no
     * longer rescans the whole startup log on each line. */
    size_t used = g_startup_log[0] ? tmnf_win32_log_length() : 0u;
    if (used >= sizeof(g_startup_log) - 1u) return;
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(g_startup_log + used, sizeof(g_startup_log) - used, fmt, ap);
    va_end(ap);
    /* 0.15.8: TMNFWin32 keeps its own log length. Keep it at the true end so
     * the D3D9/Win32 summaries (log_append) do not overwrite these lines.
     * 0.16.44: update it from the append result instead of rescanning the
     * whole buffer on every line (the quadratic scan cost grew with the log). */
    size_t end = used;
    if (n > 0) {
        end += (size_t)n;
        if (end >= sizeof(g_startup_log)) end = sizeof(g_startup_log) - 1u;
    }
    tmnf_win32_log_commit(g_startup_log, sizeof(g_startup_log), end);
}

static void startup_log_append_code(uint32_t eip) {
    if (!g_tmnf_guest_base || eip < 0x1000u || eip >= g_tmnf_guest_size) return;
    uint32_t avail = g_tmnf_guest_size - eip;
    if (avail > 16u) avail = 16u;
    char hex[16u * 3u + 1u];
    static const char digits[] = "0123456789ABCDEF";
    size_t o = 0u;
    for (uint32_t i = 0u; i < avail; i++) {
        uint8_t b = g_tmnf_guest_base[eip + i];
        if (i) hex[o++] = ' ';
        hex[o++] = digits[b >> 4];
        hex[o++] = digits[b & 15u];
    }
    hex[o] = '\0';
    startup_log_append("[game] code at eip=0x%08X: %s\n", eip, hex);
}

static const char *fault_kind_name(uint32_t kind) {
    switch (kind) {
        case FAULT_FETCH: return "fetch";
        case FAULT_DATA: return "data";
        case FAULT_DIV0: return "div0";
        default: return "unknown";
    }
}

/* 0.15.8: which module holds eip and its offset from the image base. */
static void startup_log_fault_module(uint32_t eip, uint32_t image_base, uint32_t image_size) {
    if (image_base && image_size && eip >= image_base && eip - image_base < image_size) {
        startup_log_append("[game] fault: module=TmForever.exe base=0x%08X offset=0x%08X\n",
                           image_base, eip - image_base);
    } else {
        startup_log_append("[game] fault: module=none (eip=0x%08X outside the exe image base=0x%08X size=0x%08X)\n",
                           eip, image_base, image_size);
    }
}

/* 0.15.8: the 8 dwords at esp (the guest stack when it faulted). */
static void startup_log_fault_stack(const CpuState *c) {
    uint32_t esp = c->gpr[REG_ESP];
    uint32_t dwords[8];
    for (int i = 0; i < 8; i++) {
        if (!startup_guest_read32(esp + (uint32_t)i * 4u, &dwords[i])) {
            startup_log_append("[game] fault: esp=0x%08X stack=outside guest memory\n", esp);
            return;
        }
    }
    startup_log_append("[game] fault: esp=0x%08X dwords=%08X %08X %08X %08X %08X %08X %08X %08X\n",
                       esp, dwords[0], dwords[1], dwords[2], dwords[3],
                       dwords[4], dwords[5], dwords[6], dwords[7]);
}

/* 0.15.8: the last 4 Win32 or D3D9 calls with their ret addresses. */
static void startup_log_fault_calls(void) {
    char calls[1024];
    int n = tmnf_win32_fault_calls(calls, sizeof(calls));
    if (n <= 0) {
        startup_log_append("[game] calls: none before the fault\n");
        return;
    }
    startup_log_append("[game] calls: last %d before the fault:\n", n);
    startup_log_append("%s", calls);
}

/* 0.15.8: one stop report for the game startup and the fault self-test.
 * On a data fault it adds the fault address, the bytes at eip, the module
 * offset, the stack dwords and the last Win32/D3D9 calls with rets. */
static void startup_log_stop(const CpuState *c, uint64_t start_insn, uint32_t stop,
                             uint32_t image_base, uint32_t image_size) {
    if (stop == STOP_FAULT) {
        startup_log_append("[game] stop: stop=%u (fault) eip=0x%08X fault_kind=%s fault_addr=0x%08X instructions=%llu\n",
                           stop, c->eip, fault_kind_name(c->fault_kind), c->fault_addr,
                           (unsigned long long)(c->insn_count - start_insn));
        startup_log_append("[game] regs: eax=0x%08X ebx=0x%08X ecx=0x%08X edx=0x%08X esp=0x%08X ebp=0x%08X esi=0x%08X edi=0x%08X eflags=0x%08X\n",
                           c->gpr[REG_EAX], c->gpr[REG_EBX], c->gpr[REG_ECX], c->gpr[REG_EDX],
                           c->gpr[REG_ESP], c->gpr[REG_EBP], c->gpr[REG_ESI], c->gpr[REG_EDI],
                           c->eflags);
        startup_log_append_code(c->eip);
        startup_log_fault_module(c->eip, image_base, image_size);
        startup_log_fault_stack(c);
        startup_log_fault_calls();
        x86_jit_arm64_trace_bad_fetch(c->eip, c->last_eip);
    } else {
        startup_log_append("[game] stop: stop=%u eip=0x%08X instructions=%llu\n",
                           stop, c->eip, (unsigned long long)(c->insn_count - start_insn));
        if (stop == STOP_UNIMPL || stop == STOP_INT3) {
            startup_log_append("[game] stop info: opcode=0x%X prefix=%u last_eip=0x%08X\n",
                               c->unimpl_opcode, c->unimpl_prefix, c->last_eip);
            startup_log_append_code(c->eip);
            x86_jit_arm64_trace_bad_fetch(c->eip, c->last_eip);
        }
    }
}

/* 0.16.42: the native port carries the fast HLE handlers from x86_hle.h but
 * never installed the 0F 3F <id> opcodes on the guest functions the browser
 * port patched (tmnf-wasm hle_fast.js). Without them libvorbis _mdct_backward
 * (music decoding) and memcpy/memmove/memset ran as emulated x86: the music
 * decoder spent a large instruction burst every second (the visible stutter)
 * and file/texture loading was slow.
 *
 * 0.16.50: the 0.16.49 phone log showed the remaining race stutter coming
 * from the same cause in the 3D engine's leaf functions: GmBoxAligned::
 * TestInter (0x00537530) and the other Gm box/frustum/matrix and CRT math
 * helpers the browser port patches as ids 42..74 ran as emulated x86 during
 * culling (the browser port measured 52% of in-car CPU in them). The table
 * now carries those sites too, with the signatures and displaced-instruction
 * lengths from hle_fast.js. Handlers that decline fall through the trampoline
 * exactly like the browser port's guarded patches.
 *
 * Each patch replaces the function entry with jmp -> stub in 0x01911000. The
 * stub runs the HLE opcode and, when the handler declines (invalid pointer),
 * executes the displaced prologue bytes and jumps back, so the original x86
 * function still runs. Prologue signatures are checked before patching. The
 * handlers were written for the browser port where guest memory starts at host
 * address 0; the ones used here go through tmnf_guest_ptr() for the native
 * guest memory base. */
#define TMNF_HLE_TRAMP_BASE 0x01911000u
#define TMNF_HLE_TRAMP_END  0x01920000u

typedef struct {
    uint32_t va;        /* preferred VA (image base 0x400000) */
    uint32_t sig0;      /* first 4 prologue bytes */
    uint32_t sig1;      /* next 4 prologue bytes */
    uint8_t id;         /* 0F 3F <id> handler in x86_hle.h */
    uint8_t displace;   /* whole prologue instructions replaced by the jmp */
} TmnfFastHleSite;

static const TmnfFastHleSite kFastHleSites[] = {
    { 0x0090d6e0u, 0x57565553u, 0x14247c8bu, 1u, 8u },  /* CClassicCrypto_BlowFish::DoBlock */
    { 0x00a071c0u, 0x5c8b5351u, 0x038b0c24u, 2u, 6u },  /* libvorbis _mdct_backward */
    { 0x0040c730u, 0x57ec8b55u, 0x0c758b56u, 3u, 5u },  /* _memcpy */
    { 0x0040a8c0u, 0x57ec8b55u, 0x0c758b56u, 3u, 5u },  /* _memmove */
    { 0x0040af70u, 0x0c24548bu, 0x04244c8bu, 4u, 8u },  /* _memset */
    { 0x00913f00u, 0x08244c8bu, 0x0375c985u, 5u, 6u },  /* zlib _crc32 */
    { 0x00913f20u, 0x0084ec81u, 0x03a80000u, 14u, 6u }, /* _md5_process */
    /* 0.16.50: 3D culling / matrix math leaf functions (hot in the race log) */
    { 0x00537530u, 0x0424548bu, 0xd80842d9u, 42u, 7u }, /* GmBoxAligned::TestInter */
    { 0x0052c600u, 0x0424448bu, 0x548b00d9u, 43u, 6u }, /* GmBoxAligned::SetMinMax */
    { 0x008e2750u, 0x8b24ec83u, 0xd9282454u, 44u, 7u }, /* GmIso4::SetMult */
    { 0x004574a0u, 0x0824548bu, 0x0424448bu, 45u, 8u }, /* GmVec3::SetMult */
    { 0x0090f3a0u, 0x00140cb8u, 0x5656e800u, 46u, 5u }, /* CFastRadixSort::Sort (guarded) */
    { 0x008e5c00u, 0x245c8b53u, 0x8b57560cu, 47u, 5u }, /* GmVec4::SetMult */
    { 0x0045bc60u, 0x8b0cec83u, 0x04518b01u, 48u, 5u }, /* GmVec3::Mult */
    { 0x009c1b40u, 0xdd0cec83u, 0xade82414u, 49u, 6u }, /* __CIsqrt (guarded) */
    { 0x009c9980u, 0x51ec8b55u, 0xbe565351u, 50u, 5u }, /* __floor_default (guarded) */
    { 0x009c1f1bu, 0xdd0cec83u, 0xd2e82414u, 51u, 6u }, /* __CIcos_default (guarded) */
    { 0x009c85ccu, 0x53ec8b55u, 0x006a5756u, 52u, 5u }, /* __modf_default (guarded) */
    { 0x009c204bu, 0xdd0cec83u, 0xa2e82414u, 65u, 6u }, /* __CIsin_default (guarded) */
    { 0x009778f0u, 0x00d0ec81u, 0x05d90000u, 66u, 6u }, /* CLoadGeomDynaSpriteGen::LoadSprite */
    { 0x008e2640u, 0x5608ec83u, 0x247c8b57u, 67u, 5u }, /* GmIso4::NUScaleSetInverse */
    { 0x008dfe20u, 0x8320ec83u, 0x13740039u, 68u, 6u }, /* GmFrustum::TestInter */
    { 0x008f4650u, 0x5648ec83u, 0x4c8bf18bu, 69u, 6u }, /* GmFrustumLocated::TestInter */
    { 0x0095ab10u, 0x24748b56u, 0x7e8d5708u, 71u, 5u }, /* CVisionViewportDx9::ComputeDriverWorldMatrix */
    { 0x008e5230u, 0x0824448bu, 0x0424548bu, 72u, 8u }, /* GmBoxAligned::SetMult */
    { 0x008e5610u, 0xec83eed9u, 0x0c51d824u, 73u, 5u }, /* GmBoxAligned::Include */
    { 0x009c26ccu, 0xaff83d83u, 0x740000d7u, 74u, 7u }, /* __CIexp (guarded) */
    /* 0.16.52: texture mipmap generation (the map-load bottleneck) */
    { 0x00842a60u, 0x83ec8b55u, 0xec81f8e4u, 75u, 6u }, /* CPlugBitmap::ComputeMipMapLevel */
    /* 0.16.54: per-vertex spot lighting (the rest of the map-load window) */
    { 0x005609d0u, 0x530cec83u, 0x18245c8bu, 76u, 8u }, /* CHmsZoneVPacker::PrecalcLighting_Spot */
    { 0x00561d3du, 0xffec8ee8u, 0x01c683ffu, 77u, 5u }, /* its call inside the octree vertex loop */
    /* 0.16.56: the leaf functions the map-load windows spent most of their
     * time in (see the handler comment in x86_hle.h) */
    { 0x0042dd60u, 0x8b04418bu, 0x8d04244cu, 78u, 7u }, /* CFastBuffer<wchar_t>::operator[] */
    { 0x0069c730u, 0x8b04418bu, 0x8d04244cu, 79u, 7u }, /* CFastBuffer<4-byte>::operator[] */
    { 0x004d4780u, 0x0424448bu, 0x0304e0c1u, 80u, 7u }, /* CFastBuffer<GxColor>::operator[] */
    { 0x004171a0u, 0xc033118bu, 0x7656d285u, 81u, 6u }, /* CFastBuffer<EPlugSurfaceMaterialId>::Find */
    { 0x008fed50u, 0x0824448bu, 0x3275c085u, 82u, 6u }, /* CFastString::Compare */
    { 0x00442210u, 0x0424448bu, 0x0d3b088bu, 83u, 6u }, /* CSystemPackDesc::IsChecksumNull */
    { 0x00910be0u, 0x5314ec83u, 0xf18b5655u, 84u, 5u }, /* CClassicBufferCrypted::BlowfishCBC_Read */
    /* 0.16.58: remaining load-window leaf getters and the game's zlib inflate */
    { 0x0081af00u, 0xccc3018bu, 0xccccccccu, 85u, 5u }, /* CFastBuffer<T>::GetCount */
    { 0x009353f0u, 0x0304418bu, 0xc2042444u, 86u, 10u }, /* CFastBuffer<USSkinIndex>::operator[] */
    { 0x005cf2e0u, 0x0424448bu, 0x8d04498bu, 87u, 7u }, /* CFastBuffer<VGxVertex>::operator[] */
    { 0x006f6510u, 0x0424448bu, 0x0305e0c1u, 88u, 7u }, /* CFastBuffer<VGxVertex2>::operator[] */
    { 0x008c06b0u, 0x0424448bu, 0x00a4c069u, 89u, 10u }, /* CFastBuffer<USVisualLocation>::operator[] */
    { 0x004171d0u, 0x0824448bu, 0xf18b5056u, 90u, 6u }, /* CFastBufferCat::GetElemInCat */
    { 0x004287c0u, 0xe90cc183u, 0x00273f68u, 91u, 8u }, /* CFastBufferCat::GetElemInAll */
    { 0x00428510u, 0x8b04518bu, 0x83042444u, 92u, 7u }, /* SParam_Fids::Compare */
    { 0x00917610u, 0x0424548bu, 0xd13bc933u, 96u, 6u }, /* _inflateReset */
    { 0x00917670u, 0x0c24448bu, 0x3bff3357u, 93u, 5u }, /* _inflateInit2_ */
    { 0x00917740u, 0x0c24448bu, 0x08244c8bu, 94u, 8u }, /* _inflateInit_ */
    { 0x00917870u, 0x0424448bu, 0x852cec83u, 95u, 7u }, /* _inflate */
    { 0x00918e60u, 0x24748b56u, 0x74f68508u, 97u, 5u }, /* _inflateEnd */
};

static int core_fast_hle_patch_site(uint8_t *memory, uint32_t memory_size,
                                    uint32_t va, const TmnfFastHleSite *site,
                                    uint32_t *tramp_used) {
    if (va < 0x1000u || va + 8u > memory_size) return 0;
    uint32_t sig0 = (uint32_t)memory[va] | ((uint32_t)memory[va + 1u] << 8) |
                    ((uint32_t)memory[va + 2u] << 16) | ((uint32_t)memory[va + 3u] << 24);
    uint32_t sig1 = (uint32_t)memory[va + 4u] | ((uint32_t)memory[va + 5u] << 8) |
                    ((uint32_t)memory[va + 6u] << 16) | ((uint32_t)memory[va + 7u] << 24);
    if (sig0 != site->sig0 || sig1 != site->sig1) return 0;
    uint32_t displace = site->displace;
    if (displace < 5u || va + displace > memory_size) return 0;
    uint32_t stub = TMNF_HLE_TRAMP_BASE + *tramp_used;
    uint32_t stub_len = 3u + displace + 5u;
    if (stub_len > 32u || stub + 32u > TMNF_HLE_TRAMP_END || stub + 32u > memory_size) return 0;
    uint8_t *s = memory + stub;
    s[0] = 0x0Fu;
    s[1] = 0x3Fu;
    s[2] = site->id;
    memcpy(s + 3u, memory + va, displace);
    uint32_t back = va + displace;
    uint32_t jmp_at = stub + 3u + displace;
    s[3u + displace] = 0xE9u;
    int32_t back_rel = (int32_t)(back - (jmp_at + 5u));
    s[4u + displace] = (uint8_t)(back_rel);
    s[5u + displace] = (uint8_t)(back_rel >> 8);
    s[6u + displace] = (uint8_t)(back_rel >> 16);
    s[7u + displace] = (uint8_t)(back_rel >> 24);
    uint8_t *p = memory + va;
    int32_t rel = (int32_t)(stub - (va + 5u));
    p[0] = 0xE9u;
    p[1] = (uint8_t)(rel);
    p[2] = (uint8_t)(rel >> 8);
    p[3] = (uint8_t)(rel >> 16);
    p[4] = (uint8_t)(rel >> 24);
    for (uint32_t i = 5u; i < displace; i++) p[i] = 0x90u;
    *tramp_used += 32u;
    return 1;
}

static int core_install_fast_hle(uint8_t *memory, uint32_t memory_size, uint32_t image_base) {
    if (!memory || memory_size == 0u) return 0;
    uint32_t delta = image_base - 0x400000u;
    uint32_t tramp_used = 0u;
    int patched = 0;
    size_t count = sizeof(kFastHleSites) / sizeof(kFastHleSites[0]);
    for (size_t i = 0u; i < count; i++) {
        uint32_t va = kFastHleSites[i].va + delta;
        if (core_fast_hle_patch_site(memory, memory_size, va, &kFastHleSites[i], &tramp_used)) {
            patched++;
        }
    }
    return patched;
}

static const TmnfStartupResult *startup_run_bytes(const uint8_t *bytes, uint32_t size,
                                                  uint32_t force_base,
                                                  const char *game_root,
                                                  int synthetic,
                                                  const char *exe_path,
                                                  const char *arguments) {
    memset(&g_startup_result, 0, sizeof(g_startup_result));
    g_startup_log[0] = '\0';
    frame_runner_reset_state();
    tmnf_metal_clear_latest();
    g_run_start_seconds = core_now_seconds();
    g_startup_result.used_synthetic = synthetic ? 1 : 0;
    g_startup_result.pe_bytes = size;

    uint8_t *memory = ensure_test_memory();
    uint32_t memory_size = g_test_memory_size;
    if (!memory) {
        startup_log_append("Startup FAIL: no guest memory\n");
        return &g_startup_result;
    }
    memset(memory, 0, memory_size);
    if (!tmnf_core_init(memory, memory_size)) {
        startup_log_append("Startup FAIL: core init failed\n");
        return &g_startup_result;
    }

    tmnf_win32_reset_launch(game_root, synthetic ? NULL : exe_path, synthetic ? NULL : arguments);
    core_reset_suspended_calls();

    TmnfPeInfo info;
    if (!tmnf_pe_load_ex(memory, memory_size, bytes, size, force_base,
                         startup_resolve_import, NULL, &info,
                         g_startup_log, sizeof(g_startup_log))) {
        g_startup_result.preferred_base = info.preferred_base;
        g_startup_result.image_base = info.image_base;
        /* The PE loader wrote into g_startup_log with its own cursor, so
         * refresh the tracked length before appending to it. */
        tmnf_win32_log_resync(g_startup_log, sizeof(g_startup_log));
        startup_log_append("Startup FAIL: PE load failed\n");
        return &g_startup_result;
    }

    g_startup_result.loaded = 1;
    g_startup_result.preferred_base = info.preferred_base;
    g_startup_result.image_base = info.image_base;
    g_startup_result.entry_point = info.entry_point;
    g_startup_result.section_count = info.section_count;
    g_startup_result.relocations_applied = info.relocations_applied;
    g_startup_result.imports_resolved = info.imports_resolved;

    tmnf_win32_set_image_base(info.image_base);
    g_tmnf_image_base = info.image_base ? info.image_base : 0x00400000u;
    tmnf_win32_set_log(g_startup_log, sizeof(g_startup_log));

    int fast_hle_sites = core_install_fast_hle(memory, memory_size, info.image_base);
    if (!synthetic) {
        startup_log_append("[game] fast HLE: %d/%zu prologue patches installed (tramp=0x%08X)\n",
                           fast_hle_sites,
                           sizeof(kFastHleSites) / sizeof(kFastHleSites[0]),
                           (unsigned)TMNF_HLE_TRAMP_BASE);
    }

    TmnfCoreCallbacks callbacks;
    memset(&callbacks, 0, sizeof(callbacks));
    callbacks.thunk = tmnf_win32_thunk;
    tmnf_core_set_callbacks(&callbacks);

    CpuState *c = (CpuState *)(memory + CPU_STATE_ADDR);
    /* Windows TEB / PEB expected by CRT startup and SEH code. */
    memset(memory + TEB_DEFAULT_ADDR, 0, 0x4000u);
    mem_w32(c, TEB_DEFAULT_ADDR + 0x00u, 0xFFFFFFFFu);
    mem_w32(c, TEB_DEFAULT_ADDR + 0x04u, TMNF_SELF_TEST_STACK_TOP);
    mem_w32(c, TEB_DEFAULT_ADDR + 0x08u, 0x00100000u);
    mem_w32(c, TEB_DEFAULT_ADDR + 0x18u, TEB_DEFAULT_ADDR);
    mem_w32(c, TEB_DEFAULT_ADDR + 0x20u, 1000u);
    mem_w32(c, TEB_DEFAULT_ADDR + 0x24u, 1004u);
    mem_w32(c, TEB_DEFAULT_ADDR + 0x30u, TEB_DEFAULT_ADDR + 0x2000u);
    mem_w32(c, TEB_DEFAULT_ADDR + 0x34u, 0u);
    uint32_t peb = TEB_DEFAULT_ADDR + 0x2000u;
    mem_w8(c, peb + 0x02u, 0u);
    mem_w32(c, peb + 0x08u, info.image_base);
    mem_w32(c, peb + 0x18u, 0x00010001u);
    mem_w32(c, peb + 0x64u, 4u);
    mem_w32(c, peb + 0xA4u, 5u);
    mem_w32(c, peb + 0xA8u, 1u);
    mem_w16(c, peb + 0xACu, 2600u);
    mem_w32(c, peb + 0xB0u, 2u);
    c->gpr[REG_ESP] = TMNF_SELF_TEST_STACK_TOP - 4u;
    c->gpr[REG_EBP] = TMNF_SELF_TEST_STACK_TOP - 4u;
    mem_w32(c, TMNF_SELF_TEST_STACK_TOP - 4u, HOST_RETURN_ADDR);
    c->eip = info.entry_point;
    if (!synthetic) {
        startup_log_append("[game] start: entry=0x%08X image=0x%08X sections=%u imports=%d (running the exe entry)\n",
                           info.entry_point, info.image_base, info.section_count, info.imports_resolved);
    }

    tmnf_core_clear_frame_stop();
    uint64_t start_insn = c->insn_count;
    /* 0.16.59: menu/resource initialization before the first Present can take
     * more than the old 150M instructions on a full install; the earlier cap
     * stopped startup before CreateDevice and left the game screen blank.
     * Reaching Present stops this loop early, so the higher cap only applies
     * when startup never reaches a frame. */
    const uint64_t budget = 400ULL * 1000ULL * 1000ULL;
    const double deadline = core_now_seconds() + 30.0;
    uint32_t stop = STOP_LIMIT;
    int time_capped = 0;
    int launcher_ui_wait = 0;

    for (int round = 0; round < 200000; round++) {
        if (!synthetic && tmnf_win32_launch_pending()) {
            stop = STOP_YIELD;
            break;
        }
        if (!synthetic && tmnf_win32_ui_available()) {
            /* 0.16.71: the launcher created its dialog and is pumping
             * messages; hand control to the app's launcher panel. */
            stop = STOP_YIELD;
            launcher_ui_wait = 1;
            break;
        }
        uint64_t used = c->insn_count - start_insn;
        if (used >= budget) { stop = STOP_LIMIT; break; }
        if (core_now_seconds() > deadline) { time_capped = 1; stop = STOP_LIMIT; break; }
        uint64_t remaining = budget - used;
        uint32_t batch = remaining > 2000000ULL ? 2000000u : (uint32_t)remaining;
        stop = x86_run(batch);
        if (stop == STOP_YIELD) {
            if (c->eip == HOST_RETURN_ADDR) {
                stop = STOP_RET_HOST;
                break;
            }
            if (g_guest_call_suspending) {
                core_commit_parent_suspension(c);
                launcher_ui_wait = 1;
                stop = STOP_YIELD;
                break;
            }
            if (tmnf_core_frame_stop_requested()) {
                stop = STOP_YIELD;
                break;
            }
            c->stop_reason = STOP_LIMIT;
            continue;
        }
        if (stop == STOP_LIMIT) {
            if (c->insn_count - start_insn >= budget) break;
            if (tmnf_core_frame_stop_requested()) { stop = STOP_YIELD; break; }
            c->stop_reason = STOP_LIMIT;
            continue;
        }
        if (stop == STOP_THUNK) {
            (void)tmnf_core_dispatch_thunk(c, c->thunk_id);
            if (g_guest_call_suspending) {
                /* 0.16.71: a dialog callback parked inside its modal message
                 * loop; keep its stack alive for the frame runner to resume. */
                core_commit_parent_suspension(c);
                launcher_ui_wait = 1;
                stop = STOP_YIELD;
                break;
            }
            if (c->stop_reason == STOP_UNIMPL) break;
            c->stop_reason = STOP_LIMIT;
            continue;
        }
        break;
    }

    /* 0.16.1: the full startup log is kept (no early-line truncation); the
     * buffer is large enough for the fault report and D3D9/Win32 summaries. */
    if (!synthetic) {
        startup_log_stop(c, start_insn, stop, info.image_base, info.image_size);
    }
    tmnf_core_set_callbacks(NULL);

    TmnfWin32Stats stats;
    tmnf_win32_get_stats(&stats);

    g_startup_result.entry_reached = (c->insn_count > start_insn || stats.calls > 0) ? 1 : 0;
    g_startup_result.implemented_imports = stats.implemented_imports;
    g_startup_result.calls = stats.calls;
    g_startup_result.missing_calls = stats.missing_calls;
    g_startup_result.stop_reason = stop;
    g_startup_result.stop_eip = c->eip;
    g_startup_result.instructions = c->insn_count;

    if (synthetic) {
        g_startup_result.passed = (
            info.ok &&
            g_startup_result.entry_reached &&
            info.imports_resolved == 2 &&
            stats.implemented_imports == 1 &&
            stats.calls >= 2 &&
            stats.missing_calls == 1 &&
            stop == STOP_HLT
        ) ? 1 : 0;
    } else {
        g_startup_result.passed = (
            info.ok &&
            g_startup_result.entry_reached &&
            stop != STOP_FAULT
        ) ? 1 : 0;
    }

    if (!synthetic && g_startup_result.passed) {
        if (tmnf_win32_launch_pending()) {
            /* 0.16.70: the launcher's Play button calls ShellExecuteExW for
             * TmForever.exe and the launcher then exits before its first
             * Present, so the hand-off must be recognised whatever stopped
             * startup (stop=6 from ExitProcess in the 0.16.69 device log). */
            frame_runner_mark_ready(info.image_base, info.image_size, c);
            startup_log_append("Startup yielded for a requested executable launch\n");
        } else if (launcher_ui_wait || tmnf_win32_ui_available()) {
            /* 0.16.71: the launcher dialog is open and waiting for the user. */
            frame_runner_mark_ready(info.image_base, info.image_size, c);
            startup_log_append("Startup yielded for the launcher window\n");
        } else if (stop == STOP_YIELD && tmnf_core_frame_stop_requested()) {
            frame_runner_mark_ready(info.image_base, info.image_size, c);
            startup_log_append("Startup first frame reached: D3D9 Present requested a frame yield (Metal present)\n");
        } else if (stop == STOP_LIMIT) {
            /* 0.16.59: startup stopped on its instruction/time cap before the
             * first Present (menu loading can be longer than the budget). The
             * guest state is valid, so let the frame runner continue startup
             * from here until the first Present instead of leaving a blank
             * screen with no frame loop. */
            frame_runner_mark_ready(info.image_base, info.image_size, c);
            startup_log_append("Startup stopped before first Present (cap); continuing startup in the frame runner\n");
        }
    }
    if (time_capped) {
        startup_log_append("Startup time cap reached (30s); stopping the frame runner for this import\n");
    }
    tmnf_d3d9_log_missing_summary();
    tmnf_win32_log_summary();

    startup_log_append("Startup %s (%s): imports=%d implemented=%d calls=%d missing=%d stop=%u eip=0x%08X instructions=%llu\n",
                       g_startup_result.passed ? "PASS" : "FAIL",
                       synthetic ? "synthetic import PE" : "imported exe",
                       stats.imports, stats.implemented_imports,
                       stats.calls, stats.missing_calls,
                       stop, c->eip, (unsigned long long)c->insn_count);
    return &g_startup_result;
}

const TmnfStartupResult *tmnf_startup_run_synthetic(void) {
    uint8_t pe[0x800];
    uint32_t pe_size = 0u;
    memset(pe, 0, sizeof(pe));
    g_startup_result.passed = 0;
    g_startup_log[0] = '\0';
    if (!tmnf_pe_build_import_test_image(pe, (uint32_t)sizeof(pe), &pe_size) || pe_size == 0u) {
        startup_log_append("Startup FAIL: could not build synthetic import PE\n");
        return &g_startup_result;
    }
    return startup_run_bytes(pe, pe_size, TMNF_PE_TEST_LOAD_BASE, NULL, 1, NULL, NULL);
}

const TmnfStartupResult *tmnf_startup_run_file_args(const char *exe_path, const char *game_root,
                                                    const char *arguments) {
    memset(&g_startup_result, 0, sizeof(g_startup_result));
    g_startup_log[0] = '\0';
    if (!exe_path || !*exe_path) {
        startup_log_append("Startup FAIL: no exe path\n");
        return &g_startup_result;
    }
    FILE *fp = fopen(exe_path, "rb");
    if (!fp) {
        startup_log_append("Startup FAIL: cannot open %s\n", exe_path);
        return &g_startup_result;
    }
    if (fseek(fp, 0, SEEK_END) != 0) {
        fclose(fp);
        startup_log_append("Startup FAIL: cannot seek %s\n", exe_path);
        return &g_startup_result;
    }
    long end = ftell(fp);
    if (end <= 0 || end > 64L * 1024L * 1024L) {
        fclose(fp);
        startup_log_append("Startup FAIL: bad exe size\n");
        return &g_startup_result;
    }
    rewind(fp);
    uint32_t size = (uint32_t)end;
    uint8_t *bytes = (uint8_t *)malloc(size);
    if (!bytes) {
        fclose(fp);
        startup_log_append("Startup FAIL: out of memory reading exe\n");
        return &g_startup_result;
    }
    size_t got = fread(bytes, 1u, size, fp);
    fclose(fp);
    if (got != size) {
        free(bytes);
        startup_log_append("Startup FAIL: short read on exe\n");
        return &g_startup_result;
    }
    startup_log_append("Imported exe: %s (%u bytes)%s%s\n", exe_path, size,
                       arguments && *arguments ? " args: " : "",
                       arguments && *arguments ? arguments : "");
    const TmnfStartupResult *r = startup_run_bytes(bytes, size, 0u, game_root, 0,
                                                   exe_path, arguments);
    free(bytes);
    return r;
}

const TmnfStartupResult *tmnf_startup_run_file(const char *exe_path, const char *game_root) {
    return tmnf_startup_run_file_args(exe_path, game_root, NULL);
}

/* ------------------------------------------------------------------------
 * 0.16.5: frame runner. Startup leaves the imported game at its first D3D9
 * Present (STOP_YIELD); the app drives these calls on the game queue.
 * ------------------------------------------------------------------------ */

static void frame_runner_reset_state(void) {
    g_frame_ready = 0;
    g_frame_running = 0;
    g_frame_faulted = 0;
    g_frame_abort = 0;
    g_frame_image_base = 0u;
    g_frame_image_size = 0u;
    g_frame_frames = 0u;
    g_frame_start_insn = 0u;
    g_frame_last_result = TMNF_FRAME_RESULT_STOPPED;
    g_frame_last_stop = 0u;
    g_frame_last_eip = 0u;
    frame_report_reset(NULL);
}

static void frame_runner_mark_ready(uint32_t image_base, uint32_t image_size, const CpuState *c) {
    g_frame_ready = 1;
    g_frame_running = 0;
    g_frame_faulted = 0;
    g_frame_abort = 0;
    g_frame_image_base = image_base;
    g_frame_image_size = image_size;
    g_frame_frames = 0u;
    g_frame_start_insn = c ? c->insn_count : 0u;
    g_frame_last_result = TMNF_FRAME_RESULT_STOPPED;
    g_frame_last_stop = 0u;
    g_frame_last_eip = c ? c->eip : 0u;
    frame_report_reset(c);
}

int tmnf_game_frame_ready(void) { return g_frame_ready; }

static void frame_runner_callbacks(void) {
    TmnfCoreCallbacks callbacks;
    memset(&callbacks, 0, sizeof(callbacks));
    callbacks.thunk = g_frame_thunk_fn ? g_frame_thunk_fn : tmnf_win32_thunk;
    tmnf_core_set_callbacks(&callbacks);
}

static void frame_runner_log_stop(const char *reason, uint32_t stop, const CpuState *c) {
    TmnfD3D9FrameStats fs;
    memset(&fs, 0, sizeof(fs));
    tmnf_d3d9_get_frame_stats(&fs);
    uint64_t insns = 0u;
    if (c && c->insn_count >= g_frame_start_insn) insns = c->insn_count - g_frame_start_insn;
    startup_log_append("[game] frame loop stop: reason=%s frames=%llu presents=%u stop=%u eip=0x%08X instructions=%llu elapsed_ms=%llu\n",
                       reason, (unsigned long long)g_frame_frames, fs.present_count,
                       stop, c ? c->eip : g_frame_last_eip, (unsigned long long)insns,
                       (unsigned long long)tmnf_core_elapsed_ms());
    if (c) {
        startup_log_append("[game] frame stop regs: eax=0x%08X ebx=0x%08X ecx=0x%08X edx=0x%08X esp=0x%08X ebp=0x%08X esi=0x%08X edi=0x%08X eflags=0x%08X\n",
                           c->gpr[REG_EAX], c->gpr[REG_EBX], c->gpr[REG_ECX], c->gpr[REG_EDX],
                           c->gpr[REG_ESP], c->gpr[REG_EBP], c->gpr[REG_ESI], c->gpr[REG_EDI],
                           c->eflags);
    }
    tmnf_win32_log_summary();
}

/* 0.16.34: a frame that runs long reports where it is. The 0.16.33 phone log
 * showed frame 0 taking 4.95 billion instructions and filling the guest heap
 * (496 MB live in 232,494 blocks) before it faulted, with no line saying what
 * the game was doing. Every 5 seconds of wall time or 200M instructions the
 * frame runner logs a few sampled guest eips, the Win32 calls of the window and
 * the heap allocation sites of the window, so the log names the loop. */
#define FRAME_REPORT_EIP_SLOTS 12
static double g_frame_report_seconds = 0.0;
static uint64_t g_frame_report_insn = 0u;
static uint32_t g_frame_report_eips[FRAME_REPORT_EIP_SLOTS];
static uint32_t g_frame_report_counts[FRAME_REPORT_EIP_SLOTS];
static int g_frame_report_eip_n = 0;

static void frame_report_reset(const CpuState *c) {
    g_frame_report_seconds = core_now_seconds();
    g_frame_report_insn = c ? c->insn_count : 0u;
    g_frame_report_eip_n = 0;
    memset(g_frame_report_counts, 0, sizeof(g_frame_report_counts));
}

static void frame_report_sample(uint32_t eip) {
    for (int i = 0; i < g_frame_report_eip_n; i++) {
        if (g_frame_report_eips[i] == eip) { g_frame_report_counts[i]++; return; }
    }
    if (g_frame_report_eip_n < FRAME_REPORT_EIP_SLOTS) {
        int i = g_frame_report_eip_n++;
        g_frame_report_eips[i] = eip;
        g_frame_report_counts[i] = 1u;
        return;
    }
    int small = 0;
    for (int i = 1; i < g_frame_report_eip_n; i++) {
        if (g_frame_report_counts[i] < g_frame_report_counts[small]) small = i;
    }
    if (g_frame_report_counts[small] <= 1u) {
        g_frame_report_eips[small] = eip;
        g_frame_report_counts[small] = 1u;
    }
}

static void frame_report_log(const CpuState *c, uint32_t stop) {
    TmnfD3D9FrameStats fs;
    memset(&fs, 0, sizeof(fs));
    tmnf_d3d9_get_frame_stats(&fs);
    uint64_t insns = 0u;
    if (c && c->insn_count >= g_frame_start_insn) insns = c->insn_count - g_frame_start_insn;
    char hot[96];
    size_t used = 0u;
    hot[0] = '\0';
    for (int k = 0; k < 3; k++) {
        int best = -1;
        for (int i = 0; i < g_frame_report_eip_n; i++) {
            if (g_frame_report_counts[i] == 0u) continue;
            if (best < 0 || g_frame_report_counts[i] > g_frame_report_counts[best]) best = i;
        }
        if (best < 0) break;
        int n = snprintf(hot + used, sizeof(hot) - used, "%s0x%08X(%u)",
                         k ? "," : "", g_frame_report_eips[best], g_frame_report_counts[best]);
        if (n < 0 || (size_t)n >= sizeof(hot) - used) break;
        used += (size_t)n;
        g_frame_report_counts[best] = 0u;
    }
    char rep[640];
    rep[0] = '\0';
    (void)tmnf_win32_heap_report(rep, sizeof(rep));
    /* 0.16.34: a few code addresses from the guest stack (a crashed-scan
     * backtrace): the sampled eip names the loop body, the stack names its
     * callers when the frames kept return addresses. */
    char stk[160];
    size_t su = 0u;
    stk[0] = '\0';
    if (c && g_frame_image_size > 0u) {
        uint32_t esp = c->gpr[REG_ESP];
        int found = 0;
        for (uint32_t i = 0u; i < 160u && found < 8; i++) {
            uint32_t v = 0u;
            if (!startup_guest_read32(esp + i * 4u, &v)) break;
            if (v < g_frame_image_base) continue;
            if (v - g_frame_image_base >= g_frame_image_size) continue;
            int n = snprintf(stk + su, sizeof(stk) - su, "%s0x%08X", found ? "," : "", v);
            if (n < 0 || (size_t)n >= sizeof(stk) - su) break;
            su += (size_t)n;
            found++;
        }
    }
    if (su == 0u) snprintf(stk, sizeof(stk), "none");
    startup_log_append("[game] frame running long: frames=%llu presents=%u eip=0x%08X stop=%u insns=%llu heap_avail=%u hot=%s stk=%s %s\n",
                       (unsigned long long)g_frame_frames, fs.present_count,
                       c ? c->eip : g_frame_last_eip, stop, (unsigned long long)insns,
                       tmnf_win32_heap_available(), hot[0] ? hot : "none", stk, rep);
}

static void frame_log_top_interp_ops(char *out, size_t cap, uint64_t *counts) {
    if (!out || cap == 0u) return;
    out[0] = '\0';
    size_t used = 0u;
    for (int k = 0; k < 5; k++) {
        unsigned best = X86_INTERP_OP_PROFILE_SIZE;
        for (unsigned i = 0u; i < X86_INTERP_OP_PROFILE_SIZE; i++) {
            if (counts[i] == 0u) continue;
            if (best == X86_INTERP_OP_PROFILE_SIZE || counts[i] > counts[best]) best = i;
        }
        if (best == X86_INTERP_OP_PROFILE_SIZE) break;
        char name[12];
        if (best >= 256u) snprintf(name, sizeof(name), "0F%02X", best - 256u);
        else snprintf(name, sizeof(name), "%02X", best);
        int n = snprintf(out + used, cap - used, "%s%s:%llu",
                         k ? "," : "", name, (unsigned long long)counts[best]);
        counts[best] = 0u;
        if (n < 0 || (size_t)n >= cap - used) {
            if (used < cap) out[used] = '\0';
            break;
        }
        used += (size_t)n;
    }
    if (used == 0u) snprintf(out, cap, "none");
}

static void frame_log_on_present(void) {
    CpuState *c = g_tmnf_guest_base ? (CpuState *)(g_tmnf_guest_base + CPU_STATE_ADDR) : NULL;
    TmnfJitArm64Stats js;
    memset(&js, 0, sizeof(js));
    x86_jit_arm64_get_stats(&js);
    TmnfWin32Stats ws;
    memset(&ws, 0, sizeof(ws));
    tmnf_win32_get_stats(&ws);
    TmnfD3D9FrameStats fs;
    memset(&fs, 0, sizeof(fs));
    tmnf_d3d9_get_frame_stats(&fs);

    double now_s = core_now_seconds();
    uint64_t frame_us = 0u;
    if (g_frame_last_present_s > 0.0 && now_s > g_frame_last_present_s) {
        double frame_dt = now_s - g_frame_last_present_s;
        if (frame_dt < 5.0) frame_us = (uint64_t)(frame_dt * 1000000.0);
    }
    g_frame_last_present_s = now_s;

    FrameLogTotals cur;
    frame_log_read_totals(&cur);
    uint64_t f_guest = frame_log_delta(cur.guest_us, g_pf_totals.guest_us);
    uint64_t f_present = frame_log_delta(cur.present_us, g_pf_totals.present_us);
    uint64_t f_pace = frame_log_delta(cur.pace_us, g_pf_totals.pace_us);
    uint64_t f_metal = frame_log_delta(cur.metal_us, g_pf_totals.metal_us);
    uint64_t f_hle = frame_log_delta(cur.hle_us, g_pf_totals.hle_us);
    uint64_t f_draw = frame_log_delta(cur.draw_us, g_pf_totals.draw_us);
    uint64_t f_thunk = frame_log_delta(cur.thunk_us, g_pf_totals.thunk_us);
    uint64_t f_view = frame_log_delta(cur.view_us, g_pf_totals.view_us);
    uint64_t cur_insns = c ? c->insn_count : 0u;
    uint64_t f_insns = frame_log_delta(cur_insns, g_pf_insns);
    uint64_t cur_calls = (uint64_t)(uint32_t)ws.calls;
    uint64_t f_calls = frame_log_delta(cur_calls, g_pf_win32_calls);
    uint64_t f_jit_insns = frame_log_delta(js.guest_instructions, g_pf_jit_insns);
    unsigned f_jit_pct = f_insns > 0u ? (unsigned)((f_jit_insns * 100u) / f_insns) : 0u;
    if (frame_us > g_frame_max_sample.frame_us) {
        FrameLogSlowest *s = &g_frame_max_sample;
        s->frame_us = frame_us;
        s->guest_us = f_guest;
        s->outside_us = frame_us > f_guest ? frame_us - f_guest : 0u;
        s->present_us = f_present;
        s->pace_us = f_pace;
        s->metal_us = f_metal;
        s->hle_us = f_hle;
        s->draw_us = f_draw;
        s->thunk_us = f_thunk;
        s->view_us = f_view;
        s->insns = f_insns;
        s->calls = f_calls;
        s->jit_pct = f_jit_pct;
        s->eip = c ? c->eip : 0u;
        frame_samples_top3(s);
    }
    frame_samples_reset();
    g_pf_totals = cur;
    g_pf_insns = cur_insns;
    g_pf_jit_insns = js.guest_instructions;
    g_pf_win32_calls = cur_calls;

    if ((g_frame_frames % 60u) != 0u) return;

    uint64_t nframes = g_frame_frames >= 60u ? 60u : (g_frame_frames ? g_frame_frames : 1u);
    double dt = now_s > g_frame_log_seconds ? now_s - g_frame_log_seconds : 0.0;
    uint64_t avg_us = (uint64_t)(dt * 1000000.0 / (double)nframes);
    uint64_t insns = frame_log_delta(cur_insns, g_frame_log_insns);
    uint64_t jit_delta = frame_log_delta(js.guest_instructions, g_frame_log_jit_insns);
    unsigned jit_pct = insns > 0u ? (unsigned)((jit_delta * 100u) / insns) : 0u;
    uint64_t guest_delta = frame_log_delta(cur.guest_us, g_frame_log_totals.guest_us);
    uint64_t present_delta = frame_log_delta(cur.present_us, g_frame_log_totals.present_us);
    uint64_t pace_delta = frame_log_delta(cur.pace_us, g_frame_log_totals.pace_us);
    uint64_t metal_delta = frame_log_delta(cur.metal_us, g_frame_log_totals.metal_us);
    uint64_t hle_delta = frame_log_delta(cur.hle_us, g_frame_log_totals.hle_us);
    uint64_t draw_delta = frame_log_delta(cur.draw_us, g_frame_log_totals.draw_us);
    uint64_t thunk_delta = frame_log_delta(cur.thunk_us, g_frame_log_totals.thunk_us);
    uint64_t view_delta = frame_log_delta(cur.view_us, g_frame_log_totals.view_us);
    uint64_t calls_delta = frame_log_delta(ws.calls, g_frame_log_win32_calls);
    uint64_t blocks_delta = frame_log_delta(js.blocks_executed, g_frame_log_jit_blocks);
    uint64_t compiled_delta = frame_log_delta(js.blocks_compiled, g_frame_log_jit_compiled);
    uint64_t flushes_delta = frame_log_delta(js.cache_flushes, g_frame_log_jit_flushes);
    uint64_t unsup_delta = frame_log_delta(js.exit_unsupported, g_frame_log_jit_unsup);
    uint64_t inval_delta = frame_log_delta(js.exit_invalidate, g_frame_log_jit_inval);
    uint64_t budget_delta = frame_log_delta(js.exit_budget, g_frame_log_jit_budget);
    uint64_t jit_ipb = blocks_delta > 0u ? jit_delta / blocks_delta : 0u;

    uint64_t guest_pf = guest_delta / nframes;
    uint64_t outside_pf = avg_us > guest_pf ? avg_us - guest_pf : 0u;
    char unsup[96];
    x86_jit_arm64_unsup_summary(unsup, sizeof(unsup));
    uint64_t interp_ops[X86_INTERP_OP_PROFILE_SIZE];
    x86_interp_op_profile_snapshot(interp_ops);
    for (unsigned i = 0u; i < X86_INTERP_OP_PROFILE_SIZE; i++) {
        uint64_t snap = interp_ops[i];
        interp_ops[i] = frame_log_delta(snap, g_frame_log_interp_ops[i]);
        g_frame_log_interp_ops[i] = snap;
    }
    char interp[160];
    frame_log_top_interp_ops(interp, sizeof(interp), interp_ops);
    uint64_t audio_starts_now = 0u, audio_stops_now = 0u;
    uint32_t audio_connects_now = 0u, audio_restarts_now = 0u;
    tmnf_audio_get_diag(&audio_starts_now, &audio_stops_now,
                        &audio_connects_now, &audio_restarts_now);
    uint64_t audio_starts_delta = frame_log_delta(audio_starts_now, g_audio_diag_starts);
    uint64_t audio_stops_delta = frame_log_delta(audio_stops_now, g_audio_diag_stops);
    uint32_t audio_connects_delta = audio_connects_now >= g_audio_diag_connects
                                        ? audio_connects_now - g_audio_diag_connects : 0u;
    uint32_t audio_restarts_delta = audio_restarts_now >= g_audio_diag_restarts
                                        ? audio_restarts_now - g_audio_diag_restarts : 0u;
    g_audio_diag_starts = audio_starts_now;
    g_audio_diag_stops = audio_stops_now;
    g_audio_diag_connects = audio_connects_now;
    g_audio_diag_restarts = audio_restarts_now;

    startup_log_append("[game] frame %llu: draws=%u triangles=%u elapsed_ms=%llu "
                       "avg_us=%llu max_us=%llu guest_us=%llu outside_us=%llu "
                       "present_us=%llu pace_us=%llu metal_us=%llu d3d9_us=%llu draw_us=%llu "
                       "win32_us=%llu view_us=%llu insns_per_frame=%llu jit_pct=%u "
                       "jit_blocks_pf=%llu jit_compiled_pf=%llu jit_ipb=%llu jit_unsup_pf=%llu "
                       "jit_budget_pf=%llu jit_flushes=%llu jit_inval_exits=%llu "
                       "win32_per_frame=%llu audio=%llu/%llu/%u/%u unsup=%s interp=%s\n",
                       (unsigned long long)g_frame_frames, fs.frame_draws, fs.frame_triangles,
                       (unsigned long long)tmnf_core_elapsed_ms(),
                       (unsigned long long)avg_us,
                       (unsigned long long)g_frame_max_sample.frame_us,
                       (unsigned long long)guest_pf,
                       (unsigned long long)outside_pf,
                       (unsigned long long)(present_delta / nframes),
                       (unsigned long long)(pace_delta / nframes),
                       (unsigned long long)(metal_delta / nframes),
                       (unsigned long long)(hle_delta / nframes),
                       (unsigned long long)(draw_delta / nframes),
                       (unsigned long long)(thunk_delta / nframes),
                       (unsigned long long)(view_delta / nframes),
                       (unsigned long long)(insns / nframes),
                       jit_pct,
                       (unsigned long long)(blocks_delta / nframes),
                       (unsigned long long)(compiled_delta / nframes),
                       (unsigned long long)jit_ipb,
                       (unsigned long long)(unsup_delta / nframes),
                       (unsigned long long)(budget_delta / nframes),
                       (unsigned long long)flushes_delta,
                       (unsigned long long)inval_delta,
                       (unsigned long long)(calls_delta / nframes),
                       (unsigned long long)audio_starts_delta,
                       (unsigned long long)audio_stops_delta,
                       (unsigned)audio_connects_delta,
                       (unsigned)audio_restarts_delta,
                       unsup[0] ? unsup : "none",
                       interp);
    tmnf_audio_log_mix_snapshot();

    char prof[192];
    prof_samples_report(prof, sizeof(prof), 6);
    prof_samples_reset();
    char pcall[160];
    pcall[0] = '\0';
    tmnf_win32_calls_report(pcall, sizeof(pcall), 4);
    char d9forms[96];
    frame_log_d9_forms(d9forms, sizeof(d9forms), 4);
    startup_log_append("[game] frame %llu profile: insns=%llu jit_pct=%u top_eips=%s top_calls=%s top_d9=%s\n",
                       (unsigned long long)g_frame_frames, (unsigned long long)insns, jit_pct,
                       prof, pcall[0] ? pcall : "none", d9forms);
    if (g_frame_frames <= 300u) {
        uint32_t ms[6];
        x86_hle_mipmap_stats(ms);
        startup_log_append("[game] hle mipmap: calls=%u ran=%u declined=(weights=%u fmt16=%u bounds=%u other=%u)\n",
                           ms[0], ms[1], ms[2], ms[3], ms[4], ms[5]);
    }
    {
        uint32_t ps[6], pd[6];
        int any = 0;
        x86_hle_plspot_stats(ps);
        for (int i = 0; i < 6; i++) {
            pd[i] = ps[i] - g_frame_log_pls[i];
            g_frame_log_pls[i] = ps[i];
            if (pd[i]) any = 1;
        }
        if (any) {
            startup_log_append("[game] hle spot: calls=%u ran=%u loops=%u loop_verts=%u loop_ran=%u declined=%u\n",
                               pd[0], pd[1], pd[2], pd[3], pd[4], pd[5]);
        }
    }
    {
        uint32_t ls[6], ld[6];
        int any = 0;
        x86_hle_leaf_stats(ls);
        for (int i = 0; i < 6; i++) {
            ld[i] = ls[i] - g_frame_log_leaf[i];
            g_frame_log_leaf[i] = ls[i];
            if (ld[i]) any = 1;
        }
        if (any) {
            startup_log_append("[game] hle leaf: cmp=%u idxw=%u idx4=%u idx16=%u find=%u isnull=%u\n",
                               ld[0], ld[1], ld[2], ld[3], ld[4], ld[5]);
        }
    }
    {
        uint32_t bs[5], bd[5];
        int any = 0;
        x86_hle_bcbc_stats(bs);
        for (int i = 0; i < 5; i++) {
            bd[i] = bs[i] - g_frame_log_bcbc[i];
            g_frame_log_bcbc[i] = bs[i];
            if (bd[i]) any = 1;
        }
        if (any) {
            startup_log_append("[game] hle cbc: calls=%u ran=%u refills=%u bytes=%u declined=%u\n",
                               bd[0], bd[1], bd[2], bd[3], bd[4]);
        }
    }
    {
        uint32_t fs[8], fd[8];
        int any = 0;
        x86_hle_fid_stats(fs);
        for (int i = 0; i < 8; i++) {
            fd[i] = fs[i] - g_frame_log_fid[i];
            g_frame_log_fid[i] = fs[i];
            if (fd[i]) any = 1;
        }
        if (any) {
            startup_log_append("[game] hle fid: getcnt=%u idxskin=%u idxvert=%u idxvert2=%u idxvis=%u cat=%u all=%u cmp=%u\n",
                               fd[0], fd[1], fd[2], fd[3], fd[4], fd[5], fd[6], fd[7]);
        }
    }
    {
        uint32_t zs[6], zd[6];
        int any = 0;
        x86_hle_zlib_stats(zs);
        for (int i = 0; i < 6; i++) {
            zd[i] = zs[i] - g_frame_log_zlib[i];
            g_frame_log_zlib[i] = zs[i];
            if (zd[i]) any = 1;
        }
        if (any) {
            startup_log_append("[game] hle zlib: calls=%u inits=%u ends=%u in=%u out=%u declined=%u\n",
                               zd[0], zd[1], zd[2], zd[3], zd[4], zd[5]);
        }
    }

    if (g_frame_max_sample.frame_us > 0u &&
        (g_frame_max_sample.frame_us > avg_us + avg_us / 2u ||
         g_frame_max_sample.frame_us > 40000u)) {
        const FrameLogSlowest *s = &g_frame_max_sample;
        char hot[96];
        if (s->hot_n[0] || s->hot_n[1] || s->hot_n[2]) {
            snprintf(hot, sizeof(hot), "0x%08X:%u,0x%08X:%u,0x%08X:%u",
                     s->hot_eip[0], s->hot_n[0], s->hot_eip[1], s->hot_n[1],
                     s->hot_eip[2], s->hot_n[2]);
        } else {
            snprintf(hot, sizeof(hot), "none");
        }
        startup_log_append("[game] frame %llu slowest: frame_us=%llu guest_us=%llu outside_us=%llu "
                           "present_us=%llu pace_us=%llu metal_us=%llu d3d9_us=%llu draw_us=%llu "
                           "win32_us=%llu view_us=%llu insns=%llu calls=%llu jit_pct=%u eip=0x%08X hot=%s\n",
                           (unsigned long long)g_frame_frames,
                           (unsigned long long)s->frame_us,
                           (unsigned long long)s->guest_us,
                           (unsigned long long)s->outside_us,
                           (unsigned long long)s->present_us,
                           (unsigned long long)s->pace_us,
                           (unsigned long long)s->metal_us,
                           (unsigned long long)s->hle_us,
                           (unsigned long long)s->draw_us,
                           (unsigned long long)s->thunk_us,
                           (unsigned long long)s->view_us,
                           (unsigned long long)s->insns,
                           (unsigned long long)s->calls,
                           s->jit_pct,
                           s->eip,
                           hot);
    }

    g_frame_log_seconds = now_s;
    g_frame_log_insns = cur_insns;
    g_frame_log_jit_insns = js.guest_instructions;
    g_frame_log_win32_calls = ws.calls;
    g_frame_log_jit_blocks = js.blocks_executed;
    g_frame_log_jit_compiled = js.blocks_compiled;
    g_frame_log_jit_flushes = js.cache_flushes;
    g_frame_log_jit_unsup = js.exit_unsupported;
    g_frame_log_jit_inval = js.exit_invalidate;
    g_frame_log_jit_budget = js.exit_budget;
    g_frame_log_totals = cur;
    memset(&g_frame_max_sample, 0, sizeof(g_frame_max_sample));
}

int tmnf_game_frame_start(void) {
    if (!g_frame_ready || g_frame_running || !g_tmnf_guest_base) return 0;
    CpuState *c = (CpuState *)(g_tmnf_guest_base + CPU_STATE_ADDR);
    frame_runner_callbacks();
    g_frame_abort = 0;
    g_frame_faulted = 0;
    g_frame_running = 1;
    g_frame_frames = 0u;
    g_frame_start_insn = c->insn_count;
    g_frame_last_result = TMNF_FRAME_RESULT_STOPPED;
    g_frame_last_stop = 0u;
    g_frame_last_eip = c->eip;
    tmnf_core_clear_frame_stop();
    TmnfD3D9FrameStats fs;
    memset(&fs, 0, sizeof(fs));
    tmnf_d3d9_get_frame_stats(&fs);
    startup_log_append("[game] frame loop start: eip=0x%08X presents=%u draws=%u triangles=%u elapsed_ms=%llu\n",
                       c->eip, fs.present_count, fs.frame_draws, fs.frame_triangles,
                       (unsigned long long)tmnf_core_elapsed_ms());
    frame_report_reset(c);
    frame_log_profile_reset(c);
    return 1;
}

void tmnf_game_frame_request_stop(void) { g_frame_abort = 1; }

static int game_frame_step_inner(uint32_t max_instructions) {
    if (!g_frame_ready || !g_frame_running || !g_tmnf_guest_base) return TMNF_FRAME_RESULT_STOPPED;
    CpuState *c = (CpuState *)(g_tmnf_guest_base + CPU_STATE_ADDR);
    if (max_instructions == 0u) max_instructions = TMNF_FRAME_DEFAULT_BUDGET;
    frame_runner_callbacks();
    if (g_frame_abort) {
        frame_runner_log_stop("user", 0u, c);
        g_frame_running = 0;
        g_frame_ready = 0;
        g_frame_abort = 0;
        g_frame_last_result = TMNF_FRAME_RESULT_STOPPED;
        return TMNF_FRAME_RESULT_STOPPED;
    }
    if (g_suspended_call_count == 0 && tmnf_win32_pump_messages()) {
        frame_runner_log_stop("quit", 0u, c);
        g_frame_running = 0;
        g_frame_ready = 0;
        g_frame_abort = 0;
        g_frame_last_result = TMNF_FRAME_RESULT_STOPPED;
        return TMNF_FRAME_RESULT_STOPPED;
    }
    tmnf_core_clear_frame_stop();
    uint64_t remaining_budget = (uint64_t)max_instructions;
    uint32_t stop = STOP_LIMIT;
    int result = TMNF_FRAME_RESULT_BUDGET;
    if (g_suspended_call_count > 0) {
        uint64_t used = 0;
        int resumed = core_resume_suspended(max_instructions, &used);
        if (resumed == 1) {
            stop = STOP_YIELD;
            remaining_budget = 0;
        } else if (resumed == 2) {
            result = TMNF_FRAME_RESULT_STOPPED;
            stop = c->stop_reason;
            remaining_budget = 0;
        } else if (resumed == 3) {
            result = TMNF_FRAME_RESULT_FAULT;
            stop = STOP_FAULT;
            remaining_budget = 0;
        } else {
            remaining_budget = used >= remaining_budget ? 0 : remaining_budget - used;
        }
    }
    uint64_t start_insn = c->insn_count;
    while (remaining_budget > 0 && c->insn_count - start_insn < remaining_budget) {
        if (g_frame_abort) { result = TMNF_FRAME_RESULT_STOPPED; stop = c->stop_reason; break; }
        uint64_t done = c->insn_count - start_insn;
        uint64_t remain = remaining_budget - done;
        uint32_t batch = remain > 100000ULL ? 100000u : (uint32_t)remain;
        if (batch == 0u) break;
        stop = x86_run(batch);
        if (stop == STOP_YIELD) {
            if (c->eip == HOST_RETURN_ADDR) { result = TMNF_FRAME_RESULT_STOPPED; break; }
            if (g_guest_call_suspending) {
                /* 0.16.71: a dialog callback parked inside its modal message
                 * loop; keep the top-level state for the next frame step. */
                core_commit_parent_suspension(c);
                stop = STOP_YIELD;
                result = TMNF_FRAME_RESULT_BUDGET;
                break;
            }
            if (tmnf_core_frame_stop_requested()) { result = TMNF_FRAME_RESULT_PRESENT; break; }
            if (g_frame_abort) { result = TMNF_FRAME_RESULT_STOPPED; break; }
            c->stop_reason = STOP_LIMIT;
            continue;
        }
        if (stop == STOP_LIMIT) {
            if (g_frame_abort) { result = TMNF_FRAME_RESULT_STOPPED; break; }
            if (tmnf_core_frame_stop_requested()) { result = TMNF_FRAME_RESULT_PRESENT; break; }
            /* 0.16.49: only a full 100k-instruction batch boundary is a valid
             * time sample now that handled thunks no longer yield; sampling
             * after Present or another stop picked thunk return sites. */
            frame_sample_eip(c->eip);
            prof_sample_eip(c->eip);
            c->stop_reason = STOP_LIMIT;
            continue;
        }
        if (stop == STOP_THUNK) {
            (void)tmnf_core_dispatch_thunk(c, c->thunk_id);
            if (g_guest_call_suspending) {
                /* 0.16.71: the dialog proc parked in its modal message loop;
                 * keep the top-level state for the next frame step. */
                core_commit_parent_suspension(c);
                stop = STOP_YIELD;
                result = TMNF_FRAME_RESULT_BUDGET;
                break;
            }
            if (c->stop_reason == STOP_UNIMPL) { result = TMNF_FRAME_RESULT_STOPPED; break; }
            c->stop_reason = STOP_LIMIT;
            continue;
        }
        if (stop == STOP_FAULT) { result = TMNF_FRAME_RESULT_FAULT; break; }
        result = TMNF_FRAME_RESULT_STOPPED;
        break;
    }
    g_frame_last_stop = stop;
    g_frame_last_eip = c->eip;
    g_frame_last_result = (uint32_t)result;
    if (result == TMNF_FRAME_RESULT_PRESENT) {
        g_frame_frames++;
        tmnf_core_clear_frame_stop();
        frame_report_reset(c);
        return TMNF_FRAME_RESULT_PRESENT;
    }
    if (result == TMNF_FRAME_RESULT_FAULT) {
        startup_log_stop(c, g_frame_start_insn, stop, g_frame_image_base, g_frame_image_size);
        frame_runner_log_stop("fault", stop, c);
        g_frame_faulted = 1;
        g_frame_running = 0;
        g_frame_ready = 0;
        g_frame_abort = 0;
        return TMNF_FRAME_RESULT_FAULT;
    }
    if (result == TMNF_FRAME_RESULT_STOPPED) {
        if (g_frame_abort) {
            frame_runner_log_stop("user", stop, c);
        } else if (stop == STOP_LIMIT) {
            frame_runner_log_stop("quit", stop, c);
        } else {
            startup_log_stop(c, g_frame_start_insn, stop, g_frame_image_base, g_frame_image_size);
            frame_runner_log_stop("exit", stop, c);
        }
        g_frame_running = 0;
        g_frame_ready = 0;
        g_frame_abort = 0;
        return TMNF_FRAME_RESULT_STOPPED;
    }
    /* The frame is not done (another budget step follows): report where the
     * guest is when this frame has run long. */
    if (g_frame_report_seconds <= 0.0) frame_report_reset(c);
    frame_report_sample(c->eip);
    double report_now = core_now_seconds();
    if (report_now - g_frame_report_seconds >= 5.0 ||
        (c->insn_count >= g_frame_report_insn &&
         c->insn_count - g_frame_report_insn >= 200000000ULL)) {
        frame_report_log(c, stop);
        frame_report_reset(c);
    }
    return TMNF_FRAME_RESULT_BUDGET;
}

int tmnf_game_frame_step(uint32_t max_instructions) {
    double started_s = core_now_seconds();
    int result = game_frame_step_inner(max_instructions);
    double ended_s = core_now_seconds();
    if (ended_s > started_s)
        g_guest_us_total += (uint64_t)((ended_s - started_s) * 1000000.0);
    if (result == TMNF_FRAME_RESULT_PRESENT) frame_log_on_present();
    return result;
}

void tmnf_game_frame_get_info(TmnfFrameInfo *out) {
    if (!out) return;
    memset(out, 0, sizeof(*out));
    out->ready = g_frame_ready;
    out->running = g_frame_running;
    out->faulted = g_frame_faulted;
    out->last_result = g_frame_last_result;
    out->stop_reason = g_frame_last_stop;
    out->stop_eip = g_frame_last_eip;
    out->frames = g_frame_frames;
    if (g_tmnf_guest_base) {
        CpuState *c = (CpuState *)(g_tmnf_guest_base + CPU_STATE_ADDR);
        out->instructions = c->insn_count;
    }
    TmnfD3D9FrameStats fs;
    memset(&fs, 0, sizeof(fs));
    tmnf_d3d9_get_frame_stats(&fs);
    out->present_count = fs.present_count;
    out->draws = fs.frame_draws;
    out->triangles = fs.frame_triangles;
}

size_t tmnf_game_log_length(void) {
    /* 0.16.44: g_log_len is kept current by every write; no per-step strlen. */
    if (!g_startup_log[0]) return 0u;
    return tmnf_win32_log_length();
}

int tmnf_game_log_next_line(size_t offset, char *out, size_t cap, size_t *next_offset) {
    if (next_offset) *next_offset = offset;
    size_t len = g_startup_log[0] ? tmnf_win32_log_length() : 0u;
    if (offset >= len) return 0;
    const char *start = g_startup_log + offset;
    const char *nl = (const char *)memchr(start, '\n', len - offset);
    if (!nl) return 0;
    size_t n = (size_t)(nl - start);
    if (out && cap > 0u) {
        size_t copy = n < cap - 1u ? n : cap - 1u;
        memcpy(out, start, copy);
        out[copy] = '\0';
    }
    if (next_offset) *next_offset = offset + n + 1u;
    return 1;
}

static int g_frame_test_present_every = 0;
static int g_frame_test_countdown = 0;

static int frame_test_thunk(void *context, void *cpu_ptr, uint32_t thunk_id) {
    (void)context;
    (void)thunk_id;
    CpuState *c = (CpuState *)cpu_ptr;
    uint32_t esp = c->gpr[REG_ESP];
    uint32_t ret = 0u;
    if (startup_guest_read32(esp, &ret)) c->eip = ret;
    c->gpr[REG_ESP] = esp + 4u;
    if (g_frame_test_present_every > 0) {
        if (--g_frame_test_countdown <= 0) {
            g_frame_test_countdown = g_frame_test_present_every;
            tmnf_core_request_frame_stop();
            /* Match D3D9 Present: ask for a frame stop and yield so the frame
             * runner presents right here instead of running the full batch. */
            c->stop_reason = STOP_YIELD;
        }
    }
    return 1;
}

static int frame_test_setup(uint8_t *memory, uint32_t mem_size,
                            const uint8_t *code, uint32_t code_len,
                            uint32_t image_base, uint32_t image_size) {
    if (!tmnf_core_init(memory, mem_size)) return 0;
    tmnf_win32_reset(NULL);
    tmnf_win32_set_log(g_startup_log, sizeof(g_startup_log));
    if (code_len > mem_size - TMNF_SELF_TEST_CODE_ADDR) return 0;
    memcpy(memory + TMNF_SELF_TEST_CODE_ADDR, code, code_len);
    CpuState *c = (CpuState *)(memory + CPU_STATE_ADDR);
    c->gpr[REG_ESP] = TMNF_SELF_TEST_STACK_TOP - 0x10u;
    c->gpr[REG_EBP] = TMNF_SELF_TEST_STACK_TOP - 0x10u;
    c->eip = TMNF_SELF_TEST_CODE_ADDR;
    c->eflags = 0x00000202u;
    frame_runner_reset_state();
    g_frame_ready = 1;
    g_frame_image_base = image_base;
    g_frame_image_size = image_size;
    g_frame_last_eip = c->eip;
    g_frame_thunk_fn = frame_test_thunk;
    return 1;
}

const TmnfFrameSelfTestResult *tmnf_frame_runner_self_test(void) {
    static TmnfFrameSelfTestResult r;
    memset(&r, 0, sizeof(r));
    g_startup_log[0] = '\0';
    uint8_t *saved_base = g_tmnf_guest_base;
    uint32_t saved_size = g_tmnf_guest_size;
    const uint32_t mem_size = 8u * 1024u * 1024u;
    uint8_t *memory = (uint8_t *)calloc(1u, mem_size);
    if (!memory) {
        startup_log_append("Frame runner self-test FAIL: no guest memory\n");
        return &r;
    }
    g_tmnf_guest_base = memory;
    g_tmnf_guest_size = mem_size;
    static const uint8_t loop_code[] = {
        0xE8, 0xFB, 0xEF, 0x3F, 0x01, /* call 0x01800000 (THUNK_BASE_ADDR) */
        0xEB, 0xF9                    /* jmp 0x00401000 */
    };
    static const uint8_t fault_code[] = {
        0xA1, 0xF0, 0xFF, 0xFF, 0xFF, /* mov eax, [0xFFFFFFF0] */
        0xC3                          /* ret */
    };
    g_frame_test_present_every = 1;
    g_frame_test_countdown = 1;
    if (frame_test_setup(memory, mem_size, loop_code, (uint32_t)sizeof(loop_code),
                         0x00400000u, 0x00020000u) &&
        tmnf_game_frame_start()) {
        int first = tmnf_game_frame_step(TMNF_FRAME_DEFAULT_BUDGET);
        TmnfFrameInfo info;
        memset(&info, 0, sizeof(info));
        tmnf_game_frame_get_info(&info);
        r.resume_reached_present = (first == TMNF_FRAME_RESULT_PRESENT && info.frames == 1u) ? 1 : 0;
        int all_present = 1;
        for (int i = 1; i < 60; i++) {
            int step = tmnf_game_frame_step(TMNF_FRAME_DEFAULT_BUDGET);
            if (step != TMNF_FRAME_RESULT_PRESENT) { all_present = 0; break; }
        }
        tmnf_game_frame_get_info(&info);
        r.frames = info.frames;
        r.frames_increased = (all_present && info.frames == 60u) ? 1 : 0;
        r.periodic_logged = strstr(g_startup_log, "[game] frame 60:") != NULL ? 1 : 0;
        r.log_has_start = strstr(g_startup_log, "[game] frame loop start:") != NULL ? 1 : 0;
        tmnf_game_frame_request_stop();
        int stopped = tmnf_game_frame_step(TMNF_FRAME_DEFAULT_BUDGET);
        tmnf_game_frame_get_info(&info);
        r.stop_ended_loop = (stopped == TMNF_FRAME_RESULT_STOPPED && info.running == 0) ? 1 : 0;
        r.log_has_stop = strstr(g_startup_log, "[game] frame loop stop: reason=user") != NULL ? 1 : 0;
    }
    g_frame_test_present_every = 0;
    g_frame_test_countdown = 0;
    if (frame_test_setup(memory, mem_size, fault_code, (uint32_t)sizeof(fault_code),
                         0x00400000u, 0x00020000u) &&
        tmnf_game_frame_start()) {
        int fstep = tmnf_game_frame_step(TMNF_FRAME_DEFAULT_BUDGET);
        TmnfFrameInfo info;
        memset(&info, 0, sizeof(info));
        tmnf_game_frame_get_info(&info);
        r.fault_stop_reason = info.stop_reason;
        r.fault_stopped = (fstep == TMNF_FRAME_RESULT_FAULT && info.faulted != 0 &&
                           info.running == 0) ? 1 : 0;
        r.fault_reported = (strstr(g_startup_log, "[game] stop: stop=4 (fault) eip=0x00401000") != NULL &&
                            strstr(g_startup_log, "[game] regs:") != NULL &&
                            strstr(g_startup_log, "[game] code at eip=0x00401000: A1 F0 FF FF FF") != NULL &&
                            strstr(g_startup_log, "[game] frame loop stop: reason=fault") != NULL) ? 1 : 0;
    }
    r.passed = (r.resume_reached_present && r.frames_increased && r.periodic_logged &&
                r.stop_ended_loop && r.fault_stopped && r.fault_reported &&
                r.log_has_start && r.log_has_stop && r.frames >= 60u) ? 1 : 0;
    startup_log_append("Frame runner self-test %s: resume=%d frames=%llu periodic=%d stop=%d fault=%d fault_report=%d start_log=%d stop_log=%d\n",
                       r.passed ? "PASS" : "FAIL", r.resume_reached_present,
                       (unsigned long long)r.frames, r.periodic_logged, r.stop_ended_loop,
                       r.fault_stopped, r.fault_reported, r.log_has_start, r.log_has_stop);
    tmnf_core_set_callbacks(NULL);
    tmnf_win32_reset(NULL);
    g_frame_thunk_fn = NULL;
    frame_runner_reset_state();
    g_tmnf_guest_base = saved_base;
    g_tmnf_guest_size = saved_size;
    free(memory);
    return &r;
}

/* 0.15.8: run a tiny guest snippet that reads outside guest memory
 * (mov eax, [0xFFFFFFF0]) through the same fault report as startup, then the
 * D3D9/Win32 summaries, so a test can check tmnf_startup_last_log(). */
const TmnfStartupResult *tmnf_startup_fault_self_test(void) {
    memset(&g_startup_result, 0, sizeof(g_startup_result));
    g_startup_log[0] = '\0';
    uint8_t *saved_base = g_tmnf_guest_base;
    uint32_t saved_size = g_tmnf_guest_size;
    const uint32_t mem_size = 8u * 1024u * 1024u;
    uint8_t *memory = (uint8_t *)calloc(1u, mem_size);
    if (!memory) {
        startup_log_append("Fault self-test FAIL: no guest memory\n");
        return &g_startup_result;
    }
    if (!tmnf_core_init(memory, mem_size)) {
        startup_log_append("Fault self-test FAIL: core init failed\n");
        free(memory);
        g_tmnf_guest_base = saved_base;
        g_tmnf_guest_size = saved_size;
        return &g_startup_result;
    }
    tmnf_win32_reset(NULL);
    tmnf_win32_set_log(g_startup_log, sizeof(g_startup_log));

    static const uint8_t code[] = {
        0xA1, 0xF0, 0xFF, 0xFF, 0xFF,  /* mov eax, [0xFFFFFFF0] */
        0xC3                            /* ret (not reached) */
    };
    memcpy(memory + TMNF_SELF_TEST_CODE_ADDR, code, sizeof(code));
    CpuState *c = (CpuState *)(memory + CPU_STATE_ADDR);
    const uint32_t stack = TMNF_SELF_TEST_STACK_TOP;
    for (uint32_t i = 0u; i < 8u; i++) {
        mem_w32(c, stack + i * 4u, 0x5A5A0000u + i);
    }
    c->gpr[REG_EAX] = 0xAAAAAAAAu;
    c->gpr[REG_EBX] = 0xBBBBBBBBu;
    c->gpr[REG_ECX] = 0xCCCCCCCCu;
    c->gpr[REG_EDX] = 0xDDDDDDDDu;
    c->gpr[REG_ESI] = 0x51515151u;
    c->gpr[REG_EDI] = 0x71717171u;
    c->gpr[REG_EBP] = stack + 0x40u;
    c->gpr[REG_ESP] = stack;
    c->eflags = 0x00000202u;
    c->eip = TMNF_SELF_TEST_CODE_ADDR;

    uint64_t start_insn = c->insn_count;
    uint32_t stop = x86_run(16u);
    startup_log_stop(c, start_insn, stop, 0x00400000u, 0x00020000u);
    /* The summaries use TMNFWin32's log_append; they must not overwrite the
     * [game] fault lines written by startup_log_append. */
    tmnf_d3d9_log_missing_summary();
    tmnf_win32_log_summary();
    g_startup_result.stop_reason = stop;
    g_startup_result.stop_eip = c->eip;
    g_startup_result.instructions = c->insn_count;
    g_startup_result.passed = (stop == STOP_FAULT && c->fault_kind == FAULT_DATA &&
                               c->fault_addr == 0xFFFFFFF0u) ? 1 : 0;
    startup_log_append("Fault self-test %s: stop=%u eip=0x%08X fault_kind=%s fault_addr=0x%08X instructions=%llu\n",
                       g_startup_result.passed ? "PASS" : "FAIL", stop, c->eip,
                       fault_kind_name(c->fault_kind), c->fault_addr,
                       (unsigned long long)(c->insn_count - start_insn));

    tmnf_core_set_callbacks(NULL);
    tmnf_win32_reset(NULL);
    g_tmnf_guest_base = saved_base;
    g_tmnf_guest_size = saved_size;
    free(memory);
    return &g_startup_result;
}

/* 0.15.9: the game's copy loop at TmForever.exe offset 0xC954 reads
 * [esi+3] from a bad pointer (8A 46 03 = mov al, [esi+3]). Run that
 * snippet with a bad esi through the fault report so a test can check the
 * exported log shows the faulting instruction, the address and the regs. */
const TmnfStartupResult *tmnf_startup_copy_fault_self_test(void) {
    memset(&g_startup_result, 0, sizeof(g_startup_result));
    g_startup_log[0] = '\0';
    uint8_t *saved_base = g_tmnf_guest_base;
    uint32_t saved_size = g_tmnf_guest_size;
    const uint32_t mem_size = 8u * 1024u * 1024u;
    uint8_t *memory = (uint8_t *)calloc(1u, mem_size);
    if (!memory) {
        startup_log_append("Copy fault self-test FAIL: no guest memory\n");
        return &g_startup_result;
    }
    if (!tmnf_core_init(memory, mem_size)) {
        startup_log_append("Copy fault self-test FAIL: core init failed\n");
        free(memory);
        g_tmnf_guest_base = saved_base;
        g_tmnf_guest_size = saved_size;
        return &g_startup_result;
    }
    tmnf_win32_reset(NULL);
    tmnf_win32_set_log(g_startup_log, sizeof(g_startup_log));

    static const uint8_t code[] = {
        0x8A, 0x46, 0x03,  /* mov al, [esi+3] */
        0x88, 0x47, 0x03,  /* mov [edi+3], al */
        0x83, 0xEE, 0x01,  /* sub esi, 1 */
        0xC3               /* ret (not reached) */
    };
    memcpy(memory + TMNF_SELF_TEST_CODE_ADDR, code, sizeof(code));
    CpuState *c = (CpuState *)(memory + CPU_STATE_ADDR);
    c->gpr[REG_EAX] = 0x00000000u;
    c->gpr[REG_EBX] = 0x06DB0600u;
    c->gpr[REG_ECX] = 0x9F47C4CCu;
    c->gpr[REG_EDX] = 0x00000003u;
    c->gpr[REG_ESI] = 0x9F47C4C9u;
    c->gpr[REG_EDI] = 0xA682C829u;
    c->gpr[REG_EBP] = 0x003FE864u;
    c->gpr[REG_ESP] = 0x003FE85Cu;
    c->eflags = 0x00200286u;
    c->eip = TMNF_SELF_TEST_CODE_ADDR;

    uint64_t start_insn = c->insn_count;
    uint32_t stop = x86_run(16u);
    startup_log_stop(c, start_insn, stop, 0x00400000u, 0x00A00000u);
    tmnf_d3d9_log_missing_summary();
    tmnf_win32_log_summary();
    g_startup_result.stop_reason = stop;
    g_startup_result.stop_eip = c->eip;
    g_startup_result.instructions = c->insn_count;
    g_startup_result.passed = (stop == STOP_FAULT && c->fault_kind == FAULT_DATA &&
                               c->fault_addr == 0x9F47C4CCu) ? 1 : 0;
    startup_log_append("Copy fault self-test %s: stop=%u eip=0x%08X fault_kind=%s fault_addr=0x%08X instructions=%llu\n",
                       g_startup_result.passed ? "PASS" : "FAIL", stop, c->eip,
                       fault_kind_name(c->fault_kind), c->fault_addr,
                       (unsigned long long)(c->insn_count - start_insn));

    tmnf_core_set_callbacks(NULL);
    tmnf_win32_reset(NULL);
    g_tmnf_guest_base = saved_base;
    g_tmnf_guest_size = saved_size;
    free(memory);
    return &g_startup_result;
}

const char *tmnf_startup_last_log(void) {
    return g_startup_log;
}

/* 0.16.1: verify that a long startup log keeps its earliest lines and never
 * inserts the old "earlier startup lines truncated" line. */
const TmnfStartupResult *tmnf_startup_log_full_self_test(void) {
    memset(&g_startup_result, 0, sizeof(g_startup_result));
    g_startup_log[0] = '\0';
    startup_log_append("[logtest] first early line\n");
    char filler[1024];
    memset(filler, 'x', sizeof(filler) - 2u);
    filler[sizeof(filler) - 2u] = '\n';
    filler[sizeof(filler) - 1u] = '\0';
    for (int i = 0; i < 400; i++) {
        startup_log_append("[logtest] line %05d %s", i, filler);
    }
    startup_log_append("[logtest] last line after filler\n");
    size_t len = strlen(g_startup_log);
    int ok = (len > 262144u &&
              strstr(g_startup_log, "[logtest] first early line") != NULL &&
              strstr(g_startup_log, "[logtest] last line after filler") != NULL &&
              strstr(g_startup_log, "earlier startup lines truncated") == NULL) ? 1 : 0;
    g_startup_result.passed = ok;
    startup_log_append("Log full self-test %s: bytes=%u\n", ok ? "PASS" : "FAIL", (unsigned)len);
    return &g_startup_result;
}
