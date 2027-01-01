#ifndef TMNFWIN32_H
#define TMNFWIN32_H

#include <stdint.h>
#include <stddef.h>

typedef struct TmnfWin32Stats {
    int imports;
    int implemented_imports;
    int calls;
    int missing_calls;
} TmnfWin32Stats;

void tmnf_win32_reset(const char *game_root);
/* 0.16.68: launch the Win32 layer for a chosen executable and command line
 * (for example TmForeverLauncher.exe or TmForever.exe). `reset` keeps the
 * default C:\TrackMania\TmForever.exe for self-tests. */
void tmnf_win32_reset_launch(const char *game_root, const char *exe_path, const char *arguments);
/* 0.16.68: a ShellExecute on an .exe sets a pending launch request that the
 * app frame loop takes over after stopping the current guest image. */
int tmnf_win32_take_launch_request(char *exe_path, size_t exe_cap,
                                   char *arguments, size_t args_cap);
int tmnf_win32_launch_pending(void);
/* 0.16.71: TMNF launcher window for the app's launcher panel. While the
 * launcher's dialog is open for input, ui_available() is 1 and a JSON snapshot
 * lists the visible dialogs, their controls, combo/tab items and state. The
 * app sends taps and values back with the ui_* calls. All of these run on the
 * game queue between guest steps. */
int tmnf_win32_ui_available(void);
uint32_t tmnf_win32_ui_generation(void);
int tmnf_win32_ui_snapshot(char *buf, size_t cap);
int tmnf_win32_ui_click(uint32_t hwnd);
int tmnf_win32_ui_select(uint32_t hwnd, int index);
int tmnf_win32_ui_set_text(uint32_t hwnd, const char *text);
int tmnf_win32_ui_set_track(uint32_t hwnd, int value);
/* 0.16.72: pixels of a launcher image control's bitmap (e.g. the main
 * dialog logo) as RGBA8888, top-down. Returns the byte count needed
 * (width * height * 4) or 0 when the control has no bitmap. The app draws
 * the launcher window natively from the snapshot and this image. */
size_t tmnf_win32_ui_image(uint32_t hwnd, uint8_t *out, size_t cap,
                           uint32_t *out_w, uint32_t *out_h);
/* 0.16.12: basename of the last image file (.tga/.dds/.bmp/.png/.jpg) the
 * game opened for reading, used to name textures created through D3DX from
 * memory so draw logs show the file each texture came from. */
const char *tmnf_win32_last_read_image(void);
/* 0.16.74: basename of the last sound file (.wav/.ogg/.mp3) opened for
 * reading, attached to OpenAL buffers for the source start log lines. */
const char *tmnf_win32_last_read_sound(void);
void tmnf_win32_set_image_base(uint32_t image_base);
void tmnf_win32_set_log(char *buf, size_t cap);
/* 0.16.44: O(1) log cursor updates for TMNFCore and the game log reader. */
void tmnf_win32_log_commit(char *buf, size_t cap, size_t used);
size_t tmnf_win32_log_length(void);
/* Recomputed log length after TMNFCore writes the startup log directly. */
void tmnf_win32_log_resync(char *buf, size_t cap);
/* Last 4 Win32/D3D9 calls with their guest ret addresses (fault report). */
void tmnf_win32_note_hle_call(const char *line);
/* 0.16.45: compact D3D9 call note (no formatting on the hot path). */
void tmnf_win32_note_d3d9_call(uint32_t obj_type, uint32_t slot, uint32_t ret);
int tmnf_win32_fault_calls(char *out, size_t cap);
uint32_t tmnf_win32_register_import(const char *dll, const char *name);
int tmnf_win32_thunk(void *context, void *cpu, uint32_t thunk_id);
/* 0.16.59: inline handler for the hot kernel32 imports (GetLastError,
 * SetLastError, Tls/Fls get/set, QPC, Enter/LeaveCriticalSection, ...).
 * Returns 1 when handled without the generic thunk bookkeeping. */
int tmnf_win32_try_fast_thunk(void *cpu, uint32_t thunk_id);
void tmnf_win32_get_stats(TmnfWin32Stats *out);
void tmnf_win32_log_line(const char *line);
void tmnf_win32_log_summary(void);
/* 0.16.5: runs due Win32 timers and reports a posted WM_QUIT between game
 * frames. Returns 1 when WM_QUIT has been posted. */
int tmnf_win32_pump_messages(void);
/* 0.16.24: touch and on-screen input state the game reads: keyboard virtual
 * keys, the client cursor, mouse buttons and the Win32 input message queue. */
void tmnf_win32_input_key(uint32_t vk, uint32_t dik, int extended, int down);
void tmnf_win32_input_char(uint32_t ch);
void tmnf_win32_input_mouse_move(int32_t x, int32_t y);
void tmnf_win32_input_mouse_button(uint32_t button, int down);
void tmnf_win32_input_release_all(void);
void tmnf_win32_set_cursor_client(int32_t x, int32_t y);
void tmnf_win32_get_cursor_client(int32_t *x, int32_t *y);
int tmnf_win32_input_self_test(char *log, size_t log_cap);
uint32_t tmnf_win32_heap_alloc(uint32_t size, int zero);
void tmnf_win32_heap_free(uint32_t ptr);
/* 0.16.16: bytes left in the guest heap window plus reusable freed blocks. */
uint32_t tmnf_win32_heap_available(void);
/* 0.16.34: the Win32 calls and the heap allocation sites (guest return address,
 * API name, count, size) seen since the last report, for the slow-frame log so
 * a phone log shows what a long frame runs and what holds the heap. Clears the
 * window. Returns the length written to out. */
int tmnf_win32_heap_report(char *out, size_t cap);
/* 0.16.53: top Win32 imports called since the last report (counts per import),
 * for the 60-frame frame-log profile line. Clears the per-import counters. */
int tmnf_win32_calls_report(char *out, size_t cap, int max_calls);
/* Guest heap cursor, for self-tests that swap in their own guest memory.
 * rewind(0) starts at WIN32_HEAP_START; a saved mark restores the cursor. */
uint32_t tmnf_win32_heap_mark(void);
void tmnf_win32_heap_rewind(uint32_t mark);
int tmnf_win32_heap_self_test(char *log, size_t log_cap);
int tmnf_win32_fls_self_test(char *log, size_t log_cap);
int tmnf_win32_openal_self_test(char *log, size_t log_cap);
int tmnf_win32_loop_self_test(char *log, size_t log_cap);
int tmnf_win32_fs_self_test(const char *game_root, char *log, size_t log_cap);
int tmnf_win32_mapping_self_test(char *log, size_t log_cap);
int tmnf_win32_thread_self_test(char *log, size_t log_cap);
int tmnf_jit_hook_self_test(char *log, size_t log_cap);
int tmnf_win32_compat_self_test(char *log, size_t log_cap);
int tmnf_win32_winmm_self_test(const char *game_root, char *log, size_t log_cap);
int tmnf_win32_ws2_self_test(char *log, size_t log_cap);
int tmnf_win32_rpc_self_test(char *log, size_t log_cap);
int tmnf_win32_netapi_self_test(char *log, size_t log_cap);
int tmnf_win32_bink_self_test(char *log, size_t log_cap);
int tmnf_win32_d3dx_self_test(char *log, size_t log_cap);
int tmnf_win32_d3dx_assemble_self_test(char *log, size_t log_cap);
int tmnf_win32_d3dx_dot_self_test(char *log, size_t log_cap);
int tmnf_win32_d3dx_compile_self_test(char *log, size_t log_cap);
int tmnf_win32_d3dx_math_self_test(char *log, size_t log_cap);
int tmnf_win32_d3dx_decl_self_test(char *log, size_t log_cap);
int tmnf_win32_d3dx_resource_self_test(char *log, size_t log_cap);
int tmnf_win32_d3dx_ps11_self_test(char *log, size_t log_cap);
int tmnf_win32_d3dx_hlsl_self_test(char *log, size_t log_cap);
int tmnf_win32_d3dx_hlsl_real_self_test(char *log, size_t log_cap);
int tmnf_win32_d3dx_samplers_self_test(char *log, size_t log_cap);
int tmnf_win32_d3dx_semantics_self_test(char *log, size_t log_cap);
int tmnf_win32_wininet_self_test(char *log, size_t log_cap);
int tmnf_win32_locale_self_test(char *log, size_t log_cap);
int tmnf_win32_d3dx_hlsl_vs_self_test(char *log, size_t log_cap);
int tmnf_win32_d3dx_hlsl_extra_self_test(char *log, size_t log_cap);
int tmnf_win32_d3dx_hlsl_matrix_self_test(char *log, size_t log_cap);
int tmnf_win32_d3dx_hlsl_wrapper_self_test(char *log, size_t log_cap);

#endif
