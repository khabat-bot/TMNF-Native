#ifndef TMNFCORE_H
#define TMNFCORE_H

#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Native host table for HLE opcodes and Win32 thunk traps. */
typedef struct TmnfCoreCallbacks {
    void *context;
    int (*hle)(void *context, void *cpu, uint8_t id);
    int (*thunk)(void *context, void *cpu, uint32_t thunk_id);
} TmnfCoreCallbacks;

typedef struct TmnfSelfTestResult {
    int passed;
    int hle_called;
    uint32_t stop_reason;
    uint32_t final_eax;
    uint32_t final_ebx;
    uint32_t final_ecx;
    uint32_t final_edx;
    uint32_t final_eip;
    uint32_t final_eflags;
    uint64_t instructions;
    uint32_t memory_bytes;
    uint32_t code_bytes;
} TmnfSelfTestResult;

typedef struct TmnfPeInfo {
    int ok;
    int refused;
    uint32_t image_base;
    uint32_t preferred_base;
    uint32_t entry_point;
    uint32_t image_size;
    uint32_t section_count;
    uint32_t relocations_applied;
    uint32_t imports_resolved;
} TmnfPeInfo;

typedef uint32_t (*TmnfPeImportResolve)(void *context, const char *dll, const char *name);

typedef struct TmnfPeSelfTestResult {
    int passed;
    int loaded;
    int entry_reached;
    int hle_called;
    int refused_bad_pe;
    uint32_t hle_number;
    uint32_t call_eax;
    uint32_t call_ebx;
    uint32_t call_ecx;
    uint32_t call_edx;
    uint32_t call_return_eip;
    uint32_t stop_reason;
    uint32_t final_eip;
    uint32_t entry_point;
    uint32_t image_base;
    uint32_t preferred_base;
    uint32_t section_count;
    uint32_t relocations_applied;
    uint32_t pe_bytes;
    uint64_t instructions;
} TmnfPeSelfTestResult;

typedef struct TmnfStartupResult {
    int passed;
    int used_synthetic;
    int loaded;
    int entry_reached;
    int imports_resolved;
    int implemented_imports;
    int calls;
    int missing_calls;
    uint32_t stop_reason;
    uint32_t stop_eip;
    uint32_t entry_point;
    uint32_t image_base;
    uint32_t preferred_base;
    uint32_t section_count;
    uint32_t relocations_applied;
    uint32_t pe_bytes;
    uint64_t instructions;
} TmnfStartupResult;

/* The host owns the guest memory and gives its base pointer to the core. */
int tmnf_core_init(uint8_t *memory, uint32_t size);
void tmnf_core_set_callbacks(const TmnfCoreCallbacks *callbacks);

/* Re-entrant guest call used by WndProc, timer callbacks and _initterm. */
uint32_t tmnf_core_call_guest(uint32_t addr, const uint32_t *args, int nargs);
/* 0.16.71: a window/dialog procedure call that the frame runner may park
 * while the guest pumps an empty modal message loop (the launcher's own
 * Configuration dialog runs its DoModal inside DispatchMessageW). */
uint32_t tmnf_core_call_guest_yieldable(uint32_t addr, const uint32_t *args, int nargs);
/* True while a yieldable callback may be parked and resumed later. */
int tmnf_core_callback_can_yield(void);
/* Called by GetMessageW when the queue is empty so an idle modal loop parks
 * and the app can handle the launcher panel between frame steps. */
void tmnf_core_request_callback_yield(void);
/* 0.16.71: bounds for re-entrant guest callbacks. The launcher's dialog
 * initialization parses every translation file, which takes far more than the
 * game's default callback budget; the Win32 layer raises it for the launcher. */
void tmnf_core_set_guest_call_budget(uint64_t max_instructions, double timeout_seconds);
/* Ask the frame runner to stop after the current API call (D3D9 Present). */
void tmnf_core_request_frame_stop(void);
void tmnf_core_clear_frame_stop(void);
int tmnf_core_frame_stop_requested(void);

/* Runs the hand-assembled x86 blob and returns the last result. */
const TmnfSelfTestResult *tmnf_self_test_run(void);

/* Loads a PE32 x86 image into guest memory. force_base == 0 uses its preferred base. */
int tmnf_pe_load(uint8_t *guest_memory, uint32_t guest_size,
                 const uint8_t *file, uint32_t file_size,
                 uint32_t force_base, TmnfPeInfo *info,
                 char *log, size_t log_cap);
int tmnf_pe_load_ex(uint8_t *guest_memory, uint32_t guest_size,
                    const uint8_t *file, uint32_t file_size,
                    uint32_t force_base, TmnfPeImportResolve resolve,
                    void *resolve_context, TmnfPeInfo *info,
                    char *log, size_t log_cap);

/* Runs the synthetic PE test and a bad-file refusal check. */
const TmnfPeSelfTestResult *tmnf_pe_self_test_run(void);
const char *tmnf_pe_last_log(void);

/* Step 4 startup path: synthetic import test or an imported app-private exe. */
const TmnfStartupResult *tmnf_startup_run_synthetic(void);
const TmnfStartupResult *tmnf_startup_run_file(const char *exe_path, const char *game_root);
/* 0.16.68: run an imported exe with a Win32 command line (the launcher passes
 * e.g. /bench or userdir=... to TmForever.exe). */
const TmnfStartupResult *tmnf_startup_run_file_args(const char *exe_path, const char *game_root,
                                                    const char *arguments);
/* 0.16.5: frame runner. After the imported game stops at its first Present
 * (STOP_YIELD), these calls resume the CPU for one frame or a per-frame
 * instruction budget, present/yield again, stop cleanly, or report a fault. */
#define TMNF_FRAME_RESULT_BUDGET  0
#define TMNF_FRAME_RESULT_PRESENT 1
#define TMNF_FRAME_RESULT_STOPPED 2
#define TMNF_FRAME_RESULT_FAULT   3
#define TMNF_FRAME_DEFAULT_BUDGET 2000000u

typedef struct TmnfFrameInfo {
    int ready;
    int running;
    int faulted;
    uint32_t last_result;
    uint32_t stop_reason;
    uint32_t stop_eip;
    uint64_t frames;
    uint64_t instructions;
    uint32_t present_count;
    uint32_t draws;
    uint32_t triangles;
} TmnfFrameInfo;

int tmnf_game_frame_ready(void);
/* Starts the frame loop after startup reached the first Present. */
int tmnf_game_frame_start(void);
/* Resumes the game until the next Present, the per-frame budget, Stop, or a
 * stop/fault. max_instructions == 0 uses TMNF_FRAME_DEFAULT_BUDGET. */
int tmnf_game_frame_step(uint32_t max_instructions);
/* Safe to call from any thread; ends the current frame loop cleanly. */
void tmnf_game_frame_request_stop(void);
void tmnf_game_frame_get_info(TmnfFrameInfo *out);
/* Incremental read of the game log (same buffer as tmnf_startup_last_log). */
size_t tmnf_game_log_length(void);
int tmnf_game_log_next_line(size_t offset, char *out, size_t cap, size_t *next_offset);
/* 0.16.6: milliseconds since this game startup began (0 before startup). */
uint64_t tmnf_core_elapsed_ms(void);
/* 0.16.5: frame runner self-test: resume to next Present, frame counting,
 * Stop ending the loop, and a fault stopping it with its full report. */
typedef struct TmnfFrameSelfTestResult {
    int passed;
    int resume_reached_present;
    int frames_increased;
    int periodic_logged;
    int stop_ended_loop;
    int fault_stopped;
    int fault_reported;
    int log_has_start;
    int log_has_stop;
    uint64_t frames;
    uint32_t fault_stop_reason;
} TmnfFrameSelfTestResult;
const TmnfFrameSelfTestResult *tmnf_frame_runner_self_test(void);
/* 0.15.8: runs a guest data fault and leaves its report in the last log. */
const TmnfStartupResult *tmnf_startup_fault_self_test(void);
/* 0.15.9: runs the game's copy-loop read ([esi+3]) from a bad pointer. */
const TmnfStartupResult *tmnf_startup_copy_fault_self_test(void);
/* 0.16.1: keeps early lines of a long exported startup log (no truncation line). */
const TmnfStartupResult *tmnf_startup_log_full_self_test(void);
const char *tmnf_startup_last_log(void);

#ifdef __cplusplus
}
#endif

#endif
