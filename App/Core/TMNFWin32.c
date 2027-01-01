#include "TMNFWin32.h"
#include "TMNFD3D9.h"
#include "TMNFD3DX.h"
#include "TMNFShader.h"
#include "TMNFDInput8.h"
#include "TMNFCore.h"
#include "TMNFNet.h"
#include "tmnf_guest.h"
#include "x86_core.h"
#include "x86_mem.h"
#include "../Audio/TMNFAudio.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <pthread.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#define WIN32_MAX_IMPORTS 2048
#define WIN32_MAX_FILES 32
#define WIN32_MAX_FINDS 8
#define WIN32_MAX_MAPPINGS 8
/* 0.16.40: Packs\stadium.pak is larger than the old 64 MB cap, so
 * CreateFileMappingW fell back to a zeroed 64 KB mapping and the campaign
 * 3D scene loaded with no geometry data. */
#define WIN32_MAX_MAPPING_BYTES (256L * 1024L * 1024L)
#define WIN32_MAX_MISSING 96
#define WIN32_MAX_MODULES 32
/* 0.16.32: the browser port reserves 0x02000000..0x06000000 for its HLE
 * small-object slab; the native core never executes those slab handlers, so
 * the guest heap starts there instead. 0.16.33: the phone log with a 223 MB
 * window still filled it completely during frame 0 (cursor 0x0FEF7F00,
 * freeblocks=1) and faulted at 0x0090C064. The guest memory is now 512 MB
 * (matching the browser port's larger budget) and the heap ends one MB below
 * the guest memory top, giving a 479 MB heap window. */
#define WIN32_HEAP_START 0x02000000u
#define WIN32_HEAP_END   0x1FF00000u
/* 0.16.32: read-only installed game files report this fixed 2008-04-16
 * FILETIME, the same value the browser port returns, so the game's
 * Config\checksum.txt cache stays valid when the files were copied or
 * extracted at a different time. */
#define WIN32_ASSET_FILETIME 128528000000000000ULL

static uint32_t heap_end(void) {
    uint32_t lim = WIN32_HEAP_END;
    if (g_tmnf_guest_size > 0x00100000u) {
        uint32_t safe = g_tmnf_guest_size - 0x00100000u;
        if (lim > safe) lim = safe;
    }
    if (lim <= WIN32_HEAP_START) lim = WIN32_HEAP_START + 0x01000000u;
    return lim;
}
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
    uint32_t nargs;
    uint32_t args_shown;
    uint8_t logged;
    uint8_t gpa_logged;
    uint8_t is_cdecl;
    uint8_t is_openal;
    uint8_t has_stub;
    uint8_t name_nargs;
    uint8_t openal_get_error;
    uint8_t fast_kind;
} Win32Import;

/* 0.16.59: hot kernel32 calls handled inline by the thunk without the generic
 * bookkeeping (argument formatting, fault/recent call rings, allocation-site
 * bookkeeping). Race frames make ~35k each of GetLastError/SetLastError/
 * TlsGetValue/FlsGetValue and ~26k QueryPerformanceCounter calls. */
enum {
    WIN32_FAST_NONE = 0,
    WIN32_FAST_GET_LAST_ERROR,
    WIN32_FAST_SET_LAST_ERROR,
    WIN32_FAST_TLS_GET,
    WIN32_FAST_TLS_SET,
    WIN32_FAST_FLS_GET,
    WIN32_FAST_FLS_SET,
    WIN32_FAST_QPC,
    WIN32_FAST_QPC_FREQ,
    WIN32_FAST_GET_TICK_COUNT,
    WIN32_FAST_ENCODE_POINTER,
    WIN32_FAST_DECODE_POINTER,
    WIN32_FAST_ENTER_CS,
    WIN32_FAST_LEAVE_CS,
    WIN32_FAST_INTERLOCKED_INC,
    WIN32_FAST_INTERLOCKED_DEC,
    WIN32_FAST_INTERLOCKED_XCHG,
    WIN32_FAST_INTERLOCKED_CMPXCHG
};

typedef struct {
    DIR *dir;
    char dirpath[1024];
    char relpath[768];
    char pattern[260];
    int used;
} WinFind;

typedef struct {
    uint8_t *data;
    size_t size;
} WinMapping;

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
/* 0.16.45: the game calls Win32/OpenAL imports and D3D9 methods millions of
 * times per level load (HeapAlloc/HeapFree alone are ~4.5M per 200M guest
 * instructions). The thunk used to format the call line, its arguments and
 * the fault/last-20 rings with several snprintf calls on every call. The
 * rings now store raw fields and build strings only when the summary or the
 * fault report actually prints them. */
typedef struct {
    int call_no;
    uint32_t thunk_id;
    uint32_t ret;
    uint32_t args[8];
    uint8_t nargs;
} WinRecentCall;
static WinRecentCall g_last20[20];
static int g_last20_count = 0;
static int g_last20_next = 0;
/* 0.15.8: last 4 Win32 or D3D9 calls with their guest ret addresses, copied
 * into the startup log when the game stops on a fault. */
#define WIN32_FAULT_CALLS 4
typedef struct {
    uint8_t kind; /* 0 formatted text, 1 Win32 import, 2 D3D9 method */
    int call_no;
    uint32_t a;   /* thunk id or D3D9 slot */
    uint32_t b;   /* D3D9 object type */
    uint32_t ret;
    char text[160];
} WinFaultEntry;
static WinFaultEntry g_fault_calls[WIN32_FAULT_CALLS];
static int g_fault_call_count = 0;
static int g_fault_call_next = 0;
static uint32_t g_last_error = 0;
static char g_last_read_image[128];
static char g_last_read_sound[128];
static uint8_t g_tls_used[64];
static uint32_t g_tls[64];
static uint8_t g_fls_used[1024];
static uint32_t g_fls[1024];
static uint32_t g_heap_next = WIN32_HEAP_START;
/* 0.16.16: the guest heap is a bump arena, but the game frees its own
 * allocations (HeapFree/LocalFree/GlobalFree/VirtualFree), unmaps file views and
 * releases D3D9 resources constantly. Reuse freed blocks so the heap window
 * does not run out during startup; when it ran out, later menu textures
 * (background, fonts) failed to load and the old texture stayed on screen. */
#define WIN32_HEAP_MAGIC 0x48454150u
/* 0.16.31: the frame-0 skin/avatar scan does hundreds of thousands of small
 * allocations and frees. Keep a FREE marker in the block header and the
 * previous block size at hdr+12 so a freed block merges with free neighbors,
 * grows the free list on the host heap instead of dropping entries past a
 * fixed cap, and hands a freed top block back to the bump cursor. Without
 * this the free list filled with tiny 0x80 fragments and later frees were
 * dropped, so the cursor reached 0x0F000000 and OnProgramMemoryDepletion
 * fired at 0x0090C064. */
#define WIN32_HEAP_FREE_MAGIC 0x46524545u
typedef struct { uint32_t addr; uint32_t total; } WinHeapFreeBlock;
/* 0.16.43: loading a challenge makes about 2.3 million HeapAlloc calls and as
 * many HeapFree calls per 200 million guest instructions, and every one of
 * them scanned the whole free list twice: best fit for the allocation and the
 * address lookup when a free merged its neighbors. Free blocks now sit in one
 * list per power-of-two size class, so a best fit only scans the smallest
 * class that has a fitting block and a removal only scans the class the block
 * belongs to (its size is in the header). */
#define WIN32_HEAP_CLASSES 32
typedef struct {
    WinHeapFreeBlock *blocks;
    int count;
    int cap;
    /* 0.16.53: upper bound on the largest block in this class, so a request
     * larger than the class can skip it without scanning its list. */
    uint32_t max_total;
} WinHeapClass;
static WinHeapClass g_heap_free_cls[WIN32_HEAP_CLASSES];
static int heap_free_class_of(uint32_t total) {
    if (total == 0u) return 0;
    int c = 31 - __builtin_clz(total);
    return c < WIN32_HEAP_CLASSES ? c : WIN32_HEAP_CLASSES - 1;
}
static int g_heap_fail_logs = 0;
static uint64_t g_heap_allocs = 0u, g_heap_frees = 0u;
static uint64_t g_heap_alloc_bytes = 0u, g_heap_free_bytes = 0u;
static uint64_t g_heap_read_bytes = 0u;
/* 0.16.34: the phone log for 0.16.33 showed frame 0 allocating 1.39 GB and
 * keeping 496 MB live (232,494 blocks of about 2 KB) until the heap ran out at
 * 0x0090C064. Track what allocates it: the win32 thunk records the call in
 * progress (its guest return address and the import name) and every
 * heap_alloc_size counts the block under that site for the current report
 * window, while every Win32 call counts up per import. The frame runner asks
 * for a report every few seconds of a long frame and the heap-full log asks
 * for one too, so a phone log shows the loop that holds the memory. */
#define WIN32_ALLOC_SITE_SLOTS 32
typedef struct {
    uint32_t eip;
    const char *api;
    uint32_t count;
    uint64_t bytes;
    uint32_t max_req;
} WinAllocSite;
static WinAllocSite g_alloc_sites[WIN32_ALLOC_SITE_SLOTS];
static int g_alloc_site_n = 0;
static uint32_t g_alloc_call_eip = 0u;
static const char *g_alloc_call_api = NULL;
static int g_alloc_in_win32_call = 0;
static uint32_t g_epoch_calls[WIN32_MAX_IMPORTS];
static int g_slow_openal_logs = 0;
static int g_alloc_site_last = -1;
static void alloc_site_note(uint32_t req, uint32_t total) {
    uint32_t eip = g_alloc_in_win32_call ? g_alloc_call_eip : 0u;
    const char *api = g_alloc_in_win32_call
                          ? (g_alloc_call_api ? g_alloc_call_api : "?")
                          : "internal";
    /* 0.16.43: a hot site repeats on millions of allocations, so try the last
     * site found before walking the table. */
    int found = -1;
    if (g_alloc_site_last >= 0 && g_alloc_site_last < g_alloc_site_n &&
        g_alloc_sites[g_alloc_site_last].eip == eip &&
        g_alloc_sites[g_alloc_site_last].api == api) {
        found = g_alloc_site_last;
    } else {
        for (int i = 0; i < g_alloc_site_n; i++) {
            if (g_alloc_sites[i].eip == eip && g_alloc_sites[i].api == api) { found = i; break; }
        }
    }
    if (found < 0) {
        if (g_alloc_site_n >= WIN32_ALLOC_SITE_SLOTS) {
            /* Replace the smallest site so a new hot site still gets in. */
            int small = 0;
            for (int i = 1; i < g_alloc_site_n; i++) {
                if (g_alloc_sites[i].bytes < g_alloc_sites[small].bytes) small = i;
            }
            if (g_alloc_sites[small].bytes > (uint64_t)total) return;
            found = small;
        } else {
            found = g_alloc_site_n++;
        }
        g_alloc_sites[found].eip = eip;
        g_alloc_sites[found].api = api;
        g_alloc_sites[found].count = 0u;
        g_alloc_sites[found].bytes = 0u;
        g_alloc_sites[found].max_req = 0u;
    }
    g_alloc_site_last = found;
    g_alloc_sites[found].count++;
    g_alloc_sites[found].bytes += (uint64_t)total;
    if (req > g_alloc_sites[found].max_req) g_alloc_sites[found].max_req = req;
}
/* Appends the biggest allocation sites of this window and clears them, so the
 * next report shows only what was allocated since. */
static void alloc_sites_report(char *out, size_t cap, int max_sites) {
    size_t used = 0u;
    if (out && cap) out[0] = '\0';
    for (int k = 0; k < max_sites; k++) {
        int best = -1;
        for (int i = 0; i < g_alloc_site_n; i++) {
            if (g_alloc_sites[i].count == 0u) continue;
            if (best < 0 || g_alloc_sites[i].bytes > g_alloc_sites[best].bytes) best = i;
        }
        if (best < 0) break;
        int n = snprintf(out + used, used < cap ? cap - used : 0u,
                         "%s eip=0x%08X api=%s n=%u kb=%llu max=%u",
                         k ? ";" : "", g_alloc_sites[best].eip, g_alloc_sites[best].api,
                         g_alloc_sites[best].count,
                         (unsigned long long)(g_alloc_sites[best].bytes >> 10),
                         g_alloc_sites[best].max_req);
        if (n < 0) break;
        used += (size_t)n;
        g_alloc_sites[best].count = 0u;
        g_alloc_sites[best].bytes = 0u;
        if (used + 1u >= cap) break;
    }
    if (out && cap) out[used < cap ? used : cap - 1u] = '\0';
}
static void epoch_calls_report(char *out, size_t cap, int max_calls) {
    size_t used = 0u;
    if (out && cap) out[0] = '\0';
    for (int k = 0; k < max_calls; k++) {
        int best = -1;
        for (int i = 0; i < g_import_count && i < WIN32_MAX_IMPORTS; i++) {
            if (g_epoch_calls[i] == 0u) continue;
            if (best < 0 || g_epoch_calls[i] > g_epoch_calls[best]) best = i;
        }
        if (best < 0) break;
        int n = snprintf(out + used, used < cap ? cap - used : 0u, "%s%s!%s(%u)",
                         k ? "," : "", g_imports[best].dll, g_imports[best].name,
                         g_epoch_calls[best]);
        if (n < 0) break;
        used += (size_t)n;
        g_epoch_calls[best] = 0u;
        if (used + 1u >= cap) break;
    }
    if (out && cap) out[used < cap ? used : cap - 1u] = '\0';
}
/* One report line body for the frame runner: the Win32 calls of this window
 * and the allocation sites of this window. The window is cleared afterwards. */
int tmnf_win32_heap_report(char *out, size_t cap) {
    char calls[192], sites[384];
    calls[0] = '\0';
    sites[0] = '\0';
    epoch_calls_report(calls, sizeof(calls), 4);
    alloc_sites_report(sites, sizeof(sites), 3);
    int n = snprintf(out, cap, "calls=%s allocs=[%s]",
                     calls[0] ? calls : "none", sites);
    return n < 0 ? 0 : n;
}
/* 0.16.53: the Win32 calls of the last 60-frame window for the frame log, so
 * a loading log shows which API the game hammers (HeapAlloc/HeapFree or the
 * file calls) even when no frame is long enough for a "frame running long"
 * report. Clears the per-import counters. */
int tmnf_win32_calls_report(char *out, size_t cap, int max_calls) {
    if (!out || cap == 0u) return 0;
    out[0] = '\0';
    epoch_calls_report(out, cap, max_calls);
    memset(g_epoch_calls, 0, sizeof(g_epoch_calls));
    return (int)strlen(out);
}
/* 0.16.17: heap blocks are zeroed on every allocation, even without
 * HEAP_ZERO_MEMORY. The old bump arena always handed out zeroed memory (guest
 * memory is cleared at run start and never reused); reusing a freed block
 * without clearing it exposed stale bytes to code that relied on that, which
 * crashed the menu setup with a garbage pointer read from a recycled block. */
#define WIN32_MAX_MAP_VIEWS 64
typedef struct { uint32_t base; uint32_t len; } WinMapView;
static WinMapView g_map_views[WIN32_MAX_MAP_VIEWS];
static int g_map_view_count = 0;
static int g_va_logs = 0, g_vf_logs = 0, g_map_view_logs = 0, g_unmap_view_logs = 0;
static int g_gfattr_diag_logs = 0;
static int g_find_long_logs = 0;
static int g_file_open_logs = 0;
#define WIN32_D3DX_SRC_SEEN 32
static uint32_t g_d3dx_src_seen[WIN32_D3DX_SRC_SEEN];
static int g_d3dx_src_seen_count = 0;
static FILE *g_files[WIN32_MAX_FILES];
static int g_file_readonly[WIN32_MAX_FILES];
static char g_modules[WIN32_MAX_MODULES][128];
static uint32_t g_next_module_handle = 0x70000000u;
static uint32_t g_main_hwnd = WIN32_MAIN_HWND;
static uint64_t g_perf_base_us = 0u;
static int g_quit_posted = 0;
static int g_quit_delivered = 0;
static uint32_t g_main_wndproc = 0u;
static char g_main_title[256];
/* 0.16.68: the chosen executable's Win32 module path and command line, and a
 * pending ShellExecute of another .exe that the app runs after stopping the
 * current guest image. */
static char g_exe_name[96] = "TmForever.exe";
static char g_module_win[260] = "C:\\TrackMania\\TmForever.exe";
static char g_cmd_args[1024];
static int g_launch_pending = 0;
static char g_launch_exe[1024];
static char g_launch_args[1024];

/* 0.16.68: a small window/dialog table for MFC launchers. The game only needs
 * its main window, but the TMNF launcher creates a dialog, child controls and
 * message loops, so messages and window state need real per-handle records.
 * 0.16.71: the launcher's dialogs stay open for the user; combo boxes and tab
 * controls keep their item lists for the app's launcher panel. */
#define WIN32_MAX_WINDOWS 256
#define WIN32_MAX_CLASSES 16
#define WIN32_MAX_ITEMS_LISTS 24
#define WIN32_MAX_ITEMS 48
#define WIN32_ITEM_LEN 96
typedef struct {
    uint8_t used;
    int count;
    int sel;
    char items[WIN32_MAX_ITEMS][WIN32_ITEM_LEN];
} Win32Items;
static Win32Items g_items_pool[WIN32_MAX_ITEMS_LISTS];
#define WIN32_MAX_BITMAPS 16
typedef struct {
    uint8_t used;
    uint32_t handle;
    uint32_t data_va;
    uint32_t data_size;
} Win32Bitmap;
static Win32Bitmap g_bitmaps[WIN32_MAX_BITMAPS];
static uint32_t g_next_bitmap_handle = 0x00310000u;
typedef struct {
    uint8_t used;
    uint32_t hwnd;
    uint32_t parent;
    uint32_t proc;
    uint32_t dlg_id;
    uint32_t style;
    uint32_t userdata;
    int32_t x, y, w, h;
    uint8_t visible;
    uint8_t enabled;
    uint8_t checked;
    uint8_t is_dialog;
    int16_t items_idx;
    int32_t track_pos;
    int32_t track_min;
    int32_t track_max;
    uint32_t notify_ptr;
    uint32_t image_bmp;
    char cls[64];
    char text[512];
} Win32Window;
static Win32Window g_windows[WIN32_MAX_WINDOWS];
static uint32_t g_next_hwnd = 0x00110000u;
static uint32_t g_active_hwnd = WIN32_MAIN_HWND;
static uint32_t g_focus_hwnd = WIN32_MAIN_HWND;
static uint32_t g_ui_generation = 0u;
static void win_ui_touch(void) { g_ui_generation++; }
typedef struct {
    char name[64];
    uint32_t proc;
} Win32Class;
static Win32Class g_classes[WIN32_MAX_CLASSES];

/* 0.16.68: in-memory registry used by the launcher for its settings and GPU
 * performance result; reads and writes succeed instead of always returning
 * FILE_NOT_FOUND. */
#define WIN32_MAX_REG_KEYS 64
#define WIN32_MAX_REG_VALUES 256
typedef struct {
    uint8_t used;
    char path[256];
} Win32RegKey;
typedef struct {
    uint8_t used;
    int key;
    char name[128];
    uint32_t type;
    uint32_t size;
    uint8_t data[768];
} Win32RegValue;
static Win32RegKey g_reg_keys[WIN32_MAX_REG_KEYS];
static Win32RegValue g_reg_values[WIN32_MAX_REG_VALUES];

/* 0.16.68: GlobalAddAtom table for MFC. */
#define WIN32_MAX_ATOMS 64
static char g_atoms[WIN32_MAX_ATOMS][128];

/* 0.16.69: ids handed out by RegisterWindowMessage (commctrl_DragListMsg). */
#define WIN32_MAX_REGWIN_MSGS 16
static char g_regwin_msgs[WIN32_MAX_REGWIN_MSGS][128];

static void win_register_class_common(const char *name, uint32_t proc);
static uint32_t win_create_window_common(uint32_t parent, const char *cls, const char *title,
                                         uint32_t style, int x, int y, int w, int h,
                                         uint32_t dlg_id, int wide);
static Win32Window *win_window_find(uint32_t hwnd);
static uint32_t win_window_get_long(uint32_t hwnd, int32_t idx);
static uint32_t win_window_set_long(uint32_t hwnd, int32_t idx, uint32_t val);
static uint32_t win_window_get_text(uint32_t hwnd, char *out, size_t cap);
static void win_window_set_text(uint32_t hwnd, const char *text);
static uint32_t win_send_to_window(uint32_t hwnd, uint32_t msg, uint32_t wp, uint32_t lp);
static uint32_t win_dispatch_to_window(uint32_t hwnd, uint32_t msg, uint32_t wp, uint32_t lp);
static void win32_reset_ui_state(void);
static void win_update_active_after_hide(uint32_t hidden);
static void win_cbt_hook_window_created(uint32_t hwnd, uint32_t parent, const char *cls,
                                        const char *title, uint32_t style, uint32_t exstyle,
                                        int x, int y, int w, int h);
#define WIN32_MAX_TIMERS 16
typedef struct {
    uint32_t hwnd;
    uint32_t id;
    uint32_t elapse;
    uint32_t proc;
    double due_ms;
    int used;
} WinTimer;
static WinTimer g_timers[WIN32_MAX_TIMERS];
static uint32_t g_next_timer_id = 1u;

/* 0.16.69: SetWindowsHookEx hooks. MFC's dialog creation installs a WH_CBT
 * hook, throws when SetWindowsHookEx fails, and expects HCBT_CREATEWND so it
 * can attach the new HWND to its CWnd. */
#define WIN32_MAX_HOOKS 8
typedef struct {
    uint32_t handle;
    uint32_t proc;
    uint32_t thread_id;
    int id;
    int used;
} Win32Hook;
static Win32Hook g_hooks[WIN32_MAX_HOOKS];
static uint32_t g_next_hook_handle = 0x00300010u;

/* OpenAL guest handles and returned-string slots.  Host pointers are 64-bit on
 * arm64, so the guest sees small opaque handles and we keep the real device
 * and context pointers here. */
#define WIN32_OPENAL_DEVICE_HANDLE  0x7F00A001u
#define WIN32_OPENAL_CONTEXT_HANDLE 0x7F00A002u
/* 0.16.42: moved from 0x000C0000 to 0x000CE000 so the D3D9 object tables
 * then ended at 0x000C7C00, below the thread stack fallback at 0x000D0000.
 * 0.16.43: the D3D9 buffer pools moved to 0x00160000, so the string slots
 * (ending at 0x000CE800) are the only table left below that fallback. */
#define WIN32_OPENAL_STR_BASE       0x000CE000u
#define WIN32_OPENAL_STR_SLOT       128u
#define WIN32_OPENAL_STR_MAX        16
static ALCdevice *g_oa_device = NULL;
static ALCcontext *g_oa_context = NULL;
static char g_oa_str_text[WIN32_OPENAL_STR_MAX][WIN32_OPENAL_STR_SLOT];
static int g_oa_str_count = 0;
static int32_t g_cursor_x = 400;
static int32_t g_cursor_y = 300;
static int g_cursor_show = 0;
static int32_t g_cursor_display_count = 0;
/* 0.16.24: input state fed by the touch overlay. The game reads it through
 * GetAsyncKeyState / GetKeyState / GetKeyboardState, GetCursorPos and its
 * window message loop (WM_KEY*, WM_CHAR, WM_MOUSE*). */
static uint8_t g_key_state[256];
#define WIN32_INPUT_MSGS 256
typedef struct {
    uint32_t hwnd;
    uint32_t msg;
    uint32_t wp;
    uint32_t lp;
    double ts;
} Win32InputMsg;
static Win32InputMsg g_input_msgs[WIN32_INPUT_MSGS];
static int g_input_msg_head = 0;
static int g_input_msg_count = 0;
static int g_input_read_logs = 0;
static int g_input_dispatch_logs = 0;
static int32_t g_cursor_log_x = -1;
static int32_t g_cursor_log_y = -1;
/* 0.16.59: the touch overlay updates cursor, key and message state from the
 * main thread while the game's frame loop reads it on its own thread. */
static pthread_mutex_t g_input_lock = PTHREAD_MUTEX_INITIALIZER;
static WinFind g_finds[WIN32_MAX_FINDS];
static WinMapping g_mappings[WIN32_MAX_MAPPINGS];
static uint64_t g_missing_total = 0;
static char g_missing_names[WIN32_MAX_MISSING][128];
static uint32_t g_missing_counts[WIN32_MAX_MISSING];
static int g_missing_distinct = 0;
/* d3dx9_30.dll imports seen while loading the exe (for the log). The kind is
 * F (real handler), S (arg-count stub) or U (unknown, guessed 4). */
#define WIN32_MAX_D3DX_IMPORTS 128
static char g_d3dx_imports[WIN32_MAX_D3DX_IMPORTS][96];
static char g_d3dx_import_kinds[WIN32_MAX_D3DX_IMPORTS];
static int g_d3dx_import_count = 0;
static uint32_t g_rand_seed = 1u;
static uint32_t g_temp_seq = 0u;
static int g_wsa_started = 0;
static uint32_t g_wsa_last_error = 0u;
static uint32_t g_wsa_ntoa_ptr = 0u;
static void wininet_pump(void);
static int wininet_pending_jobs(void);

static int gw_valid(uint32_t addr, uint32_t len);
static uint8_t gr8(uint32_t a);
static void gw8(uint32_t a, uint8_t v);
static void gw16(uint32_t a, uint16_t v);
static void gw32(uint32_t a, uint32_t v);
static void gzero(uint32_t a, uint32_t n);
static uint32_t heap_alloc_size(uint32_t size, int zero);
/* 0.16.64: real Winsock 2 sockets. Each Win32 socket handle owns a
 * non-blocking BSD socket; connect/accept/select/send/recv map host results
 * and errno values to Winsock handles and WSA error codes. */
#define WIN32_WS2_MAX_SOCKETS 64
#define WIN32_WS2_SOCKET_BASE 0x7F00D000u
#define WIN32_WS2_LOCAL_IP   0x7F000001u /* 127.0.0.1 fallback */
#define WS2_INVALID_SOCKET      0xFFFFFFFFu
#define WS2_SOCKET_ERROR        0xFFFFFFFFu
#define WS2_WSAEACCES           10013u
#define WS2_WSAEFAULT           10014u
#define WS2_WSAEINVAL           10022u
#define WS2_WSAEMFILE           10024u
#define WS2_WSAEWOULDBLOCK      10035u
#define WS2_WSAEINPROGRESS      10036u
#define WS2_WSAEALREADY         10037u
#define WS2_WSAENOTSOCK         10038u
#define WS2_WSAEDESTADDRREQ     10039u
#define WS2_WSAEMSGSIZE         10040u
#define WS2_WSAEPROTOTYPE       10041u
#define WS2_WSAENOPROTOOPT      10042u
#define WS2_WSAEPROTONOSUPPORT  10043u
#define WS2_WSAESOCKTNOSUPPORT  10044u
#define WS2_WSAEOPNOTSUPP       10045u
#define WS2_WSAEPFNOSUPPORT     10046u
#define WS2_WSAEAFNOSUPPORT     10047u
#define WS2_WSAEADDRINUSE       10048u
#define WS2_WSAEADDRNOTAVAIL    10049u
#define WS2_WSAENETDOWN         10050u
#define WS2_WSAENETUNREACH      10051u
#define WS2_WSAENETRESET        10052u
#define WS2_WSAECONNABORTED     10053u
#define WS2_WSAECONNRESET       10054u
#define WS2_WSAENOBUFS          10055u
#define WS2_WSAEISCONN          10056u
#define WS2_WSAENOTCONN         10057u
#define WS2_WSAESHUTDOWN        10058u
#define WS2_WSAETIMEDOUT        10060u
#define WS2_WSAECONNREFUSED     10061u
#define WS2_WSAEHOSTDOWN        10064u
#define WS2_WSAEHOSTUNREACH     10065u
#define WS2_WSANOTINITIALISED   10093u
#define WS2_WSAHOST_NOT_FOUND   11001u
#define WS2_STATE_NEW        0
#define WS2_STATE_CONNECTING 1
#define WS2_STATE_CONNECTED  2
#define WS2_STATE_LISTENING  3
#define WS2_STATE_ERROR      4
typedef struct {
    int used;
    uint32_t handle;
    uint32_t type;
    uint32_t protocol;
    int fd;
    int state;
    uint32_t so_error;
    uint32_t local_ip;
    uint16_t local_port;
    uint32_t remote_ip;
    uint16_t remote_port;
    int bound;
    int connected;
    int listening;
    int nonblocking;
    uint8_t *send_buf;
    size_t send_len;
    size_t send_cap;
    uint64_t tx_bytes;
    uint64_t rx_bytes;
} Win32Ws2Socket;
static Win32Ws2Socket g_ws2_sockets[WIN32_WS2_MAX_SOCKETS];
static uint32_t g_ws2_hostent_ptr = 0u;
static double g_ws2_accept_log_ms = -1.0e9;
static double g_ws2_select_log_ms = -1.0e9;
static uint64_t g_ws2_io_tx_last = 0u;
static uint64_t g_ws2_io_rx_last = 0u;
static double g_ws2_io_log_ms = -1.0e9;
static Win32Ws2Socket *ws2_find_socket(uint32_t h) {
    for (int i = 0; i < WIN32_WS2_MAX_SOCKETS; i++) {
        if (g_ws2_sockets[i].used && g_ws2_sockets[i].handle == h) return &g_ws2_sockets[i];
    }
    return NULL;
}
static Win32Ws2Socket *ws2_alloc_socket(void) {
    for (int i = 0; i < WIN32_WS2_MAX_SOCKETS; i++) {
        if (!g_ws2_sockets[i].used) {
            memset(&g_ws2_sockets[i], 0, sizeof(g_ws2_sockets[i]));
            g_ws2_sockets[i].used = 1;
            g_ws2_sockets[i].handle = WIN32_WS2_SOCKET_BASE + (uint32_t)i;
            g_ws2_sockets[i].fd = -1;
            g_ws2_sockets[i].state = WS2_STATE_NEW;
            g_ws2_sockets[i].local_ip = tmnf_net_local_ipv4();
            return &g_ws2_sockets[i];
        }
    }
    return NULL;
}
static void ws2_close_socket(Win32Ws2Socket *s) {
    if (!s) return;
    if (s->fd >= 0) {
        close(s->fd);
        s->fd = -1;
    }
    free(s->send_buf);
    s->send_buf = NULL;
    s->send_len = 0u;
    s->send_cap = 0u;
}
static void ws2_shutdown_all(void) {
    for (int i = 0; i < WIN32_WS2_MAX_SOCKETS; i++) {
        if (g_ws2_sockets[i].used) ws2_close_socket(&g_ws2_sockets[i]);
    }
    memset(g_ws2_sockets, 0, sizeof(g_ws2_sockets));
}
static void ws2_sockaddr_read(uint32_t ptr, uint32_t *ip, uint16_t *port) {
    if (ip) *ip = 0u;
    if (port) *port = 0u;
    if (!ptr || !gw_valid(ptr, 8u)) return;
    uint32_t b0 = gr8(ptr + 4u), b1 = gr8(ptr + 5u), b2 = gr8(ptr + 6u), b3 = gr8(ptr + 7u);
    if (ip) *ip = (b0 << 24) | (b1 << 16) | (b2 << 8) | b3;
    if (port) *port = (uint16_t)(((uint32_t)gr8(ptr + 2u) << 8) | (uint32_t)gr8(ptr + 3u));
}
static void ws2_sockaddr_write(uint32_t ptr, uint32_t ip, uint16_t port) {
    if (!ptr || !gw_valid(ptr, 16u)) return;
    gzero(ptr, 16u);
    gw16(ptr + 0u, 2u);
    gw8(ptr + 2u, (uint8_t)(port >> 8));
    gw8(ptr + 3u, (uint8_t)(port & 0xFFu));
    gw8(ptr + 4u, (uint8_t)((ip >> 24) & 0xFFu));
    gw8(ptr + 5u, (uint8_t)((ip >> 16) & 0xFFu));
    gw8(ptr + 6u, (uint8_t)((ip >> 8) & 0xFFu));
    gw8(ptr + 7u, (uint8_t)(ip & 0xFFu));
}
static uint32_t ws2_hostent(const char *name, uint32_t ip) {
    if (!g_ws2_hostent_ptr) g_ws2_hostent_ptr = heap_alloc_size(384u, 1u);
    uint32_t base = g_ws2_hostent_ptr;
    if (!base || !gw_valid(base, 384u)) return 0u;
    gzero(base, 384u);
    uint32_t name_ptr = base + 32u;
    uint32_t aliases_ptr = base + 296u;
    uint32_t addr_data = base + 304u;
    uint32_t addr_list = base + 312u;
    const char *canon = (name && name[0]) ? name : "tmnf";
    size_t n = strlen(canon);
    if (n > 255u) n = 255u;
    for (size_t i = 0u; i < n; i++) gw8(name_ptr + (uint32_t)i, (uint8_t)canon[i]);
    gw8(addr_data + 0u, (uint8_t)((ip >> 24) & 0xFFu));
    gw8(addr_data + 1u, (uint8_t)((ip >> 16) & 0xFFu));
    gw8(addr_data + 2u, (uint8_t)((ip >> 8) & 0xFFu));
    gw8(addr_data + 3u, (uint8_t)(ip & 0xFFu));
    gw32(addr_list + 0u, addr_data);
    gw32(addr_list + 4u, 0u);
    gw32(base + 0u, name_ptr);
    gw32(base + 4u, aliases_ptr);
    gw16(base + 8u, 2u);
    gw16(base + 10u, 4u);
    gw32(base + 12u, addr_list);
    return base;
}
static uint32_t g_window_userdata = 0u;
static uint32_t g_window_style = 0u;
static uint32_t g_pointer_cookie = 0u;
#define WIN32_MAX_GPA 32
static char g_gpa_names[WIN32_MAX_GPA][96];
static uint32_t g_gpa_counts[WIN32_MAX_GPA];
static uint32_t g_gpa_eips[WIN32_MAX_GPA];
static int g_gpa_distinct = 0;
static int g_startup_loop_detected = 0;
static uint8_t g_name_addr_logged[3];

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
    uint8_t *p = g_tmnf_guest_base + a;
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static uint64_t gr64(uint32_t a) {
    return (uint64_t)gr32(a) | ((uint64_t)gr32(a + 4u) << 32);
}
static void gw8(uint32_t a, uint8_t v) { if (gw_valid(a, 1u)) g_tmnf_guest_base[a] = v; }
static void gw16(uint32_t a, uint16_t v) { gw8(a, (uint8_t)v); gw8(a + 1u, (uint8_t)(v >> 8)); }
static void gw32(uint32_t a, uint32_t v) {
    if (!gw_valid(a, 4u)) return;
    uint8_t *p = g_tmnf_guest_base + a;
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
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
    uint32_t i = 0u;
    for (; i < cap - 1u && s[i]; i++) gw8(addr + i, (uint8_t)s[i]);
    gw8(addr + i, 0u);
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

static uint64_t win_monotonic_us(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0u;
    return (uint64_t)ts.tv_sec * 1000000ULL + (uint64_t)ts.tv_nsec / 1000ULL;
}

static uint32_t win_fast_rd32(uint32_t a) {
    if (!g_tmnf_guest_base || a >= g_tmnf_guest_size || g_tmnf_guest_size - a < 4u) return 0u;
    uint32_t v;
    __builtin_memcpy(&v, g_tmnf_guest_base + a, 4u);
    return v;
}
static void win_fast_wr32(uint32_t a, uint32_t v) {
    if (!g_tmnf_guest_base || a >= g_tmnf_guest_size || g_tmnf_guest_size - a < 4u) return;
    __builtin_memcpy(g_tmnf_guest_base + a, &v, 4u);
}
static void win_fast_wr64(uint32_t a, uint64_t v) {
    if (!g_tmnf_guest_base || a >= g_tmnf_guest_size || g_tmnf_guest_size - a < 8u) return;
    __builtin_memcpy(g_tmnf_guest_base + a, &v, 8u);
}

/* ---- 0.16.24: touch/on-screen input state ------------------------------ */

/* The game window client area (GetClientRect) follows the selected D3D9
 * display mode (800x600 by default); the menu is drawn in that space and the
 * client cursor stays inside it. */
#define WIN32_CLIENT_W win32_client_w()
#define WIN32_CLIENT_H win32_client_h()

static int32_t win32_client_w(void) {
    uint32_t w = tmnf_d3d9_client_width();
    return (int32_t)(w ? w : 800u);
}

static int32_t win32_client_h(void) {
    uint32_t h = tmnf_d3d9_client_height();
    return (int32_t)(h ? h : 600u);
}

static uint32_t win32_mouse_lparam(int32_t x, int32_t y) {
    return (((uint32_t)y & 0xFFFFu) << 16) | ((uint32_t)x & 0xFFFFu);
}

static uint32_t win32_mouse_buttons_wp(void) {
    uint32_t wp = 0u;
    if (g_key_state[0x01] & 0x80u) wp |= 0x0001u; /* MK_LBUTTON */
    if (g_key_state[0x02] & 0x80u) wp |= 0x0002u; /* MK_RBUTTON */
    if (g_key_state[0x04] & 0x80u) wp |= 0x0010u; /* MK_MBUTTON */
    return wp;
}

static void win32_set_cursor_locked(int32_t x, int32_t y) {
    if (x < 0) x = 0;
    if (x > WIN32_CLIENT_W - 1) x = WIN32_CLIENT_W - 1;
    if (y < 0) y = 0;
    if (y > WIN32_CLIENT_H - 1) y = WIN32_CLIENT_H - 1;
    g_cursor_x = x;
    g_cursor_y = y;
}

void tmnf_win32_set_cursor_client(int32_t x, int32_t y) {
    pthread_mutex_lock(&g_input_lock);
    win32_set_cursor_locked(x, y);
    pthread_mutex_unlock(&g_input_lock);
}

void tmnf_win32_get_cursor_client(int32_t *x, int32_t *y) {
    pthread_mutex_lock(&g_input_lock);
    if (x) *x = g_cursor_x;
    if (y) *y = g_cursor_y;
    pthread_mutex_unlock(&g_input_lock);
}

/* Callers hold g_input_lock. */
static void win32_post_input_msg(uint32_t msg, uint32_t wp, uint32_t lp) {
    if (g_input_msg_count >= WIN32_INPUT_MSGS) {
        g_input_msg_head = (g_input_msg_head + 1) % WIN32_INPUT_MSGS;
        g_input_msg_count--;
    }
    int idx = (g_input_msg_head + g_input_msg_count) % WIN32_INPUT_MSGS;
    g_input_msgs[idx].hwnd = g_main_hwnd;
    g_input_msgs[idx].msg = msg;
    g_input_msgs[idx].wp = wp;
    g_input_msgs[idx].lp = lp;
    g_input_msgs[idx].ts = now_ms();
    g_input_msg_count++;
}

void tmnf_win32_input_mouse_move(int32_t x, int32_t y) {
    pthread_mutex_lock(&g_input_lock);
    win32_set_cursor_locked(x, y);
    win32_post_input_msg(0x0200u, win32_mouse_buttons_wp(),
                         win32_mouse_lparam(g_cursor_x, g_cursor_y));
    pthread_mutex_unlock(&g_input_lock);
}

void tmnf_win32_input_mouse_button(uint32_t button, int down) {
    uint32_t vk = button == 0u ? 0x01u : (button == 1u ? 0x02u : 0x04u);
    pthread_mutex_lock(&g_input_lock);
    g_key_state[vk] = down ? 0x80u : 0u;
    uint32_t lp = win32_mouse_lparam(g_cursor_x, g_cursor_y);
    uint32_t msg;
    uint32_t wp = 0u;
    if (button == 0u) {
        msg = down ? 0x0201u : 0x0202u;
        if (down) wp = 0x0001u;
    } else if (button == 1u) {
        msg = down ? 0x0204u : 0x0205u;
        if (down) wp = 0x0002u;
    } else {
        msg = down ? 0x0207u : 0x0208u;
        if (down) wp = 0x0010u;
    }
    win32_post_input_msg(msg, wp, lp);
    pthread_mutex_unlock(&g_input_lock);
}

void tmnf_win32_input_key(uint32_t vk, uint32_t dik, int extended, int down) {
    vk &= 0xFFu;
    if (vk == 0u) return;
    uint32_t scan = dik & 0x7Fu;
    uint32_t ext = (extended || (dik & 0x80u)) ? 1u : 0u;
    /* WM_KEYDOWN/WM_KEYUP lParam: repeat count 1, scan code, extended bit,
     * previous/transition state bits for key up. */
    uint32_t lp = (down ? 1u : 0xC0000001u) | (scan << 16) | (ext ? 0x01000000u : 0u);
    pthread_mutex_lock(&g_input_lock);
    g_key_state[vk] = down ? 0x80u : 0u;
    win32_post_input_msg(down ? 0x0100u : 0x0101u, vk, lp);
    pthread_mutex_unlock(&g_input_lock);
}

void tmnf_win32_input_char(uint32_t ch) {
    pthread_mutex_lock(&g_input_lock);
    win32_post_input_msg(0x0102u, ch & 0xFFFFu, 1u);
    pthread_mutex_unlock(&g_input_lock);
}

void tmnf_win32_input_release_all(void) {
    static const uint32_t btn_vk[3] = { 0x01u, 0x02u, 0x04u };
    static const uint32_t btn_up[3] = { 0x0202u, 0x0205u, 0x0208u };
    pthread_mutex_lock(&g_input_lock);
    for (int b = 0; b < 3; b++) {
        if (!(g_key_state[btn_vk[b]] & 0x80u)) continue;
        g_key_state[btn_vk[b]] = 0u;
        win32_post_input_msg(btn_up[b], 0u, win32_mouse_lparam(g_cursor_x, g_cursor_y));
    }
    for (uint32_t vk = 0u; vk < 256u; vk++) {
        if (vk == 0x01u || vk == 0x02u || vk == 0x04u) continue;
        if (!(g_key_state[vk] & 0x80u)) continue;
        g_key_state[vk] = 0u;
        win32_post_input_msg(0x0101u, vk, 0xC0000001u);
    }
    pthread_mutex_unlock(&g_input_lock);
}

static void win32_input_log_read(const char *fmt, ...) {
    if (g_input_read_logs >= 64) return;
    g_input_read_logs++;
    char buf[192];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    log_append("input read %s\n", buf);
}

static uint64_t filetime_now(void) {
    time_t t = time(NULL);
    return ((uint64_t)t + 11644473600ULL) * 10000000ULL;
}

static void write_system_time(uint32_t p) {
    /* 0.16.53: the map loader called GetLocalTime and FileTimeToSystemTime
     * hundreds of times a second; cache the broken-down time for the current
     * second instead of calling time() and gmtime_r() on every call. */
    static time_t cached_t = 0;
    static int cached_ok = 0;
    static struct tm cached_tm;
    time_t t = time(NULL);
    if (!cached_ok || t != cached_t) {
        if (gmtime_r(&t, &cached_tm) == NULL) return;
        cached_t = t;
        cached_ok = 1;
    }
    const struct tm *tmv = &cached_tm;
    if (!gw_valid(p, 16u)) return;
    gw16(p + 0u, (uint16_t)(tmv->tm_year + 1900));
    gw16(p + 2u, (uint16_t)(tmv->tm_mon + 1));
    gw16(p + 4u, (uint16_t)tmv->tm_wday);
    gw16(p + 6u, (uint16_t)tmv->tm_mday);
    gw16(p + 8u, (uint16_t)tmv->tm_hour);
    gw16(p + 10u, (uint16_t)tmv->tm_min);
    gw16(p + 12u, (uint16_t)tmv->tm_sec);
    gw16(p + 14u, 0u);
}

static int win_processor_feature(CpuState *c) {
    uint32_t f = arg(c, 0);
    uint32_t r = (f == 3u || f == 6u || f == 10u || f == 12u) ? 1u : 0u;
    return win_ret(c, 1u, r);
}
static int win_last_error(CpuState *c) { return win_ret_noargs(c, g_last_error); }
static int win_set_last_error(CpuState *c) {
    g_last_error = arg(c, 0);
    gw32(TEB_DEFAULT_ADDR + 0x34u, g_last_error);
    return win_ret(c, 1u, 0u);
}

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
    uint32_t avail = tmnf_win32_heap_available();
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
    uint64_t avail = (uint64_t)tmnf_win32_heap_available();
    if (avail < 16ULL * 1024ULL * 1024ULL) avail = 16ULL * 1024ULL * 1024ULL;
    gw32(p + 0u, 64u); gw32(p + 4u, 1u);
    gw64(p + 8u, total); gw64(p + 16u, avail);
    gw64(p + 24u, total); gw64(p + 32u, avail);
    gw64(p + 40u, total); gw64(p + 48u, avail);
    gw64(p + 56u, 0u);
    return win_ret(c, 1u, 1u);
}

static void heap_freelist_reset(void) {
    for (int c = 0; c < WIN32_HEAP_CLASSES; c++) {
        g_heap_free_cls[c].count = 0;
        g_heap_free_cls[c].max_total = 0u;
    }
}

static int heap_free_grow(WinHeapClass *cl) {
    if (cl->count < cl->cap) return 1;
    int cap = cl->cap ? cl->cap * 2 : 64;
    if (cap < cl->cap) return 0;
    WinHeapFreeBlock *nb = (WinHeapFreeBlock *)realloc(cl->blocks, (size_t)cap * sizeof(*nb));
    if (!nb) return 0;
    cl->blocks = nb;
    cl->cap = cap;
    return 1;
}

static int heap_free_add(uint32_t addr, uint32_t total) {
    WinHeapClass *cl = &g_heap_free_cls[heap_free_class_of(total)];
    if (!heap_free_grow(cl)) return 0;
    cl->blocks[cl->count].addr = addr;
    cl->blocks[cl->count].total = total;
    cl->count++;
    if (total > cl->max_total) cl->max_total = total;
    return 1;
}

static int heap_free_remove_addr(uint32_t addr, uint32_t total) {
    WinHeapClass *cl = &g_heap_free_cls[heap_free_class_of(total)];
    for (int i = 0; i < cl->count; i++) {
        if (cl->blocks[i].addr == addr) {
            cl->blocks[i] = cl->blocks[--cl->count];
            return 1;
        }
    }
    return 0;
}

/* Store the size of the block ending at `end` in the next block header's
 * prev_total slot, so a later free can find its previous physical block. */
static void heap_set_next_prev(uint32_t end, uint32_t total, uint32_t limit) {
    if (end >= WIN32_HEAP_START && end < limit && limit - end >= 16u)
        gw32(end + 12u, total);
}

static void heap_log_full(uint32_t size, uint32_t limit) {
    if (g_heap_fail_logs >= 8) return;
    g_heap_fail_logs++;
    uint32_t maxfree = 0u;
    int freeblocks = 0;
    for (int c = 0; c < WIN32_HEAP_CLASSES; c++) {
        for (int i = 0; i < g_heap_free_cls[c].count; i++) {
            if (g_heap_free_cls[c].blocks[i].total > maxfree) maxfree = g_heap_free_cls[c].blocks[i].total;
        }
        freeblocks += g_heap_free_cls[c].count;
    }
    uint32_t avail = limit > g_heap_next ? limit - g_heap_next : 0u;
    for (int c = 0; c < WIN32_HEAP_CLASSES; c++) {
        for (int i = 0; i < g_heap_free_cls[c].count; i++) avail += g_heap_free_cls[c].blocks[i].total;
    }
    log_append("Win32 heap full: request=%u cursor=0x%08X limit=0x%08X freeblocks=%d maxfree=%u avail=%u\n",
               size, g_heap_next, limit, freeblocks, maxfree, avail);
    /* 0.16.33: also report what the heap holds so a phone log says whether
     * frame 0 is retaining many blocks or one huge buffer. */
    uint32_t hdr = WIN32_HEAP_START;
    uint32_t liveblocks = 0u, livebytes = 0u, largest = 0u;
    while (hdr + 16u <= g_heap_next) {
        uint32_t total = gr32(hdr + 8u);
        if (total < 32u || total > g_heap_next - hdr) break;
        if (gr32(hdr + 4u) == WIN32_HEAP_MAGIC) {
            uint32_t req = gr32(hdr);
            liveblocks++;
            livebytes += req;
            if (req > largest) largest = req;
        }
        hdr += total;
    }
    log_append("Win32 heap stats: liveblocks=%u live=%u largest=%u allocs=%llu frees=%llu "
               "allocMB=%llu freeMB=%llu readMB=%llu\n",
               liveblocks, livebytes, largest, (unsigned long long)g_heap_allocs,
               (unsigned long long)g_heap_frees,
               (unsigned long long)(g_heap_alloc_bytes >> 20),
               (unsigned long long)(g_heap_free_bytes >> 20),
               (unsigned long long)(g_heap_read_bytes >> 20));
    /* 0.16.34: the allocation sites of this window, so the log names the code
     * that kept the blocks. */
    char sites[420];
    sites[0] = '\0';
    alloc_sites_report(sites, sizeof(sites), 6);
    log_append("Win32 heap top alloc: %s\n", sites[0] ? sites : "none");
}

static uint32_t heap_alloc_size(uint32_t size, int zero) {
    if (size == 0u) size = 16u;
    uint32_t total = (size + 15u) & ~15u;
    if (total < size) return 0u;
    uint32_t limit = heap_end();
    uint32_t block_total = 16u + total;
    if (block_total < total) return 0u;
    int best_cls = -1, best = -1;
    for (int c = heap_free_class_of(block_total); c < WIN32_HEAP_CLASSES && best < 0; c++) {
        WinHeapClass *cl = &g_heap_free_cls[c];
        if (cl->count <= 0) { cl->max_total = 0u; continue; }
        if (cl->max_total < block_total) continue;
        uint32_t seen_max = 0u;
        for (int i = 0; i < cl->count; i++) {
            uint32_t t = cl->blocks[i].total;
            if (t > seen_max) seen_max = t;
            if (t >= block_total) {
                best = i;
                best_cls = c;
                break;
            }
        }
        if (best < 0) cl->max_total = seen_max;
    }
    uint32_t hdr = 0u;
    if (best >= 0) {
        WinHeapClass *cl = &g_heap_free_cls[best_cls];
        uint32_t base = cl->blocks[best].addr;
        uint32_t avail = cl->blocks[best].total;
        if (avail - block_total >= 32u) {
            uint32_t rem = avail - block_total;
            WinHeapClass *rc = &g_heap_free_cls[heap_free_class_of(rem)];
            if (rc == cl || heap_free_grow(rc)) {
                uint32_t rem_hdr = base + block_total;
                cl->blocks[best] = cl->blocks[--cl->count];
                gw32(rem_hdr + 4u, WIN32_HEAP_FREE_MAGIC);
                gw32(rem_hdr + 8u, rem);
                gw32(rem_hdr + 12u, block_total);
                heap_set_next_prev(base + avail, rem, limit);
                rc->blocks[rc->count].addr = rem_hdr;
                rc->blocks[rc->count].total = rem;
                rc->count++;
                if (rem > rc->max_total) rc->max_total = rem;
                hdr = base;
            }
        } else {
            block_total = avail;
            cl->blocks[best] = cl->blocks[--cl->count];
            hdr = base;
        }
    }
    if (hdr == 0u) {
        if (g_heap_next >= limit) {
            heap_log_full(size, limit);
            return 0u;
        }
        hdr = (g_heap_next + 15u) & ~15u;
        if (hdr >= limit || limit - hdr < block_total) {
            heap_log_full(size, limit);
            return 0u;
        }
        if (hdr == WIN32_HEAP_START || hdr != g_heap_next) gw32(hdr + 12u, 0u);
        g_heap_next = hdr + block_total;
        heap_set_next_prev(g_heap_next, block_total, limit);
    }
    gw32(hdr, size);
    gw32(hdr + 4u, WIN32_HEAP_MAGIC);
    gw32(hdr + 8u, block_total);
    uint32_t ptr = hdr + 16u;
    g_heap_allocs++;
    g_heap_alloc_bytes += block_total;
    (void)zero;
    gzero(ptr, total);
    alloc_site_note(size, block_total);
    return ptr;
}

/* Returns a heap block to the free list, merging it with free neighbors and
 * giving a top block back to the bump cursor. Fast and safe against double
 * frees, foreign pointers and pointers into memory that was swapped out: the
 * header magic must match a live block inside the current heap window. */
static void heap_free_block(uint32_t ptr) {
    if (!ptr) return;
    uint32_t limit = heap_end();
    if (ptr < WIN32_HEAP_START + 16u || ptr >= limit) return;
    uint32_t hdr = ptr - 16u;
    if ((hdr & 15u) != 0u) return;
    if (gr32(hdr + 4u) != WIN32_HEAP_MAGIC) return;
    uint32_t block_total = gr32(hdr + 8u);
    if (block_total < 32u || hdr + block_total > limit) return;
    g_heap_frees++;
    g_heap_free_bytes += block_total;
    uint32_t prev_total = gr32(hdr + 12u);
    gw32(hdr + 4u, 0u);
    if (prev_total >= 32u && prev_total <= hdr - WIN32_HEAP_START) {
        uint32_t prev_hdr = hdr - prev_total;
        if (prev_hdr >= WIN32_HEAP_START && (prev_hdr & 15u) == 0u &&
            gr32(prev_hdr + 4u) == WIN32_HEAP_FREE_MAGIC &&
            gr32(prev_hdr + 8u) == prev_total &&
            heap_free_remove_addr(prev_hdr, prev_total)) {
            hdr = prev_hdr;
            block_total += prev_total;
            prev_total = gr32(hdr + 12u);
        }
    }
    uint32_t next_hdr = hdr + block_total;
    while (next_hdr >= WIN32_HEAP_START && next_hdr < g_heap_next &&
           next_hdr < limit && limit - next_hdr >= 16u &&
           gr32(next_hdr + 4u) == WIN32_HEAP_FREE_MAGIC) {
        uint32_t next_total = gr32(next_hdr + 8u);
        if (next_total < 32u || next_hdr + next_total > g_heap_next) break;
        if (!heap_free_remove_addr(next_hdr, next_total)) break;
        block_total += next_total;
        next_hdr = hdr + block_total;
    }
    if (hdr + block_total == g_heap_next) {
        /* The top block becomes bump space again; hdr+12 keeps prev_total for
         * the next allocation at this address. */
        g_heap_next = hdr;
        gw32(hdr + 4u, 0u);
        return;
    }
    gw32(hdr + 4u, WIN32_HEAP_FREE_MAGIC);
    gw32(hdr + 8u, block_total);
    gw32(hdr + 12u, prev_total);
    heap_set_next_prev(hdr + block_total, block_total, limit);
    (void)heap_free_add(hdr, block_total);
}

/* Guest heap space left in the bump window plus free-list reuse, for logs. */
uint32_t tmnf_win32_heap_available(void) {
    uint32_t limit = heap_end();
    uint32_t avail = limit > g_heap_next ? limit - g_heap_next : 0u;
    for (int c = 0; c < WIN32_HEAP_CLASSES; c++) {
        for (int i = 0; i < g_heap_free_cls[c].count; i++) avail += g_heap_free_cls[c].blocks[i].total;
    }
    return avail;
}

/* A self-test that swaps in its own guest memory must also rewind this heap
 * cursor: the game's startup run leaves g_heap_next wherever it spent the
 * heap, and the 128 MB D3D9 self-test memory only has a 95 MB heap window. */
uint32_t tmnf_win32_heap_mark(void) {
    return g_heap_next;
}
void tmnf_win32_heap_rewind(uint32_t mark) {
    uint32_t limit = heap_end();
    if (mark < WIN32_HEAP_START || mark >= limit) mark = WIN32_HEAP_START;
    g_heap_next = mark;
    heap_freelist_reset();
}
static uint32_t heap_size_of(uint32_t ptr) {
    if (ptr < WIN32_HEAP_START + 16u || ptr >= heap_end()) return 0u;
    uint32_t hdr = ptr - 16u;
    if ((hdr & 15u) != 0u || gr32(hdr + 4u) != WIN32_HEAP_MAGIC) return 0u;
    return gr32(hdr);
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
    heap_free_block(ptr);
    return win_ret(c, 4u, np);
}
static int win_heap_free(CpuState *c) {
    heap_free_block(arg(c, 2));
    return win_ret(c, 3u, 1u);
}
static int win_heap_size(CpuState *c) { return win_ret(c, 3u, heap_size_of(arg(c, 2))); }
static int win_virtual_alloc(CpuState *c) {
    uint32_t addr = arg(c, 0), size = arg(c, 1), type = arg(c, 2);
    if (addr && gw_valid(addr, size)) {
        gzero(addr, size);
        if (g_va_logs < 16) {
            g_va_logs++;
            log_append("VirtualAlloc(addr=0x%08X, size=%u, type=0x%X) -> 0x%08X\n", addr, size, type, addr);
        }
        return win_ret(c, 4u, addr);
    }
    uint32_t ptr = heap_alloc_size(size, 1);
    if (g_va_logs < 16) {
        g_va_logs++;
        log_append("VirtualAlloc(addr=0x%08X, size=%u, type=0x%X) -> 0x%08X\n", addr, size, type, ptr);
    }
    return win_ret(c, 4u, ptr);
}
static int win_virtual_free(CpuState *c) {
    uint32_t ptr = arg(c, 0), size = arg(c, 1), type = arg(c, 2);
    if (g_vf_logs < 16) {
        g_vf_logs++;
        log_append("VirtualFree(ptr=0x%08X, size=%u, type=0x%X)\n", ptr, size, type);
    }
    /* MEM_RELEASE (0x8000) returns the block; MEM_DECOMMIT (0x4000) keeps the
     * address range reserved, so the block must not go to the free list or a
     * later allocation would overlap the game's still-reserved pages. */
    if ((type & 0x8000u) != 0u) {
        heap_free_block(ptr);
    } else if ((type & 0x4000u) != 0u && ptr && size && gw_valid(ptr, size)) {
        gzero(ptr, size);
    }
    return win_ret(c, 3u, 1u);
}
static int win_global_alloc(CpuState *c) {
    uint32_t flags = arg(c, 0), size = arg(c, 1);
    return win_ret(c, 2u, heap_alloc_size(size, (flags & 0x40u) != 0u));
}
static int win_global_lock(CpuState *c) { return win_ret(c, 1u, arg(c, 0)); }
static int win_global_free(CpuState *c) {
    heap_free_block(arg(c, 0));
    return win_ret(c, 1u, 0u);
}
static int win_local_alloc(CpuState *c) {
    uint32_t flags = arg(c, 0), size = arg(c, 1);
    return win_ret(c, 2u, heap_alloc_size(size, (flags & 0x40u) != 0u));
}
static int win_local_free(CpuState *c) {
    heap_free_block(arg(c, 0));
    return win_ret(c, 1u, 0u);
}
/* LocalReAlloc and GlobalReAlloc share one contract: a null handle allocates,
 * zero bytes frees the block, and any other size moves the old bytes into a
 * fresh block. LMEM_MOVEABLE (0x0002) needs no special handling because every
 * handle here is already a movable guest-heap pointer. A failed grow leaves
 * the old block alive, as Windows does. */
static uint32_t win_handle_realloc(uint32_t ptr, uint32_t size, uint32_t flags) {
    if (!ptr) return heap_alloc_size(size, (flags & 0x40u) != 0u);
    if (size == 0u) { heap_free_block(ptr); return 0u; }
    uint32_t old = heap_size_of(ptr);
    uint32_t np = heap_alloc_size(size, (flags & 0x40u) != 0u);
    if (!np) return 0u;
    uint32_t copy = old < size ? old : size;
    if (copy > 0u && gw_valid(ptr, copy) && gw_valid(np, copy))
        memmove(g_tmnf_guest_base + np, g_tmnf_guest_base + ptr, copy);
    heap_free_block(ptr);
    return np;
}
static int win_local_realloc(CpuState *c) {
    return win_ret(c, 3u, win_handle_realloc(arg(c, 0), arg(c, 1), arg(c, 2)));
}
static int win_global_realloc(CpuState *c) {
    return win_ret(c, 3u, win_handle_realloc(arg(c, 0), arg(c, 1), arg(c, 2)));
}
static int win_handle_size(CpuState *c) {
    return win_ret(c, 1u, heap_size_of(arg(c, 0)));
}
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
/* Fiber Local Storage uses a separate index space from TLS.  The guest runs on
 * one host thread here, so the stored values are the current thread's values. */
static int win_fls_alloc(CpuState *c) {
    for (uint32_t i = 0u; i < 1024u; i++) {
        if (!g_fls_used[i]) {
            g_fls_used[i] = 1u;
            g_fls[i] = 0u;
            return win_ret(c, 1u, i);
        }
    }
    return win_ret(c, 1u, 0xFFFFFFFFu);
}
static int win_fls_free(CpuState *c) {
    uint32_t i = arg(c, 0);
    if (i < 1024u) {
        g_fls_used[i] = 0u;
        g_fls[i] = 0u;
        return win_ret(c, 1u, 1u);
    }
    return win_ret(c, 1u, 0u);
}
static int win_fls_get(CpuState *c) {
    uint32_t i = arg(c, 0);
    uint32_t v = (i < 1024u && g_fls_used[i]) ? g_fls[i] : 0u;
    return win_ret(c, 1u, v);
}
static int win_fls_set(CpuState *c) {
    uint32_t i = arg(c, 0), v = arg(c, 1);
    if (i < 1024u && g_fls_used[i]) {
        g_fls[i] = v;
        return win_ret(c, 2u, 1u);
    }
    return win_ret(c, 2u, 0u);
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
#define WIN32_MAX_THREADS 8
#define WIN32_THREAD_HANDLE_BASE 0x00070000u
#define WIN32_THREAD_READY 1
#define WIN32_THREAD_SUSPENDED 2
#define WIN32_THREAD_EXITED 3
#define WIN32_THREAD_WAITING 4
#define WIN32_THREAD_STACK_SIZE (64u * 1024u)
#define WIN32_THREAD_STACK_FALLBACK 0x000D0000u
#define WIN32_STILL_ACTIVE 259u

typedef struct {
    int used;
    int state;
    int suspend_count;
    uint32_t handle;
    uint32_t id;
    uint32_t wait_target;
    uint32_t exit_code;
    CpuState cpu;
} WinThread;

static WinThread g_threads[WIN32_MAX_THREADS];
static int g_current_thread = 0;
static uint32_t g_next_thread_id = 1005u;

static int win_thread_index_for_handle(uint32_t handle) {
    for (int i = 1; i < WIN32_MAX_THREADS; i++) {
        if (g_threads[i].used && g_threads[i].handle == handle) return i;
    }
    return -1;
}

static void win_thread_wake_waiters(int target) {
    for (int i = 0; i < WIN32_MAX_THREADS; i++) {
        if (g_threads[i].used && g_threads[i].state == WIN32_THREAD_WAITING &&
            g_threads[i].wait_target == (uint32_t)target) {
            g_threads[i].state = WIN32_THREAD_READY;
            g_threads[i].wait_target = 0xFFFFFFFFu;
        }
    }
}

static int win_thread_schedule(CpuState *c) {
    int cur = g_current_thread;
    if (cur < 0 || cur >= WIN32_MAX_THREADS || !g_threads[cur].used) {
        cur = 0;
        g_current_thread = 0;
        g_threads[0].used = 1;
    }
    g_threads[cur].cpu = *c;
    for (int off = 1; off < WIN32_MAX_THREADS; off++) {
        int idx = (cur + off) % WIN32_MAX_THREADS;
        if (g_threads[idx].used && g_threads[idx].state == WIN32_THREAD_READY) {
            g_current_thread = idx;
            *c = g_threads[idx].cpu;
            return 1;
        }
    }
    return 0;
}

static int win_thread_exit(CpuState *c) {
    int cur = g_current_thread;
    if (cur > 0 && cur < WIN32_MAX_THREADS && g_threads[cur].used) {
        g_threads[cur].exit_code = c->gpr[REG_EAX];
        g_threads[cur].state = WIN32_THREAD_EXITED;
        g_threads[cur].suspend_count = 0;
        win_thread_wake_waiters(cur);
    }
    if (!win_thread_schedule(c)) {
        c->eip = HOST_RETURN_ADDR;
        c->stop_reason = STOP_YIELD;
    }
    return 1;
}

static int win_exit_thread(CpuState *c) {
    uint32_t code = arg(c, 0);
    int cur = g_current_thread;
    if (cur > 0 && cur < WIN32_MAX_THREADS && g_threads[cur].used) {
        g_threads[cur].exit_code = code;
        g_threads[cur].state = WIN32_THREAD_EXITED;
        g_threads[cur].suspend_count = 0;
        win_thread_wake_waiters(cur);
    }
    if (!win_thread_schedule(c)) {
        c->gpr[REG_EAX] = code;
        c->eip = HOST_RETURN_ADDR;
        c->stop_reason = STOP_YIELD;
    }
    return 1;
}

static int win_wait_for_single_impl(CpuState *c, uint32_t nargs) {
    uint32_t h = arg(c, 0), timeout = arg(c, 1);
    int t = win_thread_index_for_handle(h);
    if (t < 0) return win_ret(c, nargs, 0u);
    if (g_threads[t].state == WIN32_THREAD_EXITED) return win_ret(c, nargs, 0u);
    if (timeout == 0u) return win_ret(c, nargs, 0x102u);
    int cur = g_current_thread;
    if (cur < 0 || cur >= WIN32_MAX_THREADS || !g_threads[cur].used) cur = 0;
    (void)win_ret(c, nargs, 0u);
    g_threads[cur].wait_target = (uint32_t)t;
    g_threads[cur].state = WIN32_THREAD_WAITING;
    if (!win_thread_schedule(c)) {
        g_threads[cur].state = WIN32_THREAD_READY;
        g_threads[cur].wait_target = 0xFFFFFFFFu;
    }
    return 1;
}

static int win_sleep_impl(CpuState *c, uint32_t nargs) {
    (void)win_ret(c, nargs, 0u);
    /* 0.16.69: WinINet completion callbacks are normally delivered between
     * frames. The launcher waits for its update check in a SleepEx loop during
     * startup, so deliver finished requests here as Windows does. */
    if (g_tmnf_guest_base) {
        wininet_pump();
        if (wininet_pending_jobs()) {
            /* A pending request gets a brief host wait so a guest Sleep or
             * SleepEx loop (the launcher's update check) does not spin out the
             * startup instruction budget. */
            usleep(2000);
            wininet_pump();
        }
    }
    int cur = g_current_thread;
    if (cur >= 0 && cur < WIN32_MAX_THREADS && g_threads[cur].used) {
        if (g_threads[cur].state == WIN32_THREAD_WAITING) g_threads[cur].state = WIN32_THREAD_READY;
        (void)win_thread_schedule(c);
    }
    return 1;
}

static int win_create_thread(CpuState *c) {
    uint32_t start = arg(c, 2), param = arg(c, 3), flags = arg(c, 4), tid_ptr = arg(c, 5);
    int slot = -1;
    for (int i = 1; i < WIN32_MAX_THREADS; i++) {
        if (!g_threads[i].used) { slot = i; break; }
    }
    if (slot < 0) { g_last_error = 8u; return win_ret(c, 6u, 0u); }
    uint32_t stack_base = 0u;
    if (g_tmnf_guest_size > WIN32_HEAP_START + 0x00200000u) {
        stack_base = heap_alloc_size(WIN32_THREAD_STACK_SIZE, 1);
    }
    if (!stack_base) stack_base = WIN32_THREAD_STACK_FALLBACK + (uint32_t)slot * WIN32_THREAD_STACK_SIZE;
    if (!gw_valid(stack_base, WIN32_THREAD_STACK_SIZE)) {
        g_last_error = 8u;
        return win_ret(c, 6u, 0u);
    }
    uint32_t exit_thunk = tmnf_win32_register_import("tmnf-internal.dll", "ThreadExit");
    if (!exit_thunk) { g_last_error = 8u; return win_ret(c, 6u, 0u); }
    WinThread *t = &g_threads[slot];
    memset(t, 0, sizeof(*t));
    t->used = 1;
    t->handle = WIN32_THREAD_HANDLE_BASE + (uint32_t)slot;
    t->id = g_next_thread_id++;
    t->suspend_count = (flags & 4u) ? 1 : 0;
    t->state = (flags & 4u) ? WIN32_THREAD_SUSPENDED : WIN32_THREAD_READY;
    t->wait_target = 0xFFFFFFFFu;
    t->cpu.eflags = 0x00000202u;
    t->cpu.fs_base = TEB_DEFAULT_ADDR;
    t->cpu.mem_limit = g_tmnf_guest_size;
    t->cpu.fpu_cw = 0x037Fu;
    t->cpu.fpu_tw = 0xFFFFu;
    t->cpu.mxcsr = 0x1F80u;
    uint32_t top = (stack_base + WIN32_THREAD_STACK_SIZE) & ~15u;
    gw32(top - 8u, exit_thunk);
    gw32(top - 4u, param);
    t->cpu.gpr[REG_ESP] = top - 8u;
    t->cpu.gpr[REG_EBP] = top - 8u;
    t->cpu.eip = start;
    if (tid_ptr) gw32(tid_ptr, t->id);
    log_append("CreateThread start=0x%08X param=0x%08X handle=0x%08X id=%u%s\n",
               start, param, t->handle, t->id, (flags & 4u) ? " suspended" : "");
    return win_ret(c, 6u, t->handle);
}
static int win_get_exit_code_thread(CpuState *c) {
    uint32_t h = arg(c, 0), p = arg(c, 1);
    int t = win_thread_index_for_handle(h);
    if (t < 0) { g_last_error = 6u; if (p) gw32(p, 0u); return win_ret(c, 2u, 0u); }
    if (p) gw32(p, g_threads[t].state == WIN32_THREAD_EXITED ? g_threads[t].exit_code : WIN32_STILL_ACTIVE);
    return win_ret(c, 2u, 1u);
}
static int win_get_current_thread_id(CpuState *c) {
    int cur = g_current_thread;
    uint32_t id = (cur >= 0 && cur < WIN32_MAX_THREADS && g_threads[cur].used)
                      ? g_threads[cur].id : 1004u;
    return win_ret_noargs(c, id);
}
static int win_suspend_thread(CpuState *c) {
    uint32_t h = arg(c, 0);
    int t = win_thread_index_for_handle(h);
    if (t < 0) { g_last_error = 6u; return win_ret(c, 1u, 0xFFFFFFFFu); }
    uint32_t prev = (uint32_t)g_threads[t].suspend_count;
    g_threads[t].suspend_count++;
    if (g_threads[t].state == WIN32_THREAD_READY) g_threads[t].state = WIN32_THREAD_SUSPENDED;
    return win_ret(c, 1u, prev);
}
static int win_resume_thread(CpuState *c) {
    uint32_t h = arg(c, 0);
    int t = win_thread_index_for_handle(h);
    if (t < 0) { g_last_error = 6u; return win_ret(c, 1u, 0xFFFFFFFFu); }
    uint32_t prev = (uint32_t)g_threads[t].suspend_count;
    if (g_threads[t].suspend_count > 0) g_threads[t].suspend_count--;
    if (g_threads[t].suspend_count == 0 && g_threads[t].state == WIN32_THREAD_SUSPENDED) {
        g_threads[t].state = WIN32_THREAD_READY;
    }
    return win_ret(c, 1u, prev);
}
static int win_terminate_thread(CpuState *c) {
    uint32_t h = arg(c, 0), code = arg(c, 1);
    int t = win_thread_index_for_handle(h);
    if (t < 0) { g_last_error = 6u; return win_ret(c, 2u, 0u); }
    if (g_threads[t].state != WIN32_THREAD_EXITED) {
        g_threads[t].exit_code = code;
        g_threads[t].state = WIN32_THREAD_EXITED;
        g_threads[t].suspend_count = 0;
        win_thread_wake_waiters(t);
    }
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
    if (p) gw64(p, win_monotonic_us() + 1ULL);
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
/* Windows accepts both "KERNEL32" and "KERNEL32.DLL" for the same module,
 * and MFC's startup asks for GetModuleHandleW(TEXT("KERNEL32")). */
static int module_name_matches(const char *a, const char *b) {
    size_t la = strlen(a), lb = strlen(b);
    if (la > 4u && strcasecmp(a + la - 4u, ".dll") == 0) la -= 4u;
    if (lb > 4u && strcasecmp(b + lb - 4u, ".dll") == 0) lb -= 4u;
    return la == lb && strncasecmp(a, b, la) == 0;
}
static uint32_t module_handle_for(const char *name, int create) {
    if (!name || !*name) return g_image_base;
    const char *base = module_base_name(name);
    for (int i = 0; i < WIN32_MAX_MODULES; i++) {
        if (g_modules[i][0] && module_name_matches(g_modules[i], base)) {
            return g_next_module_handle + (uint32_t)i * 0x10000u;
        }
    }
    if (!create) return 0u;
    for (int i = 0; i < WIN32_MAX_MODULES; i++) {
        if (!g_modules[i][0]) {
            if (strchr(base, '.')) snprintf(g_modules[i], sizeof(g_modules[i]), "%s", base);
            else snprintf(g_modules[i], sizeof(g_modules[i]), "%s.dll", base);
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
    uint32_t caller = gr32(c->gpr[REG_ESP]);
    static const uint32_t kLookupNames[3] = { 0x00B2C1F0u, 0x00B2C200u, 0x00B2C210u };
    for (int i = 0; i < 3; i++) {
        if (p == kLookupNames[i] && !g_name_addr_logged[i]) {
            g_name_addr_logged[i] = 1u;
            log_append("GetProcAddress name at 0x%08X: \"%s\"\n", p, proc);
        }
    }
    uint32_t thunk = tmnf_win32_register_import(dll, proc);
    int id = (thunk >= THUNK_BASE_ADDR && thunk < THUNK_END_ADDR)
                 ? (int)((thunk - THUNK_BASE_ADDR) / THUNK_STRIDE) : -1;
    if (id >= 0 && id < g_import_count && !g_imports[id].gpa_logged) {
        g_imports[id].gpa_logged = 1u;
        log_append("import resolved (GetProcAddress): %s!%s -> thunk 0x%08X\n", dll, proc, thunk);
    }
    uint32_t count = 0u;
    int slot = -1;
    for (int i = 0; i < g_gpa_distinct; i++) {
        if (strcasecmp(g_gpa_names[i], proc) == 0 && g_gpa_eips[i] == caller) { slot = i; break; }
    }
    if (slot < 0) {
        if (g_gpa_distinct < WIN32_MAX_GPA) {
            slot = g_gpa_distinct++;
            snprintf(g_gpa_names[slot], sizeof(g_gpa_names[slot]), "%s", proc);
            g_gpa_eips[slot] = caller;
            g_gpa_counts[slot] = 0u;
        }
    }
    if (slot >= 0) {
        count = ++g_gpa_counts[slot];
    }
    if (slot >= 0 && count == 64u && !g_startup_loop_detected) {
        g_startup_loop_detected = 1;
        log_append("Startup loop detected: GetProcAddress(%s) x%u at eip=0x%08X (thunk 0x%08X, hmod=0x%08X, proc=0x%08X)\n",
                   proc, count, caller, thunk, hmod, p);
        tmnf_win32_log_summary();
        (void)win_ret(c, 2u, thunk);
        c->stop_reason = STOP_UNIMPL;
        return 0;
    }
    return win_ret(c, 2u, thunk);
}
static int win_get_module_filename_a(CpuState *c) {
    uint32_t buf = arg(c, 1), cap = arg(c, 2);
    const char *path = g_module_win;
    guest_write_cstr(buf, path, cap);
    uint32_t n = (uint32_t)strlen(path);
    return win_ret(c, 3u, n < cap ? n : cap);
}
static int win_get_module_filename_w(CpuState *c) {
    uint32_t buf = arg(c, 1), cap = arg(c, 2);
    const char *path = g_module_win;
    guest_write_wstr(buf, path, cap);
    uint32_t n = (uint32_t)strlen(path);
    return win_ret(c, 3u, n < cap ? n : cap);
}
static int win_get_cp_info(CpuState *c) {
    uint32_t p = arg(c, 1);
    gzero(p, 20u); gw32(p, 1u); gw8(p + 4u, '?');
    return win_ret(c, 2u, 1u);
}
/* 0.16.29: the game asks Windows for its locale strings when it creates the
 * local profile and picks the country flag avatar (Skins\Avatars\Flags\
 * <ISO 3166-1 alpha-3>.dds, for example USA.dds). Every LCTYPE returned
 * "en-US" before, so the flag lookup failed and CGameAvatar::GetName ran on
 * a null avatar. Return the real en-US values for the common LCTYPEs. */
static int g_locale_info_logs = 0;
static const char *win_locale_en_us(uint32_t lctype) {
    static const char *const day_names[7] = {
        "Monday", "Tuesday", "Wednesday", "Thursday", "Friday", "Saturday", "Sunday"
    };
    static const char *const abbrev_day_names[7] = {
        "Mon", "Tue", "Wed", "Thu", "Fri", "Sat", "Sun"
    };
    static const char *const month_names[12] = {
        "January", "February", "March", "April", "May", "June",
        "July", "August", "September", "October", "November", "December"
    };
    static const char *const abbrev_month_names[12] = {
        "Jan", "Feb", "Mar", "Apr", "May", "Jun",
        "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"
    };
    lctype &= ~(0x20000000u | 0x40000000u | 0x80000000u);
    if (lctype >= 0x2Au && lctype < 0x2Au + 7u) return day_names[lctype - 0x2Au];
    if (lctype >= 0x31u && lctype < 0x31u + 7u) return abbrev_day_names[lctype - 0x31u];
    if (lctype >= 0x38u && lctype < 0x38u + 12u) return month_names[lctype - 0x38u];
    if (lctype >= 0x44u && lctype < 0x44u + 12u) return abbrev_month_names[lctype - 0x44u];
    switch (lctype) {
        case 0x0001u: return "0409"; /* LOCALE_ILANGUAGE */
        case 0x0002u: return "English (United States)"; /* LOCALE_SLANGUAGE */
        case 0x0003u: return "ENU"; /* LOCALE_SABBREVLANGNAME */
        case 0x0004u: return "English"; /* LOCALE_SNATIVELANGNAME */
        case 0x0005u: return "1"; /* LOCALE_ICOUNTRY */
        case 0x0006u: return "United States"; /* LOCALE_SCOUNTRY */
        case 0x0007u: return "USA"; /* LOCALE_SABBREVCTRYNAME */
        case 0x0008u: return "United States"; /* LOCALE_SNATIVECTRYNAME */
        case 0x0009u: return "0409"; /* LOCALE_IDEFAULTLANGUAGE */
        case 0x000Au: return "1"; /* LOCALE_IDEFAULTCOUNTRY */
        case 0x000Bu: return "437"; /* LOCALE_IDEFAULTCODEPAGE */
        case 0x000Cu: return ","; /* LOCALE_SLIST */
        case 0x000Du: return "0"; /* LOCALE_IMEASURE */
        case 0x000Eu: return "."; /* LOCALE_SDECIMAL */
        case 0x000Fu: return ","; /* LOCALE_STHOUSAND */
        case 0x0010u: return "3;0"; /* LOCALE_SGROUPING */
        case 0x0011u: return "2"; /* LOCALE_IDIGITS */
        case 0x0012u: return "1"; /* LOCALE_ILZERO */
        case 0x0014u: return "$"; /* LOCALE_SCURRENCY */
        case 0x0015u: return "USD"; /* LOCALE_SINTLSYMBOL */
        case 0x0017u: return ","; /* LOCALE_SMONDTHOUS */
        case 0x0018u: return "."; /* LOCALE_SMONDDECIMALSEP */
        case 0x001Fu: return "M/d/yyyy"; /* LOCALE_SSHORTDATE */
        case 0x0020u: return "dddd, MMMM d, yyyy"; /* LOCALE_SLONGDATE */
        case 0x0028u: return "AM"; /* LOCALE_S1159 */
        case 0x0029u: return "PM"; /* LOCALE_S2359 */
        case 0x0050u: return ""; /* LOCALE_SPOSITIVESIGN */
        case 0x0051u: return "-"; /* LOCALE_SNEGATIVESIGN */
        case 0x0059u: return "en"; /* LOCALE_SISO639LANGNAME */
        case 0x005Au: return "US"; /* LOCALE_SISO3166CTRYNAME */
        case 0x1001u: return "English"; /* LOCALE_SENGLANGUAGE */
        case 0x1002u: return "United States"; /* LOCALE_SENGCOUNTRY */
        case 0x1003u: return "h:mm:ss tt"; /* LOCALE_STIMEFORMAT */
        case 0x1004u: return "1252"; /* LOCALE_IDEFAULTANSICODEPAGE */
        case 0x1010u: return "1"; /* LOCALE_INEGNUMBER */
        case 0x1011u: return "10000"; /* LOCALE_IDEFAULTMACCODEPAGE */
        default: return "";
    }
}
static int win_locale_info(CpuState *c, int wide) {
    uint32_t lcid = arg(c, 0), lctype = arg(c, 1), buf = arg(c, 2), cap = arg(c, 3);
    (void)lcid;
    const char *val = win_locale_en_us(lctype);
    uint32_t needed = (uint32_t)strlen(val) + 1u;
    if (cap == 0u) return win_ret(c, 4u, needed);
    if (wide) guest_write_wstr(buf, val, cap);
    else guest_write_cstr(buf, val, cap);
    if (g_locale_info_logs < 8) {
        g_locale_info_logs++;
        log_append("LOCALE GetLocaleInfo%s(lctype=0x%04X) -> \"%s\"\n",
                   wide ? "W" : "A", lctype & 0xFFFFu, val);
    }
    return win_ret(c, 4u, needed);
}
static int win_locale_info_a(CpuState *c) { return win_locale_info(c, 0); }
static int win_locale_info_w(CpuState *c) { return win_locale_info(c, 1); }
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
    uint32_t cap = arg(c, 0), buf = arg(c, 1);
    const char *path = "C:\\TrackMania";
    guest_write_wstr(buf, path, cap);
    return win_ret(c, 2u, (uint32_t)strlen(path));
}

static int fs_path_is_sep(char ch) { return ch == '\\' || ch == '/'; }

static int fs_rel_name_eq(const char *name, const char *rel, size_t rel_len) {
    return strlen(name) == rel_len && strncasecmp(name, rel, rel_len) == 0;
}

static void fs_normalize_winpath(const char *winpath, char *rel, size_t rel_cap) {
    if (!rel || rel_cap == 0u) return;
    rel[0] = '\0';
    if (!winpath || !*winpath) return;
    char norm[1024];
    char fallback[300];
    size_t n = 0u;
    for (size_t i = 0u; winpath[i] && n + 1u < sizeof(norm); i++) {
        char ch = winpath[i];
        if (fs_path_is_sep(ch)) ch = '/';
        if (ch == '/' && n > 0u && norm[n - 1u] == '/') continue;
        norm[n++] = ch;
    }
    norm[n] = '\0';
    const char *drive = norm;
    if (isalpha((unsigned char)drive[0]) && drive[1] == ':') drive += 2;
    while (*drive == '/') drive++;
    const char *r = drive;
    /* 0.16.35: once a known root prefix (the game folder, the install folder or
     * the app's Documents\TmForever) is stripped, keep the rest of the path as
     * it is. The marker search and the module_base_name fallback below used to
     * run on it too, so Documents\TmForever\Scores\*.* resolved to "*.*" (the
     * game folder itself), and any folder under the game folder whose name is
     * not one of the markers aliased back to the game folder again. The game's
     * CSystemFids::Browse then recursed Scores\Scores\Scores\... composing ever
     * longer paths (CFastStringInt::InternalSetCompose hot, up to 1 MB blocks)
     * and keeping every new fid until the 479 MB heap ran out at 0x0090C064. */
    int anchored = 0;
    for (int pass = 0; pass < 4; pass++) {
        const char *p;
        if ((p = find_case(r, "TMNFNative/Game/")) != NULL) {
            r = p + strlen("TMNFNative/Game/");
            anchored = 1;
            continue;
        }
        if ((p = find_case(r, "TrackMania Nations Forever/")) != NULL) {
            r = p + strlen("TrackMania Nations Forever/");
            anchored = 1;
            continue;
        }
        if ((p = find_case(r, "Users/Player/Documents/")) != NULL) {
            const char *q = p + strlen("Users/Player/Documents/");
            if (strncasecmp(q, "TmForever/", 10u) == 0) {
                q += 10;
                anchored = 1;
            } else if (strcasecmp(q, "TmForever") == 0) {
                q += strlen(q);
                anchored = 1;
            }
            r = q;
            continue;
        }
        /* 0.16.37: ProgramData\TmForever is the shared data root the game
         * builds from CSIDL_COMMON_APPDATA (Manialinks\ChallengeMusics,
         * Cache\ManiaCode). Without anchoring, a browse of
         * ProgramData\TmForever\Manialinks\ChallengeMusics\*.* fell through
         * to module_base_name and listed the game root, so a root folder
         * named ChallengeMusics made CSystemFids::Browse recurse
         * ChallengeMusics\ChallengeMusics\... until the heap ran out. */
        if ((p = find_case(r, "ProgramData/TmForever/")) != NULL) {
            r = p + strlen("ProgramData/TmForever/");
            anchored = 1;
            continue;
        }
        if ((p = find_case(r, "TrackMania/")) != NULL) {
            r = p + strlen("TrackMania/");
            anchored = 1;
            continue;
        }
        /* iOS app container path (a host path or an old saved one):
         * .../Data/Application/<uuid>/{Library/Application Support/|Documents/} */
        if ((p = find_case(r, "Data/Application/")) != NULL) {
            const char *q = p + strlen("Data/Application/");
            const char *slash = strchr(q, '/');
            if (slash) {
                q = slash + 1;
                if (strncasecmp(q, "Library/Application Support/", 28u) == 0) q += 28;
                else if (strncasecmp(q, "Documents/", 10u) == 0) q += 10;
                else { r = q; continue; }
                r = q;
                anchored = 1;
                continue;
            }
        }
        break;
    }
    if (!anchored) {
        if (strcasecmp(r, "TrackMania Nations Forever") == 0 ||
            strcasecmp(r, "TrackMania") == 0 ||
            strcasecmp(r, "Users/Player/Documents") == 0 ||
            strcasecmp(r, "Users/Player/Documents/TmForever") == 0 ||
            strcasecmp(r, "ProgramData/TmForever") == 0 ||
            strcasecmp(r, "TmForever") == 0 ||
            strcasecmp(r, "TMNFNative/Game") == 0 || r[0] == '\0') {
            r += strlen(r);
        } else {
            int has_marker = 0;
            static const char *const markers[] = {
                "GameData/", "Packs/", "Skins/", "Videos/", "Config/", "Temp/",
                "Profiles/", "Profile/", "Saves/", "Save/", "Tracks/", "Replays/",
                "Screenshots/", "Logs/", "Cache/", "UserData/", "Players/", NULL
            };
            for (int i = 0; markers[i]; i++) {
                const char *p = find_case(r, markers[i]);
                if (p) { r = p; has_marker = 1; break; }
            }
            if (!has_marker && (norm[0] == '/' || (isalpha((unsigned char)norm[0]) && norm[1] == ':'))) {
                /* 0.16.37: a folder browse arrives as <dir>\*.*; the basename
                 * of the whole path was "*.*" (the game root), so any folder
                 * outside the anchored roots listed the game root. Name the
                 * parent folder of the wildcard and keep the wildcard leaf
                 * (C:\*.* stays the root). */
                const char *last_slash = strrchr(r, '/');
                const char *leaf = last_slash ? last_slash + 1 : r;
                if (strchr(leaf, '*') || strchr(leaf, '?')) {
                    const char *end = last_slash;
                    while (end && end > r && end[-1] == '/') end--;
                    if (!end || end == r) {
                        r = leaf;
                    } else {
                        const char *start = end;
                        while (start > r && start[-1] != '/') start--;
                        size_t plen = (size_t)(end - start);
                        if (plen > 127u) plen = 127u;
                        size_t llen = strlen(leaf);
                        if (llen > 127u) llen = 127u;
                        if (plen + 1u + llen < sizeof(fallback)) {
                            memcpy(fallback, start, plen);
                            fallback[plen] = '/';
                            memcpy(fallback + plen + 1u, leaf, llen);
                            fallback[plen + 1u + llen] = '\0';
                            r = fallback;
                        } else {
                            r = leaf;
                        }
                    }
                } else {
                    r = module_base_name(r);
                }
            }
        }
    }
    char comps[32][128];
    int count = 0;
    const char *p = r;
    while (*p) {
        while (*p == '/') p++;
        if (!*p) break;
        const char *start = p;
        while (*p && *p != '/') p++;
        size_t len = (size_t)(p - start);
        if (len == 1u && start[0] == '.') continue;
        if (len == 2u && start[0] == '.' && start[1] == '.') {
            if (count > 0) count--;
            continue;
        }
        if (count < 32) {
            if (len > 127u) len = 127u;
            memcpy(comps[count], start, len);
            comps[count][len] = '\0';
            count++;
        }
    }
    size_t used = 0u;
    for (int i = 0; i < count; i++) {
        size_t len = strlen(comps[i]);
        if (i > 0) {
            if (used + 1u >= rel_cap) break;
            rel[used++] = '/';
        }
        if (used + len >= rel_cap) len = rel_cap - used - 1u;
        memcpy(rel + used, comps[i], len);
        used += len;
    }
    rel[used] = '\0';
}

/* 0.16.53: the 0.16.52 map-load log showed the game making thousands of Win32
 * file calls per second (CreateFileW, GetFileAttributesW, FindFirstFileW,
 * GetFileTime) while every lookup walked the path component by component and
 * opened and read each directory on the phone's filesystem with opendir and
 * readdir. fs_resolve_host now tries the exact path with one stat() first
 * (the usual case for files the game enumerated itself) and only falls back
 * to a cached directory listing when a component's case does not match. The
 * game folders do not change while a map loads; the cache is cleared whenever
 * a file or directory is created, deleted or renamed. */
#define FS_DIRCACHE_MAX 24
#define FS_DIRCACHE_MAX_NAMES 4096
#define FS_DIRCACHE_NAME_LEN 72
typedef struct {
    uint8_t used;
    int count;          /* -1: listing was too large to cache (scan live) */
    int off;
    uint32_t age;
    char path[512];
} FsDirCacheEntry;
static FsDirCacheEntry g_fs_dir_cache[FS_DIRCACHE_MAX];
static char g_fs_dir_names[FS_DIRCACHE_MAX_NAMES][FS_DIRCACHE_NAME_LEN];
static int g_fs_dir_names_used = 0;
static uint32_t g_fs_dir_cache_age = 0u;

static void fs_dir_cache_clear(void) {
    for (int i = 0; i < FS_DIRCACHE_MAX; i++) g_fs_dir_cache[i].used = 0;
    g_fs_dir_names_used = 0;
    g_fs_dir_cache_age = 0u;
}

static void fs_ci_lookup_scan(const char *dir, const char *want, char *out, size_t out_cap) {
    DIR *d = opendir(dir);
    if (!d) return;
    char exact[300];
    char fuzzy[300];
    exact[0] = '\0';
    fuzzy[0] = '\0';
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) continue;
        if (strcmp(de->d_name, want) == 0) {
            snprintf(exact, sizeof(exact), "%s", de->d_name);
            break;
        }
        if (!fuzzy[0] && strcasecmp(de->d_name, want) == 0) {
            snprintf(fuzzy, sizeof(fuzzy), "%s", de->d_name);
        }
    }
    closedir(d);
    if (exact[0]) snprintf(out, out_cap, "%s", exact);
    else if (fuzzy[0]) snprintf(out, out_cap, "%s", fuzzy);
}

static int fs_dir_cache_slot(const char *dir) {
    int free_slot = -1;
    for (int i = 0; i < FS_DIRCACHE_MAX; i++) {
        FsDirCacheEntry *e = &g_fs_dir_cache[i];
        if (e->used) {
            if (strcmp(e->path, dir) == 0) { e->age = ++g_fs_dir_cache_age; return i; }
        } else if (free_slot < 0) {
            free_slot = i;
        }
    }
    if (free_slot < 0) {
        int oldest = 0;
        for (int i = 1; i < FS_DIRCACHE_MAX; i++)
            if (g_fs_dir_cache[i].age < g_fs_dir_cache[oldest].age) oldest = i;
        free_slot = oldest;
    }
    if (g_fs_dir_names_used + 128 > FS_DIRCACHE_MAX_NAMES) fs_dir_cache_clear();
    FsDirCacheEntry *e = &g_fs_dir_cache[free_slot];
    e->used = 1;
    e->count = 0;
    e->off = g_fs_dir_names_used;
    e->age = ++g_fs_dir_cache_age;
    snprintf(e->path, sizeof(e->path), "%s", dir);
    DIR *d = opendir(dir);
    if (!d) return free_slot; /* missing directory: empty listing */
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) continue;
        size_t len = strlen(de->d_name);
        if (len >= FS_DIRCACHE_NAME_LEN || g_fs_dir_names_used >= FS_DIRCACHE_MAX_NAMES) {
            e->count = -1; /* partial listing: lookups scan live instead */
            break;
        }
        memcpy(g_fs_dir_names[g_fs_dir_names_used], de->d_name, len + 1u);
        g_fs_dir_names_used++;
        e->count++;
    }
    closedir(d);
    return free_slot;
}

static void fs_ci_lookup(const char *dir, const char *want, char *out, size_t out_cap) {
    if (!out || out_cap == 0u) return;
    snprintf(out, out_cap, "%s", want ? want : "");
    if (!dir || !want || !*want) return;
    int slot = fs_dir_cache_slot(dir);
    FsDirCacheEntry *e = &g_fs_dir_cache[slot];
    if (e->count < 0) { fs_ci_lookup_scan(dir, want, out, out_cap); return; }
    const char *fuzzy = NULL;
    for (int i = 0; i < e->count; i++) {
        const char *n = g_fs_dir_names[e->off + i];
        if (strcmp(n, want) == 0) { snprintf(out, out_cap, "%s", n); return; }
        if (!fuzzy && strcasecmp(n, want) == 0) fuzzy = n;
    }
    if (fuzzy) snprintf(out, out_cap, "%s", fuzzy);
}

/* Existing unpacked game files (GameData/Packs/Skins/Videos and root files)
 * are read-only; Config, Temp and new files are writable. */
static int fs_path_readonly(const char *rel, int exists, int is_dir) {
    if (!rel || !*rel) return 1;
    const char *slash = strchr(rel, '/');
    size_t top_len = slash ? (size_t)(slash - rel) : strlen(rel);
    static const char *const ro_dirs[] = { "GameData", "Packs", "Skins", "Videos", NULL };
    for (int i = 0; ro_dirs[i]; i++) {
        if (fs_rel_name_eq(ro_dirs[i], rel, top_len)) return 1;
    }
    if (!slash) return (exists && !is_dir) ? 1 : 0;
    return 0;
}

static int fs_resolve_host(const char *winpath, char *host, size_t host_cap,
                           char *rel_out, size_t rel_cap, int create_dirs) {
    char rel[768];
    fs_normalize_winpath(winpath, rel, sizeof(rel));
    if (rel_out && rel_cap > 0u) snprintf(rel_out, rel_cap, "%s", rel);
    if (!host || host_cap == 0u) return 0;
    if (!g_game_root[0]) {
        snprintf(host, host_cap, "%s", rel);
        return 1;
    }
    size_t root_len = strlen(g_game_root);
    while (root_len > 1u && g_game_root[root_len - 1u] == '/') root_len--;
    if (root_len >= host_cap) return 0;
    memcpy(host, g_game_root, root_len);
    host[root_len] = '\0';
    size_t used = root_len;
    if (!rel[0]) return 1;
    /* 0.16.53: exact-case fast path: one stat() resolves the common case
     * without the per-component directory scans below. */
    {
        size_t rel_len = strlen(rel);
        if (root_len + 1u + rel_len < host_cap) {
            host[root_len] = '/';
            memcpy(host + root_len + 1u, rel, rel_len + 1u);
            struct stat st;
            if (stat(host, &st) == 0) return 1;
            host[root_len] = '\0';
        }
    }
    const char *p = rel;
    while (*p) {
        const char *slash = strchr(p, '/');
        size_t len = slash ? (size_t)(slash - p) : strlen(p);
        if (len > 0u) {
            char comp[256];
            if (len >= sizeof(comp)) len = sizeof(comp) - 1u;
            memcpy(comp, p, len);
            comp[len] = '\0';
            int last = (slash == NULL || slash[1] == '\0');
            char actual[300];
            fs_ci_lookup(host, comp, actual, sizeof(actual));
            const char *use = (actual[0] && !strchr(comp, '*') && !strchr(comp, '?')) ? actual : comp;
            if (used + 1u + strlen(use) >= host_cap) return 0;
            host[used] = '/';
            snprintf(host + used + 1u, host_cap - used - 1u, "%s", use);
            struct stat st;
            int exists = (stat(host, &st) == 0);
            if (!exists && !last && create_dirs) {
                if (mkdir(host, 0755) == 0) fs_dir_cache_clear();
            }
            used = strlen(host);
        }
        if (!slash) break;
        p = slash + 1;
    }
    return 1;
}

static void resolve_game_path(const char *winpath, char *out, size_t out_cap) {
    if (!fs_resolve_host(winpath, out, out_cap, NULL, 0u, 0)) {
        if (out && out_cap > 0u) out[0] = '\0';
    }
}

static int win_is_image_path(const char *p) {
    if (!p) return 0;
    const char *dot = strrchr(p, '.');
    if (!dot) return 0;
    return strcasecmp(dot, ".dds") == 0 || strcasecmp(dot, ".tga") == 0 ||
           strcasecmp(dot, ".bmp") == 0 || strcasecmp(dot, ".png") == 0 ||
           strcasecmp(dot, ".jpg") == 0 || strcasecmp(dot, ".jpeg") == 0;
}

static int win_is_sound_path(const char *p) {
    if (!p) return 0;
    const char *dot = strrchr(p, '.');
    if (!dot) return 0;
    return strcasecmp(dot, ".wav") == 0 || strcasecmp(dot, ".ogg") == 0 ||
           strcasecmp(dot, ".mp3") == 0;
}

static void win_note_read_sound(const char *rel, const char *path) {
    const char *src = (rel && rel[0]) ? rel : path;
    if (!win_is_sound_path(src)) return;
    const char *base = src;
    for (const char *q = src; *q; q++) {
        if (*q == '/' || *q == '\\') base = q + 1;
    }
    snprintf(g_last_read_sound, sizeof(g_last_read_sound), "%s", base);
}

const char *tmnf_win32_last_read_sound(void) {
    return g_last_read_sound;
}

static void win_note_read_image(const char *rel, const char *path) {
    const char *src = (rel && rel[0]) ? rel : path;
    if (!win_is_image_path(src)) return;
    const char *base = src;
    for (const char *q = src; *q; q++) {
        if (*q == '/' || *q == '\\') base = q + 1;
    }
    snprintf(g_last_read_image, sizeof(g_last_read_image), "%s", base);
}

const char *tmnf_win32_last_read_image(void) {
    return g_last_read_image;
}

static uint32_t file_open_handle(const char *winpath, uint32_t access, uint32_t creation) {
    char path[1400], rel[768];
    int writable = (access & 0x40000000u) != 0u;
    int create_dirs = (writable && creation != 3u) ? 1 : 0;
    if (!fs_resolve_host(winpath, path, sizeof(path), rel, sizeof(rel), create_dirs)) {
        g_last_error = 3u;
        return 0xFFFFFFFFu;
    }
    struct stat st;
    int exists = (stat(path, &st) == 0);
    if (exists && S_ISDIR(st.st_mode)) { g_last_error = 5u; return 0xFFFFFFFFu; }
    int readonly = fs_path_readonly(rel, exists, exists && S_ISDIR(st.st_mode)) ? 1 : 0;
    if (writable && exists && creation == 1u) { g_last_error = 80u; return 0xFFFFFFFFu; }
    if (creation == 3u && !exists) { g_last_error = 2u; return 0xFFFFFFFFu; }
    if (creation == 5u && !exists) { g_last_error = 2u; return 0xFFFFFFFFu; }
    const char *mode = "rb";
    if (writable && !readonly) {
        if (creation == 2u || creation == 5u || creation == 1u) mode = "wb+";
        else if (creation == 4u) mode = exists ? "rb+" : "wb+";
        else mode = "rb+";
    }
    FILE *fp = fopen(path, mode);
    if (!fp && writable && !readonly && creation == 4u) fp = fopen(path, "wb+");
    if (!fp) {
        g_last_error = (creation == 3u || creation == 4u) ? (exists ? 5u : 2u) : 5u;
        return 0xFFFFFFFFu;
    }
    for (int i = 0; i < WIN32_MAX_FILES; i++) {
        if (!g_files[i]) {
            g_files[i] = fp;
            g_file_readonly[i] = readonly;
            /* 0.16.53: a file created or opened for writing can add a name to
             * its directory, so the cached case-insensitive directories are
             * no longer complete (the fs self-test created Config\... and
             * then opened it with different case). */
            if (writable || creation != 3u) fs_dir_cache_clear();
            if (!writable) win_note_read_image(rel, path);
            if (!writable) win_note_read_sound(rel, path);
            if (rel[0] && g_file_open_logs < 160) {
                g_file_open_logs++;
                log_append("file open: Game/%s (%s%s)\n", rel, mode, readonly ? ", read-only" : "");
            } else if (!rel[0] && g_file_open_logs < 160) {
                g_file_open_logs++;
                log_append("file open: %s (%s%s)\n", path, mode, readonly ? ", read-only" : "");
            }
            return 0x100u + (uint32_t)i;
        }
    }
    fclose(fp);
    g_last_error = 18u;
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
    if (h == 0xFFFFFFFFu) log_append("[diag] CreateFileA failed: \"%s\" err=%u access=0x%08X creation=%u\n",
                                     name, g_last_error, arg(c, 1), arg(c, 4));
    return win_ret(c, 7u, h);
}
static int win_create_file_w(CpuState *c) {
    char name[512]; guest_wstr(arg(c, 0), name, sizeof(name));
    uint32_t h = file_open_handle(name, arg(c, 1), arg(c, 4));
    if (h == 0xFFFFFFFFu) log_append("[diag] CreateFileW failed: \"%s\" err=%u access=0x%08X creation=%u\n",
                                     name, g_last_error, arg(c, 1), arg(c, 4));
    return win_ret(c, 7u, h);
}
static int win_read_file(CpuState *c) {
    uint32_t h = arg(c, 0);
    FILE *fp = file_for_handle(h);
    uint32_t buf = arg(c, 1), n = arg(c, 2), read_ptr = arg(c, 3);
    if (read_ptr) gw32(read_ptr, 0u);
    if (!fp) { g_last_error = 6u; return win_ret(c, 5u, 0u); }
    size_t got = 0u;
    if (n > 0u) {
        if (gw_valid(buf, n)) {
            got = fread(g_tmnf_guest_base + buf, 1u, n, fp);
        } else {
            uint8_t tmp[4096];
            while (got < n) {
                uint32_t remain = n - (uint32_t)got;
                uint32_t chunk = remain < sizeof(tmp) ? remain : (uint32_t)sizeof(tmp);
                size_t r = fread(tmp, 1u, chunk, fp);
                if (r > 0u && gw_valid(buf + (uint32_t)got, (uint32_t)r)) {
                    memcpy(g_tmnf_guest_base + buf + got, tmp, r);
                }
                got += r;
                if (r < chunk) break;
            }
        }
    }
    if (read_ptr) gw32(read_ptr, (uint32_t)got);
    g_heap_read_bytes += (uint64_t)got;
    if (ferror(fp)) { g_last_error = 5u; clearerr(fp); return win_ret(c, 5u, 0u); }
    return win_ret(c, 5u, 1u);
}
static int win_write_file(CpuState *c) {
    uint32_t h = arg(c, 0);
    FILE *fp = file_for_handle(h);
    uint32_t buf = arg(c, 1), n = arg(c, 2), wrote_ptr = arg(c, 3);
    if (wrote_ptr) gw32(wrote_ptr, 0u);
    if (!fp) { g_last_error = 6u; return win_ret(c, 5u, 0u); }
    uint32_t slot = h - 0x100u;
    if (slot < WIN32_MAX_FILES && g_file_readonly[slot]) {
        g_last_error = 5u;
        return win_ret(c, 5u, 0u);
    }
    if (n == 0u) return win_ret(c, 5u, 1u);
    size_t wrote = 0u;
    if (gw_valid(buf, n)) {
        wrote = fwrite(g_tmnf_guest_base + buf, 1u, n, fp);
    } else {
        uint8_t tmp[4096];
        while (wrote < n) {
            uint32_t remain = n - (uint32_t)wrote;
            uint32_t chunk = remain < sizeof(tmp) ? remain : (uint32_t)sizeof(tmp);
            for (uint32_t i = 0u; i < chunk; i++) tmp[i] = gr8(buf + (uint32_t)wrote + i);
            size_t w = fwrite(tmp, 1u, chunk, fp);
            wrote += w;
            if (w < chunk) break;
        }
    }
    if (wrote_ptr) gw32(wrote_ptr, (uint32_t)wrote);
    if (wrote != n) { g_last_error = 5u; return win_ret(c, 5u, 0u); }
    return win_ret(c, 5u, 1u);
}
static int win_set_file_pointer(CpuState *c) {
    uint32_t h = arg(c, 0);
    FILE *fp = file_for_handle(h);
    int32_t dist = (int32_t)arg(c, 1);
    uint32_t method = arg(c, 3);
    if (!fp) { g_last_error = 6u; return win_ret(c, 4u, 0xFFFFFFFFu); }
    int whence = SEEK_SET;
    if (method == 1u) whence = SEEK_CUR;
    else if (method == 2u) whence = SEEK_END;
    else if (method != 0u) { g_last_error = 87u; return win_ret(c, 4u, 0xFFFFFFFFu); }
    if (fseek(fp, dist, whence) != 0) { g_last_error = 25u; return win_ret(c, 4u, 0xFFFFFFFFu); }
    long pos = ftell(fp);
    if (pos < 0) { g_last_error = 25u; return win_ret(c, 4u, 0xFFFFFFFFu); }
    return win_ret(c, 4u, (uint32_t)pos);
}
static int win_get_file_size(CpuState *c) {
    uint32_t h = arg(c, 0);
    FILE *fp = file_for_handle(h); uint32_t high = arg(c, 1);
    if (!fp) { g_last_error = 6u; if (high) gw32(high, 0u); return win_ret(c, 2u, 0xFFFFFFFFu); }
    long cur = ftell(fp); fseek(fp, 0, SEEK_END); long end = ftell(fp); fseek(fp, cur, SEEK_SET);
    if (end < 0) end = 0;
    if (high) gw32(high, (uint32_t)((uint64_t)end >> 32));
    return win_ret(c, 2u, (uint32_t)end);
}
static int win_set_end_of_file(CpuState *c) {
    uint32_t h = arg(c, 0);
    FILE *fp = file_for_handle(h);
    if (!fp) { g_last_error = 6u; return win_ret(c, 1u, 0u); }
    uint32_t slot = h - 0x100u;
    if (slot < WIN32_MAX_FILES && g_file_readonly[slot]) { g_last_error = 5u; return win_ret(c, 1u, 0u); }
    fflush(fp);
    long pos = ftell(fp);
    if (pos < 0 || ftruncate(fileno(fp), (off_t)pos) != 0) { g_last_error = 5u; return win_ret(c, 1u, 0u); }
    return win_ret(c, 1u, 1u);
}
static int win_close_handle(CpuState *c) {
    uint32_t h = arg(c, 0);
    if (h < 0x100u) return win_ret(c, 1u, 1u);
    if (h >= 0x600u && h < 0x600u + (uint32_t)WIN32_MAX_MAPPINGS) {
        WinMapping *m = &g_mappings[h - 0x600u];
        if (m->data) {
            free(m->data);
            m->data = NULL;
            m->size = 0u;
            return win_ret(c, 1u, 1u);
        }
    }
    FILE *fp = file_for_handle(h);
    if (fp) {
        uint32_t i = h - 0x100u;
        fclose(fp);
        g_files[i] = NULL;
        g_file_readonly[i] = 0;
        return win_ret(c, 1u, 1u);
    }
    g_last_error = 6u;
    return win_ret(c, 1u, 0u);
}
static uint32_t fs_file_attributes(const char *winpath) {
    char path[1400], rel[768];
    if (!fs_resolve_host(winpath, path, sizeof(path), rel, sizeof(rel), 0)) return 0xFFFFFFFFu;
    struct stat st;
    if (stat(path, &st) != 0) { g_last_error = 2u; return 0xFFFFFFFFu; }
    uint32_t attr = S_ISDIR(st.st_mode) ? 0x10u : 0x80u;
    if (fs_path_readonly(rel, 1, S_ISDIR(st.st_mode))) attr |= 0x01u;
    return attr;
}
static int win_get_file_attributes_w(CpuState *c) {
    char name[512]; guest_wstr(arg(c, 0), name, sizeof(name));
    uint32_t attr = fs_file_attributes(name);
    uint32_t caller = gr32(c->gpr[REG_ESP]);
    /* 0.16.34: bounded: the skin scan calls this thousands of times and the
     * line plus its code dump filled the 1 MB startup log, which would push the
     * slow-frame and heap diagnostics out of the phone log. */
    if (g_gfattr_diag_logs < 200) {
        g_gfattr_diag_logs++;
        log_append("[diag] GetFileAttributesW \"%s\" -> 0x%08X err=%u caller=0x%08X\n", name, attr, g_last_error, caller);
        if (g_gfattr_diag_logs <= 24 && g_tmnf_guest_base && caller >= 16u &&
            (uint64_t)caller + 24u <= (uint64_t)g_tmnf_guest_size) {
            char b[160];
            int o = 0;
            static const char hx[] = "0123456789ABCDEF";
            for (int i = -16; i < 24; i++) {
                uint8_t v = g_tmnf_guest_base[caller + (uint32_t)i];
                b[o++] = hx[v >> 4]; b[o++] = hx[v & 15]; b[o++] = ' ';
            }
            b[o] = '\0';
            log_append("[diag] GFAttr caller code: %s\n", b);
        }
    }
    return win_ret(c, 1u, attr);
}
static int win_get_file_attributes_a(CpuState *c) {
    char name[512]; guest_cstr(arg(c, 0), name, sizeof(name));
    uint32_t attr = fs_file_attributes(name);
    if (g_gfattr_diag_logs < 200) {
        g_gfattr_diag_logs++;
        log_append("[diag] GetFileAttributesA \"%s\" -> 0x%08X err=%u\n", name, attr, g_last_error);
    }
    return win_ret(c, 1u, attr);
}
static int win_create_directory_w(CpuState *c) {
    char name[512]; guest_wstr(arg(c, 0), name, sizeof(name));
    char path[1400], rel[768];
    if (!fs_resolve_host(name, path, sizeof(path), rel, sizeof(rel), 1)) { g_last_error = 3u; return win_ret(c, 2u, 0u); }
    struct stat st;
    if (stat(path, &st) == 0) return win_ret(c, 2u, S_ISDIR(st.st_mode) ? 1u : 0u);
    if (mkdir(path, 0755) == 0) { fs_dir_cache_clear(); return win_ret(c, 2u, 1u); }
    g_last_error = (errno == EEXIST) ? 183u : 5u;
    return win_ret(c, 2u, 0u);
}
static int win_delete_file_w(CpuState *c) {
    char name[512]; guest_wstr(arg(c, 0), name, sizeof(name));
    char path[1400], rel[768];
    if (!fs_resolve_host(name, path, sizeof(path), rel, sizeof(rel), 0)) { g_last_error = 3u; return win_ret(c, 1u, 0u); }
    struct stat st;
    if (stat(path, &st) != 0) { g_last_error = 2u; return win_ret(c, 1u, 0u); }
    if (fs_path_readonly(rel, 1, S_ISDIR(st.st_mode))) { g_last_error = 5u; return win_ret(c, 1u, 0u); }
    if (remove(path) != 0) { g_last_error = 5u; return win_ret(c, 1u, 0u); }
    fs_dir_cache_clear();
    return win_ret(c, 1u, 1u);
}
static int win_delete_file_a(CpuState *c) {
    char name[512]; guest_cstr(arg(c, 0), name, sizeof(name));
    char path[1400], rel[768];
    if (!fs_resolve_host(name, path, sizeof(path), rel, sizeof(rel), 0)) { g_last_error = 3u; return win_ret(c, 1u, 0u); }
    struct stat st;
    if (stat(path, &st) != 0) { g_last_error = 2u; return win_ret(c, 1u, 0u); }
    if (fs_path_readonly(rel, 1, S_ISDIR(st.st_mode))) { g_last_error = 5u; return win_ret(c, 1u, 0u); }
    if (remove(path) != 0) { g_last_error = 5u; return win_ret(c, 1u, 0u); }
    fs_dir_cache_clear();
    return win_ret(c, 1u, 1u);
}
static int win_get_file_time(CpuState *c) {
    /* 0.16.31: the game's CSystemManagerFile::GetTimeWrite calls
     * GetFileTime(h, NULL, NULL, &filetime) for the checksum cache timestamp.
     * The old handler wrote 24 bytes at lpCreationTime only, so this call
     * left the last-write FILETIME uninitialized and the game kept recomputing
     * file props/checksums. Write each requested FILETIME from the file's mtime.
     * 0.16.32: read-only installed assets use the same fixed 2008-04-16
     * FILETIME as the browser port so the checksum cache stays valid even when
     * the game files were copied or extracted later. */
    uint32_t h = arg(c, 0);
    FILE *fp = file_for_handle(h);
    if (!fp) { g_last_error = 6u; return win_ret(c, 4u, 0u); }
    uint64_t ft = 0u;
    uint32_t slot = h - 0x100u;
    if (slot < WIN32_MAX_FILES && g_file_readonly[slot]) {
        ft = WIN32_ASSET_FILETIME;
    } else {
        struct stat st;
        if (fstat(fileno(fp), &st) != 0) {
            g_last_error = 5u;
            return win_ret(c, 4u, 0u);
        }
        ft = ((uint64_t)st.st_mtime + 11644473600ULL) * 10000000ULL;
    }
    for (int i = 1; i <= 3; i++) {
        uint32_t p = arg(c, (uint32_t)i);
        if (p) gw64(p, ft);
    }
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
    win_register_class_common(name, wndproc);
    log_append("USER32 RegisterClassW(\"%s\", wndProc=0x%08X)\n", name, wndproc);
    return win_ret(c, 1u, 0xC001u);
}
static int win_create_window(CpuState *c) {
    uint32_t cls = arg(c, 1), title = arg(c, 2);
    char clsname[128], t[512];
    if (cls > 0xFFFFu) guest_wstr(cls, clsname, sizeof(clsname)); else snprintf(clsname, sizeof(clsname), "#%u", cls);
    if (title > 0xFFFFu) guest_wstr(title, t, sizeof(t)); else if (title) snprintf(t, sizeof(t), "#%u", title); else t[0] = '\0';
    uint32_t hwnd = win_create_window_common(arg(c, 8), clsname, t, arg(c, 3),
                                             (int32_t)arg(c, 4), (int32_t)arg(c, 5),
                                             (int32_t)arg(c, 6), (int32_t)arg(c, 7), 0, 1);
    g_window_style = arg(c, 3);
    if (!g_main_title[0]) snprintf(g_main_title, sizeof(g_main_title), "%s", t);
    log_append("USER32 CreateWindowExW(\"%s\", \"%s\", style=0x%08X) -> hwnd=0x%08X\n",
               clsname, t, g_window_style, hwnd);
    return win_ret(c, 12u, hwnd);
}
static int win_get_window_rect(CpuState *c) {
    uint32_t p = arg(c, 1);
    if (p) { gw32(p, 0u); gw32(p + 4u, 0u); gw32(p + 8u, (uint32_t)WIN32_CLIENT_W); gw32(p + 12u, (uint32_t)WIN32_CLIENT_H); }
    return win_ret(c, 2u, 1u);
}
static int win_get_client_rect(CpuState *c) {
    uint32_t p = arg(c, 1);
    if (p) { gw32(p, 0u); gw32(p + 4u, 0u); gw32(p + 8u, (uint32_t)WIN32_CLIENT_W); gw32(p + 12u, (uint32_t)WIN32_CLIENT_H); }
    return win_ret(c, 2u, 1u);
}
static int win_peek_message_w(CpuState *c) {
    return win_ret(c, 5u, 0u);
}
static int win_post_quit(CpuState *c) {
    uint32_t esp = c->gpr[REG_ESP];
    uint32_t caller = gr32(esp);
    log_append("[diag] PostQuitMessage from eip=0x%08X esp=0x%08X stack=%08X %08X %08X %08X %08X %08X %08X %08X\n",
               caller, esp, gr32(esp), gr32(esp + 4u), gr32(esp + 8u), gr32(esp + 12u),
               gr32(esp + 16u), gr32(esp + 20u), gr32(esp + 24u), gr32(esp + 28u));
    if (g_tmnf_guest_base && caller >= 16u && (uint64_t)caller + 8u < (uint64_t)g_tmnf_guest_size) {
        char b[80];
        int o = 0;
        static const char hx[] = "0123456789ABCDEF";
        for (int i = -16; i < 8; i++) {
            uint8_t v = g_tmnf_guest_base[caller + (uint32_t)i];
            b[o++] = hx[v >> 4]; b[o++] = hx[v & 15]; b[o++] = ' ';
        }
        b[o] = '\0';
        log_append("[diag] caller code -16..+8: %s\n", b);
    }
    tmnf_win32_log_summary();
    g_quit_posted = 1;
    g_quit_delivered = 0;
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
    uint32_t r = idx == 0u ? (uint32_t)WIN32_CLIENT_W : (idx == 1u ? (uint32_t)WIN32_CLIENT_H : 0u);
    return win_ret(c, 1u, r);
}

static int win_direct3d_create9(CpuState *c) {
    uint32_t sdk = arg(c, 0);
    uint32_t obj = tmnf_d3d9_direct3d_create9(sdk);
    log_append("d3d9.dll!Direct3DCreate9(sdk=0x%08X) -> object 0x%08X\n", sdk, obj);
    return win_ret(c, 1u, obj);
}

/* ---- d3dx9_30.dll (April 2006 SDK): D3DXCheckVersion and shader profiles --
 * D3DXCheckVersion had hit the guessed nargs=4 stub and corrupted the stack
 * (0.15.1 stop at eip 0x00414116). Both are stdcall and pop exact args. */
static int win_d3dx_check_version(CpuState *c) {
    uint32_t d3d_ver = arg(c, 0), d3dx_ver = arg(c, 1);
    /* D3D_SDK_VERSION 32 (0x20) and D3DX_SDK_VERSION 30 for d3dx9_30.dll. */
    int match = (d3d_ver == 32u && d3dx_ver == 30u);
    uint32_t hr = match ? 0u : 0x80004005u; /* S_OK, else E_FAIL */
    log_append("d3dx9_30.dll!D3DXCheckVersion(d3d=%u, d3dx=%u) -> %s 0x%08X\n",
               d3d_ver, d3dx_ver, match ? "S_OK" : "E_FAIL", hr);
    return win_ret(c, 2u, hr);
}
static int win_d3dx_shader_profile(CpuState *c, const char *profile) {
    uint32_t dev = arg(c, 0);
    uint32_t bytes = (uint32_t)strlen(profile) + 1u;
    uint32_t ptr = heap_alloc_size(bytes, 1);
    if (ptr) guest_write_cstr(ptr, profile, bytes);
    log_append("d3dx9_30.dll!%s(device=0x%08X) -> \"%s\" (0x%08X)\n",
               profile[0] == 'v' ? "D3DXGetVertexShaderProfile" : "D3DXGetPixelShaderProfile",
               dev, profile, ptr);
    return win_ret(c, 1u, ptr);
}
static int win_d3dx_vertex_shader_profile(CpuState *c) {
    /* The device caps report VertexShaderVersion 0xFFFE0200 (vs_2_0). */
    return win_d3dx_shader_profile(c, "vs_2_0");
}
static int win_d3dx_pixel_shader_profile(CpuState *c) {
    /* The device caps report PixelShaderVersion 0xFFFF0200 (ps_2_0). */
    return win_d3dx_shader_profile(c, "ps_2_0");
}
/* D3DXGetDriverLevel (0.15.5): 1 arg (device), returns the driver level.
 * 900 (0x384) is the Direct3D 9 level; 1000 is the Direct3D 10 level. The
 * game hit the guessed 4-arg stub (stop=4 eip=0x06DB0607) because this
 * export has no @N suffix to carry its arg count. */
static int win_d3dx_get_driver_level(CpuState *c) {
    uint32_t dev = arg(c, 0);
    uint32_t level = 900u;
    log_append("d3dx9_30.dll!D3DXGetDriverLevel(device=0x%08X) -> %u (0x%X)\n",
               dev, level, level);
    return win_ret(c, 1u, level);
}
/* D3DXAssembleShader (0.15.6): 7 stdcall args (pSrcData, SrcDataLen,
 * pDefines, pInclude, Flags, ppShader, ppErrorMsgs). The 0.15.5 log stopped
 * here with 382 bytes of shader text; the bytecode goes into a D3DX buffer
 * whose pointer is returned at *ppShader. */
static int win_d3dx_assemble_shader(CpuState *c) {
    uint32_t src_ptr = arg(c, 0), src_len = arg(c, 1);
    uint32_t flags = arg(c, 4);
    uint32_t pp_shader = arg(c, 5), pp_errors = arg(c, 6);
    if (pp_shader) gw32(pp_shader, 0u);
    if (pp_errors) gw32(pp_errors, 0u);
    char src[8192];
    uint32_t want = src_len;
    if (want > (uint32_t)sizeof(src) - 1u) want = (uint32_t)sizeof(src) - 1u;
    uint32_t n = 0u;
    for (; n < want; n++) src[n] = (char)gr8(src_ptr + n);
    src[n] = '\0';
    log_append("d3dx9_30.dll!D3DXAssembleShader(src=0x%08X, len=%u, flags=0x%X, ppShader=0x%08X, ppErrorMsgs=0x%08X)\n",
               src_ptr, src_len, flags, pp_shader, pp_errors);
    if (n > 0u) log_append("d3dx9_30.dll shader source (%u bytes):\n%.*s\n", n, (int)n, src);
    uint32_t tokens[2048];
    uint32_t count = 0u;
    char elog[512];
    elog[0] = '\0';
    int ok = tmnf_d3dx_assemble_shader(src, n, tokens, 2048u, &count, elog, sizeof(elog));
    if (ok && count > 0u) {
        uint32_t buf = tmnf_d3d9_d3dx_create_buffer(tokens, count * 4u);
        if (buf) {
            if (pp_shader) gw32(pp_shader, buf);
            log_append("d3dx9_30.dll!D3DXAssembleShader -> S_OK, %u tokens, %u bytes, version=0x%08X, buffer 0x%08X, first=0x%08X\n",
                       count, count * 4u, tokens[0], buf, tokens[0]);
            return win_ret(c, 7u, 0u);
        }
        log_append("d3dx9_30.dll!D3DXAssembleShader -> E_OUTOFMEMORY (no D3DX buffer)\n");
        return win_ret(c, 7u, 0x8007000Eu);
    }
    log_append("d3dx9_30.dll!D3DXAssembleShader -> D3DERR_INVALIDCALL: %s\n",
               elog[0] ? elog : "assemble failed");
    if (pp_errors) {
        char ebuf[640];
        int el = snprintf(ebuf, sizeof(ebuf), "%s\n", elog[0] ? elog : "shader assemble error");
        if (el < 1) el = 1;
        uint32_t err_obj = tmnf_d3d9_d3dx_create_buffer(ebuf, (uint32_t)el + 1u);
        if (err_obj) gw32(pp_errors, err_obj);
    }
    return win_ret(c, 7u, 0x8876086Cu);
}

static int win_d3dx_generic(CpuState *c, const char *name, uint32_t nargs);

/* 0.16.1: D3DXCompileShader prints the full shader source (the game passes
 * HLSL and ps_1_1 assembly here) before the result line from the dispatcher,
 * so the exported startup log shows what was compiled and why it failed. */
static int win_d3dx_compile_shader(CpuState *c) {
    uint32_t src_ptr = arg(c, 0), src_len = arg(c, 1);
    uint32_t cap = src_len;
    if (cap > 65535u) cap = 65535u;
    char *src = (char *)malloc((size_t)cap + 1u);
    if (src) {
        uint32_t n = 0u;
        for (; n < cap; n++) src[n] = (char)gr8(src_ptr + n);
        src[n] = '\0';
        uint32_t hash = 2166136261u;
        for (uint32_t i = 0u; i < n; i++) {
            hash ^= (uint8_t)src[i];
            hash *= 16777619u;
        }
        hash ^= src_len;
        int seen = 0;
        for (int i = 0; i < g_d3dx_src_seen_count; i++) {
            if (g_d3dx_src_seen[i] == hash) { seen = 1; break; }
        }
        if (!seen) {
            if (g_d3dx_src_seen_count < WIN32_D3DX_SRC_SEEN)
                g_d3dx_src_seen[g_d3dx_src_seen_count++] = hash;
            /* 0.16.16: cap the printed source so the exported log stays small
             * enough to read; the start of the shader holds the constant
             * declarations and entry point. */
            if (n > 4096u) {
                src[4096] = '\0';
                log_append("d3dx9_30.dll!D3DXCompileShader source (%u bytes, first 4096):\n%s\n", src_len, src);
            } else {
                log_append("d3dx9_30.dll!D3DXCompileShader source (%u bytes):\n%s\n", src_len, src);
            }
        }
        free(src);
    } else {
        log_append("d3dx9_30.dll!D3DXCompileShader source (%u bytes): (out of memory)\n", src_len);
    }
    return win_d3dx_generic(c, "D3DXCompileShader", 10u);
}

/* 0.15.8 follow-up: real D3DX handlers. Argument marshalling stays here; the
 * work is in TMNFD3DX.c (shader introspection, matrix math, image load/save,
 * texture and surface helpers). Every call logs the call and its result. */
static int win_ret_float(CpuState *c, uint32_t nargs, float v) {
    int r = win_ret(c, nargs, 0u);
    c->fpu_top = (c->fpu_top - 1u) & 7u;
    c->fpu_st[c->fpu_top] = (double)v;
    return r;
}
static int win_d3dx_generic(CpuState *c, const char *name, uint32_t nargs) {
    uint32_t args[16];
    memset(args, 0, sizeof(args));
    for (uint32_t i = 0u; i < nargs && i < 16u; i++) args[i] = arg(c, (int)i);
    /* 0.16.44: D3DXMatrixTranslation is called dozens of times per rendered
     * frame (the 0.16.43 level log was ~90% these lines). Formatting and
     * appending one line per call both flooded the log and cost CPU in the
     * frame loop, so only the first few calls of a run are logged. */
    int quiet = 0;
    if (strcmp(name, "D3DXMatrixTranslation") == 0) {
        static int translation_logs = 0;
        if (translation_logs >= 4) quiet = 1;
        else translation_logs++;
    }
    char logbuf[1024];
    logbuf[0] = '\0';
    char *logp = quiet ? NULL : logbuf;
    size_t logcap = quiet ? 0u : sizeof(logbuf);
    uint32_t r = tmnf_d3dx_guest_dispatch(name, args, (int)nargs, c->gpr[REG_ESP],
                                          logp, logcap);
    if (!quiet && logbuf[0]) log_append("d3dx9_30.dll!%s\n", logbuf);
    if (tmnf_d3dx_guest_returns_float(name)) {
        float fv;
        memcpy(&fv, &r, 4u);
        return win_ret_float(c, nargs, fv);
    }
    return win_ret(c, nargs, r);
}
#define DX_IMPL_FN(name, nargs) \
    static int win_d3dx_real_##name(CpuState *c) { return win_d3dx_generic(c, #name, nargs); }
DX_IMPL_FN(D3DXGetShaderInputSemantics, 3)
DX_IMPL_FN(D3DXGetShaderOutputSemantics, 3)
DX_IMPL_FN(D3DXGetShaderSamplers, 3)
DX_IMPL_FN(D3DXGetShaderConstantTable, 2)
DX_IMPL_FN(D3DXGetShaderConstantTableEx, 3)
DX_IMPL_FN(D3DXGetShaderSize, 1)
DX_IMPL_FN(D3DXGetShaderVersion, 1)
DX_IMPL_FN(D3DXFindShaderComment, 4)
DX_IMPL_FN(D3DXDeclaratorFromFVF, 2)
DX_IMPL_FN(D3DXFVFFromDeclarator, 2)
DX_IMPL_FN(D3DXGetDeclLength, 1)
DX_IMPL_FN(D3DXGetDeclVertexSize, 2)
DX_IMPL_FN(D3DXGetFVFVertexSize, 1)
DX_IMPL_FN(D3DXOptimizeFaces, 5)
DX_IMPL_FN(D3DXOptimizeVertices, 5)
DX_IMPL_FN(D3DXMatrixIdentity, 1)
DX_IMPL_FN(D3DXMatrixMultiply, 3)
DX_IMPL_FN(D3DXMatrixMultiplyTranspose, 3)
DX_IMPL_FN(D3DXMatrixScaling, 4)
DX_IMPL_FN(D3DXMatrixRotationX, 2)
DX_IMPL_FN(D3DXMatrixRotationY, 2)
DX_IMPL_FN(D3DXMatrixRotationZ, 2)
DX_IMPL_FN(D3DXMatrixPerspectiveFovLH, 5)
DX_IMPL_FN(D3DXMatrixOrthoLH, 5)
DX_IMPL_FN(D3DXMatrixDeterminant, 1)
DX_IMPL_FN(D3DXMatrixTranspose, 2)
DX_IMPL_FN(D3DXMatrixInverse, 3)
DX_IMPL_FN(D3DXMatrixTranslation, 4)
DX_IMPL_FN(D3DXPlaneTransform, 3)
DX_IMPL_FN(D3DXVec2Length, 1)
DX_IMPL_FN(D3DXVec2Dot, 2)
DX_IMPL_FN(D3DXVec2Normalize, 2)
DX_IMPL_FN(D3DXVec2Add, 3)
DX_IMPL_FN(D3DXVec2Subtract, 3)
DX_IMPL_FN(D3DXVec2Scale, 3)
DX_IMPL_FN(D3DXVec2Lerp, 4)
DX_IMPL_FN(D3DXVec2Minimize, 3)
DX_IMPL_FN(D3DXVec2Maximize, 3)
DX_IMPL_FN(D3DXVec3Length, 1)
DX_IMPL_FN(D3DXVec3Dot, 2)
DX_IMPL_FN(D3DXVec3Cross, 3)
DX_IMPL_FN(D3DXVec3Normalize, 2)
DX_IMPL_FN(D3DXVec3Add, 3)
DX_IMPL_FN(D3DXVec3Subtract, 3)
DX_IMPL_FN(D3DXVec3Scale, 3)
DX_IMPL_FN(D3DXVec3Lerp, 4)
DX_IMPL_FN(D3DXVec3Minimize, 3)
DX_IMPL_FN(D3DXVec3Maximize, 3)
DX_IMPL_FN(D3DXVec3TransformCoord, 3)
DX_IMPL_FN(D3DXVec3TransformNormal, 3)
DX_IMPL_FN(D3DXVec3Transform, 3)
DX_IMPL_FN(D3DXVec4Length, 1)
DX_IMPL_FN(D3DXVec4Dot, 2)
DX_IMPL_FN(D3DXVec4Normalize, 2)
DX_IMPL_FN(D3DXVec4Add, 3)
DX_IMPL_FN(D3DXVec4Subtract, 3)
DX_IMPL_FN(D3DXVec4Scale, 3)
DX_IMPL_FN(D3DXVec4Lerp, 4)
DX_IMPL_FN(D3DXVec4Minimize, 3)
DX_IMPL_FN(D3DXVec4Maximize, 3)
DX_IMPL_FN(D3DXVec4Transform, 3)
DX_IMPL_FN(D3DXCreateBuffer, 2)
DX_IMPL_FN(D3DXCreateTexture, 8)
DX_IMPL_FN(D3DXCreateCubeTexture, 7)
DX_IMPL_FN(D3DXCreateVolumeTexture, 9)
DX_IMPL_FN(D3DXCreateMesh, 6)
DX_IMPL_FN(D3DXCreateMeshFVF, 6)
DX_IMPL_FN(D3DXCreateEffectPool, 1)
DX_IMPL_FN(D3DXGetImageInfoFromFileInMemory, 3)
DX_IMPL_FN(D3DXGetImageInfoFromFileA, 2)
DX_IMPL_FN(D3DXGetImageInfoFromFileW, 2)
DX_IMPL_FN(D3DXCreateTextureFromFileInMemory, 4)
DX_IMPL_FN(D3DXCreateTextureFromFileInMemoryEx, 15)
DX_IMPL_FN(D3DXCreateTextureFromFileA, 3)
DX_IMPL_FN(D3DXCreateTextureFromFileW, 3)
DX_IMPL_FN(D3DXCreateTextureFromFileExA, 14)
DX_IMPL_FN(D3DXCreateTextureFromFileExW, 14)
DX_IMPL_FN(D3DXLoadSurfaceFromMemory, 10)
DX_IMPL_FN(D3DXLoadSurfaceFromFileInMemory, 9)
DX_IMPL_FN(D3DXLoadSurfaceFromFileA, 8)
DX_IMPL_FN(D3DXLoadSurfaceFromFileW, 8)
DX_IMPL_FN(D3DXLoadSurfaceFromSurface, 8)
DX_IMPL_FN(D3DXSaveSurfaceToFileInMemory, 5)
DX_IMPL_FN(D3DXSaveSurfaceToFileA, 5)
DX_IMPL_FN(D3DXSaveSurfaceToFileW, 5)
DX_IMPL_FN(D3DXSaveTextureToFileInMemory, 4)
DX_IMPL_FN(D3DXSaveTextureToFileA, 4)
DX_IMPL_FN(D3DXSaveTextureToFileW, 4)
DX_IMPL_FN(D3DXFilterTexture, 4)

int tmnf_d3dx_read_file_path(const char *winpath, uint8_t **data, uint32_t *size) {
    if (!winpath || !data || !size) return 0;
    char host[1400];
    resolve_game_path(winpath, host, sizeof(host));
    if (!host[0]) return 0;
    FILE *fp = fopen(host, "rb");
    if (!fp) return 0;
    if (fseek(fp, 0, SEEK_END) != 0) { fclose(fp); return 0; }
    long len = ftell(fp);
    if (len < 0 || len > 64L * 1024L * 1024L) { fclose(fp); return 0; }
    if (fseek(fp, 0, SEEK_SET) != 0) { fclose(fp); return 0; }
    uint8_t *buf = (uint8_t *)malloc((size_t)len + 1u);
    if (!buf) { fclose(fp); return 0; }
    size_t got = fread(buf, 1u, (size_t)len, fp);
    fclose(fp);
    *data = buf;
    *size = (uint32_t)got;
    return 1;
}

int tmnf_d3dx_write_file_path(const char *winpath, const uint8_t *data, uint32_t size) {
    if (!winpath || !data) return 0;
    char host[1400];
    resolve_game_path(winpath, host, sizeof(host));
    if (!host[0]) return 0;
    FILE *fp = fopen(host, "wb");
    if (!fp) return 0;
    size_t wrote = fwrite(data, 1u, size, fp);
    fclose(fp);
    return wrote == size ? 1 : 0;
}

/* ---- WebAssembly-port compatibility layer --------------------------------- */

static int is_cdecl_dll(const char *dll) {
    return dll && strcasecmp(dll, "OpenAL32.dll") == 0;
}

static int is_cdecl_name(const char *dll, const char *name) {
    if (is_cdecl_dll(dll)) return 1;
    if (name && (strcasecmp(name, "wsprintfA") == 0 || strcasecmp(name, "wsprintfW") == 0 ||
                 strcasecmp(name, "wvsprintfA") == 0 || strcasecmp(name, "wvsprintfW") == 0)) return 1;
    return 0;
}

static int win_ret_cdecl(CpuState *c, uint32_t eax) {
    uint32_t esp = c->gpr[REG_ESP];
    uint32_t ret = gr32(esp);
    c->gpr[REG_EAX] = eax;
    c->gpr[REG_ESP] = esp + 4u;
    c->eip = ret;
    return 1;
}

static uint64_t filetime_from_time(time_t t) {
    return ((uint64_t)t + 11644473600ULL) * 10000000ULL;
}

static uint32_t guest_wstr_len(uint32_t addr) {
    uint32_t n = 0u;
    while (n < 65536u && gr16(addr + n * 2u) != 0u) n++;
    return n;
}

static int win_encode_pointer(CpuState *c) {
    uint32_t v = arg(c, 0);
    return win_ret(c, 1u, v ^ g_pointer_cookie);
}
static int win_decode_pointer(CpuState *c) {
    uint32_t v = arg(c, 0);
    return win_ret(c, 1u, v ^ g_pointer_cookie);
}

static uint16_t char_type_bits(uint16_t ch) {
    if (ch >= 0x41u && ch <= 0x5Au) return 0x0101u;
    if (ch >= 0x61u && ch <= 0x7Au) return 0x0102u;
    if (ch >= 0x30u && ch <= 0x39u) return 0x0004u;
    if (ch == 0x20u || ch == 0x09u || ch == 0x0Au || ch == 0x0Du) return 0x0008u;
    if (ch < 0x20u || ch == 0x7Fu) return 0x0020u;
    return 0x0010u;
}

static int win_get_string_type_w(CpuState *c) {
    uint32_t src = arg(c, 1), out = arg(c, 3);
    int32_t cnt = (int32_t)arg(c, 2);
    uint32_t len;
    if (cnt == -1) len = guest_wstr_len(src) + 1u;
    else if (cnt < 0) return win_ret(c, 4u, 0u);
    else len = (uint32_t)cnt;
    for (uint32_t i = 0u; i < len && i < 65536u; i++) {
        gw16(out + i * 2u, char_type_bits(gr16(src + i * 2u)));
    }
    return win_ret(c, 4u, 1u);
}

static int win_get_string_type_a(CpuState *c) {
    uint32_t src = arg(c, 2), out = arg(c, 4);
    int32_t cnt = (int32_t)arg(c, 3);
    uint32_t len;
    if (cnt == -1) {
        len = 0u;
        while (len < 4096u && gr8(src + len) != 0u) len++;
        len++;
    } else if (cnt < 0) return win_ret(c, 5u, 0u);
    else len = (uint32_t)cnt;
    for (uint32_t i = 0u; i < len && i < 65536u; i++) {
        gw16(out + i * 2u, char_type_bits(gr8(src + i)));
    }
    return win_ret(c, 5u, 1u);
}

static int win_lcmap_string_a(CpuState *c) {
    uint32_t flags = arg(c, 1), src = arg(c, 2), dst = arg(c, 4);
    int32_t cch_src = (int32_t)arg(c, 3), cch_dst = (int32_t)arg(c, 5);
    char buf[512];
    size_t len = 0u;
    if (cch_src == -1) {
        while (len + 1u < sizeof(buf) && gr8(src + (uint32_t)len) != 0u) {
            buf[len] = (char)gr8(src + (uint32_t)len);
            len++;
        }
        buf[len++] = '\0';
    } else {
        len = (size_t)cch_src < sizeof(buf) ? (size_t)cch_src : sizeof(buf) - 1u;
        for (size_t i = 0u; i < len; i++) buf[i] = (char)gr8(src + (uint32_t)i);
    }
    if ((flags & 0x100u) != 0u) for (size_t i = 0u; i < len; i++) buf[i] = (char)tolower((unsigned char)buf[i]);
    if ((flags & 0x200u) != 0u) for (size_t i = 0u; i < len; i++) buf[i] = (char)toupper((unsigned char)buf[i]);
    if (cch_dst == 0) return win_ret(c, 6u, (uint32_t)len);
    uint32_t n = (uint32_t)len < (uint32_t)cch_dst ? (uint32_t)len : (uint32_t)cch_dst;
    for (uint32_t i = 0u; i < n; i++) gw8(dst + i, (uint8_t)buf[i]);
    return win_ret(c, 6u, n);
}

static int win_lcmap_string_w(CpuState *c) {
    uint32_t flags = arg(c, 1), src = arg(c, 2), dst = arg(c, 4);
    int32_t cch_src = (int32_t)arg(c, 3), cch_dst = (int32_t)arg(c, 5);
    uint16_t buf[512];
    size_t len = 0u;
    if (cch_src == -1) {
        while (len + 1u < sizeof(buf) / sizeof(buf[0])) {
            buf[len] = gr16(src + (uint32_t)len * 2u);
            if (buf[len] == 0u) break;
            len++;
        }
        buf[len++] = 0u;
    } else {
        len = (size_t)cch_src < sizeof(buf) / sizeof(buf[0]) ? (size_t)cch_src : sizeof(buf) / sizeof(buf[0]) - 1u;
        for (size_t i = 0u; i < len; i++) buf[i] = gr16(src + (uint32_t)i * 2u);
    }
    for (size_t i = 0u; i < len; i++) {
        if ((flags & 0x100u) != 0u && buf[i] >= 'A' && buf[i] <= 'Z') buf[i] = (uint16_t)(buf[i] + 32u);
        if ((flags & 0x200u) != 0u && buf[i] >= 'a' && buf[i] <= 'z') buf[i] = (uint16_t)(buf[i] - 32u);
    }
    if (cch_dst == 0) return win_ret(c, 6u, (uint32_t)len);
    uint32_t n = (uint32_t)len < (uint32_t)cch_dst ? (uint32_t)len : (uint32_t)cch_dst;
    for (uint32_t i = 0u; i < n; i++) gw16(dst + i * 2u, buf[i]);
    return win_ret(c, 6u, n);
}

static int win_compare_string_w(CpuState *c) {
    uint32_t flags = arg(c, 1), a_ptr = arg(c, 2), b_ptr = arg(c, 4);
    int32_t a_len = (int32_t)arg(c, 3), b_len = (int32_t)arg(c, 5);
    char a[512], b[512];
    if (a_len == -1) guest_wstr(a_ptr, a, sizeof(a));
    else { size_t n = (size_t)a_len < sizeof(a) - 1u ? (size_t)a_len : sizeof(a) - 1u; for (size_t i = 0u; i < n; i++) a[i] = (char)(gr16(a_ptr + (uint32_t)i * 2u) & 0xFFu); a[n] = 0; }
    if (b_len == -1) guest_wstr(b_ptr, b, sizeof(b));
    else { size_t n = (size_t)b_len < sizeof(b) - 1u ? (size_t)b_len : sizeof(b) - 1u; for (size_t i = 0u; i < n; i++) b[i] = (char)(gr16(b_ptr + (uint32_t)i * 2u) & 0xFFu); b[n] = 0; }
    int r = (flags & 1u) ? strcasecmp(a, b) : strcmp(a, b);
    return win_ret(c, 6u, r < 0 ? 1u : (r > 0 ? 3u : 2u));
}

static int win_compare_string_a(CpuState *c) {
    uint32_t flags = arg(c, 1), a_ptr = arg(c, 2), b_ptr = arg(c, 4);
    int32_t a_len = (int32_t)arg(c, 3), b_len = (int32_t)arg(c, 5);
    char a[512], b[512];
    if (a_len == -1) guest_cstr(a_ptr, a, sizeof(a));
    else { size_t n = (size_t)a_len < sizeof(a) - 1u ? (size_t)a_len : sizeof(a) - 1u; for (size_t i = 0u; i < n; i++) a[i] = (char)gr8(a_ptr + (uint32_t)i); a[n] = 0; }
    if (b_len == -1) guest_cstr(b_ptr, b, sizeof(b));
    else { size_t n = (size_t)b_len < sizeof(b) - 1u ? (size_t)b_len : sizeof(b) - 1u; for (size_t i = 0u; i < n; i++) b[i] = (char)gr8(b_ptr + (uint32_t)i); b[n] = 0; }
    int r = (flags & 1u) ? strcasecmp(a, b) : strcmp(a, b);
    return win_ret(c, 6u, r < 0 ? 1u : (r > 0 ? 3u : 2u));
}

static int win_lstrlen_a(CpuState *c) {
    char s[4096]; guest_cstr(arg(c, 0), s, sizeof(s));
    return win_ret(c, 1u, (uint32_t)strlen(s));
}
static int win_lstrlen_w(CpuState *c) {
    return win_ret(c, 1u, guest_wstr_len(arg(c, 0)));
}
static int win_lstrcmp_a(CpuState *c) {
    char a[1024], b[1024]; guest_cstr(arg(c, 0), a, sizeof(a)); guest_cstr(arg(c, 1), b, sizeof(b));
    int r = strcmp(a, b);
    return win_ret(c, 2u, (uint32_t)(r < 0 ? -1 : (r > 0 ? 1 : 0)));
}
static int win_lstrcmpi_w(CpuState *c) {
    char a[1024], b[1024]; guest_wstr(arg(c, 0), a, sizeof(a)); guest_wstr(arg(c, 1), b, sizeof(b));
    int r = strcasecmp(a, b);
    return win_ret(c, 2u, (uint32_t)(r < 0 ? -1 : (r > 0 ? 1 : 0)));
}
static int win_lstrcpy_a(CpuState *c) {
    uint32_t dst = arg(c, 0); char s[4096]; guest_cstr(arg(c, 1), s, sizeof(s));
    guest_write_cstr(dst, s, 4096u);
    return win_ret(c, 2u, dst);
}
static int win_lstrcpy_w(CpuState *c) {
    uint32_t dst = arg(c, 0); char s[2048]; guest_wstr(arg(c, 1), s, sizeof(s));
    guest_write_wstr(dst, s, 2048u);
    return win_ret(c, 2u, dst);
}
static int win_lstrcpyn_w(CpuState *c) {
    uint32_t dst = arg(c, 0), cap = arg(c, 2); char s[2048]; guest_wstr(arg(c, 1), s, sizeof(s));
    if (cap > 0u) guest_write_wstr(dst, s, cap);
    return win_ret(c, 3u, dst);
}
static int win_lstrcat_a(CpuState *c) {
    char a[2048], b[2048]; guest_cstr(arg(c, 0), a, sizeof(a)); guest_cstr(arg(c, 1), b, sizeof(b));
    size_t la = strlen(a); if (la + strlen(b) + 1u < sizeof(a)) strcat(a, b);
    guest_write_cstr(arg(c, 0), a, 2048u);
    return win_ret(c, 2u, arg(c, 0));
}
static int win_lstrcat_w(CpuState *c) {
    char a[2048], b[2048]; guest_wstr(arg(c, 0), a, sizeof(a)); guest_wstr(arg(c, 1), b, sizeof(b));
    size_t la = strlen(a); if (la + strlen(b) + 1u < sizeof(a)) strcat(a, b);
    guest_write_wstr(arg(c, 0), a, 2048u);
    return win_ret(c, 2u, arg(c, 0));
}

static void write_win32_file_attributes(uint32_t p, const struct stat *st, int ok, int readonly) {
    if (!gw_valid(p, 36u)) return;
    memset(g_tmnf_guest_base + p, 0, 36u);
    if (!ok) return;
    uint32_t attr = S_ISDIR(st->st_mode) ? 0x10u : 0x80u;
    if (readonly) attr |= 0x01u;
    gw32(p + 0u, attr);
    uint64_t ft = readonly ? WIN32_ASSET_FILETIME : filetime_from_time(st->st_mtime);
    gw64(p + 4u, ft); gw64(p + 12u, ft); gw64(p + 20u, ft);
    gw32(p + 28u, (uint32_t)((uint64_t)st->st_size >> 32));
    gw32(p + 32u, (uint32_t)st->st_size);
}

static int win_file_attributes_ex(CpuState *c, int wide) {
    char name[512];
    if (wide) guest_wstr(arg(c, 0), name, sizeof(name));
    else guest_cstr(arg(c, 0), name, sizeof(name));
    char path[1400], rel[768];
    struct stat st;
    int ok = fs_resolve_host(name, path, sizeof(path), rel, sizeof(rel), 0);
    if (ok) ok = (stat(path, &st) == 0);
    int readonly = (ok && fs_path_readonly(rel, 1, S_ISDIR(st.st_mode))) ? 1 : 0;
    write_win32_file_attributes(arg(c, 2), &st, ok, readonly);
    if (!ok) g_last_error = 2u;
    return win_ret(c, 3u, ok ? 1u : 0u);
}
static int win_get_file_attributes_ex_w(CpuState *c) { return win_file_attributes_ex(c, 1); }
static int win_get_file_attributes_ex_a(CpuState *c) { return win_file_attributes_ex(c, 0); }

static int wildcard_ci(const char *pat, const char *name) {
    /* 0.16.30: Windows FindFirstFileW matches a trailing ".*" against a name
     * without a dot too, so "*.*" matches dotless directories such as
     * Skins\Avatars\Flags. The game browses Skins\Avatars with s_WildcardAny
     * ("*.*") to find the avatars; without this the Flags folder was skipped,
     * ScanDiskForAvatars installed no avatars and CGameAvatar::GetName ran on
     * the null avatar at 0x005D8060. */
    size_t pat_len = strlen(pat);
    if (name && strchr(name, '.') == NULL && pat_len >= 2u &&
        pat[pat_len - 2u] == '.' && pat[pat_len - 1u] == '*' && pat_len <= 259u) {
        char base[260];
        memcpy(base, pat, pat_len - 2u);
        base[pat_len - 2u] = '\0';
        if (wildcard_ci(base, name)) return 1;
    }
    while (*pat) {
        if (*pat == '*') {
            while (*pat == '*') pat++;
            if (!*pat) return 1;
            for (; *name; name++) if (wildcard_ci(pat, name)) return 1;
            return 0;
        }
        if (*pat == '?') { if (!*name) return 0; pat++; name++; continue; }
        if (tolower((unsigned char)*pat) != tolower((unsigned char)*name)) return 0;
        pat++; name++;
    }
    return *name == '\0';
}

static int read_find_entry(WinFind *f, char *name_out, size_t name_cap,
                           int *is_dir, uint64_t *size, uint64_t *filetime) {
    if (!f || !f->dir) return 0;
    struct dirent *de;
    while ((de = readdir(f->dir)) != NULL) {
        if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) continue;
        if (!wildcard_ci(f->pattern, de->d_name)) continue;
        char full[1400];
        snprintf(full, sizeof(full), "%s/%s", f->dirpath, de->d_name);
        struct stat st;
        if (stat(full, &st) != 0) continue;
        snprintf(name_out, name_cap, "%s", de->d_name);
        *is_dir = S_ISDIR(st.st_mode) ? 1 : 0;
        *size = (uint64_t)st.st_size;
        char rel[1024];
        if (f->relpath[0]) snprintf(rel, sizeof(rel), "%s/%s", f->relpath, de->d_name);
        else snprintf(rel, sizeof(rel), "%s", de->d_name);
        int readonly = fs_path_readonly(rel, 1, *is_dir);
        *filetime = readonly ? WIN32_ASSET_FILETIME : filetime_from_time(st.st_mtime);
        return 1;
    }
    return 0;
}

static void write_find_data_w(uint32_t ptr, const char *name, int is_dir, uint64_t size, uint64_t ft) {
    if (!gw_valid(ptr, 592u)) return;
    memset(g_tmnf_guest_base + ptr, 0, 592u);
    gw32(ptr + 0u, is_dir ? 0x10u : 0x80u);
    gw64(ptr + 4u, ft); gw64(ptr + 12u, ft); gw64(ptr + 20u, ft);
    gw32(ptr + 28u, (uint32_t)(size >> 32));
    gw32(ptr + 32u, (uint32_t)size);
    guest_write_wstr(ptr + 44u, name, 260u);
}

static void write_find_data_a(uint32_t ptr, const char *name, int is_dir, uint64_t size, uint64_t ft) {
    if (!gw_valid(ptr, 320u)) return;
    memset(g_tmnf_guest_base + ptr, 0, 320u);
    gw32(ptr + 0u, is_dir ? 0x10u : 0x80u);
    gw64(ptr + 4u, ft); gw64(ptr + 12u, ft); gw64(ptr + 20u, ft);
    gw32(ptr + 28u, (uint32_t)(size >> 32));
    gw32(ptr + 32u, (uint32_t)size);
    guest_write_cstr(ptr + 44u, name, 260u);
}

static int find_slot_for_handle(uint32_t h) {
    if (h >= 0x500u && h < 0x500u + (uint32_t)WIN32_MAX_FINDS) return (int)(h - 0x500u);
    return -1;
}

static int fs_resolve_pattern(const char *winpat, char *host_dir, size_t host_dir_cap,
                              char *rel_dir, size_t rel_dir_cap,
                              char *pattern, size_t pat_cap) {
    char raw[1024];
    size_t rn = 0u;
    if (winpat) {
        for (size_t i = 0u; winpat[i] && rn + 1u < sizeof(raw); i++) {
            raw[rn++] = fs_path_is_sep(winpat[i]) ? '/' : winpat[i];
        }
    }
    raw[rn] = '\0';
    int trailing_sep = (rn > 0u && raw[rn - 1u] == '/');
    char rel[768];
    fs_normalize_winpath(winpat, rel, sizeof(rel));
    char dirrel[768];
    if (trailing_sep) {
        snprintf(dirrel, sizeof(dirrel), "%s", rel);
        snprintf(pattern, pat_cap, "%s", "*");
    } else {
        const char *slash = strrchr(rel, '/');
        if (slash) {
            size_t dlen = (size_t)(slash - rel);
            if (dlen >= sizeof(dirrel)) dlen = sizeof(dirrel) - 1u;
            memcpy(dirrel, rel, dlen);
            dirrel[dlen] = '\0';
            snprintf(pattern, pat_cap, "%s", slash + 1);
        } else {
            dirrel[0] = '\0';
            snprintf(pattern, pat_cap, "%s", rel[0] ? rel : "*");
        }
    }
    if (!pattern[0]) snprintf(pattern, pat_cap, "%s", "*");
    if (rel_dir && rel_dir_cap > 0u) snprintf(rel_dir, rel_dir_cap, "%s", dirrel);
    return fs_resolve_host(dirrel, host_dir, host_dir_cap, NULL, 0u, 0);
}

static uint32_t find_open_pattern(const char *winpat, int wide_out, uint32_t out_ptr) {
    char dirpath[1400], rel_dir[768], pattern[260];
    if (!fs_resolve_pattern(winpat, dirpath, sizeof(dirpath), rel_dir, sizeof(rel_dir),
                            pattern, sizeof(pattern))) {
        g_last_error = 3u;
        return 0xFFFFFFFFu;
    }
    if (!dirpath[0]) snprintf(dirpath, sizeof(dirpath), ".");
    int slot = -1;
    for (int i = 0; i < WIN32_MAX_FINDS; i++) if (!g_finds[i].used) { slot = i; break; }
    if (slot < 0) { g_last_error = 18u; return 0xFFFFFFFFu; }
    DIR *d = opendir(dirpath);
    if (!d) { g_last_error = 2u; return 0xFFFFFFFFu; }
    WinFind *f = &g_finds[slot];
    memset(f, 0, sizeof(*f));
    f->dir = d; f->used = 1;
    snprintf(f->dirpath, sizeof(f->dirpath), "%s", dirpath);
    snprintf(f->relpath, sizeof(f->relpath), "%s", rel_dir);
    snprintf(f->pattern, sizeof(f->pattern), "%s", pattern);
    char name[260]; int is_dir = 0; uint64_t size = 0; uint64_t ft = 0u;
    if (!read_find_entry(f, name, sizeof(name), &is_dir, &size, &ft)) {
        closedir(d); memset(f, 0, sizeof(*f));
        g_last_error = 2u;
        return 0xFFFFFFFFu;
    }
    if (wide_out) write_find_data_w(out_ptr, name, is_dir, size, ft);
    else write_find_data_a(out_ptr, name, is_dir, size, ft);
    return 0x500u + (uint32_t)slot;
}

static int win_find_first_file_w(CpuState *c) {
    char pat[512]; guest_wstr(arg(c, 0), pat, sizeof(pat));
    /* 0.16.35: a runaway fid browse composes ever longer paths (the 0.16.34
     * phone log spun in CSystemFids::BrowsePath + CFastStringInt::InternalSetCompose);
     * log the first few long lookups so the phone log names the path. */
    if (g_find_long_logs < 24 && strlen(pat) >= 180u) {
        size_t L = strlen(pat);
        const char *tail = L > 80u ? pat + L - 80u : pat;
        g_find_long_logs++;
        log_append("[find] long path len=%u head=%.80s tail=%s\n", (unsigned)L, pat, tail);
    }
    uint32_t h = find_open_pattern(pat, 1, arg(c, 1));
    return win_ret(c, 2u, h);
}
static int win_find_first_file_a(CpuState *c) {
    char pat[512]; guest_cstr(arg(c, 0), pat, sizeof(pat));
    uint32_t h = find_open_pattern(pat, 0, arg(c, 1));
    return win_ret(c, 2u, h);
}
static int win_find_next_file_w(CpuState *c) {
    int slot = find_slot_for_handle(arg(c, 0));
    if (slot < 0 || !g_finds[slot].used) { g_last_error = 18u; return win_ret(c, 2u, 0u); }
    char name[260]; int is_dir = 0; uint64_t size = 0; uint64_t ft = 0u;
    if (!read_find_entry(&g_finds[slot], name, sizeof(name), &is_dir, &size, &ft)) {
        g_last_error = 18u; return win_ret(c, 2u, 0u);
    }
    write_find_data_w(arg(c, 1), name, is_dir, size, ft);
    return win_ret(c, 2u, 1u);
}
static int win_find_next_file_a(CpuState *c) {
    int slot = find_slot_for_handle(arg(c, 0));
    if (slot < 0 || !g_finds[slot].used) { g_last_error = 18u; return win_ret(c, 2u, 0u); }
    char name[260]; int is_dir = 0; uint64_t size = 0; uint64_t ft = 0u;
    if (!read_find_entry(&g_finds[slot], name, sizeof(name), &is_dir, &size, &ft)) {
        g_last_error = 18u; return win_ret(c, 2u, 0u);
    }
    write_find_data_a(arg(c, 1), name, is_dir, size, ft);
    return win_ret(c, 2u, 1u);
}
static void close_find_slot(int slot) {
    if (slot >= 0 && slot < WIN32_MAX_FINDS && g_finds[slot].used) {
        if (g_finds[slot].dir) closedir(g_finds[slot].dir);
        memset(&g_finds[slot], 0, sizeof(g_finds[slot]));
    }
}
static int win_find_close(CpuState *c) {
    int slot = find_slot_for_handle(arg(c, 0));
    close_find_slot(slot);
    return win_ret(c, 1u, 1u);
}

static int win_remove_directory_common(CpuState *c, int wide) {
    char name[512];
    if (wide) guest_wstr(arg(c, 0), name, sizeof(name));
    else guest_cstr(arg(c, 0), name, sizeof(name));
    char path[1400], rel[768];
    if (!fs_resolve_host(name, path, sizeof(path), rel, sizeof(rel), 0)) { g_last_error = 3u; return win_ret(c, 1u, 0u); }
    struct stat st;
    if (stat(path, &st) != 0) { g_last_error = 2u; return win_ret(c, 1u, 0u); }
    if (fs_path_readonly(rel, 1, S_ISDIR(st.st_mode))) { g_last_error = 5u; return win_ret(c, 1u, 0u); }
    if (rmdir(path) != 0) { g_last_error = 5u; return win_ret(c, 1u, 0u); }
    fs_dir_cache_clear();
    return win_ret(c, 1u, 1u);
}
static int win_remove_directory_w(CpuState *c) { return win_remove_directory_common(c, 1); }
static int win_remove_directory_a(CpuState *c) { return win_remove_directory_common(c, 0); }
static int win_create_directory_a(CpuState *c) {
    char name[512]; guest_cstr(arg(c, 0), name, sizeof(name));
    char path[1400], rel[768];
    if (!fs_resolve_host(name, path, sizeof(path), rel, sizeof(rel), 1)) { g_last_error = 3u; return win_ret(c, 2u, 0u); }
    struct stat st;
    if (stat(path, &st) == 0) return win_ret(c, 2u, S_ISDIR(st.st_mode) ? 1u : 0u);
    if (mkdir(path, 0755) == 0) { fs_dir_cache_clear(); return win_ret(c, 2u, 1u); }
    g_last_error = (errno == EEXIST) ? 183u : 5u;
    return win_ret(c, 2u, 0u);
}
static int win_copy_file_w(CpuState *c) {
    char srcw[512], dstw[512]; guest_wstr(arg(c, 0), srcw, sizeof(srcw)); guest_wstr(arg(c, 1), dstw, sizeof(dstw));
    char src[1400], dst[1400], srel[768], drel[768];
    if (!fs_resolve_host(srcw, src, sizeof(src), srel, sizeof(srel), 0) ||
        !fs_resolve_host(dstw, dst, sizeof(dst), drel, sizeof(drel), 1)) {
        g_last_error = 3u; return win_ret(c, 3u, 0u);
    }
    (void)srel;
    struct stat sst, dstst;
    int sexists = (stat(src, &sst) == 0);
    int dexists = (stat(dst, &dstst) == 0);
    if (!sexists) { g_last_error = 2u; return win_ret(c, 3u, 0u); }
    if (arg(c, 2) && dexists) { g_last_error = 80u; return win_ret(c, 3u, 0u); }
    if (dexists && fs_path_readonly(drel, 1, S_ISDIR(dstst.st_mode))) { g_last_error = 5u; return win_ret(c, 3u, 0u); }
    FILE *in = fopen(src, "rb");
    if (!in) { g_last_error = 2u; return win_ret(c, 3u, 0u); }
    FILE *out = fopen(dst, "wb");
    if (!out) { fclose(in); g_last_error = 5u; return win_ret(c, 3u, 0u); }
    char buf[8192]; size_t n;
    int failed = 0;
    while ((n = fread(buf, 1, sizeof(buf), in)) > 0) {
        if (fwrite(buf, 1, n, out) != n) { failed = 1; break; }
    }
    if (ferror(in)) failed = 1;
    if (fclose(in) != 0) failed = 1;
    if (fclose(out) != 0) failed = 1;
    if (failed) {
        remove(dst);
        g_last_error = 5u;
        return win_ret(c, 3u, 0u);
    }
    fs_dir_cache_clear();
    return win_ret(c, 3u, 1u);
}
static int win_move_file_common(CpuState *c, int ex) {
    char srcw[512], dstw[512]; guest_wstr(arg(c, 0), srcw, sizeof(srcw)); guest_wstr(arg(c, 1), dstw, sizeof(dstw));
    char src[1400], dst[1400], srel[768], drel[768];
    uint32_t nargs = ex ? 3u : 2u;
    if (!fs_resolve_host(srcw, src, sizeof(src), srel, sizeof(srel), 0) ||
        !fs_resolve_host(dstw, dst, sizeof(dst), drel, sizeof(drel), 1)) {
        g_last_error = 3u; return win_ret(c, nargs, 0u);
    }
    struct stat sst, dstst;
    if (stat(src, &sst) != 0) { g_last_error = 2u; return win_ret(c, nargs, 0u); }
    if (fs_path_readonly(srel, 1, S_ISDIR(sst.st_mode))) { g_last_error = 5u; return win_ret(c, nargs, 0u); }
    if (stat(dst, &dstst) == 0) {
        if (ex && (arg(c, 2) & 1u) != 0u) {
            if (fs_path_readonly(drel, 1, S_ISDIR(dstst.st_mode))) { g_last_error = 5u; return win_ret(c, nargs, 0u); }
            remove(dst);
        }
        if (!ex) { g_last_error = 183u; return win_ret(c, nargs, 0u); }
    }
    int ok = (rename(src, dst) == 0);
    if (!ok) g_last_error = 2u;
    if (ok) fs_dir_cache_clear();
    return win_ret(c, nargs, ok ? 1u : 0u);
}
static int win_move_file_w(CpuState *c) { return win_move_file_common(c, 0); }
static int win_move_file_ex_w(CpuState *c) { return win_move_file_common(c, 1); }
static int win_get_short_path_name_w(CpuState *c) {
    char src[1024]; guest_wstr(arg(c, 0), src, sizeof(src));
    guest_write_wstr(arg(c, 1), src, arg(c, 2));
    return win_ret(c, 3u, (uint32_t)strlen(src));
}
static int win_get_short_path_name_a(CpuState *c) {
    char src[1024]; guest_cstr(arg(c, 0), src, sizeof(src));
    guest_write_cstr(arg(c, 1), src, arg(c, 2));
    return win_ret(c, 3u, (uint32_t)strlen(src));
}
static int win_get_long_path_name_w(CpuState *c) {
    char src[1024]; guest_wstr(arg(c, 0), src, sizeof(src));
    guest_write_wstr(arg(c, 1), src, arg(c, 2));
    return win_ret(c, 3u, (uint32_t)strlen(src));
}
static int win_get_long_path_name_a(CpuState *c) {
    char src[1024]; guest_cstr(arg(c, 0), src, sizeof(src));
    guest_write_cstr(arg(c, 1), src, arg(c, 2));
    return win_ret(c, 3u, (uint32_t)strlen(src));
}
static int win_get_full_path_name_w(CpuState *c) {
    char src[1024]; guest_wstr(arg(c, 0), src, sizeof(src));
    if (arg(c, 2)) guest_write_wstr(arg(c, 2), src, arg(c, 1));
    return win_ret(c, 4u, (uint32_t)strlen(src));
}
static int win_get_full_path_name_a(CpuState *c) {
    char src[1024]; guest_cstr(arg(c, 0), src, sizeof(src));
    if (arg(c, 2)) guest_write_cstr(arg(c, 2), src, arg(c, 1));
    return win_ret(c, 4u, (uint32_t)strlen(src));
}
static int win_get_temp_path_w(CpuState *c) {
    const char *tmp = "C:\\Users\\Player\\AppData\\Local\\Temp\\";
    guest_write_wstr(arg(c, 1), tmp, arg(c, 0));
    return win_ret(c, 2u, (uint32_t)strlen(tmp));
}
static int win_get_temp_path_a(CpuState *c) {
    const char *tmp = "C:\\Users\\Player\\AppData\\Local\\Temp\\";
    guest_write_cstr(arg(c, 1), tmp, arg(c, 0));
    return win_ret(c, 2u, (uint32_t)strlen(tmp));
}
static int win_get_temp_file_name_w(CpuState *c) {
    char dir[512], pfx[16]; guest_wstr(arg(c, 0), dir, sizeof(dir)); guest_wstr(arg(c, 1), pfx, sizeof(pfx));
    uint32_t unique = arg(c, 2) & 0xFFFFu;
    size_t dl = strlen(dir);
    while (dl > 0 && (dir[dl - 1u] == '\\' || dir[dl - 1u] == '/')) dir[--dl] = '\0';
    if (!dir[0]) snprintf(dir, sizeof(dir), "%s", "C:\\Users\\Player\\AppData\\Local\\Temp");
    if (!pfx[0]) snprintf(pfx, sizeof(pfx), "%s", "tmp");
    uint32_t num = unique;
    char path[1400], host[1400], rel[768];
    int ok = 0;
    for (int tries = 0; tries < 64; tries++) {
        if (num == 0u) {
            g_temp_seq = (g_temp_seq + 1u) & 0xFFFFu;
            if (g_temp_seq == 0u) g_temp_seq = 1u;
            num = g_temp_seq;
        }
        snprintf(path, sizeof(path), "%s\\%s%04X.tmp", dir, pfx, num);
        if (!fs_resolve_host(path, host, sizeof(host), rel, sizeof(rel), 1)) break;
        FILE *fp = fopen(host, "rb");
        if (fp) {
            fclose(fp);
            if (unique != 0u) { g_last_error = 80u; return win_ret(c, 4u, 0u); }
            num = 0u;
            continue;
        }
        fp = fopen(host, "wb");
        if (fp) { fclose(fp); ok = 1; break; }
        num = 0u;
    }
    if (!ok) { g_last_error = 5u; return win_ret(c, 4u, 0u); }
    guest_write_wstr(arg(c, 3), path, 260u);
    return win_ret(c, 4u, num);
}
static int win_get_private_profile_string_a(CpuState *c) {
    char sec[128], key[128], def[512], file[512];
    guest_cstr(arg(c, 0), sec, sizeof(sec));
    guest_cstr(arg(c, 1), key, sizeof(key));
    guest_cstr(arg(c, 2), def, sizeof(def));
    guest_cstr(arg(c, 5), file, sizeof(file));
    char val[512]; snprintf(val, sizeof(val), "%s", def);
    char top_val[512]; int have_top = 0;
    char host[1024]; resolve_game_path(file, host, sizeof(host));
    FILE *fp = fopen(host, "rb");
    if (fp) {
        char line[512]; int in_sec = 0; int seen_section = 0; int found = 0;
        while (fgets(line, sizeof(line), fp)) {
            char *s = line;
            while (*s == ' ' || *s == '\t') s++;
            size_t n = strlen(s);
            while (n > 0 && (s[n - 1] == '\n' || s[n - 1] == '\r' || s[n - 1] == ' ' || s[n - 1] == '\t')) s[--n] = 0;
            if (!*s || *s == ';') continue;
            if (*s == '[' && n > 1 && s[n - 1] == ']') {
                s[n - 1] = 0;
                seen_section = 1;
                in_sec = (strcasecmp(s + 1, sec) == 0);
                continue;
            }
            char *eq = strchr(s, '=');
            if (!eq) continue;
            *eq = 0;
            char *k = s; size_t kn = strlen(k);
            while (kn > 0 && (k[kn - 1] == ' ' || k[kn - 1] == '\t')) k[--kn] = 0;
            char *v = eq + 1; while (*v == ' ' || *v == '\t') v++;
            if (strcasecmp(k, key) != 0) continue;
            /* 0.16.29: Nadeo.ini has top-level keys with no [section] header. */
            if (in_sec || sec[0] == '\0') { snprintf(val, sizeof(val), "%s", v); found = 1; break; }
            if (!seen_section && !have_top) { snprintf(top_val, sizeof(top_val), "%s", v); have_top = 1; }
        }
        if (!found && have_top) snprintf(val, sizeof(val), "%s", top_val);
        fclose(fp);
    }
    guest_write_cstr(arg(c, 3), val, arg(c, 4));
    size_t vlen = strlen(val);
    uint32_t cap = arg(c, 4);
    if (cap == 0u) return win_ret(c, 6u, 0u);
    return win_ret(c, 6u, vlen >= cap ? cap - 1u : (uint32_t)vlen);
}
static int win_get_volume_information_w(CpuState *c) {
    if (arg(c, 1)) guest_write_wstr(arg(c, 1), "TMNF", arg(c, 2));
    if (arg(c, 3)) gw32(arg(c, 3), 0x12345678u);
    if (arg(c, 4)) gw32(arg(c, 4), 255u);
    if (arg(c, 5)) gw32(arg(c, 5), 0u);
    if (arg(c, 6)) guest_write_wstr(arg(c, 6), "NTFS", arg(c, 7));
    return win_ret(c, 8u, 1u);
}
static int win_get_disk_free_space_ex_w(CpuState *c) {
    uint64_t freeb = 10ULL * 1024ULL * 1024ULL * 1024ULL;
    if (arg(c, 1)) gw64(arg(c, 1), freeb);
    if (arg(c, 2)) gw64(arg(c, 2), freeb * 2ULL);
    if (arg(c, 3)) gw64(arg(c, 3), freeb);
    return win_ret(c, 4u, 1u);
}
static int win_get_disk_free_space_w(CpuState *c) {
    if (arg(c, 1)) gw32(arg(c, 1), 8u);
    if (arg(c, 2)) gw32(arg(c, 2), 512u);
    if (arg(c, 3)) gw32(arg(c, 3), 1000000u);
    if (arg(c, 4)) gw32(arg(c, 4), 4000000u);
    return win_ret(c, 5u, 1u);
}

static int win_create_file_mapping(CpuState *c) {
    uint32_t hFile = arg(c, 0);
    int slot = -1;
    for (int i = 0; i < WIN32_MAX_MAPPINGS; i++) if (!g_mappings[i].data) { slot = i; break; }
    if (slot < 0) return win_ret(c, 6u, 0u);
    uint8_t *data = NULL; size_t size = 0u;
    FILE *fp = file_for_handle(hFile);
    if (fp) {
        long cur = ftell(fp);
        fseek(fp, 0, SEEK_END); long end = ftell(fp); fseek(fp, cur, SEEK_SET);
        if (end > 0 && end <= WIN32_MAX_MAPPING_BYTES) {
            size = (size_t)end;
            data = (uint8_t *)calloc(1u, size);
            if (data) { fseek(fp, 0, SEEK_SET); (void)fread(data, 1u, size, fp); fseek(fp, cur, SEEK_SET); }
        }
    }
    if (!data) {
        uint32_t sz = arg(c, 4);
        if (sz == 0u) sz = 65536u;
        if (sz > (uint32_t)WIN32_MAX_MAPPING_BYTES) sz = (uint32_t)WIN32_MAX_MAPPING_BYTES;
        size = sz;
        data = (uint8_t *)calloc(1u, size);
    }
    if (!data) return win_ret(c, 6u, 0u);
    g_mappings[slot].data = data; g_mappings[slot].size = size;
    return win_ret(c, 6u, 0x600u + (uint32_t)slot);
}
static int win_map_view_of_file(CpuState *c) {
    uint32_t h = arg(c, 0);
    if (h < 0x600u || h >= 0x600u + (uint32_t)WIN32_MAX_MAPPINGS) return win_ret(c, 5u, 0u);
    WinMapping *m = &g_mappings[h - 0x600u];
    if (!m->data) return win_ret(c, 5u, 0u);
    uint64_t off = ((uint64_t)arg(c, 2) << 32) | arg(c, 3);
    uint32_t bytes = arg(c, 4);
    if (off >= m->size) return win_ret(c, 5u, 0u);
    size_t avail = m->size - (size_t)off;
    size_t len = bytes && bytes < avail ? bytes : avail;
    uint32_t ptr = heap_alloc_size((uint32_t)len, 1);
    if (ptr && gw_valid(ptr, (uint32_t)len)) memcpy(g_tmnf_guest_base + ptr, m->data + off, len);
    if (ptr && g_map_view_count < WIN32_MAX_MAP_VIEWS) {
        g_map_views[g_map_view_count].base = ptr;
        g_map_views[g_map_view_count].len = (uint32_t)len;
        g_map_view_count++;
    }
    if (g_map_view_logs < 16) {
        g_map_view_logs++;
        log_append("MapViewOfFile(h=0x%08X, off=%llu, bytes=%u) -> 0x%08X (%u bytes)\n",
                   h, (unsigned long long)off, bytes, ptr, (unsigned)(ptr ? len : 0u));
    }
    return win_ret(c, 5u, ptr);
}

static int win_unmap_view_of_file(CpuState *c) {
    uint32_t ptr = arg(c, 0);
    if (g_unmap_view_logs < 16) {
        g_unmap_view_logs++;
        log_append("UnmapViewOfFile(0x%08X)\n", ptr);
    }
    /* Only free a view this emulator mapped and has not unmapped yet: a second
     * unmap of a stale pointer must not free a heap block that was reused for
     * something else in between. */
    for (int i = 0; i < g_map_view_count; i++) {
        if (g_map_views[i].base == ptr) {
            heap_free_block(ptr);
            g_map_views[i] = g_map_views[--g_map_view_count];
            break;
        }
    }
    return win_ret(c, 1u, 1u);
}
static int win_get_file_size_ex(CpuState *c) {
    FILE *fp = file_for_handle(arg(c, 0));
    uint32_t p = arg(c, 1);
    if (!fp) { g_last_error = 6u; return win_ret(c, 2u, 0u); }
    long cur = ftell(fp); fseek(fp, 0, SEEK_END); long end = ftell(fp); fseek(fp, cur, SEEK_SET);
    if (end < 0) end = 0;
    if (p) gw64(p, (uint64_t)end);
    return win_ret(c, 2u, 1u);
}
static int win_set_file_pointer_ex(CpuState *c) {
    FILE *fp = file_for_handle(arg(c, 0));
    if (!fp) return win_ret(c, 5u, 0u);
    uint64_t dist = ((uint64_t)arg(c, 2) << 32) | arg(c, 1);
    uint32_t out = arg(c, 3);
    uint32_t method = arg(c, 4);
    int whence = SEEK_SET;
    if (method == 1u) whence = SEEK_CUR;
    else if (method == 2u) whence = SEEK_END;
    if (fseeko(fp, (off_t)(int64_t)dist, whence) != 0) return win_ret(c, 5u, 0u);
    off_t pos = ftello(fp);
    if (out) {
        if (gw_valid(out, 8u)) { gw32(out, (uint32_t)pos); gw32(out + 4u, (uint32_t)((uint64_t)pos >> 32)); }
    }
    return win_ret(c, 5u, 1u);
}
static int win_get_file_information_by_handle(CpuState *c) {
    uint32_t h = arg(c, 0);
    FILE *fp = file_for_handle(h);
    uint32_t p = arg(c, 1);
    if (!fp || !gw_valid(p, 52u)) return win_ret(c, 2u, 0u);
    memset(g_tmnf_guest_base + p, 0, 52u);
    struct stat st;
    if (fstat(fileno(fp), &st) == 0) {
        uint32_t slot = h - 0x100u;
        int readonly = (slot < WIN32_MAX_FILES && g_file_readonly[slot]) ? 1 : 0;
        gw32(p + 0u, S_ISDIR(st.st_mode) ? 0x10u : 0x80u);
        uint64_t ft = readonly ? WIN32_ASSET_FILETIME : filetime_from_time(st.st_mtime);
        gw64(p + 4u, ft); gw64(p + 12u, ft); gw64(p + 20u, ft);
        gw32(p + 28u, 0x12345678u);
        gw32(p + 32u, (uint32_t)((uint64_t)st.st_size >> 32));
        gw32(p + 36u, (uint32_t)st.st_size);
        gw32(p + 40u, 1u);
    }
    return win_ret(c, 2u, 1u);
}

static int win_get_tick_count64(CpuState *c) { return win_ret_noargs(c, (uint32_t)now_ms()); }
static int win_query_unbiased_interrupt_time(CpuState *c) {
    uint32_t p = arg(c, 0);
    if (p) gw64(p, (uint64_t)(now_ms() * 10000.0));
    return win_ret(c, 1u, 1u);
}
static int win_get_system_times(CpuState *c) {
    if (arg(c, 0)) gw64(arg(c, 0), 0u);
    if (arg(c, 1)) gw64(arg(c, 1), 0u);
    if (arg(c, 2)) gw64(arg(c, 2), (uint64_t)(now_ms() * 10000.0));
    return win_ret(c, 3u, 1u);
}
static int win_get_native_system_info(CpuState *c) { return win_system_info(c); }
static int win_get_locale_zero(CpuState *c) { (void)c; return 0; }
static int win_get_default_lang_id(CpuState *c) { return win_ret_noargs(c, 0x0409u); }
static int win_get_default_lcid(CpuState *c) { return win_ret_noargs(c, 0x0409u); }
static int win_get_default_ui_language(CpuState *c) { return win_ret_noargs(c, 0x0409u); }
static int win_thread_locale(CpuState *c) { return win_ret_noargs(c, 0x0409u); }
static int win_set_thread_locale(CpuState *c) { return win_ret(c, 1u, 1u); }

static int win_get_module_handle_ex_a(CpuState *c) {
    uint32_t flags = arg(c, 0), namep = arg(c, 1), outp = arg(c, 2);
    (void)flags;
    uint32_t h = 0u;
    if (namep) { char name[256]; guest_cstr(namep, name, sizeof(name)); h = module_handle_for(name, 1); }
    else h = g_image_base;
    if (outp) gw32(outp, h);
    return win_ret(c, 3u, h ? 1u : 0u);
}
static int win_get_module_handle_ex_w(CpuState *c) {
    uint32_t flags = arg(c, 0), namep = arg(c, 1), outp = arg(c, 2);
    (void)flags;
    uint32_t h = 0u;
    if (namep) { char name[256]; guest_wstr(namep, name, sizeof(name)); h = module_handle_for(name, 1); }
    else h = g_image_base;
    if (outp) gw32(outp, h);
    return win_ret(c, 3u, h ? 1u : 0u);
}
static int win_get_system_directory_a(CpuState *c) {
    const char *s = "C:\\Windows\\System32"; guest_write_cstr(arg(c, 0), s, arg(c, 1));
    return win_ret(c, 2u, (uint32_t)strlen(s));
}
static int win_get_system_directory_w(CpuState *c) {
    const char *s = "C:\\Windows\\System32"; guest_write_wstr(arg(c, 0), s, arg(c, 1));
    return win_ret(c, 2u, (uint32_t)strlen(s));
}
static int win_get_windows_directory_a(CpuState *c) {
    const char *s = "C:\\Windows"; guest_write_cstr(arg(c, 0), s, arg(c, 1));
    return win_ret(c, 2u, (uint32_t)strlen(s));
}
static int win_get_windows_directory_w(CpuState *c) {
    const char *s = "C:\\Windows"; guest_write_wstr(arg(c, 0), s, arg(c, 1));
    return win_ret(c, 2u, (uint32_t)strlen(s));
}
static int win_get_current_directory_a(CpuState *c) {
    const char *s = "C:\\TrackMania"; guest_write_cstr(arg(c, 1), s, arg(c, 0));
    return win_ret(c, 2u, (uint32_t)strlen(s));
}
static int win_set_current_directory(CpuState *c) { (void)arg(c, 0); return win_ret(c, 1u, 1u); }
static int win_is_wow64_process(CpuState *c) {
    if (arg(c, 1)) gw32(arg(c, 1), 0u);
    return win_ret(c, 2u, 1u);
}
static int win_get_process_affinity_mask(CpuState *c) {
    if (arg(c, 1)) gw32(arg(c, 1), 1u);
    if (arg(c, 2)) gw32(arg(c, 2), 1u);
    return win_ret(c, 3u, 1u);
}
static int win_get_exit_code_process(CpuState *c) {
    if (arg(c, 1)) gw32(arg(c, 1), 0u);
    return win_ret(c, 2u, 1u);
}

static uint32_t random_u32(void) {
    g_rand_seed = g_rand_seed * 214013u + 2531011u;
    return g_rand_seed;
}

/* 0.16.67: Win32 x86 SEH dispatch for MSVC C++ exceptions. The game's CRT
 * throws with RaiseException(0xE06D7363), and __except_handler4 in the exe
 * expects the OS side: walk the fs:[0] chain, call each handler with
 * (ExceptionRecord, EstablisherFrame, ContextRecord, DispatcherContext),
 * honor ExceptionContinueExecution/ContinueSearch, and run inner unwind
 * handlers from RtlUnwind. Before this, RaiseException returned straight
 * back to _CxxThrowException and the game faulted instead of catching. */
#define WIN32_SEH_RETURN_THUNK 0x018FFFF0u
#define WIN32_SEH_RETURN_THUNK_ID \
    ((WIN32_SEH_RETURN_THUNK - THUNK_BASE_ADDR) / THUNK_STRIDE)
typedef struct {
    int active;
    uint32_t rec;
    uint32_t ex_rec;
    uint32_t ctx;
    uint32_t disp_ctx;
    uint32_t stack_esp;
    uint32_t saved_esp;
    uint32_t saved_eip;
} Win32SehState;
static Win32SehState g_seh;
static uint32_t g_seh_raise_logs = 0u;
static uint32_t g_seh_return_logs = 0u;
static uint32_t g_seh_unwind_logs = 0u;

static void seh_build_context(CpuState *c, uint32_t ctx, uint32_t eip, uint32_t esp) {
    if (!ctx || !gw_valid(ctx, 716u)) return;
    gzero(ctx, 716u);
    gw32(ctx + 0x00u, 0x00010007u); /* CONTEXT_FULL */
    gw32(ctx + 0x9Cu, c->gpr[REG_EDI]);
    gw32(ctx + 0xA0u, c->gpr[REG_ESI]);
    gw32(ctx + 0xA4u, c->gpr[REG_EBX]);
    gw32(ctx + 0xA8u, c->gpr[REG_EDX]);
    gw32(ctx + 0xACu, c->gpr[REG_ECX]);
    gw32(ctx + 0xB0u, c->gpr[REG_EAX]);
    gw32(ctx + 0xB4u, c->gpr[REG_EBP]);
    gw32(ctx + 0xB8u, eip);
    gw32(ctx + 0xC0u, c->eflags);
    gw32(ctx + 0xC4u, esp);
}

static int seh_invoke_next(CpuState *c) {
    while (g_seh.rec != 0xFFFFFFFFu && g_seh.rec >= 0x1000u &&
           g_seh.rec + 8u <= g_tmnf_guest_size) {
        uint32_t frame = g_seh.rec;
        uint32_t next = gr32(frame);
        uint32_t handler = gr32(frame + 4u);
        g_seh.rec = next;
        if (handler >= 0x1000u && handler < g_tmnf_guest_size) {
            uint32_t esp = g_seh.stack_esp - 20u;
            if (!gw_valid(esp, 20u)) break;
            gw32(esp + 0u, WIN32_SEH_RETURN_THUNK);
            gw32(esp + 4u, g_seh.ex_rec);
            gw32(esp + 8u, frame);
            gw32(esp + 12u, g_seh.ctx);
            gw32(esp + 16u, g_seh.disp_ctx);
            c->gpr[REG_ESP] = esp;
            c->eip = handler;
            return 1;
        }
    }
    g_seh.active = 0;
    c->gpr[REG_ESP] = g_seh.saved_esp;
    c->eip = g_seh.saved_eip;
    c->gpr[REG_EAX] = 0u;
    return 1;
}

static int win_seh_return(CpuState *c) {
    uint32_t disposition = c->gpr[REG_EAX];
    if (g_seh_return_logs < 8u) {
        g_seh_return_logs++;
        log_append("SEH handler returned %u\n", disposition);
    }
    if (disposition == 0u && gw_valid(g_seh.ctx, 716u)) {
        uint32_t p = g_seh.ctx;
        c->gpr[REG_EDI] = gr32(p + 0x9Cu);
        c->gpr[REG_ESI] = gr32(p + 0xA0u);
        c->gpr[REG_EBX] = gr32(p + 0xA4u);
        c->gpr[REG_EDX] = gr32(p + 0xA8u);
        c->gpr[REG_ECX] = gr32(p + 0xACu);
        c->gpr[REG_EAX] = gr32(p + 0xB0u);
        c->gpr[REG_EBP] = gr32(p + 0xB4u);
        c->eip = gr32(p + 0xB8u);
        c->eflags = gr32(p + 0xC0u);
        c->gpr[REG_ESP] = gr32(p + 0xC4u);
        g_seh.active = 0;
        return 1;
    }
    return seh_invoke_next(c);
}

static int win_raise_exception(CpuState *c) {
    uint32_t code = arg(c, 0);
    uint32_t flags = arg(c, 1);
    uint32_t nargs = arg(c, 2);
    uint32_t pargs = arg(c, 3);
    uint32_t entry_esp = c->gpr[REG_ESP];
    uint32_t ret_addr = gr32(entry_esp);
    if (nargs > 15u) nargs = 15u;
    if (g_seh_raise_logs < 16u) {
        g_seh_raise_logs++;
        log_append("RaiseException(code=0x%08X flags=0x%08X) ret=0x%08X head=0x%08X\n",
                   code, flags, ret_addr, gr32(TEB_DEFAULT_ADDR));
    }
    uint32_t ex_rec = heap_alloc_size(80u, 1);
    uint32_t ctx = heap_alloc_size(720u, 1);
    uint32_t disp = heap_alloc_size(16u, 1);
    if (!ex_rec || !ctx || !disp || !gw_valid(entry_esp, 20u)) {
        return win_ret(c, 4u, 0u);
    }
    gw32(ex_rec + 0u, code);
    gw32(ex_rec + 4u, flags);
    gw32(ex_rec + 8u, 0u);
    gw32(ex_rec + 12u, ret_addr);
    gw32(ex_rec + 16u, nargs);
    if (pargs && nargs > 0u && gw_valid(pargs, nargs * 4u)) {
        for (uint32_t i = 0u; i < nargs; i++)
            gw32(ex_rec + 20u + i * 4u, gr32(pargs + i * 4u));
    }
    seh_build_context(c, ctx, ret_addr, entry_esp + 20u);
    gzero(disp, 16u);
    g_seh.active = 1;
    g_seh.rec = gr32(TEB_DEFAULT_ADDR);
    g_seh.ex_rec = ex_rec;
    g_seh.ctx = ctx;
    g_seh.disp_ctx = disp;
    g_seh.stack_esp = entry_esp;
    g_seh.saved_esp = entry_esp + 20u;
    g_seh.saved_eip = ret_addr;
    return seh_invoke_next(c);
}

static int win_rtl_unwind(CpuState *c) {
    uint32_t entry_esp = c->gpr[REG_ESP];
    uint32_t target_frame = arg(c, 0);
    uint32_t target_ip = arg(c, 1);
    uint32_t ex_rec = arg(c, 2);
    uint32_t ret_val = arg(c, 3);
    if (g_seh_unwind_logs < 8u) {
        g_seh_unwind_logs++;
        log_append("RtlUnwind(frame=0x%08X ip=0x%08X rec=0x%08X ret=0x%08X)\n",
                   target_frame, target_ip, ex_rec, ret_val);
    }
    if (!ex_rec) {
        ex_rec = heap_alloc_size(80u, 1);
        if (ex_rec) {
            gzero(ex_rec, 80u);
            gw32(ex_rec + 0u, 0xC0000027u); /* STATUS_UNWIND */
        }
    }
    if (ex_rec && gw_valid(ex_rec + 4u, 4u)) {
        gw32(ex_rec + 4u, gr32(ex_rec + 4u) | 2u); /* EXCEPTION_UNWINDING */
    }
    uint32_t ctx = heap_alloc_size(720u, 1);
    uint32_t disp = heap_alloc_size(16u, 1);
    if (ctx) seh_build_context(c, ctx, gr32(entry_esp), entry_esp + 20u);
    if (disp) gzero(disp, 16u);
    uint32_t cur = gr32(TEB_DEFAULT_ADDR);
    uint32_t hargs[4];
    for (int guard = 0; guard < 256; guard++) {
        if (cur == 0xFFFFFFFFu || cur == target_frame) break;
        if (cur < 0x1000u || cur + 8u > g_tmnf_guest_size) break;
        uint32_t next = gr32(cur);
        uint32_t handler = gr32(cur + 4u);
        gw32(TEB_DEFAULT_ADDR, next);
        if (handler >= 0x1000u && handler < g_tmnf_guest_size &&
            ex_rec && ctx && disp) {
            hargs[0] = ex_rec;
            hargs[1] = cur;
            hargs[2] = ctx;
            hargs[3] = disp;
            (void)tmnf_core_call_guest(handler, hargs, 4);
        }
        cur = next;
    }
    if (target_ip) {
        c->gpr[REG_EAX] = ret_val;
        c->gpr[REG_ESP] = entry_esp + 20u;
        c->eip = target_ip;
        return 1;
    }
    return win_ret(c, 4u, ret_val);
}
static int win_simple_ret_one(CpuState *c) { return win_ret(c, 0u, 1u); }

/* GDI32 minimal drawing surface (loading screens use GetDIBits/dib sections) */
static uint32_t g_gdi_bits_ptr = 0u;
static uint32_t g_gdi_bits_size = 0u;

static int win_gdi_get_device_caps(CpuState *c) {
    uint32_t idx = arg(c, 1);
    uint32_t r = 0u;
    if (idx == 8u) r = (uint32_t)WIN32_CLIENT_W;
    else if (idx == 10u) r = (uint32_t)WIN32_CLIENT_H;
    else if (idx == 12u) r = 32u;
    else if (idx == 14u) r = 1u;
    else if (idx == 88u) r = 32u;
    return win_ret(c, 2u, r);
}
static int win_gdi_create_dib_section(CpuState *c) {
    uint32_t bi = arg(c, 1);
    int32_t w = (int32_t)gr32(bi + 4u), h = (int32_t)gr32(bi + 8u);
    uint16_t bpp = gr16(bi + 14u);
    if (w <= 0) w = WIN32_CLIENT_W; if (h <= 0) h = WIN32_CLIENT_H;
    if (w > 4096) w = 4096; if (h > 4096) h = 4096;
    uint32_t bytes = (uint32_t)w * (uint32_t)h * (uint32_t)(bpp >= 24 ? 4 : (bpp / 8 ? bpp / 8 : 1));
    if (bytes > 64u * 1024u * 1024u) bytes = 64u * 1024u * 1024u;
    g_gdi_bits_ptr = heap_alloc_size(bytes, 1);
    g_gdi_bits_size = g_gdi_bits_ptr ? bytes : 0u;
    if (arg(c, 3)) gw32(arg(c, 3), g_gdi_bits_ptr);
    log_append("GDI CreateDIBSection(%dx%d, %u bpp) -> bits 0x%08X (%u bytes)\n", w, h, bpp, g_gdi_bits_ptr, bytes);
    return win_ret(c, 6u, 0x00400003u);
}
static int win_gdi_get_dibits(CpuState *c) {
    uint32_t hdc = arg(c, 0), hbmp = arg(c, 1), start = arg(c, 2), lines = arg(c, 3);
    uint32_t bits = arg(c, 4), bi = arg(c, 5);
    (void)hdc; (void)hbmp; (void)start; (void)bi;
    if (bits && g_gdi_bits_ptr && g_gdi_bits_size > 0u) {
        uint32_t n = g_gdi_bits_size;
        if (lines > 0u && n > lines * 4096u) n = lines * 4096u;
        if (gw_valid(bits, n)) memcpy(g_tmnf_guest_base + bits, g_tmnf_guest_base + g_gdi_bits_ptr, n);
    }
    return win_ret(c, 7u, lines ? lines : 0u);
}
static int win_gdi_text_extent(CpuState *c) {
    if (arg(c, 3)) { gw32(arg(c, 3) + 0u, 0u); gw32(arg(c, 3) + 4u, 0u); }
    return win_ret(c, 4u, 1u);
}

/* USER32 helpers */
static int win_register_class_w(CpuState *c) {
    uint32_t p = arg(c, 0);
    uint32_t wndproc = gr32(p + 4u);
    uint32_t nameptr = gr32(p + 36u);
    char name[128];
    if (nameptr > 0xFFFFu) guest_wstr(nameptr, name, sizeof(name)); else snprintf(name, sizeof(name), "#%u", nameptr);
    win_register_class_common(name, wndproc);
    log_append("USER32 RegisterClassW(\"%s\", wndProc=0x%08X)\n", name, wndproc);
    return win_ret(c, 1u, 0xC001u);
}
static int win_register_class_a(CpuState *c) {
    uint32_t p = arg(c, 0);
    uint32_t wndproc = gr32(p + 4u);
    uint32_t nameptr = gr32(p + 36u);
    char name[128];
    if (nameptr > 0xFFFFu) guest_cstr(nameptr, name, sizeof(name)); else snprintf(name, sizeof(name), "#%u", nameptr);
    win_register_class_common(name, wndproc);
    log_append("USER32 RegisterClassA(\"%s\", wndProc=0x%08X)\n", name, wndproc);
    return win_ret(c, 1u, 0xC001u);
}
static int win_register_class_ex_w(CpuState *c) {
    uint32_t p = arg(c, 0);
    uint32_t wndproc = gr32(p + 8u);
    uint32_t nameptr = gr32(p + 40u);
    char name[128];
    if (nameptr > 0xFFFFu) guest_wstr(nameptr, name, sizeof(name));
    else snprintf(name, sizeof(name), "#%u", nameptr);
    win_register_class_common(name, wndproc);
    log_append("USER32 RegisterClassExW(\"%s\", wndProc=0x%08X)\n", name, wndproc);
    return win_ret(c, 1u, 0xC001u);
}
static int win_create_window_a(CpuState *c) {
    uint32_t cls = arg(c, 1), title = arg(c, 2);
    char clsname[128], t[512];
    if (cls > 0xFFFFu) guest_cstr(cls, clsname, sizeof(clsname)); else snprintf(clsname, sizeof(clsname), "#%u", cls);
    if (title > 0xFFFFu) guest_cstr(title, t, sizeof(t)); else if (title) snprintf(t, sizeof(t), "#%u", title); else t[0] = '\0';
    uint32_t hwnd = win_create_window_common(arg(c, 8), clsname, t, arg(c, 3),
                                             (int32_t)arg(c, 4), (int32_t)arg(c, 5),
                                             (int32_t)arg(c, 6), (int32_t)arg(c, 7), 0, 0);
    g_window_style = arg(c, 3);
    if (!g_main_title[0]) snprintf(g_main_title, sizeof(g_main_title), "%s", t);
    log_append("USER32 CreateWindowExA(\"%s\", \"%s\", style=0x%08X) -> hwnd=0x%08X\n",
               clsname, t, g_window_style, hwnd);
    return win_ret(c, 12u, hwnd);
}
static int win_get_window_text_w(CpuState *c) {
    char t[512];
    win_window_get_text(arg(c, 0), t, sizeof(t));
    guest_write_wstr(arg(c, 1), t, arg(c, 2));
    return win_ret(c, 3u, (uint32_t)strlen(t));
}
static int win_get_window_text_a(CpuState *c) {
    char t[512];
    win_window_get_text(arg(c, 0), t, sizeof(t));
    guest_write_cstr(arg(c, 1), t, arg(c, 2));
    return win_ret(c, 3u, (uint32_t)strlen(t));
}
static int win_set_window_text_w(CpuState *c) {
    uint32_t p = arg(c, 1);
    if (p) {
        char t[512];
        guest_wstr(p, t, sizeof(t));
        win_window_set_text(arg(c, 0), t);
    }
    return win_ret(c, 2u, 1u);
}
static int win_set_window_text_a(CpuState *c) {
    uint32_t p = arg(c, 1);
    if (p) {
        char t[512];
        guest_cstr(p, t, sizeof(t));
        win_window_set_text(arg(c, 0), t);
    }
    return win_ret(c, 2u, 1u);
}
static int win_get_window_long_w(CpuState *c) {
    return win_ret(c, 2u, win_window_get_long(arg(c, 0), (int32_t)arg(c, 1)));
}
static int win_set_window_long_w(CpuState *c) {
    return win_ret(c, 3u, win_window_set_long(arg(c, 0), (int32_t)arg(c, 1), arg(c, 2)));
}
static int win_window_text_ops(CpuState *c) {
    uint32_t p = arg(c, 0);
    if (gw_valid(p, 16u)) { gw32(p, arg(c, 1)); gw32(p + 4u, arg(c, 2)); gw32(p + 8u, arg(c, 3)); gw32(p + 12u, arg(c, 4)); }
    return win_ret(c, 5u, 1u);
}
#define WIN32_WM_NULL   0x0000u
#define WIN32_WM_QUIT   0x0012u
#define WIN32_WM_TIMER  0x0113u

static uint32_t timer_id_in_use(uint32_t id) {
    for (int i = 0; i < WIN32_MAX_TIMERS; i++) {
        if (g_timers[i].used && g_timers[i].id == id) return 1u;
    }
    return 0u;
}

static int win_set_timer(CpuState *c) {
    uint32_t hwnd = arg(c, 0), id = arg(c, 1), elapse = arg(c, 2), proc = arg(c, 3);
    int slot = -1;
    if (id != 0u) {
        for (int i = 0; i < WIN32_MAX_TIMERS; i++) {
            if (g_timers[i].used && g_timers[i].id == id && g_timers[i].hwnd == hwnd) {
                slot = i;
                break;
            }
        }
    }
    if (slot < 0) {
        for (int i = 0; i < WIN32_MAX_TIMERS; i++) {
            if (!g_timers[i].used) { slot = i; break; }
        }
        if (slot < 0) return win_ret(c, 4u, 0u);
        if (id == 0u) {
            for (int tries = 0; tries < 65536; tries++) {
                uint32_t cand = g_next_timer_id++;
                if (g_next_timer_id == 0u) g_next_timer_id = 1u;
                if (cand != 0u && !timer_id_in_use(cand)) { id = cand; break; }
            }
            if (id == 0u) return win_ret(c, 4u, 0u);
        }
        g_timers[slot].used = 1;
        g_timers[slot].hwnd = hwnd;
        g_timers[slot].id = id;
    }
    g_timers[slot].elapse = elapse == 0u ? 1u : elapse;
    g_timers[slot].proc = proc;
    g_timers[slot].due_ms = now_ms() + (double)g_timers[slot].elapse;
    return win_ret(c, 4u, id);
}

static int win_kill_timer(CpuState *c) {
    uint32_t hwnd = arg(c, 0), id = arg(c, 1);
    for (int i = 0; i < WIN32_MAX_TIMERS; i++) {
        if (g_timers[i].used && g_timers[i].id == id && g_timers[i].hwnd == hwnd) {
            g_timers[i].used = 0;
            return win_ret(c, 2u, 1u);
        }
    }
    return win_ret(c, 2u, 0u);
}

static int win_fill_message(uint32_t msg_ptr, uint32_t hwnd, uint32_t msg, uint32_t wp, uint32_t lp) {
    if (!gw_valid(msg_ptr, 28u)) return 0;
    memset(g_tmnf_guest_base + msg_ptr, 0, 28u);
    gw32(msg_ptr + 0u, hwnd);
    gw32(msg_ptr + 4u, msg);
    gw32(msg_ptr + 8u, wp);
    gw32(msg_ptr + 12u, lp);
    gw32(msg_ptr + 16u, (uint32_t)now_ms());
    pthread_mutex_lock(&g_input_lock);
    int32_t cx = g_cursor_x, cy = g_cursor_y;
    pthread_mutex_unlock(&g_input_lock);
    gw32(msg_ptr + 20u, (uint32_t)cx);
    gw32(msg_ptr + 24u, (uint32_t)cy);
    return 1;
}

static int win_take_input_message(uint32_t msg_ptr, uint32_t hwnd_filter, uint32_t min_msg,
                                  uint32_t max_msg, int remove, uint32_t *out_kind) {
    uint32_t m_hwnd = 0u, m_msg = 0u, m_wp = 0u, m_lp = 0u;
    int found = 0;
    pthread_mutex_lock(&g_input_lock);
    for (int i = 0; i < g_input_msg_count; i++) {
        int idx = (g_input_msg_head + i) % WIN32_INPUT_MSGS;
        Win32InputMsg *m = &g_input_msgs[idx];
        if (hwnd_filter != 0u && m->hwnd != hwnd_filter) continue;
        if (min_msg != 0u && m->msg < min_msg) continue;
        if (max_msg != 0u && m->msg > max_msg) continue;
        m_hwnd = m->hwnd;
        m_msg = m->msg;
        m_wp = m->wp;
        m_lp = m->lp;
        if (remove) {
            for (int j = i; j < g_input_msg_count - 1; j++) {
                int a = (g_input_msg_head + j) % WIN32_INPUT_MSGS;
                int b = (g_input_msg_head + j + 1) % WIN32_INPUT_MSGS;
                g_input_msgs[a] = g_input_msgs[b];
            }
            g_input_msg_count--;
        }
        found = 1;
        break;
    }
    pthread_mutex_unlock(&g_input_lock);
    if (!found) return 0;
    if (!win_fill_message(msg_ptr, m_hwnd, m_msg, m_wp, m_lp)) return 0;
    if (out_kind) *out_kind = m_msg;
    return 1;
}

static int win_take_message(uint32_t msg_ptr, uint32_t hwnd_filter, uint32_t min_msg,
                            uint32_t max_msg, int remove, uint32_t *out_kind) {
    if (win_take_input_message(msg_ptr, hwnd_filter, min_msg, max_msg, remove, out_kind)) return 1;
    if (g_quit_posted && !g_quit_delivered) {
        if (!win_fill_message(msg_ptr, g_main_hwnd, WIN32_WM_QUIT, 0u, 0u)) return 0;
        if (remove) g_quit_delivered = 1;
        if (out_kind) *out_kind = WIN32_WM_QUIT;
        return 1;
    }
    double now = now_ms();
    for (int i = 0; i < WIN32_MAX_TIMERS; i++) {
        WinTimer *t = &g_timers[i];
        if (!t->used || t->due_ms > now) continue;
        if (hwnd_filter != 0u && t->hwnd != hwnd_filter) continue;
        if (min_msg != 0u || max_msg != 0u) {
            if (WIN32_WM_TIMER < min_msg) continue;
            if (max_msg != 0u && WIN32_WM_TIMER > max_msg) continue;
        }
        if (!win_fill_message(msg_ptr, t->hwnd, WIN32_WM_TIMER, t->id, t->proc)) return 0;
        if (remove) {
            double next = now + (double)t->elapse;
            t->due_ms = next > now ? next : now + 1.0;
        }
        if (out_kind) *out_kind = WIN32_WM_TIMER;
        return 1;
    }
    return 0;
}

static int win_peak_message(CpuState *c) {
    uint32_t msg = arg(c, 0), hwnd = arg(c, 1), min_msg = arg(c, 2), max_msg = arg(c, 3);
    uint32_t remove = arg(c, 4);
    int got = win_take_message(msg, hwnd, min_msg, max_msg, (remove & 1u) != 0u, NULL);
    return win_ret(c, 5u, got ? 1u : 0u);
}

static int win_get_message(CpuState *c) {
    uint32_t msg = arg(c, 0), hwnd = arg(c, 1), min_msg = arg(c, 2), max_msg = arg(c, 3);
    uint32_t kind = 0u;
    if (win_take_message(msg, hwnd, min_msg, max_msg, 1, &kind)) {
        return win_ret(c, 4u, kind == WIN32_WM_QUIT ? 0u : 1u);
    }
    /* Blocking GetMessage would freeze the interpreter.  Report a harmless
     * WM_NULL and return 1 so a message loop keeps spinning its frame. */
    (void)win_fill_message(msg, 0u, WIN32_WM_NULL, 0u, 0u);
    /* 0.16.71: a dialog handler waiting in its own modal loop parks here so
     * the app can handle the launcher panel between frame steps. */
    tmnf_core_request_callback_yield();
    return win_ret(c, 4u, 1u);
}

static int win_dispatch_message(CpuState *c) {
    uint32_t p = arg(c, 0);
    if (!gw_valid(p, 16u)) return win_ret(c, 1u, 0u);
    uint32_t hwnd = gr32(p), msg = gr32(p + 4u), wp = gr32(p + 8u), lp = gr32(p + 12u);
    uint32_t r = win_dispatch_to_window(hwnd, msg, wp, lp);
    if ((msg >= 0x0100u && msg <= 0x0109u) || (msg >= 0x0200u && msg <= 0x020Eu)) {
        if (g_input_dispatch_logs < 48) {
            g_input_dispatch_logs++;
            log_append("input dispatch msg=0x%04X wp=0x%08X lp=0x%08X ret=0x%08X\n",
                       msg, wp, lp, r);
        }
    }
    return win_ret(c, 1u, r);
}

/* 0.16.5: between game frames, fire one due timer (or report WM_QUIT) so
 * timers keep running even when the guest is paused at a Present boundary. */
int tmnf_win32_pump_messages(void) {
    if (g_quit_posted && !g_quit_delivered) return 1;
    wininet_pump();
    double now = now_ms();
    for (int i = 0; i < WIN32_MAX_TIMERS; i++) {
        WinTimer *t = &g_timers[i];
        if (!t->used || t->due_ms > now) continue;
        double next = now + (double)t->elapse;
        t->due_ms = next > now ? next : now + 1.0;
        uint32_t args[4];
        args[0] = t->hwnd;
        args[1] = WIN32_WM_TIMER;
        args[2] = t->id;
        args[3] = t->proc;
        if (t->proc) {
            (void)tmnf_core_call_guest(t->proc, args, 4);
        } else if (g_main_wndproc) {
            (void)tmnf_core_call_guest(g_main_wndproc, args, 4);
        }
        break;
    }
    return (g_quit_posted && !g_quit_delivered) ? 1 : 0;
}

static int win_send_message(CpuState *c) {
    uint32_t hwnd = arg(c, 0), msg = arg(c, 1), wp = arg(c, 2), lp = arg(c, 3);
    return win_ret(c, 4u, win_send_to_window(hwnd, msg, wp, lp));
}

static int win_sleep(CpuState *c) { return win_sleep_impl(c, 1u); }
static int win_sleep_ex(CpuState *c) { return win_sleep_impl(c, 2u); }
static int win_wait_for_single(CpuState *c) { return win_wait_for_single_impl(c, 2u); }
static int win_wait_for_single_ex(CpuState *c) { return win_wait_for_single_impl(c, 3u); }
static int win_msg_wait_multi(CpuState *c) {
    for (int i = 0; i < 5; i++) (void)arg(c, i);
    return win_ret(c, 5u, 0u);
}
static int win_char_upper_w(CpuState *c) {
    uint32_t p = arg(c, 0);
    if (p < 0x10000u) {
        uint32_t ch = p;
        if (ch >= 'a' && ch <= 'z') ch -= 32u;
        return win_ret(c, 1u, ch);
    }
    char s[2048]; guest_wstr(p, s, sizeof(s));
    for (size_t i = 0u; s[i]; i++) s[i] = (char)toupper((unsigned char)s[i]);
    guest_write_wstr(p, s, 2048u);
    return win_ret(c, 1u, p);
}
static int win_char_upper_a(CpuState *c) {
    uint32_t p = arg(c, 0);
    if (p < 0x10000u) {
        uint32_t ch = p & 0xFFu;
        if (ch >= 'a' && ch <= 'z') ch -= 32u;
        return win_ret(c, 1u, ch);
    }
    char s[2048]; guest_cstr(p, s, sizeof(s));
    for (size_t i = 0u; s[i]; i++) s[i] = (char)toupper((unsigned char)s[i]);
    guest_write_cstr(p, s, 2048u);
    return win_ret(c, 1u, p);
}
static int win_char_lower_w(CpuState *c) {
    uint32_t p = arg(c, 0);
    if (p < 0x10000u) {
        uint32_t ch = p;
        if (ch >= 'A' && ch <= 'Z') ch += 32u;
        return win_ret(c, 1u, ch);
    }
    char s[2048]; guest_wstr(p, s, sizeof(s));
    for (size_t i = 0u; s[i]; i++) s[i] = (char)tolower((unsigned char)s[i]);
    guest_write_wstr(p, s, 2048u);
    return win_ret(c, 1u, p);
}
static int win_rect_copy(CpuState *c) {
    uint32_t dst = arg(c, 0), src = arg(c, 1);
    for (uint32_t i = 0u; i < 4u; i++) gw32(dst + i * 4u, gr32(src + i * 4u));
    return win_ret(c, 2u, 1u);
}
static int win_rect_empty(CpuState *c) {
    uint32_t r = arg(c, 0);
    for (uint32_t i = 0u; i < 4u; i++) gw32(r + i * 4u, 0u);
    return win_ret(c, 1u, 1u);
}
static int win_cursor_pos(CpuState *c) {
    uint32_t p = arg(c, 0);
    pthread_mutex_lock(&g_input_lock);
    int32_t cx = g_cursor_x, cy = g_cursor_y;
    pthread_mutex_unlock(&g_input_lock);
    if (p) { gw32(p, (uint32_t)cx); gw32(p + 4u, (uint32_t)cy); }
    if (cx != g_cursor_log_x || cy != g_cursor_log_y) {
        g_cursor_log_x = cx;
        g_cursor_log_y = cy;
        win32_input_log_read("GetCursorPos -> %d,%d", (int)cx, (int)cy);
    }
    return win_ret(c, 1u, 1u);
}
/* 0.16.38: Windows ShowCursor keeps a display count: TRUE adds 1, FALSE
 * subtracts 1, and the call returns the new count (negative = hidden). The
 * game's cursor setup at 0x008FAE40 loops ShowCursor(want) until
 * (result >= 0) == want; the old always-0 stub made ShowCursor(FALSE) spin
 * forever (5.8 million calls) as soon as a profile was selected. */
static int win_show_cursor(CpuState *c) {
    if (arg(c, 0)) {
        if (g_cursor_display_count < 32767) g_cursor_display_count++;
    } else {
        if (g_cursor_display_count > -32768) g_cursor_display_count--;
    }
    return win_ret(c, 1u, (uint32_t)g_cursor_display_count);
}
static int win_set_cursor_pos(CpuState *c) {
    int32_t x = (int32_t)arg(c, 0), y = (int32_t)arg(c, 1);
    pthread_mutex_lock(&g_input_lock);
    win32_set_cursor_locked(x, y);
    int32_t cx = g_cursor_x, cy = g_cursor_y;
    pthread_mutex_unlock(&g_input_lock);
    if (g_input_read_logs < 64) {
        g_input_read_logs++;
        log_append("input SetCursorPos(%d,%d) -> %d,%d\n",
                   (int)x, (int)y, (int)cx, (int)cy);
    }
    return win_ret(c, 2u, 1u);
}
static int win_get_keyboard_state(CpuState *c) {
    uint32_t p = arg(c, 0);
    uint8_t keys[256];
    pthread_mutex_lock(&g_input_lock);
    memcpy(keys, g_key_state, sizeof(keys));
    pthread_mutex_unlock(&g_input_lock);
    if (gw_valid(p, 256u) && g_tmnf_guest_base) memcpy(g_tmnf_guest_base + p, keys, 256u);
    else gzero(p, 256u);
    int down = 0;
    uint32_t first = 0u;
    for (uint32_t vk = 0u; vk < 256u; vk++) {
        if (keys[vk] & 0x80u) {
            if (!down) first = vk;
            down++;
        }
    }
    if (down > 0 && g_input_read_logs < 48) {
        g_input_read_logs++;
        log_append("input read GetKeyboardState -> %d keys down first=0x%02X\n",
                   down, (unsigned)first);
    }
    return win_ret(c, 1u, 1u);
}
static int win_set_keyboard_state(CpuState *c) {
    uint32_t p = arg(c, 0);
    if (gw_valid(p, 256u) && g_tmnf_guest_base) {
        uint8_t keys[256];
        memcpy(keys, g_tmnf_guest_base + p, 256u);
        pthread_mutex_lock(&g_input_lock);
        memcpy(g_key_state, keys, 256u);
        pthread_mutex_unlock(&g_input_lock);
    }
    return win_ret(c, 1u, 1u);
}
static int win_get_key_state(CpuState *c) {
    uint32_t vk = arg(c, 0) & 0xFFu;
    pthread_mutex_lock(&g_input_lock);
    uint8_t ks = g_key_state[vk];
    pthread_mutex_unlock(&g_input_lock);
    uint32_t r = (ks & 0x80u) ? 0x8000u : 0u;
    if (r && g_input_read_logs < 48) {
        g_input_read_logs++;
        log_append("input read GetKeyState(0x%02X) -> 0x%04X\n", (unsigned)vk, r);
    }
    return win_ret(c, 1u, r);
}
static int win_get_async_key_state(CpuState *c) {
    uint32_t vk = arg(c, 0) & 0xFFu;
    pthread_mutex_lock(&g_input_lock);
    uint8_t ks = g_key_state[vk];
    pthread_mutex_unlock(&g_input_lock);
    uint32_t r = (ks & 0x80u) ? 0x8001u : 0u;
    if (r && g_input_read_logs < 48) {
        g_input_read_logs++;
        log_append("input read GetAsyncKeyState(0x%02X) -> 0x%04X\n", (unsigned)vk, r);
    }
    return win_ret(c, 1u, r);
}
static int win_get_async_key_state2(CpuState *c) { (void)arg(c, 0); return win_ret(c, 1u, 0u); }

/* ADVAPI32 */
static int win_reg_create_key_ex(CpuState *c) {
    if (arg(c, 7)) gw32(arg(c, 7), 0x90001u);
    return win_ret(c, 9u, 0u);
}
static int win_reg_return(CpuState *c) {
    (void)c;
    return 0;
}
static int win_reg_success(CpuState *c) { return win_ret(c, 0u, 0u); }
static int win_reg_delete_key(CpuState *c) { return win_ret(c, 2u, 0u); }
static int win_reg_enum_key(CpuState *c) { return win_ret(c, 8u, 259u); }
static int win_reg_query_info(CpuState *c) { return win_ret(c, 12u, 0u); }
static int win_reg_create_key(CpuState *c) {
    if (arg(c, 2)) gw32(arg(c, 2), 0x90003u);
    return win_ret(c, 3u, 0u);
}
static int win_get_user_name_w(CpuState *c) {
    uint32_t buf = arg(c, 0), len_ptr = arg(c, 1);
    uint32_t cap = len_ptr ? gr32(len_ptr) : 0u;
    const char *val = "Player";
    guest_write_wstr(buf, val, cap);
    if (len_ptr) gw32(len_ptr, (uint32_t)strlen(val) + 1u);
    return win_ret(c, 2u, 1u);
}
static int win_get_user_name_a(CpuState *c) {
    uint32_t buf = arg(c, 0), len_ptr = arg(c, 1);
    uint32_t cap = len_ptr ? gr32(len_ptr) : 0u;
    const char *val = "Player";
    guest_write_cstr(buf, val, cap);
    if (len_ptr) gw32(len_ptr, (uint32_t)strlen(val) + 1u);
    return win_ret(c, 2u, 1u);
}
static int win_crypt_acquire(CpuState *c) {
    if (arg(c, 0)) gw32(arg(c, 0), 0x90002u);
    return win_ret(c, 5u, 1u);
}
static int win_crypt_gen_random(CpuState *c) {
    uint32_t h = arg(c, 0), len = arg(c, 1), buf = arg(c, 2);
    (void)h;
    if (gw_valid(buf, len)) {
        for (uint32_t i = 0u; i < len; i++) {
            uint32_t r = random_u32();
            gw8(buf + i, (uint8_t)(r >> 16));
        }
    }
    return win_ret(c, 3u, 1u);
}
static int win_rtl_gen_random(CpuState *c) {
    uint32_t buf = arg(c, 0), len = arg(c, 1);
    if (gw_valid(buf, len)) {
        for (uint32_t i = 0u; i < len; i++) gw8(buf + i, (uint8_t)(random_u32() >> 16));
    }
    return win_ret(c, 2u, 1u);
}
static int win_get_window_thread_process_id(CpuState *c) {
    if (arg(c, 1)) gw32(arg(c, 1), 1000u);
    return win_ret(c, 2u, 1004u);
}
static int win_crypt_release(CpuState *c) { return win_ret(c, 2u, 1u); }
static int win_open_process_token(CpuState *c) {
    if (arg(c, 2)) gw32(arg(c, 2), 0x90004u);
    return win_ret(c, 3u, 1u);
}
static int win_get_token_information(CpuState *c) { return win_ret(c, 5u, 0u); }
static int win_lookup_privilege(CpuState *c) { return win_ret(c, 3u, 1u); }
static int win_adjust_token_privileges(CpuState *c) { return win_ret(c, 6u, 1u); }
static int win_event_register(CpuState *c) {
    if (arg(c, 3)) gw32(arg(c, 3), 0x90005u);
    return win_ret(c, 4u, 0u);
}
static int win_event_write(CpuState *c) { return win_ret(c, 4u, 0u); }
static int win_event_unregister(CpuState *c) { return win_ret(c, 1u, 0u); }

/* SHELL32 / SHFOLDER */
/* 0.16.29: return the right folder for each CSIDL. The TMNF user data root
 * lives under Documents (CGameCtnApp::GetWritableDir), so CSIDL_PERSONAL must
 * be C:\Users\Player\Documents; returning AppData\Roaming for every CSIDL
 * made the game look for its profile and avatar folders in the wrong place. */
static const char *win_shell_folder_path(uint32_t csidl) {
    switch (csidl & 0xFFu) {
        case 0x05u: case 0x0Cu: return "C:\\Users\\Player\\Documents"; /* PERSONAL/MYDOCUMENTS */
        case 0x1Au: return "C:\\Users\\Player\\AppData\\Roaming"; /* APPDATA */
        case 0x1Cu: return "C:\\Users\\Player\\AppData\\Local"; /* LOCAL_APPDATA */
        case 0x28u: return "C:\\Users\\Player"; /* PROFILE */
        case 0x23u: return "C:\\ProgramData"; /* COMMON_APPDATA */
        case 0x24u: return "C:\\Windows"; /* WINDOWS */
        case 0x25u: return "C:\\Windows\\System32"; /* SYSTEM */
        case 0x26u: return "C:\\Program Files"; /* PROGRAM_FILES */
        case 0x27u: return "C:\\Users\\Player\\Pictures"; /* MYPICTURES */
        case 0x10u: return "C:\\Users\\Player\\Desktop"; /* DESKTOPDIRECTORY */
        case 0x15u: return "C:\\Users\\Player\\AppData\\Roaming\\Microsoft\\Windows\\Templates";
        case 0x2Eu: return "C:\\Users\\Public\\Documents"; /* COMMON_DOCUMENTS */
        default: return "C:\\Users\\Player\\AppData\\Roaming";
    }
}
static int win_sh_get_folder_path_w(CpuState *c) {
    guest_write_wstr(arg(c, 4), win_shell_folder_path(arg(c, 1)), 260u);
    return win_ret(c, 5u, 0u);
}
static int win_sh_get_folder_path_a(CpuState *c) {
    guest_write_cstr(arg(c, 4), win_shell_folder_path(arg(c, 1)), 260u);
    return win_ret(c, 5u, 0u);
}
static int win_command_line_to_argv_w(CpuState *c) {
    char cmd[1024]; guest_wstr(arg(c, 0), cmd, sizeof(cmd));
    char parts[32][256];
    int count = 0;
    const char *p = cmd;
    while (*p && count < 32) {
        while (*p == ' ' || *p == '\t') p++;
        if (!*p) break;
        size_t n = 0u;
        if (*p == '"') {
            p++;
            while (*p && *p != '"' && n + 1u < sizeof(parts[0])) parts[count][n++] = *p++;
            if (*p == '"') p++;
        } else {
            while (*p && *p != ' ' && *p != '\t' && n + 1u < sizeof(parts[0])) parts[count][n++] = *p++;
        }
        parts[count][n] = 0;
        count++;
    }
    uint32_t argv = heap_alloc_size((uint32_t)(count + 1) * 4u, 1);
    if (!argv) return win_ret(c, 2u, 0u);
    for (int i = 0; i < count; i++) {
        uint32_t sp = heap_alloc_size(((uint32_t)strlen(parts[i]) + 1u) * 2u, 1);
        if (sp) guest_write_wstr(sp, parts[i], (uint32_t)strlen(parts[i]) + 1u);
        gw32(argv + (uint32_t)i * 4u, sp);
    }
    if (arg(c, 1)) gw32(arg(c, 1), (uint32_t)count);
    return win_ret(c, 2u, argv);
}

/* OLEAUT32 */
static int win_sys_alloc_string(CpuState *c) {
    char s[2048]; guest_wstr(arg(c, 0), s, sizeof(s));
    uint32_t bytes = ((uint32_t)strlen(s) + 1u) * 2u;
    uint32_t ptr = heap_alloc_size(bytes, 1);
    if (ptr) guest_write_wstr(ptr, s, (uint32_t)strlen(s) + 1u);
    return win_ret(c, 1u, ptr);
}
static int win_sys_free_string(CpuState *c) { return win_ret(c, 1u, 0u); }
static int win_variant_init(CpuState *c) {
    uint32_t p = arg(c, 0);
    if (gw_valid(p, 16u)) memset(g_tmnf_guest_base + p, 0, 16u);
    return win_ret(c, 1u, 0u);
}
static int win_variant_clear(CpuState *c) {
    uint32_t p = arg(c, 0);
    if (gw_valid(p, 16u)) memset(g_tmnf_guest_base + p, 0, 16u);
    return win_ret(c, 1u, 0u);
}

/* IPHLPAPI */
static void win_ipv4_text(uint32_t ip, char out[32]) {
    snprintf(out, 32, "%u.%u.%u.%u",
             (unsigned)((ip >> 24) & 0xFFu), (unsigned)((ip >> 16) & 0xFFu),
             (unsigned)((ip >> 8) & 0xFFu), (unsigned)(ip & 0xFFu));
}
static int win_get_adapters_info(CpuState *c) {
    uint32_t out = arg(c, 0), lenptr = arg(c, 1);
    const uint32_t need = 640u;
    if (!lenptr) { g_last_error = 87u; return win_ret(c, 2u, 87u); }
    uint32_t cap = gr32(lenptr);
    if (!out || cap < need) { gw32(lenptr, need); return win_ret(c, 2u, 111u); }
    gzero(out, need);
    uint32_t ip = tmnf_net_local_ipv4();
    char ip_text[32], mask_text[32] = "255.255.255.0";
    win_ipv4_text(ip, ip_text);
    uint32_t gw = (ip & 0xFFFFFF00u) | 1u;
    char gw_text[32];
    win_ipv4_text(gw, gw_text);
    gw32(out + 0u, 0u);
    gw32(out + 4u, 1u);
    guest_write_cstr(out + 8u, "{TMNF-NATIVE-ADAPTER-0001}", 260u);
    guest_write_cstr(out + 268u, "Native Virtual Ethernet Adapter", 132u);
    gw32(out + 400u, 6u);
    gw8(out + 404u, 0x02); gw8(out + 405u, 0x54); gw8(out + 406u, 0x4Du);
    gw8(out + 407u, 0x4Eu); gw8(out + 408u, 0x46u); gw8(out + 409u, 0x01u);
    gw32(out + 412u, 1u);
    gw32(out + 416u, 6u);
    gw32(out + 420u, 1u);
    guest_write_cstr(out + 432u, ip_text, 16u);
    guest_write_cstr(out + 448u, mask_text, 16u);
    guest_write_cstr(out + 472u, gw_text, 16u);
    guest_write_cstr(out + 488u, mask_text, 16u);
    gw32(lenptr, need);
    g_last_error = 0u;
    static int adapter_logs = 0;
    if (adapter_logs++ < 4) {
        log_append("IPHLPAPI GetAdaptersInfo -> 0 (ip=%s)\n", ip_text);
    }
    return win_ret(c, 2u, 0u);
}
static int win_get_network_params(CpuState *c) {
    uint32_t out = arg(c, 0), lenptr = arg(c, 1);
    const uint32_t need = 584u;
    if (!lenptr) { g_last_error = 87u; return win_ret(c, 2u, 87u); }
    uint32_t cap = gr32(lenptr);
    if (!out || cap < need) { gw32(lenptr, need); g_last_error = 111u; return win_ret(c, 2u, 111u); }
    gzero(out, need);
    uint32_t ip = tmnf_net_local_ipv4();
    uint32_t gw = (ip & 0xFFFFFF00u) | 1u;
    char gw_text[32];
    win_ipv4_text(gw, gw_text);
    guest_write_cstr(out + 0u, "tmnf", 132u);
    guest_write_cstr(out + 132u, "", 132u);
    gw32(out + 264u, 0u);
    guest_write_cstr(out + 272u, gw_text, 16u);
    guest_write_cstr(out + 288u, "255.255.255.0", 16u);
    gw32(out + 308u, 1u);
    guest_write_cstr(out + 312u, "", 260u);
    gw32(out + 572u, 0u);
    gw32(out + 576u, 0u);
    gw32(out + 580u, 1u);
    gw32(lenptr, need);
    g_last_error = 0u;
    return win_ret(c, 2u, 0u);
}
static int win_get_ip_addr_table(CpuState *c) {
    uint32_t out = arg(c, 0), lenptr = arg(c, 1);
    const uint32_t need = 28u;
    if (!lenptr) { g_last_error = 87u; return win_ret(c, 3u, 87u); }
    uint32_t cap = gr32(lenptr);
    if (!out || cap < need) { gw32(lenptr, need); g_last_error = 122u; return win_ret(c, 3u, 122u); }
    gzero(out, need);
    uint32_t ip = tmnf_net_local_ipv4();
    uint32_t mask = 0xFFFFFF00u;
    gw32(out + 0u, 1u);
    gw32(out + 4u, htonl(ip));
    gw32(out + 8u, 1u);
    gw32(out + 12u, htonl(mask));
    gw32(out + 16u, htonl(ip | (~mask)));
    gw32(out + 20u, 1500u);
    gw16(out + 24u, 1u);
    gw16(out + 26u, 0u);
    gw32(lenptr, need);
    g_last_error = 0u;
    return win_ret(c, 3u, 0u);
}
static int win_get_number_of_interfaces(CpuState *c) {
    uint32_t p = arg(c, 0);
    if (p && gw_valid(p, 4u)) gw32(p, 1u);
    g_last_error = 0u;
    return win_ret(c, 1u, 0u);
}
static int win_get_best_interface(CpuState *c) {
    uint32_t p = arg(c, 1);
    if (p && gw_valid(p, 4u)) gw32(p, 1u);
    g_last_error = 0u;
    return win_ret(c, 2u, 0u);
}

static int win_ole_coinitialize(CpuState *c) { (void)arg(c, 0); return win_ret(c, 1u, 0u); }
static int win_ole_couninitialize(CpuState *c) { (void)c; return win_ret_noargs(c, 0u); }
static int win_ole_cocreateinstance(CpuState *c) { return win_ret(c, 5u, 0x80040154u); }
static int win_ole_coinitialize_ex(CpuState *c) { (void)arg(c, 0); (void)arg(c, 1); return win_ret(c, 2u, 0u); }
static int win_ole_cocreate_guid(CpuState *c) {
    uint32_t p = arg(c, 0);
    if (gw_valid(p, 16u)) {
        for (uint32_t i = 0u; i < 16u; i++) gw8(p + i, (uint8_t)(random_u32() >> 16));
        gw8(p + 7u, (uint8_t)((gr8(p + 7u) & 0x0Fu) | 0x40u));  /* version 4 */
        gw8(p + 8u, (uint8_t)((gr8(p + 8u) & 0x3Fu) | 0x80u));  /* RFC 4122 variant */
    }
    log_append("OLE32 CoCreateGuid -> 0\n");
    return win_ret(c, 1u, 0u);
}
static int win_ole_task_alloc(CpuState *c) { return win_ret(c, 1u, heap_alloc_size(arg(c, 0), 0)); }
static int win_ole_task_free(CpuState *c) { (void)arg(c, 0); return win_ret(c, 1u, 0u); }

/* ---- RPCRT4: GUID strings, RPC string free, UUID create (0.14.0) ----------
 * UuidToStringA was the 0.13.0 stop: the game calls it with 2 args (REFGUID,
 * unsigned char **) and needs a lowercase xxxxxxxx-xxxx-xxxx-xxxx-xxxxxxxxxxxx
 * string in a block that RpcStringFreeA clears. */
#define RPC_S_OK            0u
#define RPC_S_INVALID_UUID  1719u

static void win_make_guid(uint8_t g[16]) {
    uint32_t mix = (uint32_t)(now_ms() * 1000.0) ^ g_pointer_cookie ^ random_u32();
    for (int i = 0; i < 16; i++) {
        mix ^= mix << 13; mix ^= mix >> 17; mix ^= mix << 5;
        mix += random_u32();
        g[i] = (uint8_t)(mix >> 24);
    }
    g[7] = (uint8_t)((g[7] & 0x0Fu) | 0x40u);  /* version 4 */
    g[8] = (uint8_t)((g[8] & 0x3Fu) | 0x80u);  /* RFC 4122 variant */
}

static void win_guid_to_string(const uint8_t g[16], char out[37]) {
    static const char hex[] = "0123456789abcdef";
    int o = 0;
    for (int i = 0; i < 4; i++) { uint8_t b = g[3 - i]; out[o++] = hex[b >> 4]; out[o++] = hex[b & 15]; }
    out[o++] = '-';
    for (int i = 0; i < 2; i++) { uint8_t b = g[5 - i]; out[o++] = hex[b >> 4]; out[o++] = hex[b & 15]; }
    out[o++] = '-';
    for (int i = 0; i < 2; i++) { uint8_t b = g[7 - i]; out[o++] = hex[b >> 4]; out[o++] = hex[b & 15]; }
    out[o++] = '-';
    for (int i = 0; i < 2; i++) { uint8_t b = g[8 + i]; out[o++] = hex[b >> 4]; out[o++] = hex[b & 15]; }
    out[o++] = '-';
    for (int i = 0; i < 6; i++) { uint8_t b = g[10 + i]; out[o++] = hex[b >> 4]; out[o++] = hex[b & 15]; }
    out[o] = '\0';
}

static int win_rpc_hex_digit(char ch) {
    if (ch >= '0' && ch <= '9') return ch - '0';
    if (ch >= 'a' && ch <= 'f') return ch - 'a' + 10;
    if (ch >= 'A' && ch <= 'F') return ch - 'A' + 10;
    return -1;
}
static int win_rpc_hex_byte(const char *s, uint8_t *out) {
    int hi = win_rpc_hex_digit(s[0]), lo = win_rpc_hex_digit(s[1]);
    if (hi < 0 || lo < 0) return 0;
    *out = (uint8_t)((hi << 4) | lo);
    return 1;
}
static int win_rpc_guid_from_string(const char *s, uint8_t g[16]) {
    if (!s || strlen(s) < 36u) return 0;
    if (s[8] != '-' || s[13] != '-' || s[18] != '-' || s[23] != '-') return 0;
    if (!win_rpc_hex_byte(s + 0, &g[3]) || !win_rpc_hex_byte(s + 2, &g[2]) ||
        !win_rpc_hex_byte(s + 4, &g[1]) || !win_rpc_hex_byte(s + 6, &g[0])) return 0;
    if (!win_rpc_hex_byte(s + 9, &g[5]) || !win_rpc_hex_byte(s + 11, &g[4])) return 0;
    if (!win_rpc_hex_byte(s + 14, &g[7]) || !win_rpc_hex_byte(s + 16, &g[6])) return 0;
    if (!win_rpc_hex_byte(s + 19, &g[8]) || !win_rpc_hex_byte(s + 21, &g[9])) return 0;
    for (int i = 0; i < 6; i++) {
        if (!win_rpc_hex_byte(s + 24 + i * 2, &g[10 + i])) return 0;
    }
    return 1;
}

static int win_rpc_uuid_to_string_a(CpuState *c) {
    uint32_t uuid_ptr = arg(c, 0), out_ptr = arg(c, 1);
    uint8_t g[16];
    for (int i = 0; i < 16; i++) g[i] = gr8(uuid_ptr + (uint32_t)i);
    char str[37];
    win_guid_to_string(g, str);
    uint32_t s = heap_alloc_size(37u, 1);
    if (!s) {
        if (out_ptr) gw32(out_ptr, 0u);
        log_append("RPCRT4 UuidToStringA(%s) -> 0x%08X (out of memory)\n", str, 14u);
        return win_ret(c, 2u, 14u);
    }
    guest_write_cstr(s, str, 37u);
    if (out_ptr) gw32(out_ptr, s);
    log_append("RPCRT4 UuidToStringA(%s) -> 0 (string 0x%08X)\n", str, s);
    return win_ret(c, 2u, RPC_S_OK);
}
static int win_rpc_uuid_to_string_w(CpuState *c) {
    uint32_t uuid_ptr = arg(c, 0), out_ptr = arg(c, 1);
    uint8_t g[16];
    for (int i = 0; i < 16; i++) g[i] = gr8(uuid_ptr + (uint32_t)i);
    char str[37];
    win_guid_to_string(g, str);
    uint32_t s = heap_alloc_size(74u, 1);
    if (!s) {
        if (out_ptr) gw32(out_ptr, 0u);
        log_append("RPCRT4 UuidToStringW(%s) -> 0x%08X (out of memory)\n", str, 14u);
        return win_ret(c, 2u, 14u);
    }
    for (int i = 0; i < 37; i++) gw16(s + (uint32_t)i * 2u, (uint16_t)(uint8_t)str[i]);
    if (out_ptr) gw32(out_ptr, s);
    log_append("RPCRT4 UuidToStringW(%s) -> 0 (string 0x%08X)\n", str, s);
    return win_ret(c, 2u, RPC_S_OK);
}
static int win_rpc_string_free_a(CpuState *c) {
    uint32_t pp = arg(c, 0);
    uint32_t s = 0u;
    if (pp) { s = gr32(pp); gw32(pp, 0u); }
    log_append("RPCRT4 RpcStringFreeA(0x%08X) -> 0\n", s);
    return win_ret(c, 1u, RPC_S_OK);
}
static int win_rpc_string_free_w(CpuState *c) {
    uint32_t pp = arg(c, 0);
    uint32_t s = 0u;
    if (pp) { s = gr32(pp); gw32(pp, 0u); }
    log_append("RPCRT4 RpcStringFreeW(0x%08X) -> 0\n", s);
    return win_ret(c, 1u, RPC_S_OK);
}
static int win_rpc_uuid_from_string_a(CpuState *c) {
    char s[128]; guest_cstr(arg(c, 0), s, sizeof(s));
    uint32_t uuid_ptr = arg(c, 1);
    uint8_t g[16];
    if (!win_rpc_guid_from_string(s, g)) {
        log_append("RPCRT4 UuidFromStringA(\"%s\") -> 0x%08X (invalid)\n", s, RPC_S_INVALID_UUID);
        return win_ret(c, 2u, RPC_S_INVALID_UUID);
    }
    if (uuid_ptr) for (int i = 0; i < 16; i++) gw8(uuid_ptr + (uint32_t)i, g[i]);
    log_append("RPCRT4 UuidFromStringA(\"%s\") -> 0\n", s);
    return win_ret(c, 2u, RPC_S_OK);
}
static int win_rpc_uuid_from_string_w(CpuState *c) {
    char s[128]; guest_wstr(arg(c, 0), s, sizeof(s));
    uint32_t uuid_ptr = arg(c, 1);
    uint8_t g[16];
    if (!win_rpc_guid_from_string(s, g)) {
        log_append("RPCRT4 UuidFromStringW(\"%s\") -> 0x%08X (invalid)\n", s, RPC_S_INVALID_UUID);
        return win_ret(c, 2u, RPC_S_INVALID_UUID);
    }
    if (uuid_ptr) for (int i = 0; i < 16; i++) gw8(uuid_ptr + (uint32_t)i, g[i]);
    log_append("RPCRT4 UuidFromStringW(\"%s\") -> 0\n", s);
    return win_ret(c, 2u, RPC_S_OK);
}
static int win_rpc_uuid_create(CpuState *c) {
    uint32_t p = arg(c, 0);
    uint8_t g[16];
    win_make_guid(g);
    for (int i = 0; i < 16; i++) gw8(p + (uint32_t)i, g[i]);
    char str[37];
    win_guid_to_string(g, str);
    log_append("RPCRT4 UuidCreate -> 0 (%s)\n", str);
    return win_ret(c, 1u, RPC_S_OK);
}
static int win_rpc_uuid_create_nil(CpuState *c) {
    uint32_t p = arg(c, 0);
    if (p) gzero(p, 16u);
    log_append("RPCRT4 UuidCreateNil -> 0 (00000000-0000-0000-0000-000000000000)\n");
    return win_ret(c, 1u, RPC_S_OK);
}
static int win_rpc_uuid_compare(CpuState *c) {
    uint32_t a = arg(c, 0), b = arg(c, 1), status = arg(c, 2);
    static const int order[16] = { 3, 2, 1, 0, 5, 4, 7, 6, 8, 9, 10, 11, 12, 13, 14, 15 };
    int r = 0;
    for (int i = 0; i < 16 && r == 0; i++) {
        int va = gr8(a + (uint32_t)order[i]), vb = gr8(b + (uint32_t)order[i]);
        if (va < vb) r = -1;
        else if (va > vb) r = 1;
    }
    if (status) gw32(status, RPC_S_OK);
    log_append("RPCRT4 UuidCompare -> %d\n", r);
    return win_ret(c, 3u, (uint32_t)(int32_t)r);
}
static int win_rpc_uuid_equal(CpuState *c) {
    uint32_t a = arg(c, 0), b = arg(c, 1), status = arg(c, 2);
    int same = 1;
    for (int i = 0; i < 16; i++) {
        if (gr8(a + (uint32_t)i) != gr8(b + (uint32_t)i)) { same = 0; break; }
    }
    if (status) gw32(status, RPC_S_OK);
    log_append("RPCRT4 UuidEqual -> %d\n", same);
    return win_ret(c, 3u, (uint32_t)same);
}
static int win_rpc_uuid_is_nil(CpuState *c) {
    uint32_t p = arg(c, 0), status = arg(c, 1);
    int nil = 1;
    for (int i = 0; i < 16; i++) {
        if (gr8(p + (uint32_t)i) != 0u) { nil = 0; break; }
    }
    if (status) gw32(status, RPC_S_OK);
    log_append("RPCRT4 UuidIsNil -> %d\n", nil);
    return win_ret(c, 2u, (uint32_t)nil);
}
static int win_rpc_uuid_hash(CpuState *c) {
    uint32_t p = arg(c, 0), status = arg(c, 1);
    uint32_t h = 2166136261u;
    for (int i = 0; i < 16; i++) {
        h ^= gr8(p + (uint32_t)i);
        h *= 16777619u;
    }
    if (status) gw32(status, RPC_S_OK);
    log_append("RPCRT4 UuidHash -> 0x%08X\n", h);
    return win_ret(c, 2u, h);
}

/* ---- binkw32: Bink 1.x video (RAD Game Tools) ----------------------------
 * TmForever.exe imports these by their stdcall-decorated names (@N = args * 4).
 * There is no video playback yet: every call logs one line and returns a
 * harmless value (1 / 0 / NULL). The stack pops match the @N suffix exactly. */
static void *g_bink_sound_open = NULL;
static void *g_bink_sound_param = NULL;

static int win_bink_set_sound_system(CpuState *c) {
    uint32_t open = arg(c, 0), param = arg(c, 1);
    g_bink_sound_open = (void *)(uintptr_t)open;
    g_bink_sound_param = (void *)(uintptr_t)param;
    log_append("BINK BinkSetSoundSystem(open=0x%08X, param=0x%08X) -> 1 (stored)\n", open, param);
    return win_ret(c, 2u, 1u);
}
static int win_bink_open(CpuState *c) {
    char name[260]; guest_cstr(arg(c, 0), name, sizeof(name));
    log_append("BINK BinkOpen(\"%s\", flags=0x%08X) -> NULL\n", name, arg(c, 1));
    return win_ret(c, 2u, 0u);
}
static int win_bink_close(CpuState *c) {
    log_append("BINK BinkClose(0x%08X) -> 0\n", arg(c, 0));
    return win_ret(c, 1u, 0u);
}
static int win_bink_wait(CpuState *c) {
    log_append("BINK BinkWait(0x%08X) -> 0 (ready)\n", arg(c, 0));
    return win_ret(c, 1u, 0u);
}
static int win_bink_do_frame(CpuState *c) {
    log_append("BINK BinkDoFrame(0x%08X) -> 0\n", arg(c, 0));
    return win_ret(c, 1u, 0u);
}
static int win_bink_next_frame(CpuState *c) {
    log_append("BINK BinkNextFrame(0x%08X) -> 0\n", arg(c, 0));
    return win_ret(c, 1u, 0u);
}
static int win_bink_copy_to_buffer(CpuState *c) {
    log_append("BINK BinkCopyToBuffer(0x%08X) -> 0\n", arg(c, 0));
    return win_ret(c, 7u, 0u);
}
static int win_bink_copy_to_buffer_rect(CpuState *c) {
    log_append("BINK BinkCopyToBufferRect(0x%08X) -> 0\n", arg(c, 0));
    return win_ret(c, 11u, 0u);
}
static int win_bink_pause(CpuState *c) {
    log_append("BINK BinkPause(0x%08X, %u) -> 0\n", arg(c, 0), arg(c, 1));
    return win_ret(c, 2u, 0u);
}
static int win_bink_set_volume(CpuState *c) {
    log_append("BINK BinkSetVolume(0x%08X, %u) -> 0\n", arg(c, 0), arg(c, 1));
    return win_ret(c, 2u, 0u);
}
static int win_bink_set_pan(CpuState *c) {
    log_append("BINK BinkSetPan(0x%08X, %u) -> 0\n", arg(c, 0), arg(c, 1));
    return win_ret(c, 2u, 0u);
}
static int win_bink_set_sound_on_off(CpuState *c) {
    log_append("BINK BinkSetSoundOnOff(0x%08X, %u) -> 0\n", arg(c, 0), arg(c, 1));
    return win_ret(c, 2u, 0u);
}
static int win_bink_set_sound_track(CpuState *c) {
    log_append("BINK BinkSetSoundTrack(count=%u, tracks=0x%08X) -> 0\n", arg(c, 0), arg(c, 1));
    return win_ret(c, 2u, 0u);
}
static int win_bink_set_mix_bins(CpuState *c) {
    log_append("BINK BinkSetMixBins(0x%08X, track=%u) -> 0\n", arg(c, 0), arg(c, 1));
    return win_ret(c, 4u, 0u);
}
static int win_bink_set_mix_bin_volumes(CpuState *c) {
    log_append("BINK BinkSetMixBinVolumes(0x%08X, track=%u) -> 0\n", arg(c, 0), arg(c, 1));
    return win_ret(c, 4u, 0u);
}
static int win_bink_goto(CpuState *c) {
    log_append("BINK BinkGoto(0x%08X, frame=%u, flags=0x%08X) -> 0\n", arg(c, 0), arg(c, 1), arg(c, 2));
    return win_ret(c, 3u, 0u);
}
static int win_bink_set_frame_rate(CpuState *c) {
    log_append("BINK BinkSetFrameRate(fps=%u, us_per_frame=%u) -> 0\n", arg(c, 0), arg(c, 1));
    return win_ret(c, 2u, 0u);
}
static int win_bink_set_memory(CpuState *c) {
    log_append("BINK BinkSetMemory(open=0x%08X, close=0x%08X) -> 0\n", arg(c, 0), arg(c, 1));
    return win_ret(c, 2u, 0u);
}
static int win_bink_get_error(CpuState *c) {
    log_append("BINK BinkGetError -> 0\n");
    return win_ret(c, 0u, 0u);
}
static int win_bink_version(CpuState *c) {
    log_append("BINK BinkVersion -> 0\n");
    return win_ret(c, 0u, 0u);
}
static int win_bink_set_io_size(CpuState *c) {
    log_append("BINK BinkSetIOSize(%u) -> 0\n", arg(c, 0));
    return win_ret(c, 1u, 0u);
}
static int win_bink_should_skip(CpuState *c) {
    log_append("BINK BinkShouldSkip(0x%08X) -> 0\n", arg(c, 0));
    return win_ret(c, 1u, 0u);
}
static int win_bink_dd_surface_type(CpuState *c) {
    log_append("BINK BinkDDSurfaceType(0x%08X) -> 0 (unknown)\n", arg(c, 0));
    return win_ret(c, 1u, 0u);
}
static int win_bink_set_video_on_off(CpuState *c) {
    log_append("BINK BinkSetVideoOnOff(0x%08X, %u) -> 0\n", arg(c, 0), arg(c, 1));
    return win_ret(c, 2u, 0u);
}
static int win_bink_open_direct_sound(CpuState *c) {
    log_append("BINK BinkOpenDirectSound(0x%08X) -> NULL\n", arg(c, 0));
    return win_ret(c, 1u, 0u);
}
static int win_bink_open_miles(CpuState *c) {
    log_append("BINK BinkOpenMiles(0x%08X) -> NULL\n", arg(c, 0));
    return win_ret(c, 1u, 0u);
}
static int win_bink_open_wave_out(CpuState *c) {
    log_append("BINK BinkOpenWaveOut(0x%08X) -> NULL\n", arg(c, 0));
    return win_ret(c, 1u, 0u);
}
static int win_bink_open_xaudio2(CpuState *c) {
    log_append("BINK BinkOpenXAudio2(0x%08X) -> NULL\n", arg(c, 0));
    return win_ret(c, 1u, 0u);
}
static int win_bink_logo_address(CpuState *c) {
    log_append("BINK BinkLogoAddress -> NULL\n");
    return win_ret(c, 0u, 0u);
}
static int win_bink_service(CpuState *c) {
    log_append("BINK BinkService(0x%08X) -> 0\n", arg(c, 0));
    return win_ret(c, 1u, 0u);
}
static int win_bink_get_summary(CpuState *c) {
    uint32_t p = arg(c, 1);
    if (p && gw_valid(p, 48u)) gzero(p, 48u);
    log_append("BINK BinkGetSummary(0x%08X) -> 0\n", arg(c, 0));
    return win_ret(c, 2u, 0u);
}
static int win_bink_get_rects(CpuState *c) {
    log_append("BINK BinkGetRects(0x%08X, flags=0x%08X) -> 0\n", arg(c, 0), arg(c, 1));
    return win_ret(c, 2u, 0u);
}
static int win_bink_register_frame_buffers(CpuState *c) {
    log_append("BINK BinkRegisterFrameBuffers(0x%08X, count=%u) -> 0\n", arg(c, 0), arg(c, 1));
    return win_ret(c, 3u, 0u);
}
static int win_bink_get_frame_buffers_info(CpuState *c) {
    log_append("BINK BinkGetFrameBuffersInfo(0x%08X) -> 0\n", arg(c, 0));
    return win_ret(c, 2u, 0u);
}
static int win_bink_is_software_cursor(CpuState *c) {
    log_append("BINK BinkIsSoftwareCursor(0x%08X, %u, %u) -> 0\n", arg(c, 0), arg(c, 1), arg(c, 2));
    return win_ret(c, 3u, 0u);
}
static int win_bink_check_cursor(CpuState *c) {
    log_append("BINK BinkCheckCursor(0x%08X) -> 0\n", arg(c, 0));
    return win_ret(c, 5u, 0u);
}

/* OpenAL32 (cdecl) */
static int win_al_gen_objects(CpuState *c) {
    uint32_t n = arg(c, 0), out = arg(c, 1);
    for (uint32_t i = 0u; i < n && i < 64u; i++) {
        gw32(out + i * 4u, 0x50010u + i);
    }
    return win_ret_cdecl(c, 0u);
}
static int win_al_get_iv(CpuState *c) {
    uint32_t out = arg(c, 2);
    if (out) gw32(out, 0u);
    return win_ret_cdecl(c, 0u);
}
static int win_al_get_fv(CpuState *c) {
    uint32_t out = arg(c, 2);
    if (out) gw32(out, 0u);
    return win_ret_cdecl(c, 0u);
}
static int win_al_get_string(CpuState *c) {
    (void)c;
    return win_ret_cdecl(c, 0u);
}
static int win_al_source_play(CpuState *c) { (void)arg(c, 0); return win_ret_cdecl(c, 0u); }

/* ---- OpenAL32 routing into App/Audio/TMNFAudio.h ------------------------- */

static void *oa_ptr(uint32_t addr) {
    if (addr == 0u || !g_tmnf_guest_base || addr >= g_tmnf_guest_size) return NULL;
    return g_tmnf_guest_base + addr;
}

static const void *oa_bytes(uint32_t addr, uint32_t len) {
    if (addr == 0u || !g_tmnf_guest_base || addr >= g_tmnf_guest_size) return NULL;
    if (len > g_tmnf_guest_size - addr) return NULL;
    return g_tmnf_guest_base + addr;
}

static const char *oa_cstr(uint32_t addr) {
    return (const char *)oa_ptr(addr);
}

static float oa_f32(uint32_t bits) {
    float f;
    memcpy(&f, &bits, sizeof(f));
    return f;
}

static ALCdevice *oa_device(uint32_t handle) {
    return handle == WIN32_OPENAL_DEVICE_HANDLE ? g_oa_device : NULL;
}

static ALCcontext *oa_context(uint32_t handle) {
    return handle == WIN32_OPENAL_CONTEXT_HANDLE ? g_oa_context : NULL;
}

static uint32_t oa_guest_string(const char *s) {
    if (!s) return 0u;
    size_t n = strlen(s);
    if (n >= WIN32_OPENAL_STR_SLOT) n = WIN32_OPENAL_STR_SLOT - 1u;
    for (int i = 0; i < g_oa_str_count; i++) {
        if (strlen(g_oa_str_text[i]) == n && strncmp(g_oa_str_text[i], s, n) == 0) {
            return WIN32_OPENAL_STR_BASE + (uint32_t)i * WIN32_OPENAL_STR_SLOT;
        }
    }
    if (g_oa_str_count >= WIN32_OPENAL_STR_MAX) {
        return WIN32_OPENAL_STR_BASE + (uint32_t)(WIN32_OPENAL_STR_MAX - 1) * WIN32_OPENAL_STR_SLOT;
    }
    int slot = g_oa_str_count++;
    memcpy(g_oa_str_text[slot], s, n);
    g_oa_str_text[slot][n] = '\0';
    uint32_t addr = WIN32_OPENAL_STR_BASE + (uint32_t)slot * WIN32_OPENAL_STR_SLOT;
    if (!gw_valid(addr, (uint32_t)n + 1u)) return 0u;
    for (size_t i = 0u; i <= n; i++) gw8(addr + (uint32_t)i, (uint8_t)s[i]);
    return addr;
}

static uint32_t win_openal_dispatch(CpuState *c, const char *name) {
    if (!name) return 0u;
    /* 0.16.45: alGetError is polled tens of thousands of times per second;
     * answer it before reading six unused arguments and walking the name
     * comparisons below. */
    if (name[0] == 'a' && name[1] == 'l' && name[2] == 'G' &&
        strcasecmp(name, "alGetError") == 0) {
        return win_ret_cdecl(c, (uint32_t)alGetError());
    }
    uint32_t a0 = arg(c, 0), a1 = arg(c, 1), a2 = arg(c, 2), a3 = arg(c, 3),
             a4 = arg(c, 4), a5 = arg(c, 5);

    /* ALC */
    if (strcasecmp(name, "alcOpenDevice") == 0) {
        ALCdevice *d = alcOpenDevice((const ALCchar *)oa_cstr(a0));
        g_oa_device = d;
        return win_ret_cdecl(c, d ? WIN32_OPENAL_DEVICE_HANDLE : 0u);
    }
    if (strcasecmp(name, "alcCloseDevice") == 0) {
        ALCdevice *d = oa_device(a0);
        ALCboolean r = alcCloseDevice(d);
        if (r && d && d == g_oa_device) {
            g_oa_device = NULL;
            g_oa_context = NULL;
        }
        return win_ret_cdecl(c, (uint32_t)r);
    }
    if (strcasecmp(name, "alcCreateContext") == 0) {
        ALCcontext *ctx = alcCreateContext(oa_device(a0), (const ALCint *)oa_ptr(a1));
        g_oa_context = ctx;
        return win_ret_cdecl(c, ctx ? WIN32_OPENAL_CONTEXT_HANDLE : 0u);
    }
    if (strcasecmp(name, "alcMakeContextCurrent") == 0) {
        ALCcontext *ctx = a0 == 0u ? NULL : oa_context(a0);
        return win_ret_cdecl(c, (uint32_t)alcMakeContextCurrent(ctx));
    }
    if (strcasecmp(name, "alcDestroyContext") == 0) {
        ALCcontext *ctx = oa_context(a0);
        alcDestroyContext(ctx);
        if (ctx && ctx == g_oa_context) g_oa_context = NULL;
        return win_ret_cdecl(c, 0u);
    }
    if (strcasecmp(name, "alcProcessContext") == 0) {
        alcProcessContext(oa_context(a0));
        return win_ret_cdecl(c, 0u);
    }
    if (strcasecmp(name, "alcSuspendContext") == 0) {
        alcSuspendContext(oa_context(a0));
        return win_ret_cdecl(c, 0u);
    }
    if (strcasecmp(name, "alcGetError") == 0) {
        return win_ret_cdecl(c, (uint32_t)alcGetError(oa_device(a0)));
    }
    if (strcasecmp(name, "alcGetString") == 0) {
        const ALCchar *s = alcGetString(oa_device(a0), (ALCenum)a1);
        return win_ret_cdecl(c, oa_guest_string(s));
    }
    if (strcasecmp(name, "alcGetIntegerv") == 0) {
        alcGetIntegerv(oa_device(a0), (ALCenum)a1, (ALCsizei)a2, (ALCint *)oa_ptr(a3));
        return win_ret_cdecl(c, 0u);
    }
    if (strcasecmp(name, "alcIsExtensionPresent") == 0) {
        return win_ret_cdecl(c, (uint32_t)alcIsExtensionPresent(oa_device(a0), oa_cstr(a1)));
    }
    if (strcasecmp(name, "alcGetProcAddress") == 0) {
        (void)alcGetProcAddress(oa_device(a0), oa_cstr(a1));
        return win_ret_cdecl(c, 0u);
    }
    if (strcasecmp(name, "alcGetCurrentContext") == 0) {
        ALCcontext *ctx = alcGetCurrentContext();
        return win_ret_cdecl(c, (ctx && ctx == g_oa_context) ? WIN32_OPENAL_CONTEXT_HANDLE : 0u);
    }
    if (strcasecmp(name, "alcGetContextsDevice") == 0) {
        ALCdevice *d = alcGetContextsDevice(oa_context(a0));
        return win_ret_cdecl(c, (d && d == g_oa_device) ? WIN32_OPENAL_DEVICE_HANDLE : 0u);
    }
    if (strcasecmp(name, "alcCaptureOpenDevice") == 0) {
        ALCdevice *d = alcCaptureOpenDevice(oa_cstr(a0), (ALCuint)a1, (ALCenum)a2, (ALCsizei)a3);
        return win_ret_cdecl(c, (d && d == g_oa_device) ? WIN32_OPENAL_DEVICE_HANDLE : 0u);
    }
    if (strcasecmp(name, "alcCaptureCloseDevice") == 0) {
        return win_ret_cdecl(c, (uint32_t)alcCaptureCloseDevice(oa_device(a0)));
    }
    if (strcasecmp(name, "alcCaptureStart") == 0) {
        alcCaptureStart(oa_device(a0));
        return win_ret_cdecl(c, 0u);
    }
    if (strcasecmp(name, "alcCaptureStop") == 0) {
        alcCaptureStop(oa_device(a0));
        return win_ret_cdecl(c, 0u);
    }
    if (strcasecmp(name, "alcCaptureSamples") == 0) {
        alcCaptureSamples(oa_device(a0), oa_ptr(a1), (ALCsizei)a2);
        return win_ret_cdecl(c, 0u);
    }

    /* AL */
    if (strcasecmp(name, "alGetError") == 0) {
        return win_ret_cdecl(c, (uint32_t)alGetError());
    }
    if (strcasecmp(name, "alGetString") == 0) {
        return win_ret_cdecl(c, oa_guest_string(alGetString((ALenum)a0)));
    }
    if (strcasecmp(name, "alIsExtensionPresent") == 0) {
        return win_ret_cdecl(c, (uint32_t)alIsExtensionPresent(oa_cstr(a0)));
    }
    if (strcasecmp(name, "alGetProcAddress") == 0) {
        (void)alGetProcAddress(oa_cstr(a0));
        return win_ret_cdecl(c, 0u);
    }
    if (strcasecmp(name, "alGetEnumValue") == 0) {
        return win_ret_cdecl(c, (uint32_t)alGetEnumValue(oa_cstr(a0)));
    }
    if (strcasecmp(name, "alDistanceModel") == 0) {
        alDistanceModel((ALenum)a0);
        return win_ret_cdecl(c, 0u);
    }
    if (strcasecmp(name, "alDopplerFactor") == 0) {
        alDopplerFactor(oa_f32(a0));
        return win_ret_cdecl(c, 0u);
    }
    if (strcasecmp(name, "alDopplerVelocity") == 0) {
        alDopplerVelocity(oa_f32(a0));
        return win_ret_cdecl(c, 0u);
    }
    if (strcasecmp(name, "alSpeedOfSound") == 0) {
        alSpeedOfSound(oa_f32(a0));
        return win_ret_cdecl(c, 0u);
    }
    if (strcasecmp(name, "alEnable") == 0) {
        alEnable((ALenum)a0);
        return win_ret_cdecl(c, 0u);
    }
    if (strcasecmp(name, "alDisable") == 0) {
        alDisable((ALenum)a0);
        return win_ret_cdecl(c, 0u);
    }
    if (strcasecmp(name, "alIsEnabled") == 0) {
        return win_ret_cdecl(c, (uint32_t)alIsEnabled((ALenum)a0));
    }
    if (strcasecmp(name, "alGetInteger") == 0) {
        return win_ret_cdecl(c, (uint32_t)alGetInteger((ALenum)a0));
    }
    if (strcasecmp(name, "alGenSources") == 0) {
        alGenSources((ALsizei)a0, (ALuint *)oa_ptr(a1));
        return win_ret_cdecl(c, 0u);
    }
    if (strcasecmp(name, "alDeleteSources") == 0) {
        alDeleteSources((ALsizei)a0, (const ALuint *)oa_ptr(a1));
        return win_ret_cdecl(c, 0u);
    }
    if (strcasecmp(name, "alGenBuffers") == 0) {
        alGenBuffers((ALsizei)a0, (ALuint *)oa_ptr(a1));
        return win_ret_cdecl(c, 0u);
    }
    if (strcasecmp(name, "alDeleteBuffers") == 0) {
        alDeleteBuffers((ALsizei)a0, (const ALuint *)oa_ptr(a1));
        return win_ret_cdecl(c, 0u);
    }
    if (strcasecmp(name, "alBufferData") == 0) {
        const void *data = oa_bytes(a2, a3);
        alBufferData((ALuint)a0, (ALenum)a1, data,
                     data ? (ALsizei)a3 : 0, (ALsizei)a4);
        const char *snd = tmnf_win32_last_read_sound();
        if (snd && snd[0]) tmnf_audio_set_buffer_name((ALuint)a0, snd);
        return win_ret_cdecl(c, 0u);
    }
    if (strcasecmp(name, "alSourcei") == 0) {
        alSourcei((ALuint)a0, (ALenum)a1, (ALint)a2);
        return win_ret_cdecl(c, 0u);
    }
    if (strcasecmp(name, "alSourcef") == 0) {
        alSourcef((ALuint)a0, (ALenum)a1, oa_f32(a2));
        return win_ret_cdecl(c, 0u);
    }
    if (strcasecmp(name, "alSource3f") == 0) {
        alSource3f((ALuint)a0, (ALenum)a1, oa_f32(a2), oa_f32(a3), oa_f32(a4));
        return win_ret_cdecl(c, 0u);
    }
    if (strcasecmp(name, "alSource3i") == 0) {
        alSource3i((ALuint)a0, (ALenum)a1, (ALint)a2, (ALint)a3, (ALint)a4);
        return win_ret_cdecl(c, 0u);
    }
    if (strcasecmp(name, "alSourcefv") == 0) {
        alSourcefv((ALuint)a0, (ALenum)a1, (const ALfloat *)oa_ptr(a2));
        return win_ret_cdecl(c, 0u);
    }
    if (strcasecmp(name, "alSourceiv") == 0) {
        alSourceiv((ALuint)a0, (ALenum)a1, (const ALint *)oa_ptr(a2));
        return win_ret_cdecl(c, 0u);
    }
    if (strcasecmp(name, "alSourcePlay") == 0) {
        alSourcePlay((ALuint)a0);
        return win_ret_cdecl(c, 0u);
    }
    if (strcasecmp(name, "alSourceStop") == 0) {
        alSourceStop((ALuint)a0);
        return win_ret_cdecl(c, 0u);
    }
    if (strcasecmp(name, "alSourcePause") == 0) {
        alSourcePause((ALuint)a0);
        return win_ret_cdecl(c, 0u);
    }
    if (strcasecmp(name, "alSourceRewind") == 0) {
        alSourceRewind((ALuint)a0);
        return win_ret_cdecl(c, 0u);
    }
    if (strcasecmp(name, "alSourcePlayv") == 0) {
        alSourcePlayv((ALsizei)a0, (const ALuint *)oa_ptr(a1));
        return win_ret_cdecl(c, 0u);
    }
    if (strcasecmp(name, "alSourceStopv") == 0) {
        alSourceStopv((ALsizei)a0, (const ALuint *)oa_ptr(a1));
        return win_ret_cdecl(c, 0u);
    }
    if (strcasecmp(name, "alSourcePausev") == 0) {
        alSourcePausev((ALsizei)a0, (const ALuint *)oa_ptr(a1));
        return win_ret_cdecl(c, 0u);
    }
    if (strcasecmp(name, "alSourceRewindv") == 0) {
        alSourceRewindv((ALsizei)a0, (const ALuint *)oa_ptr(a1));
        return win_ret_cdecl(c, 0u);
    }
    if (strcasecmp(name, "alSourceQueueBuffers") == 0) {
        alSourceQueueBuffers((ALuint)a0, (ALsizei)a1, (const ALuint *)oa_ptr(a2));
        return win_ret_cdecl(c, 0u);
    }
    if (strcasecmp(name, "alSourceUnqueueBuffers") == 0) {
        alSourceUnqueueBuffers((ALuint)a0, (ALsizei)a1, (ALuint *)oa_ptr(a2));
        return win_ret_cdecl(c, 0u);
    }
    if (strcasecmp(name, "alGetSourcei") == 0) {
        alGetSourcei((ALuint)a0, (ALenum)a1, (ALint *)oa_ptr(a2));
        return win_ret_cdecl(c, 0u);
    }
    if (strcasecmp(name, "alGetSourceiv") == 0) {
        alGetSourceiv((ALuint)a0, (ALenum)a1, (ALint *)oa_ptr(a2));
        return win_ret_cdecl(c, 0u);
    }
    if (strcasecmp(name, "alGetSourcef") == 0) {
        alGetSourcef((ALuint)a0, (ALenum)a1, (ALfloat *)oa_ptr(a2));
        return win_ret_cdecl(c, 0u);
    }
    if (strcasecmp(name, "alGetSourcefv") == 0) {
        alGetSourcefv((ALuint)a0, (ALenum)a1, (ALfloat *)oa_ptr(a2));
        return win_ret_cdecl(c, 0u);
    }
    if (strcasecmp(name, "alIsSource") == 0) {
        return win_ret_cdecl(c, (uint32_t)alIsSource((ALuint)a0));
    }
    if (strcasecmp(name, "alIsBuffer") == 0) {
        return win_ret_cdecl(c, (uint32_t)alIsBuffer((ALuint)a0));
    }
    if (strcasecmp(name, "alGetBufferi") == 0) {
        alGetBufferi((ALuint)a0, (ALenum)a1, (ALint *)oa_ptr(a2));
        return win_ret_cdecl(c, 0u);
    }
    if (strcasecmp(name, "alGetBufferiv") == 0) {
        alGetBufferiv((ALuint)a0, (ALenum)a1, (ALint *)oa_ptr(a2));
        return win_ret_cdecl(c, 0u);
    }
    if (strcasecmp(name, "alListenerf") == 0) {
        alListenerf((ALenum)a0, oa_f32(a1));
        return win_ret_cdecl(c, 0u);
    }
    if (strcasecmp(name, "alListener3f") == 0) {
        alListener3f((ALenum)a0, oa_f32(a1), oa_f32(a2), oa_f32(a3));
        return win_ret_cdecl(c, 0u);
    }
    if (strcasecmp(name, "alListenerfv") == 0) {
        alListenerfv((ALenum)a0, (const ALfloat *)oa_ptr(a1));
        return win_ret_cdecl(c, 0u);
    }
    if (strcasecmp(name, "alListeneri") == 0) {
        alListeneri((ALenum)a0, (ALint)a1);
        return win_ret_cdecl(c, 0u);
    }
    if (strcasecmp(name, "alListener3i") == 0) {
        alListener3i((ALenum)a0, (ALint)a1, (ALint)a2, (ALint)a3);
        return win_ret_cdecl(c, 0u);
    }
    if (strcasecmp(name, "alListeneriv") == 0) {
        alListeneriv((ALenum)a0, (const ALint *)oa_ptr(a1));
        return win_ret_cdecl(c, 0u);
    }

    /* Extra OpenAL entry points in the import table: safe zero defaults. */
    if (strcasecmp(name, "alGetListenerf") == 0 ||
        strcasecmp(name, "alGetListeneri") == 0 ||
        strcasecmp(name, "alGetBufferf") == 0 ||
        strcasecmp(name, "alGetBufferfv") == 0) {
        if (a1) gw32(a1, 0u);
        return win_ret_cdecl(c, 0u);
    }
    if (strcasecmp(name, "alGetListenerfv") == 0 || strcasecmp(name, "alGetListeneriv") == 0) {
        if (a1) for (uint32_t i = 0u; i < 6u; i++) gw32(a1 + i * 4u, 0u);
        return win_ret_cdecl(c, 0u);
    }
    if (strcasecmp(name, "alGetListener3f") == 0) {
        if (a1) gw32(a1, 0u);
        if (a2) gw32(a2, 0u);
        if (a3) gw32(a3, 0u);
        return win_ret_cdecl(c, 0u);
    }
    if (strcasecmp(name, "alGetSource3f") == 0) {
        if (a2) gw32(a2, 0u);
        if (a3) gw32(a3, 0u);
        if (a4) gw32(a4, 0u);
        return win_ret_cdecl(c, 0u);
    }
    if (strcasecmp(name, "alBufferf") == 0 || strcasecmp(name, "alBuffer3f") == 0 ||
        strcasecmp(name, "alBufferi") == 0 || strcasecmp(name, "alBuffer3i") == 0) {
        return win_ret_cdecl(c, 0u);
    }
    (void)a5;
    return win_ret_cdecl(c, 0u);
}

/* winmm extras */
static int win_time_get_dev_caps(CpuState *c) {
    uint32_t p = arg(c, 0);
    if (p) { gw32(p, 1u); gw32(p + 4u, 1000000u); }
    return win_ret(c, 2u, 0u);
}
static int win_time_begin_period(CpuState *c) { (void)arg(c, 0); return win_ret(c, 1u, 0u); }
static int win_time_end_period(CpuState *c) { (void)arg(c, 0); return win_ret(c, 1u, 0u); }
static int win_direct_input8_create(CpuState *c) {
    (void)tmnf_dinput8_direct_input8_create(arg(c, 0), arg(c, 1), arg(c, 2), arg(c, 3), arg(c, 4));
    return win_ret(c, 5u, 0u);
}

/* DDRAW: a tiny IDirectDraw7 that answers GetAvailableVidMem with a real
 * 512 MB card. CaptureInfoGpu uses it for the video memory field the auto
 * quality uses to pick TexturesQuality; a failed DirectDrawCreateEx left the
 * memory at the framebuffer size and forced the lowest texture tier. */
#define DDRAW_OBJ_ADDR    0x000B0000u
#define DDRAW_VTABLE_ADDR 0x000B0100u
#define DDRAW_STUB_ADDR   0x000B0200u
#define DDRAW_STUB_STRIDE 32u
#define DDRAW_VIDMEM_BYTES 0x20000000u
static void ddraw_put32(uint32_t a, uint32_t v) { gw32(a, v); }
static void ddraw_put_code(uint32_t a, const uint8_t *code, uint32_t n) {
    for (uint32_t i = 0u; i < n; i++) gw8(a + i, code[i]);
}
static void ddraw_init_if_needed(void) {
    /* Rebuild when the guest buffer changed (self-tests swap in a temporary
     * guest memory window); the object address itself is a cheap check. */
    if (gr32(DDRAW_OBJ_ADDR) == DDRAW_VTABLE_ADDR &&
        gr32(DDRAW_VTABLE_ADDR + 23u * 4u) != 0u) return;
    const uint8_t ret4[] = { 0x31, 0xC0, 0xC2, 0x04, 0x00 };
    const uint8_t addref[] = { 0xB8, 0x01, 0x00, 0x00, 0x00, 0xC2, 0x04, 0x00 };
    const uint8_t qi[] = { 0x8B, 0x44, 0x24, 0x0C, 0x85, 0xC0, 0x74, 0x05,
                           0x8B, 0x4C, 0x24, 0x04, 0x89, 0x08, 0x31, 0xC0, 0xC2, 0x0C, 0x00 };
    const uint8_t vidmem[] = {
        0x8B, 0x44, 0x24, 0x0C, 0x85, 0xC0, 0x74, 0x06,
        0xC7, 0x00, 0x00, 0x00, 0x00, 0x20,
        0x8B, 0x44, 0x24, 0x10, 0x85, 0xC0, 0x74, 0x06,
        0xC7, 0x00, 0x00, 0x00, 0x00, 0x20,
        0x31, 0xC0, 0xC2, 0x10, 0x00
    };
    gzero(DDRAW_OBJ_ADDR, 64u);
    gzero(DDRAW_VTABLE_ADDR, 32u * 4u);
    gzero(DDRAW_STUB_ADDR, 32u * DDRAW_STUB_STRIDE);
    for (uint32_t slot = 0u; slot < 32u; slot++) {
        uint32_t sa = DDRAW_STUB_ADDR + slot * DDRAW_STUB_STRIDE;
        ddraw_put32(DDRAW_VTABLE_ADDR + slot * 4u, sa);
        ddraw_put_code(sa, ret4, sizeof(ret4));
    }
    ddraw_put_code(DDRAW_STUB_ADDR + 0u * DDRAW_STUB_STRIDE, qi, sizeof(qi));
    ddraw_put_code(DDRAW_STUB_ADDR + 1u * DDRAW_STUB_STRIDE, addref, sizeof(addref));
    ddraw_put_code(DDRAW_STUB_ADDR + 23u * DDRAW_STUB_STRIDE, vidmem, sizeof(vidmem));
    ddraw_put32(DDRAW_OBJ_ADDR, DDRAW_VTABLE_ADDR);
}
static int win_direct_draw_create_ex(CpuState *c) {
    uint32_t out = arg(c, 1);
    ddraw_init_if_needed();
    if (out) gw32(out, DDRAW_OBJ_ADDR);
    log_append("DDRAW DirectDrawCreateEx -> S_OK IDirectDraw7 0x%08X (512 MB VRAM)\n", DDRAW_OBJ_ADDR);
    return win_ret(c, 4u, 0u);
}
static int win_direct_draw_create(CpuState *c) {
    uint32_t out = arg(c, 1);
    ddraw_init_if_needed();
    if (out) gw32(out, DDRAW_OBJ_ADDR);
    log_append("DDRAW DirectDrawCreate -> S_OK IDirectDraw 0x%08X (512 MB VRAM)\n", DDRAW_OBJ_ADDR);
    return win_ret(c, 3u, 0u);
}

/* ---- WS2_32: Winsock 2 (the game imports it by ordinal, #115/#116) ---------
 * 0.16.64: real sockets. Every Win32 handle owns a non-blocking BSD socket;
 * connect/accept/select work with poll() and the game's guest threads keep
 * running while data moves. Error codes and stack pops match WinSock 2. */
static uint32_t ws2_errno_to_wsa(int e) {
    switch (e) {
        case EINTR: return 10004u;
        case EBADF: return 10009u;
        case EACCES: return WS2_WSAEACCES;
        case EFAULT: return WS2_WSAEFAULT;
        case EINVAL: return WS2_WSAEINVAL;
        case EMFILE: return WS2_WSAEMFILE;
#if EWOULDBLOCK != EAGAIN
        case EWOULDBLOCK:
#endif
        case EAGAIN: return WS2_WSAEWOULDBLOCK;
        case EINPROGRESS: return WS2_WSAEINPROGRESS;
        case EALREADY: return WS2_WSAEALREADY;
        case ENOTSOCK: return WS2_WSAENOTSOCK;
        case EDESTADDRREQ: return WS2_WSAEDESTADDRREQ;
        case EMSGSIZE: return WS2_WSAEMSGSIZE;
        case EPROTOTYPE: return WS2_WSAEPROTOTYPE;
        case ENOPROTOOPT: return WS2_WSAENOPROTOOPT;
        case EPROTONOSUPPORT: return WS2_WSAEPROTONOSUPPORT;
        case ESOCKTNOSUPPORT: return WS2_WSAESOCKTNOSUPPORT;
        case EOPNOTSUPP: return WS2_WSAEOPNOTSUPP;
        case EPFNOSUPPORT: return WS2_WSAEPFNOSUPPORT;
        case EAFNOSUPPORT: return WS2_WSAEAFNOSUPPORT;
        case EADDRINUSE: return WS2_WSAEADDRINUSE;
        case EADDRNOTAVAIL: return WS2_WSAEADDRNOTAVAIL;
        case ENETDOWN: return WS2_WSAENETDOWN;
        case ENETUNREACH: return WS2_WSAENETUNREACH;
        case ENETRESET: return WS2_WSAENETRESET;
        case ECONNABORTED: return WS2_WSAECONNABORTED;
        case ECONNRESET: return WS2_WSAECONNRESET;
        case ENOBUFS: return WS2_WSAENOBUFS;
        case EISCONN: return WS2_WSAEISCONN;
        case ENOTCONN: return WS2_WSAENOTCONN;
        case ESHUTDOWN: return WS2_WSAESHUTDOWN;
        case ETIMEDOUT: return WS2_WSAETIMEDOUT;
        case ECONNREFUSED: return WS2_WSAECONNREFUSED;
        case EHOSTDOWN: return WS2_WSAEHOSTDOWN;
        case EHOSTUNREACH: return WS2_WSAEHOSTUNREACH;
        default: return WS2_WSAECONNRESET;
    }
}
static void ws2_guest_copy_in(uint32_t addr, uint8_t *dst, size_t n) {
    if (n == 0u) return;
    if (gw_valid(addr, (uint32_t)n)) {
        memcpy(dst, g_tmnf_guest_base + addr, n);
        return;
    }
    for (size_t i = 0u; i < n; i++) dst[i] = gr8(addr + (uint32_t)i);
}
static void ws2_guest_copy_out(uint32_t addr, const uint8_t *src, size_t n) {
    if (n == 0u) return;
    if (gw_valid(addr, (uint32_t)n)) {
        memcpy(g_tmnf_guest_base + addr, src, n);
        return;
    }
    for (size_t i = 0u; i < n; i++) gw8(addr + (uint32_t)i, src[i]);
}
static void ws2_make_sin(uint32_t ip, uint16_t port, struct sockaddr_in *sin) {
    memset(sin, 0, sizeof(*sin));
    sin->sin_family = AF_INET;
    sin->sin_port = htons(port);
    sin->sin_addr.s_addr = ip ? htonl(ip) : htonl(INADDR_ANY);
}
static void ws2_update_local(Win32Ws2Socket *s) {
    if (!s || s->fd < 0) return;
    struct sockaddr_in sin;
    socklen_t len = sizeof(sin);
    if (getsockname(s->fd, (struct sockaddr *)&sin, &len) == 0 && sin.sin_family == AF_INET) {
        uint32_t ip = ntohl(sin.sin_addr.s_addr);
        uint16_t port = ntohs(sin.sin_port);
        if (ip != 0u) s->local_ip = ip;
        if (port != 0u) s->local_port = port;
    }
}
static int ws2_poll_revents(Win32Ws2Socket *s, short events) {
    if (!s || s->fd < 0) return 0;
    struct pollfd pfd;
    pfd.fd = s->fd;
    pfd.events = events;
    pfd.revents = 0;
    int pr = poll(&pfd, 1, 0);
    return pr > 0 ? (int)pfd.revents : 0;
}
static void ws2_check_connect(Win32Ws2Socket *s) {
    if (!s || s->state != WS2_STATE_CONNECTING || s->fd < 0) return;
    int rev = ws2_poll_revents(s, POLLOUT);
    if (rev == 0) return;
    int so_err = 0;
    socklen_t slen = sizeof(so_err);
    if (getsockopt(s->fd, SOL_SOCKET, SO_ERROR, &so_err, &slen) != 0) so_err = errno;
    if (so_err == 0 && (rev & (POLLOUT | POLLHUP)) && !(rev & POLLERR)) {
        s->state = WS2_STATE_CONNECTED;
        s->connected = 1;
        s->bound = 1;
        s->so_error = 0u;
        ws2_update_local(s);
        log_append("WS2_32 connected(s=0x%08X) tcp %u.%u.%u.%u:%u\n",
                   s->handle, (unsigned)((s->remote_ip >> 24) & 0xFFu),
                   (unsigned)((s->remote_ip >> 16) & 0xFFu),
                   (unsigned)((s->remote_ip >> 8) & 0xFFu),
                   (unsigned)(s->remote_ip & 0xFFu), (unsigned)s->remote_port);
    } else {
        if (so_err == 0) so_err = ECONNREFUSED;
        s->state = WS2_STATE_ERROR;
        s->connected = 0;
        s->so_error = ws2_errno_to_wsa(so_err);
        log_append("WS2_32 connect failed(s=0x%08X) err=%u (tcp %u.%u.%u.%u:%u)\n",
                   s->handle, s->so_error,
                   (unsigned)((s->remote_ip >> 24) & 0xFFu),
                   (unsigned)((s->remote_ip >> 16) & 0xFFu),
                   (unsigned)((s->remote_ip >> 8) & 0xFFu),
                   (unsigned)(s->remote_ip & 0xFFu), (unsigned)s->remote_port);
    }
}
static void ws2_flush_send(Win32Ws2Socket *s) {
    if (!s || s->fd < 0 || s->send_len == 0u) return;
    while (s->send_len > 0u) {
        ssize_t n = send(s->fd, s->send_buf, s->send_len, 0);
        if (n > 0) {
            s->tx_bytes += (uint64_t)n;
            size_t left = s->send_len - (size_t)n;
            if (left > 0u) memmove(s->send_buf, s->send_buf + n, left);
            s->send_len = left;
            continue;
        }
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) break;
        if (n < 0) {
            int e = ws2_errno_to_wsa(errno);
            s->so_error = (uint32_t)e;
            if (e == WS2_WSAECONNRESET || e == WS2_WSAECONNREFUSED || e == WS2_WSAESHUTDOWN) {
                s->state = WS2_STATE_ERROR;
                s->connected = 0;
            }
        }
        break;
    }
}
static int ws2_queue_send(Win32Ws2Socket *s, const uint8_t *data, size_t len) {
    if (len == 0u) return 1;
    if (s->send_len + len > 4u * 1024u * 1024u) return 0;
    size_t need = s->send_len + len;
    if (need > s->send_cap) {
        size_t ncap = s->send_cap ? s->send_cap : 4096u;
        while (ncap < need) ncap *= 2u;
        uint8_t *p = (uint8_t *)realloc(s->send_buf, ncap);
        if (!p) return 0;
        s->send_buf = p;
        s->send_cap = ncap;
    }
    memcpy(s->send_buf + s->send_len, data, len);
    s->send_len += len;
    ws2_flush_send(s);
    return 1;
}
static void ws2_maybe_log_io(void) {
    double now = now_ms();
    if (now - g_ws2_io_log_ms < 5000.0) return;
    g_ws2_io_log_ms = now;
    uint64_t tx = 0u, rx = 0u;
    int used = 0;
    for (int i = 0; i < WIN32_WS2_MAX_SOCKETS; i++) {
        if (!g_ws2_sockets[i].used) continue;
        used++;
        tx += g_ws2_sockets[i].tx_bytes;
        rx += g_ws2_sockets[i].rx_bytes;
    }
    if (tx != g_ws2_io_tx_last || rx != g_ws2_io_rx_last) {
        g_ws2_io_tx_last = tx;
        g_ws2_io_rx_last = rx;
        log_append("WS2_32 io sockets=%d tx_bytes=%llu rx_bytes=%llu\n",
                   used, (unsigned long long)tx, (unsigned long long)rx);
    }
}
static int win_wsa_startup(CpuState *c) {
    uint32_t requested = arg(c, 0);
    uint32_t lp = arg(c, 1);
    tmnf_net_global_init();
    g_wsa_started = 1;
    g_wsa_last_error = 0u;
    if (lp && gw_valid(lp, 400u)) {
        gzero(lp, 400u);
        gw16(lp + 0u, 0x0202u);   /* wVersion */
        gw16(lp + 2u, 0x0202u);   /* wHighVersion */
        guest_write_cstr(lp + 4u, "WinSock 2.0", 257u);  /* szDescription[257] */
        guest_write_cstr(lp + 261u, "Running", 129u);    /* szSystemStatus[129] */
        gw16(lp + 390u, 16u);     /* iMaxSockets */
        gw16(lp + 392u, 1472u);   /* iMaxUdpDg */
        gw32(lp + 396u, 0u);      /* lpVendorInfo */
    }
    log_append("WS2_32 WSAStartup(0x%04X) -> 0 (WSA v2.2, \"WinSock 2.0\", maxSockets=16, maxUdp=1472, handles=257)\n",
               requested & 0xFFFFu);
    return win_ret(c, 2u, 0u);
}
static int win_wsa_cleanup(CpuState *c) {
    if (!g_wsa_started) {
        g_wsa_last_error = WS2_WSANOTINITIALISED;
        log_append("WS2_32 WSACleanup -> SOCKET_ERROR (WSANOTINITIALISED 10093)\n");
        return win_ret(c, 0u, WS2_SOCKET_ERROR);
    }
    g_wsa_started = 0;
    g_wsa_last_error = 0u;
    log_append("WS2_32 WSACleanup -> 0\n");
    return win_ret(c, 0u, 0u);
}
static int win_wsa_get_last_error(CpuState *c) {
    return win_ret(c, 0u, g_wsa_last_error);
}
static int win_wsa_set_last_error(CpuState *c) {
    g_wsa_last_error = arg(c, 0);
    return win_ret(c, 1u, 0u);
}
static int win_wsa_socket(CpuState *c) {
    uint32_t af = arg(c, 0), type = arg(c, 1), proto = arg(c, 2);
    if (af != 2u || (type != 1u && type != 2u)) {
        g_wsa_last_error = WS2_WSAEINVAL;
        log_append("WS2_32 socket(af=%u, type=%u, proto=%u) -> INVALID_SOCKET (WSAEINVAL 10022, nargs=3)\n",
                   af, type, proto);
        return win_ret(c, 3u, WS2_INVALID_SOCKET);
    }
    Win32Ws2Socket *s = ws2_alloc_socket();
    if (!s) {
        g_wsa_last_error = WS2_WSAENETDOWN;
        log_append("WS2_32 socket(af=%u, type=%u, proto=%u) -> INVALID_SOCKET (no slot, nargs=3)\n",
                   af, type, proto);
        return win_ret(c, 3u, WS2_INVALID_SOCKET);
    }
    int fd = socket(AF_INET, type == 1u ? SOCK_STREAM : SOCK_DGRAM, 0);
    if (fd < 0) {
        int err = ws2_errno_to_wsa(errno);
        s->used = 0;
        g_wsa_last_error = (uint32_t)err;
        log_append("WS2_32 socket(af=%u, type=%u, proto=%u) -> INVALID_SOCKET (err=%d, nargs=3)\n",
                   af, type, proto, err);
        return win_ret(c, 3u, WS2_INVALID_SOCKET);
    }
#ifdef SO_NOSIGPIPE
    {
        int one = 1;
        setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
    }
#endif
    int fl = fcntl(fd, F_GETFL, 0);
    if (fl >= 0) fcntl(fd, F_SETFL, fl | O_NONBLOCK);
    s->type = type;
    s->protocol = proto;
    s->fd = fd;
    s->state = WS2_STATE_NEW;
    g_wsa_last_error = 0u;
    log_append("WS2_32 socket(af=%u, type=%u, proto=%u) -> handle 0x%08X (nargs=3)\n",
               af, type, proto, s->handle);
    return win_ret(c, 3u, s->handle);
}
static int win_wsa_accept(CpuState *c) {
    uint32_t h = arg(c, 0), addr_ptr = arg(c, 1), len_ptr = arg(c, 2);
    Win32Ws2Socket *s = ws2_find_socket(h);
    if (!s) { g_wsa_last_error = WS2_WSAENOTSOCK; }
    else if (!s->listening || s->state != WS2_STATE_LISTENING) { g_wsa_last_error = WS2_WSAEINVAL; }
    else if (s->fd < 0) { g_wsa_last_error = WS2_WSAENOTSOCK; }
    else {
        struct sockaddr_in peer;
        socklen_t plen = sizeof(peer);
        int cfd = accept(s->fd, (struct sockaddr *)&peer, &plen);
        if (cfd < 0) {
            int e = errno;
            if (e == EAGAIN || e == EWOULDBLOCK) {
                g_wsa_last_error = WS2_WSAEWOULDBLOCK;
                double now = now_ms();
                if (now - g_ws2_accept_log_ms >= 5000.0) {
                    g_ws2_accept_log_ms = now;
                    log_append("WS2_32 accept(s=0x%X) -> INVALID_SOCKET (err=%u, nargs=3)\n",
                               h, (unsigned)g_wsa_last_error);
                }
                return win_ret(c, 3u, WS2_INVALID_SOCKET);
            }
            g_wsa_last_error = ws2_errno_to_wsa(e);
        } else {
            Win32Ws2Socket *ns = ws2_alloc_socket();
            if (!ns) {
                close(cfd);
                g_wsa_last_error = WS2_WSAEMFILE;
            } else {
#ifdef SO_NOSIGPIPE
                {
                    int one = 1;
                    setsockopt(cfd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
                }
#endif
                int fl = fcntl(cfd, F_GETFL, 0);
                if (fl >= 0) fcntl(cfd, F_SETFL, fl | O_NONBLOCK);
                ns->fd = cfd;
                ns->type = s->type;
                ns->protocol = s->protocol;
                ns->nonblocking = s->nonblocking;
                ns->state = WS2_STATE_CONNECTED;
                ns->connected = 1;
                ns->bound = 1;
                ns->remote_ip = ntohl(peer.sin_addr.s_addr);
                ns->remote_port = ntohs(peer.sin_port);
                ns->local_ip = s->local_ip;
                ns->local_port = s->local_port;
                ws2_update_local(ns);
                if (addr_ptr) ws2_sockaddr_write(addr_ptr, ns->remote_ip, ns->remote_port);
                if (len_ptr && gw_valid(len_ptr, 4u)) gw32(len_ptr, 16u);
                g_wsa_last_error = 0u;
                log_append("WS2_32 accept(s=0x%08X) -> handle 0x%08X (remote %u.%u.%u.%u:%u)\n",
                           s->handle, ns->handle,
                           (unsigned)((ns->remote_ip >> 24) & 0xFFu),
                           (unsigned)((ns->remote_ip >> 16) & 0xFFu),
                           (unsigned)((ns->remote_ip >> 8) & 0xFFu),
                           (unsigned)(ns->remote_ip & 0xFFu), (unsigned)ns->remote_port);
                return win_ret(c, 3u, ns->handle);
            }
        }
    }
    log_append("WS2_32 accept(s=0x%X) -> INVALID_SOCKET (err=%u, nargs=3)\n",
               arg(c, 0), (unsigned)g_wsa_last_error);
    return win_ret(c, 3u, WS2_INVALID_SOCKET);
}
static int win_wsa_bind(CpuState *c) {
    Win32Ws2Socket *s = ws2_find_socket(arg(c, 0));
    if (!s) {
        g_wsa_last_error = WS2_WSAENOTSOCK;
        log_append("WS2_32 bind(s=0x%X) -> SOCKET_ERROR (WSAENOTSOCK 10038, nargs=3)\n", arg(c, 0));
        return win_ret(c, 3u, WS2_SOCKET_ERROR);
    }
    if (s->fd < 0) {
        g_wsa_last_error = WS2_WSAENOTSOCK;
        return win_ret(c, 3u, WS2_SOCKET_ERROR);
    }
    uint32_t ip = 0u; uint16_t port = 0u;
    ws2_sockaddr_read(arg(c, 1), &ip, &port);
    struct sockaddr_in sin;
    ws2_make_sin(ip, port, &sin);
    if (bind(s->fd, (struct sockaddr *)&sin, sizeof(sin)) != 0) {
        g_wsa_last_error = ws2_errno_to_wsa(errno);
        log_append("WS2_32 bind(s=0x%08X, port=%u) -> SOCKET_ERROR (err=%u, nargs=3)\n",
                   s->handle, (unsigned)port, (unsigned)g_wsa_last_error);
        return win_ret(c, 3u, WS2_SOCKET_ERROR);
    }
    s->local_ip = ip ? ip : tmnf_net_local_ipv4();
    s->local_port = port;
    s->bound = 1;
    ws2_update_local(s);
    g_wsa_last_error = 0u;
    log_append("WS2_32 bind(s=0x%08X, port=%u) -> 0 (local %u.%u.%u.%u:%u, nargs=3)\n",
               s->handle, (unsigned)port,
               (unsigned)((s->local_ip >> 24) & 0xFFu),
               (unsigned)((s->local_ip >> 16) & 0xFFu),
               (unsigned)((s->local_ip >> 8) & 0xFFu),
               (unsigned)(s->local_ip & 0xFFu), (unsigned)s->local_port);
    return win_ret(c, 3u, 0u);
}
static int win_wsa_connect(CpuState *c) {
    Win32Ws2Socket *s = ws2_find_socket(arg(c, 0));
    if (!s) {
        g_wsa_last_error = WS2_WSAENOTSOCK;
        log_append("WS2_32 connect(s=0x%X) -> SOCKET_ERROR (WSAENOTSOCK 10038, nargs=3)\n", arg(c, 0));
        return win_ret(c, 3u, WS2_SOCKET_ERROR);
    }
    if (s->fd < 0) {
        g_wsa_last_error = WS2_WSAENOTSOCK;
        return win_ret(c, 3u, WS2_SOCKET_ERROR);
    }
    uint32_t ip = 0u; uint16_t port = 0u;
    ws2_sockaddr_read(arg(c, 1), &ip, &port);
    s->remote_ip = ip;
    s->remote_port = port;
    struct sockaddr_in sin;
    ws2_make_sin(ip, port, &sin);
    if (s->type == 2u) {
        if (connect(s->fd, (struct sockaddr *)&sin, sizeof(sin)) != 0) {
            int e = errno;
            if (e != EINPROGRESS && e != EWOULDBLOCK) {
                g_wsa_last_error = ws2_errno_to_wsa(e);
                return win_ret(c, 3u, WS2_SOCKET_ERROR);
            }
        }
        s->state = WS2_STATE_CONNECTED;
        s->connected = 1;
        s->bound = 1;
        ws2_update_local(s);
        g_wsa_last_error = 0u;
        log_append("WS2_32 connect(s=0x%08X, udp %u.%u.%u.%u:%u) -> 0 (nargs=3)\n",
                   s->handle, (unsigned)((ip >> 24) & 0xFFu), (unsigned)((ip >> 16) & 0xFFu),
                   (unsigned)((ip >> 8) & 0xFFu), (unsigned)(ip & 0xFFu), (unsigned)port);
        return win_ret(c, 3u, 0u);
    }
    if (s->state == WS2_STATE_CONNECTED) {
        g_wsa_last_error = WS2_WSAEISCONN;
        return win_ret(c, 3u, WS2_SOCKET_ERROR);
    }
    if (s->state == WS2_STATE_CONNECTING) {
        g_wsa_last_error = WS2_WSAEALREADY;
        return win_ret(c, 3u, WS2_SOCKET_ERROR);
    }
    s->state = WS2_STATE_CONNECTING;
    s->connected = 0;
    s->so_error = 0u;
    int rc = connect(s->fd, (struct sockaddr *)&sin, sizeof(sin));
    if (rc == 0) {
        s->state = WS2_STATE_CONNECTED;
        s->connected = 1;
        s->bound = 1;
        ws2_update_local(s);
        g_wsa_last_error = 0u;
        log_append("WS2_32 connect(s=0x%08X, tcp %u.%u.%u.%u:%u) -> 0 (nargs=3)\n",
                   s->handle, (unsigned)((ip >> 24) & 0xFFu), (unsigned)((ip >> 16) & 0xFFu),
                   (unsigned)((ip >> 8) & 0xFFu), (unsigned)(ip & 0xFFu), (unsigned)port);
        return win_ret(c, 3u, 0u);
    }
    int e = errno;
    if (e == EINPROGRESS || e == EWOULDBLOCK) {
        g_wsa_last_error = s->nonblocking ? WS2_WSAEWOULDBLOCK : WS2_WSAEINPROGRESS;
        log_append("WS2_32 connect(s=0x%08X, tcp %u.%u.%u.%u:%u) -> SOCKET_ERROR (err=%u, nargs=3)\n",
                   s->handle, (unsigned)((ip >> 24) & 0xFFu), (unsigned)((ip >> 16) & 0xFFu),
                   (unsigned)((ip >> 8) & 0xFFu), (unsigned)(ip & 0xFFu), (unsigned)port,
                   (unsigned)g_wsa_last_error);
        return win_ret(c, 3u, WS2_SOCKET_ERROR);
    }
    int err = ws2_errno_to_wsa(e);
    if (e == EISCONN) {
        s->state = WS2_STATE_CONNECTED;
        s->connected = 1;
        s->bound = 1;
        ws2_update_local(s);
        g_wsa_last_error = 0u;
        return win_ret(c, 3u, 0u);
    }
    s->state = WS2_STATE_ERROR;
    s->so_error = (uint32_t)err;
    g_wsa_last_error = (uint32_t)err;
    log_append("WS2_32 connect(s=0x%08X, tcp %u.%u.%u.%u:%u) -> SOCKET_ERROR (err=%d, nargs=3)\n",
               s->handle, (unsigned)((ip >> 24) & 0xFFu), (unsigned)((ip >> 16) & 0xFFu),
               (unsigned)((ip >> 8) & 0xFFu), (unsigned)(ip & 0xFFu), (unsigned)port, err);
    return win_ret(c, 3u, WS2_SOCKET_ERROR);
}
static int win_wsa_listen(CpuState *c) {
    Win32Ws2Socket *s = ws2_find_socket(arg(c, 0));
    int backlog = (int)arg(c, 1);
    if (!s || s->fd < 0) { g_wsa_last_error = WS2_WSAENOTSOCK; return win_ret(c, 2u, WS2_SOCKET_ERROR); }
    if (!s->bound) {
        struct sockaddr_in sin;
        ws2_make_sin(0u, 0u, &sin);
        if (bind(s->fd, (struct sockaddr *)&sin, sizeof(sin)) == 0) {
            s->bound = 1;
            ws2_update_local(s);
        }
    }
    if (listen(s->fd, backlog > 0 ? backlog : 16) != 0) {
        g_wsa_last_error = ws2_errno_to_wsa(errno);
        log_append("WS2_32 listen(s=0x%08X) -> SOCKET_ERROR (err=%u, nargs=2)\n",
                   s->handle, (unsigned)g_wsa_last_error);
        return win_ret(c, 2u, WS2_SOCKET_ERROR);
    }
    s->listening = 1;
    s->state = WS2_STATE_LISTENING;
    g_wsa_last_error = 0u;
    log_append("WS2_32 listen(s=0x%08X, port=%u) -> 0 (nargs=2)\n",
               s->handle, (unsigned)s->local_port);
    return win_ret(c, 2u, 0u);
}
static int win_wsa_closesocket(CpuState *c) {
    uint32_t h = arg(c, 0);
    Win32Ws2Socket *s = ws2_find_socket(h);
    if (!s) {
        g_wsa_last_error = WS2_WSAENOTSOCK;
        log_append("WS2_32 closesocket(s=0x%X) -> SOCKET_ERROR (WSAENOTSOCK, nargs=1)\n", h);
        return win_ret(c, 1u, WS2_SOCKET_ERROR);
    }
    ws2_close_socket(s);
    memset(s, 0, sizeof(*s));
    g_wsa_last_error = 0u;
    log_append("WS2_32 closesocket(s=0x%08X) -> 0 (nargs=1)\n", h);
    return win_ret(c, 1u, 0u);
}
static int32_t ws2_do_send(Win32Ws2Socket *s, uint32_t bufptr, int32_t len) {
    if (!s) { g_wsa_last_error = WS2_WSAENOTSOCK; return -1; }
    if (len <= 0) { g_wsa_last_error = 0u; return 0; }
    if (s->fd < 0) { g_wsa_last_error = WS2_WSAENOTSOCK; return -1; }
    uint8_t stackbuf[4096];
    uint8_t *tmp = stackbuf;
    size_t want = (size_t)len;
    if (want > sizeof(stackbuf)) {
        tmp = (uint8_t *)malloc(want);
        if (!tmp) { g_wsa_last_error = WS2_WSAENOBUFS; return -1; }
    }
    ws2_guest_copy_in(bufptr, tmp, want);
    if (s->type == 1u) {
        ws2_check_connect(s);
        if (s->state == WS2_STATE_CONNECTING) {
            if (tmp != stackbuf) free(tmp);
            g_wsa_last_error = WS2_WSAEWOULDBLOCK;
            return -1;
        }
        if (s->state == WS2_STATE_ERROR) {
            int err = (int)(s->so_error ? s->so_error : WS2_WSAECONNRESET);
            if (tmp != stackbuf) free(tmp);
            g_wsa_last_error = (uint32_t)err;
            return -1;
        }
        if (s->state != WS2_STATE_CONNECTED) {
            if (tmp != stackbuf) free(tmp);
            g_wsa_last_error = WS2_WSAENOTCONN;
            return -1;
        }
        if (!ws2_queue_send(s, tmp, want)) {
            if (tmp != stackbuf) free(tmp);
            g_wsa_last_error = WS2_WSAEWOULDBLOCK;
            return -1;
        }
        if (tmp != stackbuf) free(tmp);
        g_wsa_last_error = 0u;
        return len;
    }
    if (s->remote_ip == 0u && s->remote_port == 0u) {
        if (tmp != stackbuf) free(tmp);
        g_wsa_last_error = WS2_WSAENOTCONN;
        return -1;
    }
    struct sockaddr_in sin;
    ws2_make_sin(s->remote_ip, s->remote_port, &sin);
    ssize_t n = sendto(s->fd, tmp, want, 0, (struct sockaddr *)&sin, sizeof(sin));
    int e = errno;
    if (tmp != stackbuf) free(tmp);
    if (n < 0) {
        g_wsa_last_error = ws2_errno_to_wsa(e);
        return -1;
    }
    s->tx_bytes += (uint64_t)n;
    g_wsa_last_error = 0u;
    return (int32_t)n;
}
static int win_wsa_send(CpuState *c) {
    Win32Ws2Socket *s = ws2_find_socket(arg(c, 0));
    if (!s) { g_wsa_last_error = WS2_WSAENOTSOCK; return win_ret(c, 4u, WS2_SOCKET_ERROR); }
    int32_t r = ws2_do_send(s, arg(c, 1), (int32_t)arg(c, 2));
    return win_ret(c, 4u, r < 0 ? WS2_SOCKET_ERROR : (uint32_t)r);
}
static int32_t ws2_do_recv(Win32Ws2Socket *s, uint32_t bufptr, int32_t len, uint32_t flags,
                           uint32_t from_ptr, uint32_t fromlen_ptr) {
    if (!s) { g_wsa_last_error = WS2_WSAENOTSOCK; return -1; }
    if (len <= 0) { g_wsa_last_error = 0u; return 0; }
    if (s->fd < 0) { g_wsa_last_error = WS2_WSAENOTSOCK; return -1; }
    uint8_t stackbuf[4096];
    uint8_t *tmp = stackbuf;
    size_t want = (size_t)len;
    if (want > sizeof(stackbuf)) {
        tmp = (uint8_t *)malloc(want);
        if (!tmp) { g_wsa_last_error = WS2_WSAENOBUFS; return -1; }
    }
    int mflags = (flags & 2u) ? MSG_PEEK : 0;
    ssize_t n;
    struct sockaddr_in from;
    socklen_t flen = sizeof(from);
    memset(&from, 0, sizeof(from));
    if (s->type == 1u) {
        ws2_check_connect(s);
        if (s->state == WS2_STATE_CONNECTING) {
            if (tmp != stackbuf) free(tmp);
            g_wsa_last_error = WS2_WSAEWOULDBLOCK;
            return -1;
        }
        if (s->state == WS2_STATE_ERROR) {
            int err = (int)(s->so_error ? s->so_error : WS2_WSAECONNRESET);
            if (tmp != stackbuf) free(tmp);
            g_wsa_last_error = (uint32_t)err;
            return -1;
        }
        if (s->state != WS2_STATE_CONNECTED) {
            if (tmp != stackbuf) free(tmp);
            g_wsa_last_error = WS2_WSAENOTCONN;
            return -1;
        }
        n = recv(s->fd, tmp, want, mflags);
    } else {
        n = recvfrom(s->fd, tmp, want, mflags, (struct sockaddr *)&from, &flen);
    }
    int e = errno;
    if (n < 0) {
        if (tmp != stackbuf) free(tmp);
        g_wsa_last_error = ws2_errno_to_wsa(e);
        return -1;
    }
    if (!(flags & 2u)) {
        s->rx_bytes += (uint64_t)n;
    }
    if (s->type == 2u && !s->bound) {
        s->bound = 1;
        ws2_update_local(s);
    }
    ws2_guest_copy_out(bufptr, tmp, (size_t)n);
    if (tmp != stackbuf) free(tmp);
    if (from_ptr) {
        uint32_t rip = ntohl(from.sin_addr.s_addr);
        uint16_t rport = ntohs(from.sin_port);
        if (!rip) { rip = s->remote_ip; rport = s->remote_port; }
        ws2_sockaddr_write(from_ptr, rip, rport);
    }
    if (fromlen_ptr && gw_valid(fromlen_ptr, 4u)) gw32(fromlen_ptr, 16u);
    g_wsa_last_error = 0u;
    return (int32_t)n;
}
static int win_wsa_recv(CpuState *c) {
    Win32Ws2Socket *s = ws2_find_socket(arg(c, 0));
    if (!s) { g_wsa_last_error = WS2_WSAENOTSOCK; return win_ret(c, 4u, WS2_SOCKET_ERROR); }
    int32_t r = ws2_do_recv(s, arg(c, 1), (int32_t)arg(c, 2), arg(c, 3), 0u, 0u);
    return win_ret(c, 4u, r < 0 ? WS2_SOCKET_ERROR : (uint32_t)r);
}
static int win_wsa_sendto(CpuState *c) {
    Win32Ws2Socket *s = ws2_find_socket(arg(c, 0));
    if (!s) { g_wsa_last_error = WS2_WSAENOTSOCK; return win_ret(c, 6u, WS2_SOCKET_ERROR); }
    if (s->type == 1u) {
        int32_t r = ws2_do_send(s, arg(c, 1), (int32_t)arg(c, 2));
        return win_ret(c, 6u, r < 0 ? WS2_SOCKET_ERROR : (uint32_t)r);
    }
    int32_t len = (int32_t)arg(c, 2);
    if (len < 0) { g_wsa_last_error = WS2_WSAEINVAL; return win_ret(c, 6u, WS2_SOCKET_ERROR); }
    if (s->fd < 0) { g_wsa_last_error = WS2_WSAENOTSOCK; return win_ret(c, 6u, WS2_SOCKET_ERROR); }
    uint32_t to_ptr = arg(c, 4);
    uint32_t ip = s->remote_ip;
    uint16_t port = s->remote_port;
    if (to_ptr) ws2_sockaddr_read(to_ptr, &ip, &port);
    if (!s->bound) {
        struct sockaddr_in bsin;
        ws2_make_sin(0u, 0u, &bsin);
        if (bind(s->fd, (struct sockaddr *)&bsin, sizeof(bsin)) == 0) {
            s->bound = 1;
            ws2_update_local(s);
        }
    }
    uint8_t stackbuf[4096];
    uint8_t *tmp = stackbuf;
    size_t want = len > 0 ? (size_t)len : 0u;
    if (want > sizeof(stackbuf)) {
        tmp = (uint8_t *)malloc(want);
        if (!tmp) { g_wsa_last_error = WS2_WSAENOBUFS; return win_ret(c, 6u, WS2_SOCKET_ERROR); }
    }
    if (want > 0u) ws2_guest_copy_in(arg(c, 1), tmp, want);
    struct sockaddr_in sin;
    ws2_make_sin(ip, port, &sin);
    ssize_t n = sendto(s->fd, tmp, want, 0, (struct sockaddr *)&sin, sizeof(sin));
    int e = errno;
    if (tmp != stackbuf) free(tmp);
    if (n < 0) {
        g_wsa_last_error = ws2_errno_to_wsa(e);
        log_append("WS2_32 sendto(s=0x%08X) -> SOCKET_ERROR (err=%u, nargs=6)\n",
                   s->handle, (unsigned)g_wsa_last_error);
        return win_ret(c, 6u, WS2_SOCKET_ERROR);
    }
    s->tx_bytes += (uint64_t)n;
    g_wsa_last_error = 0u;
    return win_ret(c, 6u, (uint32_t)n);
}
static int win_wsa_recvfrom(CpuState *c) {
    Win32Ws2Socket *s = ws2_find_socket(arg(c, 0));
    if (!s) { g_wsa_last_error = WS2_WSAENOTSOCK; return win_ret(c, 6u, WS2_SOCKET_ERROR); }
    int32_t r = ws2_do_recv(s, arg(c, 1), (int32_t)arg(c, 2), arg(c, 3), arg(c, 4), arg(c, 5));
    return win_ret(c, 6u, r < 0 ? WS2_SOCKET_ERROR : (uint32_t)r);
}
static int win_wsa_ioctlsocket(CpuState *c) {
    Win32Ws2Socket *s = ws2_find_socket(arg(c, 0));
    if (!s) { g_wsa_last_error = WS2_WSAENOTSOCK; return win_ret(c, 3u, WS2_SOCKET_ERROR); }
    uint32_t cmd = arg(c, 1), argp = arg(c, 2);
    if (cmd == 0x8004667Eu) {
        s->nonblocking = (argp && gw_valid(argp, 4u) && gr32(argp) != 0u) ? 1 : 0;
    } else if (cmd == 0x4004667Fu) {
        uint32_t avail = 0u;
        if (s->fd >= 0) {
            if (s->type == 2u) {
                uint8_t tmp[2048];
                ssize_t n = recvfrom(s->fd, tmp, sizeof(tmp), MSG_PEEK, NULL, NULL);
                if (n > 0) avail = (uint32_t)n;
            } else {
                int a = 0;
                if (ioctl(s->fd, FIONREAD, &a) == 0 && a > 0) avail = (uint32_t)a;
            }
        }
        if (argp && gw_valid(argp, 4u)) gw32(argp, avail);
    }
    g_wsa_last_error = 0u;
    return win_ret(c, 3u, 0u);
}
static int win_wsa_getsockopt(CpuState *c) {
    Win32Ws2Socket *s = ws2_find_socket(arg(c, 0));
    if (!s) { g_wsa_last_error = WS2_WSAENOTSOCK; return win_ret(c, 5u, WS2_SOCKET_ERROR); }
    uint32_t level = arg(c, 1), optname = arg(c, 2), optval = arg(c, 3), optlen = arg(c, 4);
    (void)level;
    uint32_t val = 0u;
    if (optname == 0x1007u) {
        ws2_check_connect(s);
        val = s->so_error;
        s->so_error = 0u;
    } else if (optname == 0x1008u) val = s->type;
    else if (optname == 0x1001u || optname == 0x1002u) val = 65536u;
    else if (optname == 0x0004u) val = s->bound ? 1u : 0u;
    if (optval && gw_valid(optval, 4u)) gw32(optval, val);
    if (optlen && gw_valid(optlen, 4u)) gw32(optlen, 4u);
    g_wsa_last_error = 0u;
    return win_ret(c, 5u, 0u);
}
static int win_wsa_setsockopt(CpuState *c) {
    Win32Ws2Socket *s = ws2_find_socket(arg(c, 0));
    if (!s) { g_wsa_last_error = WS2_WSAENOTSOCK; return win_ret(c, 5u, WS2_SOCKET_ERROR); }
    uint32_t level = arg(c, 1), optname = arg(c, 2), optval = arg(c, 3), optlen = arg(c, 4);
    if (s->fd >= 0 && optval && optlen >= 4u) {
        uint8_t buf[16];
        uint32_t n = optlen > sizeof(buf) ? (uint32_t)sizeof(buf) : optlen;
        ws2_guest_copy_in(optval, buf, n);
        if (level == 0xFFFFu) {
            if (optname == 0x0004u) {
                int v = (int)gr32(optval) ? 1 : 0;
                (void)buf;
                setsockopt(s->fd, SOL_SOCKET, SO_REUSEADDR, &v, sizeof(v));
            } else if (optname == 0x0020u) {
                int v = (int)gr32(optval) ? 1 : 0;
                setsockopt(s->fd, SOL_SOCKET, SO_BROADCAST, &v, sizeof(v));
            } else if (optname == 0x0008u) {
                int v = (int)gr32(optval) ? 1 : 0;
                setsockopt(s->fd, SOL_SOCKET, SO_KEEPALIVE, &v, sizeof(v));
            } else if (optname == 0x1001u || optname == 0x1002u) {
                int v = (int)gr32(optval);
                setsockopt(s->fd, SOL_SOCKET, optname == 0x1001u ? SO_SNDBUF : SO_RCVBUF, &v, sizeof(v));
            } else if (optname == 0x0080u && n >= 4u) {
                struct linger lg;
                lg.l_onoff = (int)(buf[0] | (buf[1] << 8));
                lg.l_linger = (int)(buf[2] | (buf[3] << 8));
                setsockopt(s->fd, SOL_SOCKET, SO_LINGER, &lg, sizeof(lg));
            }
        } else if (level == 6u && optname == 1u) {
            int v = (int)gr32(optval) ? 1 : 0;
            setsockopt(s->fd, IPPROTO_TCP, TCP_NODELAY, &v, sizeof(v));
        }
    }
    g_wsa_last_error = 0u;
    return win_ret(c, 5u, 0u);
}
static int win_wsa_getpeername(CpuState *c) {
    Win32Ws2Socket *s = ws2_find_socket(arg(c, 0));
    if (!s) { g_wsa_last_error = WS2_WSAENOTSOCK; return win_ret(c, 3u, WS2_SOCKET_ERROR); }
    ws2_check_connect(s);
    if (s->state != WS2_STATE_CONNECTED && s->state != WS2_STATE_LISTENING) {
        g_wsa_last_error = WS2_WSAENOTCONN;
        return win_ret(c, 3u, WS2_SOCKET_ERROR);
    }
    uint32_t ip = s->remote_ip;
    uint16_t port = s->remote_port;
    if (s->fd >= 0) {
        struct sockaddr_in sin;
        socklen_t slen = sizeof(sin);
        if (getpeername(s->fd, (struct sockaddr *)&sin, &slen) == 0 && sin.sin_family == AF_INET) {
            ip = ntohl(sin.sin_addr.s_addr);
            port = ntohs(sin.sin_port);
        }
    }
    ws2_sockaddr_write(arg(c, 1), ip, port);
    if (arg(c, 2) && gw_valid(arg(c, 2), 4u)) gw32(arg(c, 2), 16u);
    g_wsa_last_error = 0u;
    return win_ret(c, 3u, 0u);
}
static int win_wsa_getsockname(CpuState *c) {
    Win32Ws2Socket *s = ws2_find_socket(arg(c, 0));
    if (!s) { g_wsa_last_error = WS2_WSAENOTSOCK; return win_ret(c, 3u, WS2_SOCKET_ERROR); }
    ws2_update_local(s);
    ws2_sockaddr_write(arg(c, 1), s->local_ip, s->local_port);
    if (arg(c, 2) && gw_valid(arg(c, 2), 4u)) gw32(arg(c, 2), 16u);
    g_wsa_last_error = 0u;
    return win_ret(c, 3u, 0u);
}
static int win_wsa_shutdown(CpuState *c) {
    Win32Ws2Socket *s = ws2_find_socket(arg(c, 0));
    if (!s) { g_wsa_last_error = WS2_WSAENOTSOCK; return win_ret(c, 2u, WS2_SOCKET_ERROR); }
    int how = (int)arg(c, 1);
    if (s->fd < 0) { g_wsa_last_error = WS2_WSAENOTSOCK; return win_ret(c, 2u, WS2_SOCKET_ERROR); }
    ws2_flush_send(s);
    int sh = how == 0 ? SHUT_RD : (how == 1 ? SHUT_WR : SHUT_RDWR);
    if (shutdown(s->fd, sh) != 0) {
        g_wsa_last_error = ws2_errno_to_wsa(errno);
        return win_ret(c, 2u, WS2_SOCKET_ERROR);
    }
    g_wsa_last_error = 0u;
    return win_ret(c, 2u, 0u);
}
static int ws2_eval_fdset(uint32_t set_ptr, int mode) {
    if (!set_ptr || !gw_valid(set_ptr, 4u)) return 0;
    uint32_t cnt = gr32(set_ptr);
    if (cnt > 64u) cnt = 64u;
    uint32_t in[64];
    uint32_t ready[64];
    int rn = 0;
    for (uint32_t i = 0u; i < cnt; i++) {
        uint32_t p = set_ptr + 4u + i * 4u;
        in[i] = gw_valid(p, 4u) ? gr32(p) : 0u;
        if (in[i]) {
            Win32Ws2Socket *s = ws2_find_socket(in[i]);
            if (s) ws2_check_connect(s);
        }
    }
    for (uint32_t i = 0u; i < cnt; i++) {
        uint32_t h = in[i];
        Win32Ws2Socket *s = h ? ws2_find_socket(h) : NULL;
        if (!s) continue;
        int is_ready = 0;
        if (mode == 0) {
            if (s->type == 1u) {
                if (s->state == WS2_STATE_LISTENING) {
                    is_ready = (ws2_poll_revents(s, POLLIN) & POLLIN) != 0;
                } else if (s->state == WS2_STATE_CONNECTED) {
                    int rev = ws2_poll_revents(s, POLLIN);
                    is_ready = (rev & (POLLIN | POLLHUP | POLLERR)) != 0;
                }
            } else {
                is_ready = (ws2_poll_revents(s, POLLIN) & POLLIN) != 0;
            }
            if (s->type == 2u && s->state == WS2_STATE_NEW) {
                is_ready = (ws2_poll_revents(s, POLLIN) & POLLIN) != 0;
            }
        } else if (mode == 1) {
            if (s->type == 2u) {
                is_ready = 1;
            } else if (s->state == WS2_STATE_CONNECTED) {
                ws2_flush_send(s);
                is_ready = 1;
            } else if (s->state == WS2_STATE_ERROR) {
                is_ready = 1;
            }
        } else {
            if (s->state == WS2_STATE_ERROR) is_ready = 1;
            else {
                int rev = ws2_poll_revents(s, 0);
                if (rev & POLLERR) is_ready = 1;
            }
        }
        if (is_ready && rn < 64) ready[rn++] = h;
    }
    gw32(set_ptr, (uint32_t)rn);
    for (int i = 0; i < rn; i++) gw32(set_ptr + 4u + (uint32_t)i * 4u, ready[i]);
    return rn;
}
static int win_wsa_select(CpuState *c) {
    int total = 0;
    total += ws2_eval_fdset(arg(c, 1), 0);
    total += ws2_eval_fdset(arg(c, 2), 1);
    total += ws2_eval_fdset(arg(c, 3), 2);
    g_wsa_last_error = 0u;
    double now = now_ms();
    if (total > 0 && now - g_ws2_select_log_ms >= 4000.0) {
        g_ws2_select_log_ms = now;
        log_append("WS2_32 select(nfds=%u) -> %d ready\n", arg(c, 0), total);
    }
    ws2_maybe_log_io();
    return win_ret(c, 5u, (uint32_t)total);
}
static int win_wsa_gethostbyname(CpuState *c) {
    uint32_t p = arg(c, 0);
    char name[256];
    name[0] = '\0';
    if (p && gw_valid(p, 1u)) guest_cstr(p, name, sizeof(name));
    if (!name[0]) snprintf(name, sizeof(name), "tmnf");
    char *trim = name;
    while (*trim == ' ' || *trim == '\t') trim++;
    uint32_t ip = tmnf_net_resolve_ipv4(trim);
    if (ip == 0u) {
        g_wsa_last_error = WS2_WSAHOST_NOT_FOUND;
        log_append("WS2_32 gethostbyname(\"%s\") -> NULL (WSAHOST_NOT_FOUND 11001, nargs=1)\n", trim);
        return win_ret(c, 1u, 0u);
    }
    uint32_t he = ws2_hostent(trim, ip);
    if (!he) {
        g_wsa_last_error = WS2_WSAHOST_NOT_FOUND;
        log_append("WS2_32 gethostbyname(\"%s\") -> NULL (no hostent buffer, nargs=1)\n", trim);
        return win_ret(c, 1u, 0u);
    }
    g_wsa_last_error = 0u;
    log_append("WS2_32 gethostbyname(\"%s\") -> hostent 0x%08X (%u.%u.%u.%u, nargs=1)\n",
               trim, he, (unsigned)((ip >> 24) & 0xFFu), (unsigned)((ip >> 16) & 0xFFu),
               (unsigned)((ip >> 8) & 0xFFu), (unsigned)(ip & 0xFFu));
    return win_ret(c, 1u, he);
}
static int win_wsa_gethostbyaddr(CpuState *c) {
    uint32_t ip = 0u;
    uint32_t p = arg(c, 0);
    if (p && gw_valid(p, 4u)) {
        ip = ((uint32_t)gr8(p) << 24) | ((uint32_t)gr8(p + 1u) << 16) |
             ((uint32_t)gr8(p + 2u) << 8) | (uint32_t)gr8(p + 3u);
    }
    if (ip == 0u) ip = tmnf_net_local_ipv4();
    char name[32];
    if (ip == WIN32_WS2_LOCAL_IP) snprintf(name, sizeof(name), "localhost");
    else snprintf(name, sizeof(name), "%u.%u.%u.%u", (unsigned)((ip >> 24) & 0xFFu),
                  (unsigned)((ip >> 16) & 0xFFu), (unsigned)((ip >> 8) & 0xFFu),
                  (unsigned)(ip & 0xFFu));
    uint32_t he = ws2_hostent(name, ip);
    if (!he) {
        g_wsa_last_error = WS2_WSAHOST_NOT_FOUND;
        log_append("WS2_32 gethostbyaddr() -> NULL (nargs=3)\n");
        return win_ret(c, 3u, 0u);
    }
    g_wsa_last_error = 0u;
    log_append("WS2_32 gethostbyaddr(%s) -> hostent 0x%08X (nargs=3)\n", name, he);
    return win_ret(c, 3u, he);
}
static int win_wsa_gethostname(CpuState *c) {
    uint32_t buf = arg(c, 0), len = arg(c, 1);
    const char *name = "tmnf";
    if (buf && len > 0u) {
        size_t n = strlen(name);
        uint32_t i = 0u;
        for (; i < n && i + 1u < len; i++) gw8(buf + i, (uint8_t)name[i]);
        gw8(buf + i, 0u);
    }
    g_wsa_last_error = 0u;
    log_append("WS2_32 gethostname() -> 0 (\"%s\", nargs=2)\n", name);
    return win_ret(c, 2u, 0u);
}
static int win_wsa_inet_addr(CpuState *c) {
    char s[64];
    s[0] = '\0';
    guest_cstr(arg(c, 0), s, sizeof(s));
    unsigned parts[4] = {0, 0, 0, 0};
    int idx = 0;
    const char *p = s;
    int ok = 1;
    while (*p && *p != ' ') {
        if (*p < '0' || *p > '9') { ok = 0; break; }
        unsigned v = 0u;
        while (*p >= '0' && *p <= '9') {
            v = v * 10u + (unsigned)(*p - '0');
            if (v > 255u) { ok = 0; break; }
            p++;
        }
        if (!ok || idx >= 4) { ok = 0; break; }
        parts[idx++] = v;
        if (*p == '.') { p++; continue; }
        break;
    }
    if (idx != 4 || *p != '\0') ok = 0;
    if (!ok) {
        log_append("WS2_32 inet_addr(\"%s\") -> INADDR_NONE (nargs=1)\n", s);
        return win_ret(c, 1u, 0xFFFFFFFFu);
    }
    uint32_t r = (parts[3] << 24) | (parts[2] << 16) | (parts[1] << 8) | parts[0];
    log_append("WS2_32 inet_addr(\"%s\") -> 0x%08X (nargs=1)\n", s, r);
    return win_ret(c, 1u, r);
}
static int win_wsa_inet_ntoa(CpuState *c) {
    uint32_t v = arg(c, 0);
    char text[32];
    snprintf(text, sizeof(text), "%u.%u.%u.%u",
             v & 0xFFu, (v >> 8) & 0xFFu, (v >> 16) & 0xFFu, (v >> 24) & 0xFFu);
    if (!g_wsa_ntoa_ptr) g_wsa_ntoa_ptr = heap_alloc_size(32u, 1u);
    if (g_wsa_ntoa_ptr) {
        size_t n = strlen(text);
        for (size_t i = 0u; i <= n; i++) gw8(g_wsa_ntoa_ptr + (uint32_t)i, (uint8_t)text[i]);
    }
    log_append("WS2_32 inet_ntoa(0x%08X) -> \"%s\" (nargs=1)\n", v, text);
    return win_ret(c, 1u, g_wsa_ntoa_ptr);
}
static int win_wsa_htonl(CpuState *c) {
    uint32_t v = arg(c, 0);
    return win_ret(c, 1u, (v >> 24) | ((v >> 8) & 0x0000FF00u) |
                          ((v << 8) & 0x00FF0000u) | (v << 24));
}
static int win_wsa_htons(CpuState *c) {
    uint32_t v = arg(c, 0) & 0xFFFFu;
    return win_ret(c, 1u, ((v & 0xFFu) << 8) | ((v >> 8) & 0xFFu));
}
static int win_wsa_ntohl(CpuState *c) { return win_wsa_htonl(c); }
static int win_wsa_ntohs(CpuState *c) { return win_wsa_htons(c); }
static int win_wsa_getprotobyname(CpuState *c) {
    char name[64]; guest_cstr(arg(c, 0), name, sizeof(name));
    log_append("WS2_32 getprotobyname(\"%s\") -> NULL\n", name);
    return win_ret(c, 1u, 0u);
}
static int win_wsa_getprotobynumber(CpuState *c) {
    log_append("WS2_32 getprotobynumber(%u) -> NULL\n", arg(c, 0));
    return win_ret(c, 1u, 0u);
}
static int win_wsa_getservbyname(CpuState *c) {
    char name[64], proto[32];
    guest_cstr(arg(c, 0), name, sizeof(name));
    guest_cstr(arg(c, 1), proto, sizeof(proto));
    log_append("WS2_32 getservbyname(\"%s\", \"%s\") -> NULL\n", name, proto);
    return win_ret(c, 2u, 0u);
}
static int win_wsa_getservbyport(CpuState *c) {
    log_append("WS2_32 getservbyport(%u) -> NULL\n", arg(c, 0));
    return win_ret(c, 2u, 0u);
}
static int win_wsa_async_fail(CpuState *c, const char *name, uint32_t nargs) {
    g_wsa_last_error = WS2_WSAENETDOWN;
    log_append("WS2_32 %s() -> 0 (WSAENETDOWN 10050)\n", name);
    return win_ret(c, nargs, 0u);
}
static int win_wsa_async_select(CpuState *c) {
    g_wsa_last_error = WS2_WSAENETDOWN;
    log_append("WS2_32 WSAAsyncSelect(s=0x%X) -> SOCKET_ERROR (WSAENETDOWN 10050)\n", arg(c, 0));
    return win_ret(c, 4u, WS2_SOCKET_ERROR);
}
static int win_wsa_async_get_host_by_addr(CpuState *c) { return win_wsa_async_fail(c, "WSAAsyncGetHostByAddr", 7u); }
static int win_wsa_async_get_host_by_name(CpuState *c) { return win_wsa_async_fail(c, "WSAAsyncGetHostByName", 5u); }
static int win_wsa_async_get_proto_by_number(CpuState *c) { return win_wsa_async_fail(c, "WSAAsyncGetProtoByNumber", 5u); }
static int win_wsa_async_get_proto_by_name(CpuState *c) { return win_wsa_async_fail(c, "WSAAsyncGetProtoByName", 5u); }
static int win_wsa_async_get_serv_by_port(CpuState *c) { return win_wsa_async_fail(c, "WSAAsyncGetServByPort", 6u); }
static int win_wsa_async_get_serv_by_name(CpuState *c) { return win_wsa_async_fail(c, "WSAAsyncGetServByName", 6u); }
static int win_wsa_async_cancel(CpuState *c) {
    log_append("WS2_32 WSACancelAsyncRequest(0x%X) -> 0\n", arg(c, 0));
    return win_ret(c, 1u, 0u);
}
static int win_wsa_set_blocking_hook(CpuState *c) {
    log_append("WS2_32 WSASetBlockingHook(0x%08X) -> NULL\n", arg(c, 0));
    return win_ret(c, 1u, 0u);
}
static int win_wsa_unhook_blocking_hook(CpuState *c) {
    log_append("WS2_32 WSAUnhookBlockingHook -> 0\n");
    return win_ret(c, 0u, 0u);
}
static int win_wsa_cancel_blocking_call(CpuState *c) {
    log_append("WS2_32 WSACancelBlockingCall -> 0\n");
    return win_ret(c, 0u, 0u);
}
static int win_wsa_is_blocking(CpuState *c) {
    log_append("WS2_32 WSAIsBlocking -> 0\n");
    return win_ret(c, 0u, 0u);
}
static int win_wsa_fd_is_set(CpuState *c) {
    uint32_t s = arg(c, 0), set = arg(c, 1);
    int isset = 0;
    if (set && gw_valid(set, 4u)) {
        uint32_t count = gr32(set);
        if (count > 64u) count = 64u;
        for (uint32_t i = 0u; i < count; i++) {
            uint32_t p = set + 4u + i * 4u;
            if (gw_valid(p, 4u) && gr32(p) == s) { isset = 1; break; }
        }
    }
    return win_ret(c, 2u, isset ? 1u : 0u);
}
static int win_wsa_recv_ex(CpuState *c) {
    uint32_t h = arg(c, 0), bufs_ptr = arg(c, 1), buf_cnt = arg(c, 2);
    uint32_t recvd_ptr = arg(c, 3), flags_ptr = arg(c, 4);
    Win32Ws2Socket *s = ws2_find_socket(h);
    if (!s) { g_wsa_last_error = WS2_WSAENOTSOCK; return win_ret(c, 7u, WS2_SOCKET_ERROR); }
    if (recvd_ptr && gw_valid(recvd_ptr, 4u)) gw32(recvd_ptr, 0u);
    uint32_t flags = (flags_ptr && gw_valid(flags_ptr, 4u)) ? gr32(flags_ptr) : 0u;
    if (buf_cnt > 32u) buf_cnt = 32u;
    size_t total = 0u;
    for (uint32_t i = 0u; i < buf_cnt; i++) {
        uint32_t bp = bufs_ptr + i * 8u;
        if (!gw_valid(bp, 8u)) break;
        uint32_t blen = gr32(bp);
        total += blen;
    }
    if (total == 0u) { g_wsa_last_error = 0u; return win_ret(c, 7u, 0u); }
    if (total > 1024u * 1024u) total = 1024u * 1024u;
    uint8_t *tmp = (uint8_t *)malloc(total);
    if (!tmp) { g_wsa_last_error = WS2_WSAENOBUFS; return win_ret(c, 7u, WS2_SOCKET_ERROR); }
    /* Receive into tmp using the socket directly (one datagram for UDP). */
    int32_t got = -1;
    if (s->fd >= 0) {
        if (s->type == 1u) {
            ws2_check_connect(s);
            if (s->state == WS2_STATE_CONNECTING) { g_wsa_last_error = WS2_WSAEWOULDBLOCK; }
            else if (s->state == WS2_STATE_ERROR) g_wsa_last_error = s->so_error ? s->so_error : WS2_WSAECONNRESET;
            else if (s->state != WS2_STATE_CONNECTED) g_wsa_last_error = WS2_WSAENOTCONN;
            else {
                ssize_t n = recv(s->fd, tmp, total, (flags & 2u) ? MSG_PEEK : 0);
                if (n < 0) g_wsa_last_error = ws2_errno_to_wsa(errno);
                else { got = (int32_t)n; if (!(flags & 2u)) s->rx_bytes += (uint64_t)n; g_wsa_last_error = 0u; }
            }
        } else {
            ssize_t n = recvfrom(s->fd, tmp, total, (flags & 2u) ? MSG_PEEK : 0, NULL, NULL);
            if (n < 0) g_wsa_last_error = ws2_errno_to_wsa(errno);
            else { got = (int32_t)n; if (!(flags & 2u)) s->rx_bytes += (uint64_t)n; g_wsa_last_error = 0u; }
        }
    } else {
        g_wsa_last_error = WS2_WSAENOTSOCK;
    }
    if (got < 0) {
        free(tmp);
        return win_ret(c, 7u, WS2_SOCKET_ERROR);
    }
    size_t off = 0u;
    for (uint32_t i = 0u; i < buf_cnt && off < (size_t)got; i++) {
        uint32_t bp = bufs_ptr + i * 8u;
        if (!gw_valid(bp, 8u)) break;
        uint32_t blen = gr32(bp);
        uint32_t bptr = gr32(bp + 4u);
        size_t n = (size_t)got - off;
        if (n > blen) n = blen;
        if (n > 0u) ws2_guest_copy_out(bptr, tmp + off, n);
        off += n;
    }
    free(tmp);
    if (recvd_ptr && gw_valid(recvd_ptr, 4u)) gw32(recvd_ptr, (uint32_t)off);
    if (flags_ptr && gw_valid(flags_ptr, 4u)) gw32(flags_ptr, 0u);
    return win_ret(c, 7u, 0u);
}
static int win_wsa_send_ex(CpuState *c) {
    uint32_t h = arg(c, 0), bufs_ptr = arg(c, 1), buf_cnt = arg(c, 2);
    uint32_t sent_ptr = arg(c, 3);
    Win32Ws2Socket *s = ws2_find_socket(h);
    if (!s) { g_wsa_last_error = WS2_WSAENOTSOCK; return win_ret(c, 7u, WS2_SOCKET_ERROR); }
    if (sent_ptr && gw_valid(sent_ptr, 4u)) gw32(sent_ptr, 0u);
    if (buf_cnt > 32u) buf_cnt = 32u;
    size_t total = 0u;
    for (uint32_t i = 0u; i < buf_cnt; i++) {
        uint32_t bp = bufs_ptr + i * 8u;
        if (!gw_valid(bp, 8u)) break;
        total += gr32(bp);
    }
    if (total > 1024u * 1024u) total = 1024u * 1024u;
    uint8_t *tmp = total ? (uint8_t *)malloc(total) : NULL;
    if (total && !tmp) { g_wsa_last_error = WS2_WSAENOBUFS; return win_ret(c, 7u, WS2_SOCKET_ERROR); }
    size_t off = 0u;
    for (uint32_t i = 0u; i < buf_cnt && off < total; i++) {
        uint32_t bp = bufs_ptr + i * 8u;
        if (!gw_valid(bp, 8u)) break;
        uint32_t blen = gr32(bp);
        uint32_t bptr = gr32(bp + 4u);
        size_t n = blen;
        if (n > total - off) n = total - off;
        if (n) ws2_guest_copy_in(bptr, tmp + off, n);
        off += n;
    }
    int32_t sent = -1;
    if (total == 0u) {
        sent = 0;
        g_wsa_last_error = 0u;
    } else if (s->type == 1u) {
        ws2_check_connect(s);
        if (s->state == WS2_STATE_CONNECTING) g_wsa_last_error = WS2_WSAEWOULDBLOCK;
        else if (s->state == WS2_STATE_ERROR) g_wsa_last_error = s->so_error ? s->so_error : WS2_WSAECONNRESET;
        else if (s->state != WS2_STATE_CONNECTED) g_wsa_last_error = WS2_WSAENOTCONN;
        else if (ws2_queue_send(s, tmp, total)) { sent = (int32_t)total; g_wsa_last_error = 0u; }
        else g_wsa_last_error = WS2_WSAEWOULDBLOCK;
    } else if (s->remote_ip == 0u && s->remote_port == 0u) {
        g_wsa_last_error = WS2_WSAENOTCONN;
    } else if (s->fd < 0) {
        g_wsa_last_error = WS2_WSAENOTSOCK;
    } else {
        struct sockaddr_in sin;
        ws2_make_sin(s->remote_ip, s->remote_port, &sin);
        ssize_t n = sendto(s->fd, tmp, total, 0, (struct sockaddr *)&sin, sizeof(sin));
        if (n < 0) g_wsa_last_error = ws2_errno_to_wsa(errno);
        else { s->tx_bytes += (uint64_t)n; sent = (int32_t)n; g_wsa_last_error = 0u; }
    }
    free(tmp);
    if (sent < 0) return win_ret(c, 7u, WS2_SOCKET_ERROR);
    if (sent_ptr && gw_valid(sent_ptr, 4u)) gw32(sent_ptr, (uint32_t)sent);
    return win_ret(c, 7u, 0u);
}
static int win_wsa_ioctl(CpuState *c) {
    return win_ret(c, 9u, 0u);
}
static int win_wsa_event_select(CpuState *c) {
    return win_ret(c, 3u, 0u);
}
static int win_wsa_enum_events(CpuState *c) {
    uint32_t out = arg(c, 2);
    if (out && gw_valid(out, 44u)) gzero(out, 44u);
    return win_ret(c, 3u, 0u);
}
static int win_wsa_create_event(CpuState *c) { return win_ret(c, 0u, 0x00020001u); }
static int win_wsa_close_event(CpuState *c) { (void)arg(c, 0); return win_ret(c, 1u, 1u); }
static int win_wsa_reset_event(CpuState *c) { (void)arg(c, 0); return win_ret(c, 1u, 1u); }
static int win_wsa_set_event(CpuState *c) { (void)arg(c, 0); return win_ret(c, 1u, 1u); }
static int win_wsa_wait_events(CpuState *c) {
    for (int i = 0; i < 5; i++) (void)arg(c, i);
    return win_ret(c, 5u, 0u);
}
static int win_wsa_socket_a(CpuState *c) {
    /* WSASocketA/W(af, type, proto, lpProtocolInfo, g, flags): create a normal
     * AF_INET socket and pop all six arguments. */
    uint32_t af = arg(c, 0), type = arg(c, 1), proto = arg(c, 2);
    uint32_t args[3] = { af, type, proto };
    uint32_t saved_esp = c->gpr[REG_ESP];
    (void)saved_esp;
    int r = win_wsa_socket(c);
    (void)r;
    c->gpr[REG_ESP] += 12u;
    (void)args;
    return 1;
}

/* ---- WINMM MMIO (0.16.7) ------------------------------------------------
 * The game opens its sound files with mmioOpenW and walks RIFF/WAVE chunks
 * with mmioDescend/mmioAscend/mmioRead/mmioSeek. The old arg-count stubs
 * returned 0 (a 3-arg stdcall with the wrong pop) so every sound open failed.
 * Files are resolved through the game root and read into a small in-memory
 * buffer per handle; the chunk walk matches the reference browser port. */
#define WIN32_MMIO_MAX 64
#define WIN32_MMIO_HANDLE_BASE 0x7F00B000u
typedef struct {
    int used;
    uint32_t handle;
    uint8_t *data;
    uint32_t size;
    uint32_t pos;
} Win32Mmio;
static Win32Mmio g_mmio[WIN32_MMIO_MAX];

static void win_mmio_reset(void) {
    for (int i = 0; i < WIN32_MMIO_MAX; i++) {
        if (g_mmio[i].data) free(g_mmio[i].data);
        g_mmio[i].data = NULL;
        g_mmio[i].used = 0;
        g_mmio[i].size = 0u;
        g_mmio[i].pos = 0u;
    }
}
static Win32Mmio *win_mmio_from_handle(uint32_t h) {
    for (int i = 0; i < WIN32_MMIO_MAX; i++) {
        if (g_mmio[i].used && g_mmio[i].handle == h) return &g_mmio[i];
    }
    return NULL;
}
static uint32_t mmio_le32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static void guest_copy_out(uint32_t addr, const uint8_t *src, uint32_t n) {
    if (n == 0u) return;
    if (gw_valid(addr, n)) {
        memcpy(g_tmnf_guest_base + addr, src, n);
        return;
    }
    for (uint32_t i = 0u; i < n; i++) gw8(addr + i, src[i]);
}
static void guest_copy_in(uint32_t addr, uint8_t *dst, uint32_t n) {
    if (n == 0u) return;
    if (gw_valid(addr, n)) {
        memcpy(dst, g_tmnf_guest_base + addr, n);
        return;
    }
    for (uint32_t i = 0u; i < n; i++) dst[i] = gr8(addr + i);
}
static int win_mmio_open_common(CpuState *c, int wide) {
    char name[512];
    name[0] = '\0';
    uint32_t file_ptr = arg(c, 0), info_ptr = arg(c, 1);
    if (file_ptr) {
        if (wide) guest_wstr(file_ptr, name, sizeof(name));
        else guest_cstr(file_ptr, name, sizeof(name));
    }
    uint8_t *data = NULL;
    uint32_t size = 0u;
    if (info_ptr && gw_valid(info_ptr, 0x1Cu)) {
        uint32_t fcc = gr32(info_ptr + 4u);
        uint32_t cch = gr32(info_ptr + 0x14u);
        uint32_t pch = gr32(info_ptr + 0x18u);
        if (fcc == 0x204D454Du && pch && cch > 0u && cch < 64u * 1024u * 1024u) {
            data = (uint8_t *)malloc(cch);
            if (data) {
                guest_copy_in(pch, data, cch);
                size = cch;
            }
        }
    }
    if (!data && name[0]) {
        uint32_t fh = file_open_handle(name, 0x80000000u, 3u);
        if (fh != 0xFFFFFFFFu) {
            FILE *fp = file_for_handle(fh);
            if (fp) {
                long end = -1;
                if (fseek(fp, 0, SEEK_END) == 0) end = ftell(fp);
                if (end >= 0 && (uint64_t)end < 64ULL * 1024ULL * 1024ULL) {
                    if (fseek(fp, 0, SEEK_SET) == 0) {
                        size = (uint32_t)end;
                        data = (uint8_t *)malloc(size ? size : 1u);
                        if (data && size > 0u) {
                            size_t got = fread(data, 1u, size, fp);
                            if (got < size) size = (uint32_t)got;
                        }
                    }
                }
            }
            uint32_t slot = fh - 0x100u;
            if (slot < WIN32_MAX_FILES && g_files[slot]) {
                fclose(g_files[slot]);
                g_files[slot] = NULL;
                g_file_readonly[slot] = 0;
            }
        }
    }
    if (!data) {
        log_append("WINMM %s(\"%s\", nargs=3) -> NULL (open failed)\n",
                   wide ? "mmioOpenW" : "mmioOpenA", name);
        return win_ret(c, 3u, 0u);
    }
    Win32Mmio *m = NULL;
    for (int i = 0; i < WIN32_MMIO_MAX; i++) {
        if (!g_mmio[i].used) {
            m = &g_mmio[i];
            memset(m, 0, sizeof(*m));
            m->used = 1;
            m->handle = WIN32_MMIO_HANDLE_BASE + (uint32_t)i;
            break;
        }
    }
    if (!m) {
        free(data);
        log_append("WINMM %s(\"%s\", nargs=3) -> NULL (out of handles)\n",
                   wide ? "mmioOpenW" : "mmioOpenA", name);
        return win_ret(c, 3u, 0u);
    }
    m->data = data;
    m->size = size;
    m->pos = 0u;
    log_append("WINMM %s(\"%s\", nargs=3) -> handle 0x%08X (%u bytes)\n",
               wide ? "mmioOpenW" : "mmioOpenA", name, m->handle, size);
    return win_ret(c, 3u, m->handle);
}
static int win_mmio_open_w(CpuState *c) { return win_mmio_open_common(c, 1); }
static int win_mmio_open_a(CpuState *c) { return win_mmio_open_common(c, 0); }
static int win_mmio_close(CpuState *c) {
    uint32_t h = arg(c, 0);
    Win32Mmio *m = win_mmio_from_handle(h);
    if (!m) {
        log_append("WINMM mmioClose(0x%08X, nargs=2) -> 1 (bad handle)\n", h);
        return win_ret(c, 2u, 1u);
    }
    free(m->data);
    memset(m, 0, sizeof(*m));
    log_append("WINMM mmioClose(0x%08X, nargs=2) -> 0\n", h);
    return win_ret(c, 2u, 0u);
}
static int win_mmio_descend(CpuState *c) {
    uint32_t h = arg(c, 0), ck_ptr = arg(c, 1), parent_ptr = arg(c, 2), flags = arg(c, 3);
    Win32Mmio *m = win_mmio_from_handle(h);
    if (!m || !ck_ptr || !gw_valid(ck_ptr, 20u)) {
        log_append("WINMM mmioDescend(0x%08X, flags=0x%X, nargs=4) -> 257 (bad handle/info)\n", h, flags);
        return win_ret(c, 4u, 257u);
    }
    const uint8_t *data = m->data;
    uint32_t limit = m->size;
    if (parent_ptr && gw_valid(parent_ptr, 20u)) {
        uint32_t psize = gr32(parent_ptr + 4u);
        uint32_t poff = gr32(parent_ptr + 12u);
        if (poff <= m->size && psize <= m->size - poff) limit = poff + psize;
        else limit = m->size;
    }
    uint32_t want_ckid = (flags & 0x10u) ? gr32(ck_ptr + 0u) :
                         ((flags & 0x20u) ? 0x46464952u : ((flags & 0x40u) ? 0x5453494Cu : 0u));
    uint32_t want_fcc = (flags & (0x20u | 0x40u)) ? gr32(ck_ptr + 8u) : 0u;
    while (m->pos + 8u <= limit) {
        uint32_t ckid = mmio_le32(data + m->pos);
        uint32_t cksize = mmio_le32(data + m->pos + 4u);
        int is_container = (ckid == 0x46464952u || ckid == 0x5453494Cu); /* RIFF / LIST */
        uint32_t fcc = (is_container && m->pos + 12u <= limit) ? mmio_le32(data + m->pos + 8u) : 0u;
        int match = (flags == 0u) ||
                    ((flags & 0x10u) && ckid == want_ckid) ||
                    ((flags & 0x20u) && ckid == 0x46464952u && (!want_fcc || fcc == want_fcc)) ||
                    ((flags & 0x40u) && ckid == 0x5453494Cu && (!want_fcc || fcc == want_fcc));
        if (match) {
            gw32(ck_ptr + 0u, ckid);
            gw32(ck_ptr + 4u, cksize);
            gw32(ck_ptr + 8u, fcc);
            gw32(ck_ptr + 12u, m->pos + 8u);
            gw32(ck_ptr + 16u, 0u);
            m->pos += is_container ? 12u : 8u;
            return win_ret(c, 4u, 0u);
        }
        uint64_t next = (uint64_t)m->pos + 8ULL + cksize + (cksize & 1u);
        if (next <= m->pos || next > limit) break;
        m->pos = (uint32_t)next;
    }
    log_append("WINMM mmioDescend(0x%08X, flags=0x%X, nargs=4) -> 265 (chunk not found)\n", h, flags);
    return win_ret(c, 4u, 265u);
}
static int win_mmio_ascend(CpuState *c) {
    uint32_t h = arg(c, 0), ck_ptr = arg(c, 1);
    Win32Mmio *m = win_mmio_from_handle(h);
    if (!m || !ck_ptr || !gw_valid(ck_ptr, 20u)) return win_ret(c, 3u, 1u);
    uint32_t cksize = gr32(ck_ptr + 4u);
    uint32_t data_off = gr32(ck_ptr + 12u);
    uint64_t next = (uint64_t)data_off + cksize + (cksize & 1u);
    m->pos = next > m->size ? m->size : (uint32_t)next;
    return win_ret(c, 3u, 0u);
}
static int win_mmio_read(CpuState *c) {
    uint32_t h = arg(c, 0), dst = arg(c, 1);
    int32_t len = (int32_t)arg(c, 2);
    Win32Mmio *m = win_mmio_from_handle(h);
    if (!m || len < 0) return win_ret(c, 3u, 0xFFFFFFFFu);
    uint32_t want = (uint32_t)len;
    uint32_t avail = m->size > m->pos ? m->size - m->pos : 0u;
    if (want > avail) want = avail;
    if (want > 0u) {
        guest_copy_out(dst, m->data + m->pos, want);
        m->pos += want;
    }
    return win_ret(c, 3u, want);
}
static int win_mmio_seek(CpuState *c) {
    uint32_t h = arg(c, 0);
    int32_t off = (int32_t)arg(c, 1);
    uint32_t origin = arg(c, 2);
    Win32Mmio *m = win_mmio_from_handle(h);
    if (!m) return win_ret(c, 3u, 0xFFFFFFFFu);
    int64_t np = (int64_t)m->pos;
    if (origin == 0u) np = off;
    else if (origin == 1u) np = (int64_t)m->pos + off;
    else if (origin == 2u) np = (int64_t)m->size + off;
    if (np < 0) np = 0;
    if (np > (int64_t)m->size) np = m->size;
    m->pos = (uint32_t)np;
    return win_ret(c, 3u, m->pos);
}
static int win_mmio_write(CpuState *c) {
    uint32_t h = arg(c, 0);
    int32_t len = (int32_t)arg(c, 2);
    Win32Mmio *m = win_mmio_from_handle(h);
    if (!m || len < 0) return win_ret(c, 3u, 0xFFFFFFFFu);
    return win_ret(c, 3u, (uint32_t)len);
}
static int win_mmio_flush(CpuState *c) {
    Win32Mmio *m = win_mmio_from_handle(arg(c, 0));
    return win_ret(c, 2u, m ? 0u : 1u);
}
static int win_mmio_get_info(CpuState *c) {
    uint32_t h = arg(c, 0), info = arg(c, 1);
    Win32Mmio *m = win_mmio_from_handle(h);
    if (!m) return win_ret(c, 3u, 1u);
    if (info && gw_valid(info, 0x30u)) {
        gw32(info + 0x14u, 0u);
        gw32(info + 0x18u, 0u);
        gw32(info + 0x1Cu, 0u);
        gw32(info + 0x20u, 0u);
        gw32(info + 0x24u, 0u);
        gw32(info + 0x28u, 0u);
        gw32(info + 0x2Cu, m->pos);
    }
    return win_ret(c, 3u, 0u);
}
static int win_mmio_set_info(CpuState *c) {
    Win32Mmio *m = win_mmio_from_handle(arg(c, 0));
    return win_ret(c, 3u, m ? 0u : 1u);
}
static int win_mmio_advance(CpuState *c) {
    Win32Mmio *m = win_mmio_from_handle(arg(c, 0));
    return win_ret(c, 3u, m ? 0u : 1u);
}
static uint32_t mmio_fourcc_from_text(const char *s) {
    uint32_t v = 0u;
    if (!s) return 0u;
    for (int i = 0; i < 4 && s[i]; i++) {
        char ch = s[i];
        if (ch >= 'a' && ch <= 'z') ch = (char)(ch - 32);
        v |= (uint32_t)(uint8_t)ch << (i * 8);
    }
    return v;
}
static int win_mmio_string_to_fourcc(CpuState *c, int wide) {
    char s[64];
    s[0] = '\0';
    if (arg(c, 0)) {
        if (wide) guest_wstr(arg(c, 0), s, sizeof(s));
        else guest_cstr(arg(c, 0), s, sizeof(s));
    }
    uint32_t fcc = mmio_fourcc_from_text(s);
    return win_ret(c, 2u, fcc);
}
static int win_mmio_string_to_fourcc_a(CpuState *c) { return win_mmio_string_to_fourcc(c, 0); }
static int win_mmio_string_to_fourcc_w(CpuState *c) { return win_mmio_string_to_fourcc(c, 1); }

static int win_time_period(CpuState *c) { (void)arg(c, 0); return win_ret(c, 1u, 0u); }

/* 0.16.64: WININET.dll with real HTTP/HTTPS. Handles follow the Win32
 * session -> connect -> request model and deliver INTERNET_STATUS_CALLBACK
 * notifications (HANDLE_CREATED 60, REQUEST_COMPLETE 100, HANDLE_CLOSING 70)
 * through tmnf_win32_pump_messages(). HTTP runs on a worker thread
 * (TMNFNet.c) so the game's frame loop never waits on the network; a
 * synchronous HttpSendRequestA waits for its own job. */
#define WININET_MAX_HANDLES 64
#define WININET_HANDLE_BASE 0x0A100001u
#define WININET_KIND_SESSION 1
#define WININET_KIND_CONNECT 2
#define WININET_KIND_REQUEST 3
#define WININET_FLAG_ASYNC 0x10000000u
#define WININET_FLAG_SECURE 0x00800000u
#define WININET_FLAG_NO_AUTO_REDIRECT 0x00200000u
#define WININET_STATUS_HANDLE_CREATED 60u
#define WININET_STATUS_HANDLE_CLOSING 70u
#define WININET_STATUS_REQUEST_COMPLETE 100u
#define WININET_ERROR_INVALID_HANDLE 6u
#define WININET_ERROR_INSUFFICIENT_BUFFER 122u
#define WININET_ERROR_IO_PENDING 997u
#define WININET_ERROR_CANNOT_CONNECT 12029u
#define WININET_ERROR_TIMEOUT 12002u
#define WININET_ERROR_INVALID_URL 12005u
#define WININET_ERROR_NAME_NOT_RESOLVED 12007u
#define WININET_ERROR_HTTP_HEADER_NOT_FOUND 12150u
#define WININET_MAX_CALLBACKS 128

typedef struct {
    int used;
    uint32_t handle;
    uint8_t kind;
    uint32_t callback;
    uint32_t context;
    uint32_t flags;
    uint32_t parent;
    char host[256];
    uint16_t port;
    char agent[128];
    char user[128];
    char pass[128];
    char method[16];
    char url[2048];
    uint32_t req_flags;
    uint32_t sec_flags;
    char *extra_headers;
    TmnfHttpJob *job;
    TmnfHttpResult response;
    int have_response;
    size_t read_pos;
    int closed;
} WinInetObj;

typedef struct {
    uint32_t callback;
    uint32_t inet;
    uint32_t context;
    uint32_t status;
    uint32_t result;
    uint32_t error;
} WinInetCallback;

static WinInetObj g_wininet[WININET_MAX_HANDLES];
static uint32_t g_wininet_next_handle = WININET_HANDLE_BASE;
static uint32_t g_wininet_async_res_ptr = 0u;
static WinInetCallback g_wininet_cb[WININET_MAX_CALLBACKS];
static int g_wininet_cb_head = 0;
static int g_wininet_cb_count = 0;
static int g_wininet_test_capture = 0;
static WinInetCallback g_wininet_captured[16];
static int g_wininet_captured_count = 0;

static void wininet_set_last_error(uint32_t err) {
    g_last_error = err;
    if (gw_valid(TEB_DEFAULT_ADDR + 0x34u, 4u)) gw32(TEB_DEFAULT_ADDR + 0x34u, err);
}
static WinInetObj *wininet_find(uint32_t h) {
    if (!h) return NULL;
    for (int i = 0; i < WININET_MAX_HANDLES; i++) {
        if (g_wininet[i].used && g_wininet[i].handle == h) return &g_wininet[i];
    }
    return NULL;
}
static WinInetObj *wininet_alloc(uint8_t kind, uint32_t parent) {
    for (int i = 0; i < WININET_MAX_HANDLES; i++) {
        if (g_wininet[i].used) continue;
        WinInetObj *o = &g_wininet[i];
        memset(o, 0, sizeof(*o));
        o->used = 1;
        o->kind = kind;
        o->parent = parent;
        uint32_t h = g_wininet_next_handle++;
        if (h == 0u || h == 0xFFFFFFFFu) {
            g_wininet_next_handle = WININET_HANDLE_BASE;
            h = g_wininet_next_handle++;
        }
        o->handle = h;
        return o;
    }
    return NULL;
}
static void wininet_clear_obj(WinInetObj *o) {
    if (!o) return;
    if (o->job) {
        tmnf_net_http_job_release(o->job);
        o->job = NULL;
    }
    tmnf_net_http_result_free(&o->response);
    free(o->extra_headers);
    o->extra_headers = NULL;
    memset(o, 0, sizeof(*o));
}
static void wininet_reset(void) {
    for (int i = 0; i < WININET_MAX_HANDLES; i++) {
        if (g_wininet[i].used) wininet_clear_obj(&g_wininet[i]);
        else memset(&g_wininet[i], 0, sizeof(g_wininet[i]));
    }
    memset(g_wininet, 0, sizeof(g_wininet));
    g_wininet_next_handle = WININET_HANDLE_BASE;
    g_wininet_async_res_ptr = 0u;
    g_wininet_cb_head = 0;
    g_wininet_cb_count = 0;
    g_wininet_test_capture = 0;
    g_wininet_captured_count = 0;
}
static WinInetObj *wininet_session_for(WinInetObj *o) {
    WinInetObj *p = o;
    for (int depth = 0; depth < 8 && p; depth++) {
        if (p->kind == WININET_KIND_SESSION) return p;
        p = wininet_find(p->parent);
    }
    return NULL;
}
static uint32_t wininet_callback_for(WinInetObj *o) {
    WinInetObj *p = o;
    for (int depth = 0; depth < 8 && p; depth++) {
        if (p->callback) return p->callback;
        p = wininet_find(p->parent);
    }
    return 0u;
}
static void wininet_queue_cb(uint32_t callback, uint32_t inet, uint32_t context,
                             uint32_t status, uint32_t result, uint32_t error) {
    if (!callback) return;
    if (g_wininet_cb_count >= WININET_MAX_CALLBACKS) {
        g_wininet_cb_head = (g_wininet_cb_head + 1) % WININET_MAX_CALLBACKS;
        g_wininet_cb_count--;
    }
    int idx = (g_wininet_cb_head + g_wininet_cb_count) % WININET_MAX_CALLBACKS;
    g_wininet_cb[idx].callback = callback;
    g_wininet_cb[idx].inet = inet;
    g_wininet_cb[idx].context = context;
    g_wininet_cb[idx].status = status;
    g_wininet_cb[idx].result = result;
    g_wininet_cb[idx].error = error;
    g_wininet_cb_count++;
}
static void wininet_log_url(const char *url, char *out, size_t cap) {
    if (!out || cap == 0u) return;
    if (!url) { out[0] = '\0'; return; }
    size_t n = 0u;
    while (url[n] && url[n] != '?' && url[n] != '#' && n + 1u < cap) {
        out[n] = url[n];
        n++;
    }
    out[n] = '\0';
}
static void wininet_apply_result(WinInetObj *o, TmnfHttpResult *res) {
    tmnf_net_http_result_free(&o->response);
    o->response = *res;
    memset(res, 0, sizeof(*res));
    o->have_response = 1;
    o->read_pos = 0u;
}
static int wininet_pending_jobs(void) {
    for (int i = 0; i < WININET_MAX_HANDLES; i++) {
        WinInetObj *o = &g_wininet[i];
        if (o->used && o->kind == WININET_KIND_REQUEST && o->job) return 1;
    }
    return 0;
}
static void wininet_pump(void) {
    for (int i = 0; i < WININET_MAX_HANDLES; i++) {
        WinInetObj *o = &g_wininet[i];
        if (!o->used || o->kind != WININET_KIND_REQUEST || !o->job) continue;
        if (!tmnf_net_http_job_done(o->job)) continue;
        TmnfHttpResult res;
        memset(&res, 0, sizeof(res));
        if (tmnf_net_http_job_take(o->job, &res)) {
            wininet_apply_result(o, &res);
            char safe[164];
            wininet_log_url(o->url, safe, sizeof(safe));
            if (o->response.ok) {
                log_append("WININET HTTP %s %s -> %d (%zu bytes)\n",
                           o->method, safe, o->response.status, o->response.body_len);
            } else {
                log_append("WININET HTTP %s %s -> ERR %d %s\n",
                           o->method, safe,
                           o->response.error ? o->response.error : 12029,
                           o->response.error_msg);
            }
            uint32_t cb = wininet_callback_for(o);
            if (cb && o->context && !o->closed) {
                wininet_queue_cb(cb, o->handle, o->context, WININET_STATUS_REQUEST_COMPLETE,
                                 o->response.ok ? 1u : 0u,
                                 o->response.ok ? 0u : (uint32_t)(o->response.error ? o->response.error : 12029));
            }
        }
        tmnf_net_http_job_release(o->job);
        o->job = NULL;
    }
    while (g_wininet_cb_count > 0) {
        WinInetCallback it = g_wininet_cb[g_wininet_cb_head];
        g_wininet_cb_head = (g_wininet_cb_head + 1) % WININET_MAX_CALLBACKS;
        g_wininet_cb_count--;
        if (it.status == WININET_STATUS_REQUEST_COMPLETE) {
            WinInetObj *o = wininet_find(it.inet);
            if (!o || o->kind != WININET_KIND_REQUEST || o->closed) continue;
        }
        uint32_t async_ptr = 0u;
        if (it.status == WININET_STATUS_REQUEST_COMPLETE ||
            it.status == WININET_STATUS_HANDLE_CREATED) {
            if (!g_wininet_async_res_ptr) g_wininet_async_res_ptr = heap_alloc_size(16u, 1);
            async_ptr = g_wininet_async_res_ptr;
            if (async_ptr && gw_valid(async_ptr, 16u)) {
                gw32(async_ptr, it.result);
                gw32(async_ptr + 4u, it.error);
            }
        }
        if (g_wininet_test_capture) {
            if (g_wininet_captured_count < 16) g_wininet_captured[g_wininet_captured_count++] = it;
            continue;
        }
        if (it.callback && g_tmnf_guest_base) {
            uint32_t args[5];
            int has_info = (it.status == WININET_STATUS_REQUEST_COMPLETE ||
                            it.status == WININET_STATUS_HANDLE_CREATED);
            args[0] = it.inet;
            args[1] = it.context;
            args[2] = it.status;
            args[3] = has_info ? async_ptr : 0u;
            args[4] = has_info ? 8u : 0u;
            (void)tmnf_core_call_guest(it.callback, args, 5);
        }
    }
}
static uint32_t wininet_log_budget(uint32_t *counter) {
    if (*counter >= 4u) return 0u;
    (*counter)++;
    return 1u;
}
static int wininet_check_connection_common(CpuState *c, int wide) {
    char url[256];
    url[0] = '\0';
    if (arg(c, 0)) {
        if (wide) guest_wstr(arg(c, 0), url, sizeof(url));
        else guest_cstr(arg(c, 0), url, sizeof(url));
    }
    wininet_set_last_error(0u);
    log_append("WININET InternetCheckConnection%s(\"%s\", flags=0x%X, reserved=0x%X) -> TRUE (online, nargs=3)\n",
               wide ? "W" : "A", url, arg(c, 1), arg(c, 2));
    return win_ret(c, 3u, 1u);
}
static int wininet_check_connection_a(CpuState *c) { return wininet_check_connection_common(c, 0); }
static int wininet_check_connection_w(CpuState *c) { return wininet_check_connection_common(c, 1); }
static int wininet_get_connected_state(CpuState *c) {
    uint32_t flags_ptr = arg(c, 0), reserved = arg(c, 1);
    if (flags_ptr && gw_valid(flags_ptr, 4u)) gw32(flags_ptr, 2u); /* INTERNET_CONNECTION_LAN */
    wininet_set_last_error(0u);
    static uint32_t logs = 0u;
    if (wininet_log_budget(&logs)) {
        log_append("WININET InternetGetConnectedState(flags=0x%08X, reserved=0x%X) -> TRUE (LAN)\n",
                   flags_ptr, reserved);
    }
    return win_ret(c, 2u, 1u);
}
static int wininet_get_connected_state_ex_common(CpuState *c, int wide) {
    uint32_t flags_ptr = arg(c, 0), name_ptr = arg(c, 1), name_len = arg(c, 2), reserved = arg(c, 3);
    if (flags_ptr && gw_valid(flags_ptr, 4u)) gw32(flags_ptr, 2u);
    if (name_ptr && name_len > 0u) {
        if (wide) guest_write_wstr(name_ptr, "Ethernet", name_len);
        else guest_write_cstr(name_ptr, "Ethernet", name_len);
    }
    wininet_set_last_error(0u);
    static uint32_t logs = 0u;
    if (wininet_log_budget(&logs)) {
        log_append("WININET InternetGetConnectedStateEx%s(flags=0x%08X, nameLen=%u, reserved=0x%X) -> TRUE\n",
                   wide ? "W" : "A", flags_ptr, name_len, reserved);
    }
    return win_ret(c, 4u, 1u);
}
static int wininet_get_connected_state_ex_a(CpuState *c) { return wininet_get_connected_state_ex_common(c, 0); }
static int wininet_get_connected_state_ex_w(CpuState *c) { return wininet_get_connected_state_ex_common(c, 1); }
static int wininet_attempt_connect(CpuState *c) {
    uint32_t reserved = arg(c, 0);
    wininet_set_last_error(0u);
    static uint32_t logs = 0u;
    if (wininet_log_budget(&logs)) {
        log_append("WININET InternetAttemptConnect(reserved=0x%X) -> 0 (ERROR_SUCCESS, nargs=1)\n", reserved);
    }
    return win_ret(c, 1u, 0u);
}
static int wininet_open_common(CpuState *c, int wide) {
    char agent[128];
    agent[0] = '\0';
    if (arg(c, 0)) {
        if (wide) guest_wstr(arg(c, 0), agent, sizeof(agent));
        else guest_cstr(arg(c, 0), agent, sizeof(agent));
    }
    uint32_t access = arg(c, 1), flags = arg(c, 4);
    WinInetObj *o = wininet_alloc(WININET_KIND_SESSION, 0u);
    if (!o) {
        wininet_set_last_error(12001u);
        return win_ret(c, 5u, 0u);
    }
    snprintf(o->agent, sizeof(o->agent), "%s", agent[0] ? agent : "GameBox");
    o->flags = flags;
    wininet_set_last_error(0u);
    log_append("WININET InternetOpen%s(agent=\"%s\", access=%u, flags=0x%X) -> handle 0x%08X (nargs=5)\n",
               wide ? "W" : "A", o->agent, access, flags, o->handle);
    return win_ret(c, 5u, o->handle);
}
static int wininet_open_a(CpuState *c) { return wininet_open_common(c, 0); }
static int wininet_open_w(CpuState *c) { return wininet_open_common(c, 1); }
static int wininet_connect_common(CpuState *c, int wide) {
    uint32_t hSession = arg(c, 0);
    char host[256];
    host[0] = '\0';
    if (arg(c, 1)) {
        if (wide) guest_wstr(arg(c, 1), host, sizeof(host));
        else guest_cstr(arg(c, 1), host, sizeof(host));
    }
    uint16_t port = (uint16_t)(arg(c, 2) & 0xFFFFu);
    char user[128], pass[128];
    user[0] = '\0'; pass[0] = '\0';
    if (arg(c, 3)) { if (wide) guest_wstr(arg(c, 3), user, sizeof(user)); else guest_cstr(arg(c, 3), user, sizeof(user)); }
    if (arg(c, 4)) { if (wide) guest_wstr(arg(c, 4), pass, sizeof(pass)); else guest_cstr(arg(c, 4), pass, sizeof(pass)); }
    uint32_t flags = arg(c, 6), context = arg(c, 7);
    WinInetObj *session = wininet_find(hSession);
    if (!session || session->kind != WININET_KIND_SESSION) {
        wininet_set_last_error(WININET_ERROR_INVALID_HANDLE);
        return win_ret(c, 8u, 0u);
    }
    WinInetObj *o = wininet_alloc(WININET_KIND_CONNECT, hSession);
    if (!o) {
        wininet_set_last_error(12001u);
        return win_ret(c, 8u, 0u);
    }
    snprintf(o->host, sizeof(o->host), "%s", host);
    o->port = port;
    snprintf(o->user, sizeof(o->user), "%s", user);
    snprintf(o->pass, sizeof(o->pass), "%s", pass);
    o->flags = flags;
    o->context = context;
    wininet_set_last_error(0u);
    log_append("WININET InternetConnect%s(server=\"%s\", port=%u) -> handle 0x%08X (nargs=8)\n",
               wide ? "W" : "A", host, (unsigned)port, o->handle);
    return win_ret(c, 8u, o->handle);
}
static int wininet_connect_a(CpuState *c) { return wininet_connect_common(c, 0); }
static int wininet_connect_w(CpuState *c) { return wininet_connect_common(c, 1); }
static int wininet_http_open_request_common(CpuState *c, int wide) {
    uint32_t hConn = arg(c, 0);
    char verb[16], object[1200];
    verb[0] = '\0'; object[0] = '\0';
    if (arg(c, 1)) {
        if (wide) guest_wstr(arg(c, 1), verb, sizeof(verb));
        else guest_cstr(arg(c, 1), verb, sizeof(verb));
    }
    if (arg(c, 2)) {
        if (wide) guest_wstr(arg(c, 2), object, sizeof(object));
        else guest_cstr(arg(c, 2), object, sizeof(object));
    }
    uint32_t flags = arg(c, 6), context = arg(c, 7);
    WinInetObj *conn = wininet_find(hConn);
    if (!conn || conn->kind != WININET_KIND_CONNECT) {
        wininet_set_last_error(WININET_ERROR_INVALID_HANDLE);
        return win_ret(c, 8u, 0u);
    }
    if (!verb[0]) snprintf(verb, sizeof(verb), "GET");
    if (!object[0]) snprintf(object, sizeof(object), "/");
    if (object[0] != '/') {
        size_t ol = strlen(object);
        if (ol + 2u < sizeof(object)) {
            memmove(object + 1, object, ol + 1u);
            object[0] = '/';
        }
    }
    int is_https = ((flags & WININET_FLAG_SECURE) != 0u) || conn->port == 443;
    int port = conn->port ? conn->port : (is_https ? 443 : 80);
    const char *scheme = is_https ? "https" : "http";
    int defport = is_https ? 443 : 80;
    char url[2048];
    if (port != defport) {
        snprintf(url, sizeof(url), "%s://%s:%d%s", scheme, conn->host, port, object);
    } else {
        snprintf(url, sizeof(url), "%s://%s%s", scheme, conn->host, object);
    }
    WinInetObj *o = wininet_alloc(WININET_KIND_REQUEST, hConn);
    if (!o) {
        wininet_set_last_error(12001u);
        return win_ret(c, 8u, 0u);
    }
    snprintf(o->method, sizeof(o->method), "%s", verb);
    snprintf(o->url, sizeof(o->url), "%s", url);
    o->req_flags = flags;
    o->context = context;
    wininet_set_last_error(0u);
    uint32_t cb = wininet_callback_for(o);
    if (cb && o->context) {
        wininet_queue_cb(cb, o->handle, o->context, WININET_STATUS_HANDLE_CREATED, o->handle, 0u);
    }
    log_append("WININET HttpOpenRequest%s(verb=\"%s\", object=\"%s\") -> handle 0x%08X (nargs=8)\n",
               wide ? "W" : "A", verb, object, o->handle);
    return win_ret(c, 8u, o->handle);
}
static int wininet_http_open_request_a(CpuState *c) { return wininet_http_open_request_common(c, 0); }
static int wininet_http_open_request_w(CpuState *c) { return wininet_http_open_request_common(c, 1); }
static int wininet_http_add_request_headers_common(CpuState *c, int wide) {
    uint32_t hReq = arg(c, 0), hdr_ptr = arg(c, 1), hdr_len = arg(c, 2);
    WinInetObj *req = wininet_find(hReq);
    if (!req || req->kind != WININET_KIND_REQUEST) {
        wininet_set_last_error(WININET_ERROR_INVALID_HANDLE);
        return win_ret(c, 4u, 0u);
    }
    char hdr[4096];
    hdr[0] = '\0';
    if (hdr_ptr) {
        if (wide) {
            if (hdr_len == 0xFFFFFFFFu || hdr_len == 0u) guest_wstr(hdr_ptr, hdr, sizeof(hdr));
            else {
                size_t n = hdr_len < sizeof(hdr) - 1u ? hdr_len : sizeof(hdr) - 1u;
                for (size_t i = 0u; i < n; i++) hdr[i] = (char)(gr16(hdr_ptr + (uint32_t)i * 2u) & 0xFFu);
                hdr[n] = '\0';
            }
        } else {
            if (hdr_len == 0xFFFFFFFFu || hdr_len == 0u) guest_cstr(hdr_ptr, hdr, sizeof(hdr));
            else {
                size_t n = hdr_len < sizeof(hdr) - 1u ? hdr_len : sizeof(hdr) - 1u;
                for (size_t i = 0u; i < n; i++) hdr[i] = (char)gr8(hdr_ptr + (uint32_t)i);
                hdr[n] = '\0';
            }
        }
    }
    if (hdr[0]) {
        size_t old_len = req->extra_headers ? strlen(req->extra_headers) : 0u;
        size_t add_len = strlen(hdr);
        char *merged = (char *)malloc(old_len + add_len + 4u);
        if (!merged) {
            wininet_set_last_error(8u);
            return win_ret(c, 4u, 0u);
        }
        if (old_len > 0u) {
            memcpy(merged, req->extra_headers, old_len);
            if (old_len < 2u || merged[old_len - 1u] != '\n') merged[old_len++] = '\r', merged[old_len++] = '\n';
        }
        memcpy(merged + old_len, hdr, add_len);
        merged[old_len + add_len] = '\0';
        free(req->extra_headers);
        req->extra_headers = merged;
    }
    wininet_set_last_error(0u);
    return win_ret(c, 4u, 1u);
}
static int wininet_http_add_request_headers_a(CpuState *c) { return wininet_http_add_request_headers_common(c, 0); }
static int wininet_http_add_request_headers_w(CpuState *c) { return wininet_http_add_request_headers_common(c, 1); }
static int wininet_http_send_request_common(CpuState *c, int wide) {
    uint32_t hReq = arg(c, 0), hdr_ptr = arg(c, 1), hdr_len = arg(c, 2);
    uint32_t opt_ptr = arg(c, 3), opt_len = arg(c, 4);
    WinInetObj *req = wininet_find(hReq);
    if (!req || req->kind != WININET_KIND_REQUEST) {
        wininet_set_last_error(WININET_ERROR_INVALID_HANDLE);
        return win_ret(c, 5u, 0u);
    }
    char hdr[8192];
    hdr[0] = '\0';
    if (hdr_ptr) {
        if (wide) {
            if (hdr_len == 0xFFFFFFFFu || hdr_len == 0u) guest_wstr(hdr_ptr, hdr, sizeof(hdr));
            else {
                size_t n = hdr_len < sizeof(hdr) - 1u ? hdr_len : sizeof(hdr) - 1u;
                for (size_t i = 0u; i < n; i++) hdr[i] = (char)(gr16(hdr_ptr + (uint32_t)i * 2u) & 0xFFu);
                hdr[n] = '\0';
            }
        } else {
            if (hdr_len == 0xFFFFFFFFu) guest_cstr(hdr_ptr, hdr, sizeof(hdr));
            else if (hdr_len > 0u) {
                size_t n = hdr_len < sizeof(hdr) - 1u ? hdr_len : sizeof(hdr) - 1u;
                for (size_t i = 0u; i < n; i++) hdr[i] = (char)gr8(hdr_ptr + (uint32_t)i);
                hdr[n] = '\0';
            }
        }
    }
    uint8_t *body = NULL;
    size_t body_len = 0u;
    if (opt_ptr && opt_len > 0u) {
        if (opt_len > 16u * 1024u * 1024u) opt_len = 16u * 1024u * 1024u;
        body = (uint8_t *)malloc(opt_len);
        if (!body) {
            wininet_set_last_error(8u);
            return win_ret(c, 5u, 0u);
        }
        ws2_guest_copy_in(opt_ptr, body, opt_len);
        body_len = opt_len;
    }
    size_t e_len = req->extra_headers ? strlen(req->extra_headers) : 0u;
    size_t h_len = strlen(hdr);
    char *all_headers = NULL;
    if (e_len + h_len > 0u) {
        all_headers = (char *)malloc(e_len + h_len + 4u);
        if (!all_headers) {
            free(body);
            wininet_set_last_error(8u);
            return win_ret(c, 5u, 0u);
        }
        size_t off = 0u;
        if (e_len) { memcpy(all_headers, req->extra_headers, e_len); off = e_len; }
        if (h_len) {
            if (off > 0u && (off < 2u || all_headers[off - 1u] != '\n')) {
                all_headers[off++] = '\r';
                all_headers[off++] = '\n';
            }
            memcpy(all_headers + off, hdr, h_len);
            off += h_len;
        }
        all_headers[off] = '\0';
    }
    if (req->job) {
        tmnf_net_http_job_release(req->job);
        req->job = NULL;
    }
    tmnf_net_http_result_free(&req->response);
    req->have_response = 0;
    req->read_pos = 0u;
    TmnfHttpJob *job = tmnf_net_http_start(req->method, req->url, all_headers, body, body_len,
                                           (req->req_flags & WININET_FLAG_NO_AUTO_REDIRECT) != 0u);
    free(all_headers);
    free(body);
    if (!job) {
        wininet_set_last_error(WININET_ERROR_CANNOT_CONNECT);
        log_append("WININET HttpSendRequest%s(handle=0x%08X) -> FALSE (no job, err=%u, nargs=5)\n",
                   wide ? "W" : "A", hReq, WININET_ERROR_CANNOT_CONNECT);
        return win_ret(c, 5u, 0u);
    }
    req->job = job;
    WinInetObj *session = wininet_session_for(req);
    int is_async = ((req->req_flags & WININET_FLAG_ASYNC) != 0u) ||
                   (session && (session->flags & WININET_FLAG_ASYNC) != 0u);
    char safe[164];
    wininet_log_url(req->url, safe, sizeof(safe));
    if (is_async) {
        wininet_set_last_error(WININET_ERROR_IO_PENDING);
        log_append("WININET HttpSendRequest%s(handle=0x%08X, %s %s) -> FALSE (ERROR_IO_PENDING 997, nargs=5)\n",
                   wide ? "W" : "A", hReq, req->method, safe);
        return win_ret(c, 5u, 0u);
    }
    TmnfHttpResult res;
    memset(&res, 0, sizeof(res));
    int done = tmnf_net_http_job_wait(job, 20000);
    int have = 0;
    if (done && tmnf_net_http_job_take(job, &res)) have = 1;
    tmnf_net_http_job_release(job);
    req->job = NULL;
    if (!have) {
        wininet_set_last_error(WININET_ERROR_TIMEOUT);
        log_append("WININET HttpSendRequest%s(handle=0x%08X, %s %s) -> FALSE (timeout, nargs=5)\n",
                   wide ? "W" : "A", hReq, req->method, safe);
        return win_ret(c, 5u, 0u);
    }
    wininet_apply_result(req, &res);
    if (req->response.ok) {
        wininet_set_last_error(0u);
        log_append("WININET HttpSendRequest%s(handle=0x%08X, %s %s) -> TRUE (HTTP %d, %zu bytes, nargs=5)\n",
                   wide ? "W" : "A", hReq, req->method, safe, req->response.status, req->response.body_len);
        return win_ret(c, 5u, 1u);
    }
    uint32_t err = req->response.error ? (uint32_t)req->response.error : WININET_ERROR_CANNOT_CONNECT;
    wininet_set_last_error(err);
    log_append("WININET HttpSendRequest%s(handle=0x%08X, %s %s) -> FALSE (err=%u %s, nargs=5)\n",
               wide ? "W" : "A", hReq, req->method, safe, err, req->response.error_msg);
    return win_ret(c, 5u, 0u);
}
static int wininet_http_send_request_a(CpuState *c) { return wininet_http_send_request_common(c, 0); }
static int wininet_http_send_request_w(CpuState *c) { return wininet_http_send_request_common(c, 1); }
static int wininet_parse_url_simple(const char *url, int *is_https, char *host, size_t host_cap,
                                    int *port, char *path, size_t path_cap) {
    if (!url) return 0;
    while (*url == ' ' || *url == '\t') url++;
    int https = 0;
    if (strncasecmp(url, "https://", 8u) == 0) { https = 1; url += 8; }
    else if (strncasecmp(url, "http://", 7u) == 0) { url += 7; }
    else if (strstr(url, "://")) return 0;
    const char *host_end = url;
    while (*host_end && *host_end != '/' && *host_end != '?' && *host_end != '#') host_end++;
    const char *colon = NULL;
    for (const char *q = url; q < host_end; q++) if (*q == ':') { colon = q; break; }
    size_t hlen = (size_t)((colon ? colon : host_end) - url);
    if (hlen == 0u || hlen >= host_cap) return 0;
    memcpy(host, url, hlen);
    host[hlen] = '\0';
    int p = https ? 443 : 80;
    if (colon) {
        p = 0;
        for (const char *q = colon + 1; q < host_end; q++) {
            if (*q < '0' || *q > '9') return 0;
            p = p * 10 + (*q - '0');
            if (p > 65535) return 0;
        }
        if (p <= 0) return 0;
    }
    const char *pp = host_end;
    if (*pp == '\0' || *pp == '#') snprintf(path, path_cap, "/");
    else snprintf(path, path_cap, "%s", pp);
    char *hash = strchr(path, '#');
    if (hash) *hash = '\0';
    if (path[0] != '/') {
        size_t pl = strlen(path);
        if (pl + 2u >= path_cap) return 0;
        memmove(path + 1, path, pl + 1u);
        path[0] = '/';
    }
    *is_https = https;
    *port = p;
    return 1;
}
static int wininet_open_url_common(CpuState *c, int wide) {
    uint32_t hSession = arg(c, 0);
    char url[2048];
    url[0] = '\0';
    if (arg(c, 1)) {
        if (wide) guest_wstr(arg(c, 1), url, sizeof(url));
        else guest_cstr(arg(c, 1), url, sizeof(url));
    }
    char hdr[4096];
    hdr[0] = '\0';
    uint32_t hdr_ptr = arg(c, 2), hdr_len = arg(c, 3);
    if (hdr_ptr) {
        if (wide) guest_wstr(hdr_ptr, hdr, sizeof(hdr));
        else if (hdr_len == 0xFFFFFFFFu || hdr_len == 0u) guest_cstr(hdr_ptr, hdr, sizeof(hdr));
        else {
            size_t n = hdr_len < sizeof(hdr) - 1u ? hdr_len : sizeof(hdr) - 1u;
            for (size_t i = 0u; i < n; i++) hdr[i] = (char)gr8(hdr_ptr + (uint32_t)i);
            hdr[n] = '\0';
        }
    }
    uint32_t flags = arg(c, 4), context = arg(c, 5);
    WinInetObj *session = wininet_find(hSession);
    if (!session || session->kind != WININET_KIND_SESSION) {
        wininet_set_last_error(WININET_ERROR_INVALID_HANDLE);
        return win_ret(c, 6u, 0u);
    }
    int https = 0, port = 0;
    char host[256], path[1200];
    if (!wininet_parse_url_simple(url, &https, host, sizeof(host), &port, path, sizeof(path))) {
        wininet_set_last_error(WININET_ERROR_INVALID_URL);
        log_append("WININET InternetOpenUrl%s(handle=0x%08X, url=\"%s\") -> NULL (invalid URL, nargs=6)\n",
                   wide ? "W" : "A", hSession, url);
        return win_ret(c, 6u, 0u);
    }
    char clean_url[2048];
    int defport = https ? 443 : 80;
    if (port != defport) snprintf(clean_url, sizeof(clean_url), "%s://%s:%d%s", https ? "https" : "http", host, port, path);
    else snprintf(clean_url, sizeof(clean_url), "%s://%s%s", https ? "https" : "http", host, path);
    WinInetObj *o = wininet_alloc(WININET_KIND_REQUEST, hSession);
    if (!o) {
        wininet_set_last_error(12001u);
        return win_ret(c, 6u, 0u);
    }
    snprintf(o->method, sizeof(o->method), "GET");
    snprintf(o->url, sizeof(o->url), "%s", clean_url);
    o->req_flags = flags;
    o->context = context;
    if (flags & WININET_FLAG_SECURE) o->req_flags |= WININET_FLAG_SECURE;
    TmnfHttpJob *job = tmnf_net_http_start("GET", clean_url, hdr[0] ? hdr : NULL, NULL, 0u,
                                           (flags & WININET_FLAG_NO_AUTO_REDIRECT) != 0u);
    if (!job) {
        wininet_clear_obj(o);
        wininet_set_last_error(WININET_ERROR_CANNOT_CONNECT);
        return win_ret(c, 6u, 0u);
    }
    o->job = job;
    uint32_t cb = wininet_callback_for(o);
    if (cb && o->context) {
        wininet_queue_cb(cb, o->handle, o->context, WININET_STATUS_HANDLE_CREATED, o->handle, 0u);
    }
    int is_async = ((flags & WININET_FLAG_ASYNC) != 0u) || ((session->flags & WININET_FLAG_ASYNC) != 0u);
    if (is_async) {
        wininet_set_last_error(0u);
        log_append("WININET InternetOpenUrl%s(handle=0x%08X, url=\"%s\") -> handle 0x%08X (async, nargs=6)\n",
                   wide ? "W" : "A", hSession, clean_url, o->handle);
        return win_ret(c, 6u, o->handle);
    }
    TmnfHttpResult res;
    memset(&res, 0, sizeof(res));
    int done = tmnf_net_http_job_wait(job, 20000);
    int have = done && tmnf_net_http_job_take(job, &res);
    tmnf_net_http_job_release(job);
    o->job = NULL;
    if (!have || !res.ok) {
        uint32_t err = have && res.error ? (uint32_t)res.error : WININET_ERROR_CANNOT_CONNECT;
        tmnf_net_http_result_free(&res);
        uint32_t handle = o->handle;
        wininet_clear_obj(o);
        wininet_set_last_error(err);
        log_append("WININET InternetOpenUrl%s(handle=0x%08X, url=\"%s\") -> NULL (err=%u, nargs=6)\n",
                   wide ? "W" : "A", hSession, clean_url, err);
        (void)handle;
        return win_ret(c, 6u, 0u);
    }
    wininet_apply_result(o, &res);
    wininet_set_last_error(0u);
    log_append("WININET InternetOpenUrl%s(handle=0x%08X, url=\"%s\") -> handle 0x%08X (HTTP %d, nargs=6)\n",
               wide ? "W" : "A", hSession, clean_url, o->handle, o->response.status);
    return win_ret(c, 6u, o->handle);
}
static int wininet_open_url_a(CpuState *c) { return wininet_open_url_common(c, 0); }
static int wininet_open_url_w(CpuState *c) { return wininet_open_url_common(c, 1); }
static int wininet_close_handle(CpuState *c) {
    uint32_t h = arg(c, 0);
    WinInetObj *o = wininet_find(h);
    if (!o) {
        wininet_set_last_error(0u);
        return win_ret(c, 1u, 1u);
    }
    int was_request = (o->kind == WININET_KIND_REQUEST);
    uint32_t cb = was_request ? wininet_callback_for(o) : 0u;
    uint32_t ctx = o->context;
    wininet_clear_obj(o);
    if (was_request && cb && ctx) {
        wininet_queue_cb(cb, h, ctx, WININET_STATUS_HANDLE_CLOSING, 0u, 0u);
    }
    wininet_set_last_error(0u);
    return win_ret(c, 1u, 1u);
}
static int wininet_query_data_available(CpuState *c) {
    uint32_t h = arg(c, 0), out = arg(c, 1);
    WinInetObj *o = wininet_find(h);
    if (!o || o->kind != WININET_KIND_REQUEST) {
        if (out && gw_valid(out, 4u)) gw32(out, 0u);
        wininet_set_last_error(WININET_ERROR_INVALID_HANDLE);
        return win_ret(c, 4u, 0u);
    }
    uint32_t avail = 0u;
    if (o->have_response && o->response.body_len > o->read_pos) {
        size_t left = o->response.body_len - o->read_pos;
        if (left > 0xFFFFFFFFu) left = 0xFFFFFFFFu;
        avail = (uint32_t)left;
    }
    if (out && gw_valid(out, 4u)) gw32(out, avail);
    wininet_set_last_error(0u);
    return win_ret(c, 4u, 1u);
}
static int wininet_read_file(CpuState *c) {
    uint32_t h = arg(c, 0), buf = arg(c, 1), want = arg(c, 2), out_read = arg(c, 3);
    if (out_read && gw_valid(out_read, 4u)) gw32(out_read, 0u);
    WinInetObj *o = wininet_find(h);
    if (!o || o->kind != WININET_KIND_REQUEST) {
        wininet_set_last_error(WININET_ERROR_INVALID_HANDLE);
        log_append("WININET InternetReadFile(handle=0x%08X) -> FALSE (invalid handle)\n", h);
        return win_ret(c, 4u, 0u);
    }
    uint32_t got = 0u;
    if (!o->have_response) {
        wininet_set_last_error(WININET_ERROR_INVALID_HANDLE);
        return win_ret(c, 4u, 0u);
    }
    if (o->have_response && o->read_pos < o->response.body_len && want > 0u) {
        size_t avail = o->response.body_len - o->read_pos;
        size_t n = want < avail ? (size_t)want : avail;
        if (n > 0u && buf) guest_copy_out(buf, o->response.body + o->read_pos, (uint32_t)n);
        o->read_pos += n;
        got = (uint32_t)n;
    }
    if (out_read && gw_valid(out_read, 4u)) gw32(out_read, got);
    wininet_set_last_error(0u);
    return win_ret(c, 4u, 1u);
}
static int wininet_read_file_ex_common(CpuState *c, int wide) {
    (void)wide;
    uint32_t h = arg(c, 0), buffers = arg(c, 1);
    WinInetObj *o = wininet_find(h);
    if (!o || o->kind != WININET_KIND_REQUEST || !o->have_response) {
        wininet_set_last_error(WININET_ERROR_INVALID_HANDLE);
        return win_ret(c, 4u, 0u);
    }
    /* 32-bit INTERNET_BUFFERS: dwStructSize +0, lpvBuffer +20, dwBufferLength +24, 40 bytes. */
    if (!buffers || !gw_valid(buffers, 40u)) {
        wininet_set_last_error(87u); /* ERROR_INVALID_PARAMETER */
        return win_ret(c, 4u, 0u);
    }
    uint32_t dst = gr32(buffers + 20u); /* lpvBuffer */
    uint32_t want = gr32(buffers + 24u); /* dwBufferLength */
    uint32_t got = 0u;
    if (o->read_pos < o->response.body_len && want > 0u) {
        size_t avail = o->response.body_len - o->read_pos;
        size_t n = want < avail ? (size_t)want : avail;
        if (n > 0u && dst) guest_copy_out(dst, o->response.body + o->read_pos, (uint32_t)n);
        o->read_pos += n;
        got = (uint32_t)n;
    }
    gw32(buffers + 24u, got);
    wininet_set_last_error(0u);
    return win_ret(c, 4u, 1u);
}
static int wininet_read_file_ex_a(CpuState *c) { return wininet_read_file_ex_common(c, 0); }
static int wininet_read_file_ex_w(CpuState *c) { return wininet_read_file_ex_common(c, 1); }
static int wininet_http_query_info_common(CpuState *c, int wide) {
    uint32_t hReq = arg(c, 0), info_level = arg(c, 1), buf_ptr = arg(c, 2);
    uint32_t len_ptr = arg(c, 3), index_ptr = arg(c, 4);
    (void)index_ptr;
    WinInetObj *req = wininet_find(hReq);
    if (!req || req->kind != WININET_KIND_REQUEST || !len_ptr || !gw_valid(len_ptr, 4u)) {
        wininet_set_last_error(WININET_ERROR_INVALID_HANDLE);
        return win_ret(c, 5u, 0u);
    }
    if (!req->have_response) {
        wininet_set_last_error(WININET_ERROR_HTTP_HEADER_NOT_FOUND);
        return win_ret(c, 5u, 0u);
    }
    TmnfHttpResult *res = &req->response;
    uint32_t base = info_level & 0xFFFFu;
    int want_number = (info_level & 0x20000000u) != 0u;
    char *raw_headers = NULL;
    char numbuf[32];
    numbuf[0] = '\0';
    const char *val = NULL;
    if (base == 19u) {
        snprintf(numbuf, sizeof(numbuf), "%d", res->status);
        val = numbuf;
    } else if (base == 20u) {
        val = res->status_text;
    } else if (base == 21u || base == 22u) {
        char status_line[128];
        int status_len = snprintf(status_line, sizeof(status_line), "HTTP/1.1 %d %s\r\n",
                                  res->status, res->status_text);
        if (status_len < 0) status_len = 0;
        if ((size_t)status_len >= sizeof(status_line)) status_len = (int)sizeof(status_line) - 1;
        size_t total = (size_t)status_len;
        for (int i = 0; i < res->header_count; i++) {
            total += strlen(res->headers[i].name) + strlen(res->headers[i].value) + 4u;
        }
        total += 2u; /* final CRLF */
        raw_headers = (char *)malloc(total + 1u);
        if (!raw_headers) {
            wininet_set_last_error(8u);
            return win_ret(c, 5u, 0u);
        }
        size_t used = 0u;
        memcpy(raw_headers + used, status_line, (size_t)status_len);
        used += (size_t)status_len;
        for (int i = 0; i < res->header_count; i++) {
            int n = snprintf(raw_headers + used, total + 1u - used, "%s: %s\r\n",
                             res->headers[i].name, res->headers[i].value);
            if (n <= 0) continue;
            size_t written = (size_t)n;
            if (written > total - used) written = total - used;
            used += written;
        }
        raw_headers[used++] = '\r';
        raw_headers[used++] = '\n';
        raw_headers[used] = '\0';
        val = raw_headers;
    } else if (base == 5u || base == 29u) {
        if (base == 29u) val = tmnf_net_http_result_header(res, "content-encoding");
        if (!val) val = tmnf_net_http_result_header(res, "content-length");
        if (!val) {
            snprintf(numbuf, sizeof(numbuf), "%zu", res->body_len);
            val = numbuf;
        }
    } else if (base == 53u) {
        val = tmnf_net_http_result_header(res, "content-range");
        if (!val) {
            free(raw_headers);
            wininet_set_last_error(0u);
            return win_ret(c, 5u, 0u);
        }
    } else {
        static const struct { uint32_t id; const char *name; } map[] = {
            { 1u, "content-type" }, { 2u, "content-transfer-encoding" }, { 3u, "content-id" },
            { 4u, "content-description" }, { 6u, "content-language" }, { 7u, "allow" },
            { 8u, "public" }, { 9u, "date" }, { 10u, "expires" }, { 11u, "last-modified" },
            { 12u, "message-id" }, { 13u, "uri" }, { 14u, "derived-from" }, { 15u, "cost" },
            { 16u, "link" }, { 17u, "pragma" }, { 18u, "version" }, { 23u, "connection" },
            { 24u, "accept" }, { 25u, "accept-charset" }, { 26u, "accept-encoding" },
            { 27u, "accept-language" }, { 28u, "authorization" }, { 30u, "forwarded" },
            { 31u, "from" }, { 32u, "if-modified-since" }, { 33u, "location" },
            { 34u, "orig-uri" }, { 35u, "referer" }, { 36u, "retry-after" }, { 37u, "server" },
            { 38u, "title" }, { 39u, "user-agent" }, { 40u, "www-authenticate" },
            { 41u, "proxy-authenticate" }, { 42u, "accept-ranges" }, { 43u, "set-cookie" },
            { 44u, "cookie" }, { 45u, "request-method" }, { 46u, "refresh" },
            { 47u, "content-disposition" }, { 48u, "age" }, { 49u, "cache-control" },
            { 50u, "content-base" }, { 51u, "content-location" }, { 52u, "content-md5" },
            { 54u, "etag" }, { 55u, "host" }, { 56u, "if-match" }, { 57u, "if-none-match" },
            { 58u, "if-range" }, { 59u, "if-unmodified-since" }, { 60u, "max-forwards" },
            { 61u, "proxy-authorization" }, { 62u, "range" }, { 63u, "transfer-encoding" },
            { 64u, "upgrade" }, { 65u, "vary" }, { 66u, "via" }, { 67u, "warning" },
            { 68u, "expect" }, { 69u, "proxy-connection" }, { 0u, NULL }
        };
        for (int i = 0; map[i].name; i++) {
            if (map[i].id == base) {
                val = tmnf_net_http_result_header(res, map[i].name);
                break;
            }
        }
    }
    if (!val) {
        free(raw_headers);
        wininet_set_last_error(WININET_ERROR_HTTP_HEADER_NOT_FOUND);
        return win_ret(c, 5u, 0u);
    }
    if (want_number) {
        uint32_t cap = gr32(len_ptr);
        if (!buf_ptr || !gw_valid(buf_ptr, 4u) || cap < 4u) {
            gw32(len_ptr, 4u);
            free(raw_headers);
            wininet_set_last_error(WININET_ERROR_INSUFFICIENT_BUFFER);
            return win_ret(c, 5u, 0u);
        }
        uint32_t num = (uint32_t)strtoul(val, NULL, 10);
        gw32(buf_ptr, num);
        gw32(len_ptr, 4u);
        free(raw_headers);
        wininet_set_last_error(0u);
        return win_ret(c, 5u, 1u);
    }
    size_t vlen = strlen(val);
    uint32_t cap = gr32(len_ptr);
    if (wide) {
        uint32_t wchars = (uint32_t)vlen;
        if (!buf_ptr || cap < wchars + 1u) {
            gw32(len_ptr, wchars + 1u);
            free(raw_headers);
            wininet_set_last_error(WININET_ERROR_INSUFFICIENT_BUFFER);
            return win_ret(c, 5u, 0u);
        }
        for (uint32_t i = 0u; i < wchars; i++) gw16(buf_ptr + i * 2u, (uint16_t)(uint8_t)val[i]);
        gw16(buf_ptr + wchars * 2u, 0u);
        gw32(len_ptr, wchars);
    } else {
        uint32_t need = (uint32_t)vlen + 1u;
        if (!buf_ptr || cap < need) {
            gw32(len_ptr, need);
            free(raw_headers);
            wininet_set_last_error(WININET_ERROR_INSUFFICIENT_BUFFER);
            return win_ret(c, 5u, 0u);
        }
        for (uint32_t i = 0u; i <= vlen; i++) gw8(buf_ptr + i, (uint8_t)val[i]);
        gw32(len_ptr, (uint32_t)vlen);
    }
    free(raw_headers);
    wininet_set_last_error(0u);
    return win_ret(c, 5u, 1u);
}
static int wininet_http_query_info_a(CpuState *c) { return wininet_http_query_info_common(c, 0); }
static int wininet_http_query_info_w(CpuState *c) { return wininet_http_query_info_common(c, 1); }
static int wininet_set_status_callback(CpuState *c) {
    uint32_t h = arg(c, 0), cb = arg(c, 1);
    WinInetObj *o = wininet_find(h);
    if (!o) return win_ret(c, 2u, 0xFFFFFFFFu);
    uint32_t prev = o->callback;
    o->callback = cb;
    wininet_set_last_error(0u);
    return win_ret(c, 2u, prev);
}
static int wininet_query_option_common(CpuState *c, int wide) {
    uint32_t h = arg(c, 0), opt = arg(c, 1), buf = arg(c, 2), len_ptr = arg(c, 3);
    WinInetObj *o = wininet_find(h);
    if (!o || !len_ptr || !gw_valid(len_ptr, 4u)) {
        wininet_set_last_error(WININET_ERROR_INVALID_HANDLE);
        return win_ret(c, 4u, 0u);
    }
    uint32_t cap = gr32(len_ptr);
    if (opt == 31u) { /* INTERNET_OPTION_SECURITY_FLAGS */
        if (!buf || cap < 4u || !gw_valid(buf, 4u)) {
            gw32(len_ptr, 4u);
            wininet_set_last_error(WININET_ERROR_INSUFFICIENT_BUFFER);
            return win_ret(c, 4u, 0u);
        }
        gw32(buf, o->sec_flags);
        gw32(len_ptr, 4u);
        wininet_set_last_error(0u);
        return win_ret(c, 4u, 1u);
    }
    if (opt == 34u || opt == 41u) { /* URL / USER_AGENT */
        const char *val = opt == 34u ? (o->have_response && o->response.final_url[0]
                                            ? o->response.final_url : o->url) : "";
        if (opt == 41u) {
            WinInetObj *session = wininet_session_for(o);
            if (session) val = session->agent;
        }
        size_t vlen = strlen(val);
        if (wide) {
            uint32_t wchars = (uint32_t)vlen;
            if (!buf || cap < wchars + 1u) {
                gw32(len_ptr, wchars + 1u);
                wininet_set_last_error(WININET_ERROR_INSUFFICIENT_BUFFER);
                return win_ret(c, 4u, 0u);
            }
            for (uint32_t i = 0u; i < wchars; i++) gw16(buf + i * 2u, (uint16_t)(uint8_t)val[i]);
            gw16(buf + wchars * 2u, 0u);
            gw32(len_ptr, wchars);
        } else {
            uint32_t need = (uint32_t)vlen + 1u;
            if (!buf || cap < need) {
                gw32(len_ptr, need);
                wininet_set_last_error(WININET_ERROR_INSUFFICIENT_BUFFER);
                return win_ret(c, 4u, 0u);
            }
            for (uint32_t i = 0u; i <= vlen; i++) gw8(buf + i, (uint8_t)val[i]);
            gw32(len_ptr, (uint32_t)vlen);
        }
        wininet_set_last_error(0u);
        return win_ret(c, 4u, 1u);
    }
    if (opt == 9u || opt == 21u || opt == 45u || opt == 40u || opt == 36u) {
        uint32_t val = 0u;
        if (opt == 9u) val = o->kind == WININET_KIND_SESSION ? 1u : (o->kind == WININET_KIND_CONNECT ? 4u : 13u);
        else if (opt == 21u) val = o->parent;
        else if (opt == 45u) val = o->context;
        else if (opt == 40u) val = 0x00060000u; /* version 6.0 */
        else if (opt == 36u) val = 128u;        /* SECURITY_KEY_BITNESS */
        if (!buf || cap < 4u || !gw_valid(buf, 4u)) {
            gw32(len_ptr, 4u);
            wininet_set_last_error(WININET_ERROR_INSUFFICIENT_BUFFER);
            return win_ret(c, 4u, 0u);
        }
        gw32(buf, val);
        gw32(len_ptr, 4u);
        wininet_set_last_error(0u);
        return win_ret(c, 4u, 1u);
    }
    wininet_set_last_error(0u);
    return win_ret(c, 4u, 1u);
}
static int wininet_query_option_a(CpuState *c) { return wininet_query_option_common(c, 0); }
static int wininet_query_option_w(CpuState *c) { return wininet_query_option_common(c, 1); }
static int wininet_set_option_common(CpuState *c, int wide) {
    (void)wide;
    uint32_t h = arg(c, 0), opt = arg(c, 1), buf = arg(c, 2);
    WinInetObj *o = wininet_find(h);
    if (opt == 31u && o && buf && gw_valid(buf, 4u)) o->sec_flags = gr32(buf);
    else if (opt == 1u && o && buf && gw_valid(buf, 4u)) o->callback = gr32(buf);
    else if (opt == 30u && o && buf && gw_valid(buf, 4u)) {
        if (gr32(buf)) o->flags |= WININET_FLAG_ASYNC;
        else o->flags &= ~WININET_FLAG_ASYNC;
    }
    wininet_set_last_error(0u);
    return win_ret(c, 4u, 1u);
}
static int wininet_set_option_a(CpuState *c) { return wininet_set_option_common(c, 0); }
static int wininet_set_option_w(CpuState *c) { return wininet_set_option_common(c, 1); }

/* 0.16.36: OpenSSL's RAND_poll (called by the game when it creates a profile)
 * resolves NETAPI32.DLL!NetStatisticsGet and NetApiBufferFree. Real Win32:
 * NET_API_STATUS NetStatisticsGet(LPCWSTR servername, LPCWSTR service,
 * DWORD level, DWORD options, LPBYTE *bufptr) is stdcall with 5 args, and
 * RAND_poll hashes sizeof(STAT_WORKSTATION_0) (216) bytes of the returned
 * buffer (68 for STAT_SERVER_0), then frees it with NetApiBufferFree.
 * The missing-import stub popped 4 args (stack off by 4) and returned
 * NERR_Success without writing the out pointer, so OpenSSL hashed NULL
 * (stop=4 in _memcpy from _SHA1_Update). */
static int win_net_statistics_get(CpuState *c) {
    uint32_t service_ptr = arg(c, 1);
    uint32_t level = arg(c, 2);
    uint32_t bufptr = arg(c, 4);
    char service[64];
    service[0] = '\0';
    if (service_ptr && gw_valid(service_ptr, 2u)) guest_wstr(service_ptr, service, sizeof(service));
    uint32_t buf = heap_alloc_size(512u, 1u);
    static uint32_t logs = 0u;
    if (buf && bufptr && gw_valid(bufptr, 4u)) {
        gw32(bufptr, buf);
        if (logs < 4u) {
            logs++;
            log_append("NETAPI32 NetStatisticsGet(service=\"%s\", level=%u) -> 0 (buf=0x%08X, 512 bytes, nargs=5)\n",
                       service, level, buf);
        }
        return win_ret(c, 5u, 0u);
    }
    if (buf) heap_free_block(buf);
    if (logs < 4u) {
        logs++;
        log_append("NETAPI32 NetStatisticsGet(service=\"%s\", level=%u) -> 8 (no buffer, nargs=5)\n",
                   service, level);
    }
    return win_ret(c, 5u, 8u); /* ERROR_NOT_ENOUGH_MEMORY */
}
static int win_net_api_buffer_free(CpuState *c) {
    uint32_t buf = arg(c, 0);
    heap_free_block(buf);
    static uint32_t logs = 0u;
    if (logs < 4u) {
        logs++;
        log_append("NETAPI32 NetApiBufferFree(0x%08X) -> 0 (nargs=1)\n", buf);
    }
    return win_ret(c, 1u, 0u);
}
/* RAND_poll resolves this from user32.dll and calls it with one argument
 * (CURSORINFO *); the old missing stub popped 4 args and corrupted the
 * stack. Leave cbSize as the caller set it and report no cursor. */
static int win_get_cursor_info(CpuState *c) {
    uint32_t p = arg(c, 0);
    if (p && gw_valid(p, 20u)) {
        gw32(p + 4u, 0u);
        gw32(p + 8u, 0u);
        gw32(p + 12u, 0u);
        gw32(p + 16u, 0u);
    }
    return win_ret(c, 1u, 1u);
}

/* ---- 0.16.68: launcher support ----------------------------------------
 * TmForeverLauncher.exe is an MFC dialog application. It reads its dialog and
 * string templates from PE resources, creates the main dialog, and uses
 * ShellExecuteExW to run TmForever.exe. The handlers below cover the imports
 * that launcher needs in addition to the game's existing Win32 layer. */

static void win_queue_message_to(uint32_t hwnd, uint32_t msg, uint32_t wp, uint32_t lp) {
    pthread_mutex_lock(&g_input_lock);
    if (g_input_msg_count >= WIN32_INPUT_MSGS) {
        g_input_msg_head = (g_input_msg_head + 1) % WIN32_INPUT_MSGS;
        g_input_msg_count--;
    }
    int idx = (g_input_msg_head + g_input_msg_count) % WIN32_INPUT_MSGS;
    g_input_msgs[idx].hwnd = hwnd;
    g_input_msgs[idx].msg = msg;
    g_input_msgs[idx].wp = wp;
    g_input_msgs[idx].lp = lp;
    g_input_msgs[idx].ts = now_ms();
    g_input_msg_count++;
    pthread_mutex_unlock(&g_input_lock);
}

static Win32Window *win_window_find(uint32_t hwnd) {
    for (int i = 0; i < WIN32_MAX_WINDOWS; i++) {
        if (g_windows[i].used && g_windows[i].hwnd == hwnd) return &g_windows[i];
    }
    return NULL;
}

static Win32Items *win_items_alloc(Win32Window *w) {
    if (!w) return NULL;
    if (w->items_idx >= 0 && w->items_idx < WIN32_MAX_ITEMS_LISTS)
        return &g_items_pool[w->items_idx];
    for (int i = 0; i < WIN32_MAX_ITEMS_LISTS; i++) {
        if (!g_items_pool[i].used) {
            memset(&g_items_pool[i], 0, sizeof(g_items_pool[i]));
            g_items_pool[i].used = 1;
            g_items_pool[i].sel = -1;
            w->items_idx = (int16_t)i;
            return &g_items_pool[i];
        }
    }
    return NULL;
}
static Win32Items *win_items_get(Win32Window *w) {
    if (!w || w->items_idx < 0 || w->items_idx >= WIN32_MAX_ITEMS_LISTS) return NULL;
    Win32Items *it = &g_items_pool[w->items_idx];
    return it->used ? it : NULL;
}
static void win_items_release(Win32Window *w) {
    if (!w) return;
    if (w->items_idx >= 0 && w->items_idx < WIN32_MAX_ITEMS_LISTS)
        memset(&g_items_pool[w->items_idx], 0, sizeof(g_items_pool[w->items_idx]));
    w->items_idx = -1;
}

static Win32Window *win_window_alloc(uint32_t hwnd, uint32_t parent, uint32_t proc,
                                     uint32_t style, uint32_t dlg_id, int is_dialog,
                                     const char *cls, const char *title) {
    Win32Window *w = NULL;
    if (hwnd) {
        w = win_window_find(hwnd);
        if (!w) {
            for (int i = 0; i < WIN32_MAX_WINDOWS; i++) {
                if (!g_windows[i].used) { w = &g_windows[i]; break; }
            }
            if (!w) return NULL;
        }
        win_items_release(w);
    } else {
        for (int i = 0; i < WIN32_MAX_WINDOWS; i++) {
            if (!g_windows[i].used) { w = &g_windows[i]; break; }
        }
        if (!w) return NULL;
        hwnd = g_next_hwnd;
        g_next_hwnd += 4u;
        if (g_next_hwnd < 0x00110000u) g_next_hwnd = 0x00110000u;
    }
    memset(w, 0, sizeof(*w));
    w->used = 1;
    w->hwnd = hwnd;
    w->parent = parent;
    w->proc = proc;
    w->style = style;
    w->dlg_id = dlg_id;
    w->is_dialog = (uint8_t)(is_dialog ? 1 : 0);
    w->visible = 1;
    w->enabled = 1;
    w->items_idx = -1;
    w->image_bmp = 0u;
    w->w = (int32_t)WIN32_CLIENT_W;
    w->h = (int32_t)WIN32_CLIENT_H;
    snprintf(w->cls, sizeof(w->cls), "%s", cls ? cls : "");
    snprintf(w->text, sizeof(w->text), "%s", title ? title : "");
    win_ui_touch();
    return w;
}

static void win32_reset_ui_state(void) {
    memset(g_windows, 0, sizeof(g_windows));
    memset(g_items_pool, 0, sizeof(g_items_pool));
    memset(g_bitmaps, 0, sizeof(g_bitmaps));
    g_next_bitmap_handle = 0x00310000u;
    memset(g_classes, 0, sizeof(g_classes));
    memset(g_hooks, 0, sizeof(g_hooks));
    g_next_hook_handle = 0x00300010u;
    g_next_hwnd = 0x00110000u;
    g_active_hwnd = g_main_hwnd;
    g_focus_hwnd = g_main_hwnd;
    win_ui_touch();
}

static void win_register_class_common(const char *name, uint32_t proc) {
    if (!name || !*name) return;
    if (strcasecmp(name, "#32770") != 0) g_main_wndproc = proc;
    for (int i = 0; i < WIN32_MAX_CLASSES; i++) {
        if (g_classes[i].name[0] && strcasecmp(g_classes[i].name, name) == 0) {
            g_classes[i].proc = proc;
            return;
        }
    }
    for (int i = 0; i < WIN32_MAX_CLASSES; i++) {
        if (!g_classes[i].name[0]) {
            snprintf(g_classes[i].name, sizeof(g_classes[i].name), "%s", name);
            g_classes[i].proc = proc;
            return;
        }
    }
}

static uint32_t win_class_proc(const char *name) {
    if (!name) return g_main_wndproc;
    if (strcasecmp(name, "Button") == 0 || strcasecmp(name, "Static") == 0 ||
        strcasecmp(name, "Edit") == 0 || strcasecmp(name, "ComboBox") == 0 ||
        strcasecmp(name, "ListBox") == 0 || strcasecmp(name, "msctls_trackbar32") == 0 ||
        strcasecmp(name, "SysTabControl32") == 0 || strcasecmp(name, "msctls_progress32") == 0)
        return 0u;
    for (int i = 0; i < WIN32_MAX_CLASSES; i++) {
        if (g_classes[i].name[0] && strcasecmp(g_classes[i].name, name) == 0)
            return g_classes[i].proc;
    }
    return g_main_wndproc;
}

static uint32_t win_create_window_common(uint32_t parent, const char *cls, const char *title,
                                         uint32_t style, int x, int y, int w, int h,
                                         uint32_t dlg_id, int wide) {
    (void)wide;
    uint32_t hwnd = 0u;
    if (parent == 0u && dlg_id == 0u && win_window_find(g_main_hwnd) == NULL)
        hwnd = g_main_hwnd;
    Win32Window *win = win_window_alloc(hwnd, parent, win_class_proc(cls), style, dlg_id,
                                        dlg_id == 0u && parent == 0u, cls, title);
    if (!win) return 0u;
    if (x || y) { win->x = x; win->y = y; }
    if (w > 0) win->w = w;
    if (h > 0) win->h = h;
    if (win->hwnd == g_main_hwnd) {
        g_window_style = style;
        if (!g_main_title[0]) snprintf(g_main_title, sizeof(g_main_title), "%s", title ? title : "");
    }
    if (parent == 0u && dlg_id == 0u)
        win_cbt_hook_window_created(win->hwnd, parent, cls, title, style, 0u,
                                    win->x, win->y, win->w, win->h);
    return win->hwnd;
}

static uint32_t win_window_get_long(uint32_t hwnd, int32_t idx) {
    Win32Window *w = win_window_find(hwnd);
    if (!w) {
        if (hwnd == g_main_hwnd) {
            if (idx == -21) return g_window_userdata;
            if (idx == -16) return g_window_style;
            if (idx == -4) return g_main_wndproc;
            if (idx == -6 || idx == -2) return g_image_base;
        }
        return 0u;
    }
    switch (idx) {
        case -4: return w->proc ? w->proc : g_main_wndproc;
        case -6: case -2: return g_image_base;
        case -8: return w->parent;
        case -12: return w->dlg_id;
        case -16: return w->style;
        case -21: return w->userdata;
        default: return 0u;
    }
}

static uint32_t win_window_set_long(uint32_t hwnd, int32_t idx, uint32_t val) {
    Win32Window *w = win_window_find(hwnd);
    if (!w) return 0u;
    uint32_t old = 0u;
    switch (idx) {
        case -4: old = w->proc ? w->proc : g_main_wndproc; w->proc = val; if (hwnd == g_main_hwnd) g_main_wndproc = val; break;
        case -8: old = w->parent; w->parent = val; break;
        case -12: old = w->dlg_id; w->dlg_id = val; break;
        case -16: old = w->style; w->style = val; if (hwnd == g_main_hwnd) g_window_style = val; break;
        case -21: old = w->userdata; w->userdata = val; if (hwnd == g_main_hwnd) g_window_userdata = val; break;
        default: break;
    }
    return old;
}

static uint32_t win_window_get_text(uint32_t hwnd, char *out, size_t cap) {
    if (!out || cap == 0u) return 0u;
    out[0] = '\0';
    Win32Window *w = win_window_find(hwnd);
    if (w) {
        snprintf(out, cap, "%s", w->text);
    } else if (hwnd == g_main_hwnd) {
        snprintf(out, cap, "%s", g_main_title);
    }
    return (uint32_t)strlen(out);
}

static void win_window_set_text(uint32_t hwnd, const char *text) {
    Win32Window *w = win_window_find(hwnd);
    if (w) snprintf(w->text, sizeof(w->text), "%s", text ? text : "");
    if (hwnd == g_main_hwnd) snprintf(g_main_title, sizeof(g_main_title), "%s", text ? text : "");
    win_ui_touch();
}

static void win_queue_command_notify(Win32Window *w, uint32_t code) {
    if (!w || !w->parent) return;
    uint32_t wp = (w->dlg_id & 0xFFFFu) | ((code & 0xFFFFu) << 16);
    win_queue_message_to(w->parent, 0x0111u, wp, w->hwnd);
}

static uint32_t win_items_add(Win32Window *w, const char *s, int index) {
    Win32Items *it = win_items_alloc(w);
    if (!it || it->count >= WIN32_MAX_ITEMS) return 0xFFFFFFFFu;
    if (index < 0 || index > it->count) index = it->count;
    for (int i = it->count; i > index; i--)
        memcpy(it->items[i], it->items[i - 1], WIN32_ITEM_LEN);
    snprintf(it->items[index], WIN32_ITEM_LEN, "%s", s ? s : "");
    it->count++;
    if (it->sel >= index) it->sel++;
    win_ui_touch();
    return (uint32_t)index;
}

static uint32_t win_control_message(Win32Window *w, uint32_t msg, uint32_t wp, uint32_t lp) {
    if (!w) return 0u;
    switch (msg) {
        case 0x0001u: /* WM_CREATE */
            return 0u;
        case 0x000Au: /* WM_ENABLE */
            w->enabled = wp ? 1 : 0;
            win_ui_touch();
            return 0u;
        case 0x000Cu: { /* WM_SETTEXT */
            char t[512];
            if (lp) { guest_wstr(lp, t, sizeof(t)); snprintf(w->text, sizeof(w->text), "%s", t); }
            win_ui_touch();
            return 1u;
        }
        case 0x000Du: { /* WM_GETTEXT */
            size_t n = strlen(w->text);
            if (lp && wp > 0u) {
                uint32_t k = 0u;
                for (; k < wp - 1u && w->text[k]; k++) gw16(lp + k * 2u, (uint16_t)(unsigned char)w->text[k]);
                gw16(lp + k * 2u, 0u);
                return k;
            }
            return (uint32_t)n;
        }
        case 0x000Eu: /* WM_GETTEXTLENGTH */
            return (uint32_t)strlen(w->text);
        case 0x0087u: /* WM_GETDLGCODE */
            return 0u;
        case 0x00F0u: /* BM_GETCHECK */
            return w->checked ? 1u : 0u;
        case 0x00F1u: /* BM_SETCHECK */
            w->checked = (uint8_t)(wp & 3u);
            win_ui_touch();
            return 0u;
        case 0x00F2u: /* BM_GETSTATE */
            return (wp & 4u) ? 0x0004u : 0u;
        case 0x00F3u: /* BM_SETSTATE */
            return 0u;
        case 0x00F5u: /* BM_CLICK */
            win_queue_command_notify(w, 0u);
            return 0u;
        case 0x0111u: /* WM_COMMAND */
            return 0u;
        /* Combo boxes: item list and selection kept for the launcher panel. */
        case 0x0143u: /* CB_ADDSTRING */
        case 0x0144u: { /* CB_INSERTSTRING */
            char s[WIN32_ITEM_LEN];
            if (!lp) return 0xFFFFFFFFu;
            guest_wstr(lp, s, sizeof(s));
            int idx = (msg == 0x0144u && (int32_t)wp >= 0) ? (int)(int32_t)wp : -1;
            return win_items_add(w, s, idx);
        }
        case 0x0145u: { /* CB_DELETESTRING */
            Win32Items *it = win_items_get(w);
            int idx = (int)(int32_t)wp;
            if (!it || idx < 0 || idx >= it->count) return 0xFFFFFFFFu;
            for (int i = idx; i + 1 < it->count; i++)
                memcpy(it->items[i], it->items[i + 1], WIN32_ITEM_LEN);
            it->count--;
            if (it->sel == idx) it->sel = -1;
            else if (it->sel > idx) it->sel--;
            win_ui_touch();
            return (uint32_t)it->count;
        }
        case 0x0146u: { /* CB_GETCOUNT */
            Win32Items *it = win_items_get(w);
            return it ? (uint32_t)it->count : 0u;
        }
        case 0x0147u: { /* CB_GETCURSEL */
            Win32Items *it = win_items_get(w);
            int sel = it ? it->sel : -1;
            return (uint32_t)(int32_t)sel;
        }
        case 0x0148u: { /* CB_GETLBTEXT */
            Win32Items *it = win_items_get(w);
            int idx = (int)(int32_t)wp;
            if (!it || idx < 0 || idx >= it->count || !lp) return 0xFFFFFFFFu;
            guest_write_wstr(lp, it->items[idx], WIN32_ITEM_LEN);
            return (uint32_t)strlen(it->items[idx]);
        }
        case 0x0149u: { /* CB_GETLBTEXTLEN */
            Win32Items *it = win_items_get(w);
            int idx = (int)(int32_t)wp;
            if (!it || idx < 0 || idx >= it->count) return 0xFFFFFFFFu;
            return (uint32_t)strlen(it->items[idx]);
        }
        case 0x014Bu: { /* CB_RESETCONTENT */
            Win32Items *it = win_items_get(w);
            if (it) { it->count = 0; it->sel = -1; win_ui_touch(); }
            return 0u;
        }
        case 0x014Cu: /* CB_FINDSTRING */
        case 0x0158u: { /* CB_FINDSTRINGEXACT */
            Win32Items *it = win_items_get(w);
            char s[WIN32_ITEM_LEN];
            if (!it || !lp) return 0xFFFFFFFFu;
            guest_wstr(lp, s, sizeof(s));
            int start = (int)(int32_t)wp;
            if (start < 0 || start >= it->count) start = 0;
            for (int i = start; i < it->count; i++) {
                if (msg == 0x0158u) {
                    if (strcasecmp(it->items[i], s) == 0) return (uint32_t)i;
                } else if (find_case(it->items[i], s)) {
                    return (uint32_t)i;
                }
            }
            return 0xFFFFFFFFu;
        }
        case 0x014Eu: { /* CB_SETCURSEL */
            Win32Items *it = win_items_get(w);
            int idx = (int)(int32_t)wp;
            if (!it || idx < -1 || idx >= it->count) return 0xFFFFFFFFu;
            it->sel = idx;
            win_ui_touch();
            return (uint32_t)(int32_t)idx;
        }
        case 0x0180u: /* LB_ADDSTRING */
            return 0u;
        case 0x0186u: /* LB_SETCURSEL */
        case 0x0188u: /* LB_GETCURSEL */
            return 0u;
        /* Tab controls: tab labels and selected page. */
        case 0x1304u: { /* TCM_GETITEMCOUNT */
            Win32Items *it = win_items_get(w);
            return it ? (uint32_t)it->count : 0u;
        }
        case 0x1307u:   /* TCM_INSERTITEMA */
        case 0x133Eu: { /* TCM_INSERTITEMW */
            char s[WIN32_ITEM_LEN] = "";
            if (lp && gw_valid(lp, 16u) && (gr32(lp) & 1u)) {
                uint32_t p = gr32(lp + 12u);
                if (p) guest_wstr(p, s, sizeof(s));
            }
            int idx = (int)(int32_t)wp;
            return win_items_add(w, s, idx < 0 ? -1 : idx);
        }
        case 0x1308u: { /* TCM_DELETEITEM */
            Win32Items *it = win_items_get(w);
            int idx = (int)(int32_t)wp;
            if (!it || idx < 0 || idx >= it->count) return 0u;
            for (int i = idx; i + 1 < it->count; i++)
                memcpy(it->items[i], it->items[i + 1], WIN32_ITEM_LEN);
            it->count--;
            if (it->sel >= it->count) it->sel = it->count - 1;
            win_ui_touch();
            return 1u;
        }
        case 0x1309u: { /* TCM_DELETEALLITEMS */
            Win32Items *it = win_items_get(w);
            if (it) { it->count = 0; it->sel = -1; win_ui_touch(); }
            return 1u;
        }
        case 0x130Au: /* TCM_GETITEMRECT */
            if (lp && gw_valid(lp, 16u)) {
                gw32(lp, 0u); gw32(lp + 4u, 0u);
                gw32(lp + 8u, 80u); gw32(lp + 12u, 24u);
                return 1u;
            }
            return 0u;
        case 0x130Bu: { /* TCM_GETCURSEL */
            Win32Items *it = win_items_get(w);
            return (uint32_t)(int32_t)(it ? it->sel : -1);
        }
        case 0x130Cu: { /* TCM_SETCURSEL */
            Win32Items *it = win_items_get(w);
            int idx = (int)(int32_t)wp;
            if (!it || idx < -1 || idx >= it->count) return 0xFFFFFFFFu;
            it->sel = idx;
            win_ui_touch();
            return (uint32_t)(int32_t)idx;
        }
        case 0x1328u: /* TCM_ADJUSTRECT */
            return 1u;
        case 0x133Cu:   /* TCM_GETITEMW */
        case 0x1305u: { /* TCM_GETITEMA */
            Win32Items *it = win_items_get(w);
            int idx = (int)(int32_t)wp;
            if (!it || idx < 0 || idx >= it->count || !lp || !gw_valid(lp, 16u)) return 0u;
            uint32_t p = gr32(lp + 12u);
            int cch = (int)gr32(lp + 16u);
            if (p && cch > 1) guest_write_wstr(p, it->items[idx], (uint32_t)cch);
            return 1u;
        }
        case 0x133Du: /* TCM_SETITEMW */
        case 0x1306u: { /* TCM_SETITEMA */
            Win32Items *it = win_items_get(w);
            int idx = (int)(int32_t)wp;
            if (!it || idx < 0 || idx >= it->count || !lp || !gw_valid(lp, 16u)) return 0u;
            if (gr32(lp) & 1u) {
                char s[WIN32_ITEM_LEN];
                uint32_t p = gr32(lp + 12u);
                if (p) {
                    guest_wstr(p, s, sizeof(s));
                    snprintf(it->items[idx], WIN32_ITEM_LEN, "%s", s);
                    win_ui_touch();
                }
            }
            return 1u;
        }
        /* Trackbars: volume sliders in the launcher's audio page. */
        case 0x0400u: /* TBM_GETPOS */
            return (uint32_t)w->track_pos;
        case 0x0401u: /* TBM_GETRANGEMIN */
            return (uint32_t)w->track_min;
        case 0x0402u: /* TBM_GETRANGEMAX */
            return (uint32_t)w->track_max;
        case 0x0405u: /* TBM_SETPOS */
            w->track_pos = (int32_t)lp;
            win_ui_touch();
            return 0u;
        case 0x0406u: /* TBM_SETRANGE */
            w->track_min = (int16_t)(lp & 0xFFFFu);
            w->track_max = (int16_t)((lp >> 16) & 0xFFFFu);
            win_ui_touch();
            return 0u;
        case 0x0407u: /* TBM_SETRANGEMIN */
            w->track_min = (int32_t)lp;
            win_ui_touch();
            return 0u;
        case 0x0408u: /* TBM_SETRANGEMAX */
            w->track_max = (int32_t)lp;
            win_ui_touch();
            return 0u;
        case 0x0172u: { /* STM_SETIMAGE */
            uint32_t old = w->image_bmp;
            if (wp == 0u) w->image_bmp = lp;
            win_ui_touch();
            return old;
        }
        case 0x0173u: /* STM_GETIMAGE */
            return w->image_bmp;
        default:
            if ((msg & 0xFFFFu) >= 0x0400u && (msg & 0xFFFFu) < 0x0500u) return 0u;
            return 0u;
    }
}

static Win32Window *win_find_dlg_item(uint32_t dlg, uint32_t id) {
    for (int i = 0; i < WIN32_MAX_WINDOWS; i++) {
        Win32Window *w = &g_windows[i];
        if (!w->used || w->is_dialog) continue;
        if (w->dlg_id == id && (dlg == 0u || w->parent == dlg)) return w;
    }
    return NULL;
}

static uint32_t win_send_to_window(uint32_t hwnd, uint32_t msg, uint32_t wp, uint32_t lp) {
    Win32Window *w = win_window_find(hwnd);
    if (w && !w->is_dialog) {
        int is_control = (w->dlg_id != 0u) || (w->proc == 0u && hwnd != g_main_hwnd);
        if (is_control) return win_control_message(w, msg, wp, lp);
    }
    uint32_t proc = w && w->proc ? w->proc : (hwnd == g_main_hwnd ? g_main_wndproc : 0u);
    if (msg == WIN32_WM_TIMER && lp != 0u) proc = lp;
    if (!proc) return 0u;
    uint32_t args[4] = { hwnd, msg, wp, lp };
    return tmnf_core_call_guest_yieldable(proc, args, 4);
}

static uint32_t win_dispatch_to_window(uint32_t hwnd, uint32_t msg, uint32_t wp, uint32_t lp) {
    Win32Window *w = win_window_find(hwnd);
    uint32_t proc = w && w->proc ? w->proc : (hwnd == g_main_hwnd ? g_main_wndproc : 0u);
    if (msg == WIN32_WM_TIMER && lp != 0u) proc = lp;
    if (!proc) return 0u;
    uint32_t args[4] = { hwnd, msg, wp, lp };
    return tmnf_core_call_guest_yieldable(proc, args, 4);
}

/* ---- PE resource directory (launcher dialogs, strings, bitmaps) ---- */
static uint32_t win_res_base(uint32_t *out_size) {
    uint32_t base = g_image_base ? g_image_base : 0x00400000u;
    if (!g_tmnf_guest_base || !gw_valid(base, 0x100u)) return 0u;
    uint32_t pe = gr32(base + 0x3Cu);
    if (pe < 0x40u || pe > 0x10000u || !gw_valid(base + pe, 0x100u)) return 0u;
    if (gr32(base + pe) != 0x00004550u) return 0u;
    uint32_t opt = base + pe + 24u;
    if (gr16(opt) != 0x010Bu) return 0u;
    uint32_t rva = gr32(opt + 96u + 2u * 8u);
    uint32_t size = gr32(opt + 96u + 2u * 8u + 4u);
    if (!rva || !gw_valid(base + rva, 16u)) return 0u;
    if (out_size) *out_size = size;
    return base + rva;
}

static int win_res_name_matches(uint32_t res_base, uint32_t name_field,
                                int want_id, uint32_t want_num,
                                const char *want_utf8) {
    if (name_field & 0x80000000u) {
        if (want_id) return 0;
        uint32_t so = res_base + (name_field & 0x7FFFFFFFu);
        if (!gw_valid(so, 2u)) return 0;
        uint32_t n = gr16(so);
        if (!gw_valid(so + 2u, n * 2u)) return 0;
        size_t wl = strlen(want_utf8 ? want_utf8 : "");
        if (wl != n) return 0;
        for (uint32_t i = 0u; i < n; i++) {
            uint16_t ch = gr16(so + 2u + i * 2u);
            if (ch > 0x7Fu || (uint8_t)want_utf8[i] != (uint8_t)ch) return 0;
        }
        return 1;
    }
    return want_id && name_field == want_num;
}

static int win_res_wstr_match(uint32_t res_base, uint32_t name_field,
                              uint32_t want_guest_wstr) {
    if (!(name_field & 0x80000000u)) return 0;
    uint32_t so = res_base + (name_field & 0x7FFFFFFFu);
    if (!gw_valid(so, 2u)) return 0;
    uint32_t n = gr16(so);
    if (!gw_valid(so + 2u, n * 2u)) return 0;
    for (uint32_t i = 0u; i < n; i++) {
        if (gr16(so + 2u + i * 2u) != gr16(want_guest_wstr + i * 2u)) return 0;
    }
    return gr16(want_guest_wstr + n * 2u) == 0u;
}

/* Finds one child in an IMAGE_RESOURCE_DIRECTORY. Returns the high-bit-cleared
 * OffsetToData field or -1 when absent. */
static int win_res_lookup_child(uint32_t res_base, uint32_t dir_off,
                                int want_id, uint32_t want_num,
                                uint32_t want_str_guest, const char *want_utf8,
                                int want_wide) {
    uint32_t dir = res_base + dir_off;
    if (!gw_valid(dir, 16u)) return -1;
    uint32_t named = gr16(dir + 12u), ids = gr16(dir + 14u);
    uint32_t total = named + ids;
    if (total > 4096u) total = 4096u;
    for (uint32_t i = 0u; i < total; i++) {
        uint32_t e = dir + 16u + i * 8u;
        if (!gw_valid(e, 8u)) break;
        uint32_t name_field = gr32(e), ptr = gr32(e + 4u);
        int match;
        if (want_wide && want_str_guest > 0xFFFFu)
            match = win_res_wstr_match(res_base, name_field, want_str_guest);
        else
            match = win_res_name_matches(res_base, name_field, want_id, want_num,
                                         want_utf8);
        if (match) return (int)(ptr & 0x7FFFFFFFu);
    }
    return -1;
}

static uint32_t win_find_resource_common(uint32_t type, uint32_t name, int wide,
                                         uint32_t lang, int has_lang) {
    uint32_t res_base = win_res_base(NULL);
    if (!res_base) return 0u;
    int type_id = type < 0x10000u;
    uint32_t t_num = type;
    uint32_t t_str = (wide && !type_id) ? type : 0u;
    char t_a[128] = "";
    if (!wide && !type_id && type) guest_cstr(type, t_a, sizeof(t_a));
    int type_off = win_res_lookup_child(res_base, 0u, type_id, t_num, t_str,
                                        t_a, wide && !type_id);
    if (type_off < 0) return 0u;
    int name_id = name < 0x10000u;
    uint32_t n_num = name;
    char n_a[128] = "";
    if (!wide && !name_id && name) guest_cstr(name, n_a, sizeof(n_a));
    int name_off = win_res_lookup_child(res_base, (uint32_t)type_off, name_id, n_num,
                                        (wide && !name_id) ? name : 0u, n_a, wide && !name_id);
    if (name_off < 0) return 0u;
    int lang_off = -1;
    if (has_lang) {
        lang_off = win_res_lookup_child(res_base, (uint32_t)name_off, 1, lang, 0u, "", 0);
    }
    if (lang_off < 0) {
        uint32_t dir = res_base + (uint32_t)name_off;
        if (!gw_valid(dir, 16u)) return 0u;
        uint32_t total = gr16(dir + 12u) + gr16(dir + 14u);
        if (total == 0u) return 0u;
        uint32_t e = dir + 16u;
        uint32_t name_field = gr32(e), ptr = gr32(e + 4u);
        (void)name_field;
        lang_off = (int)(ptr & 0x7FFFFFFFu);
    }
    uint32_t data_entry = res_base + (uint32_t)lang_off;
    if (!gw_valid(data_entry, 16u)) return 0u;
    return data_entry;
}

static int win_find_resource_w(CpuState *c) {
    uint32_t h = arg(c, 0), name = arg(c, 1), type = arg(c, 2);
    if (h && h != g_image_base) return win_ret(c, 3u, 0u);
    uint32_t r = win_find_resource_common(type, name, 1, 0u, 0);
    return win_ret(c, 3u, r);
}
static int win_find_resource_a(CpuState *c) {
    uint32_t h = arg(c, 0), name = arg(c, 1), type = arg(c, 2);
    if (h && h != g_image_base) return win_ret(c, 3u, 0u);
    uint32_t r = win_find_resource_common(type, name, 0, 0u, 0);
    return win_ret(c, 3u, r);
}
static int win_find_resource_ex_w(CpuState *c) {
    uint32_t h = arg(c, 0), type = arg(c, 1), name = arg(c, 2), lang = arg(c, 3);
    if (h && h != g_image_base) return win_ret(c, 4u, 0u);
    return win_ret(c, 4u, win_find_resource_common(type, name, 1, lang, 1));
}
static int win_load_resource(CpuState *c) {
    uint32_t h = arg(c, 0), entry = arg(c, 1);
    if (h && h != g_image_base) return win_ret(c, 2u, 0u);
    if (!entry || !gw_valid(entry, 8u)) return win_ret(c, 2u, 0u);
    uint32_t rva = gr32(entry);
    uint32_t base = g_image_base ? g_image_base : 0x00400000u;
    return win_ret(c, 2u, gw_valid(base + rva, 1u) ? base + rva : 0u);
}
static int win_lock_resource(CpuState *c) { return win_ret(c, 1u, arg(c, 0)); }
static int win_sizeof_resource(CpuState *c) {
    uint32_t h = arg(c, 0), entry = arg(c, 1);
    if (h && h != g_image_base) return win_ret(c, 2u, 0u);
    if (!entry || !gw_valid(entry, 8u)) return win_ret(c, 2u, 0u);
    return win_ret(c, 2u, gr32(entry + 4u));
}
static int win_free_resource(CpuState *c) { return win_ret(c, 1u, 0u); }

/* 0.16.72: GDI bitmap handles for the launcher's resource bitmaps (the main
 * dialog logo loaded with LoadBitmapW and shown with STM_SETIMAGE). */
static Win32Bitmap *win_bitmap_find(uint32_t handle) {
    if (!handle) return NULL;
    for (int i = 0; i < WIN32_MAX_BITMAPS; i++) {
        if (g_bitmaps[i].used && g_bitmaps[i].handle == handle) return &g_bitmaps[i];
    }
    return NULL;
}
static uint32_t win_bitmap_load_resource(uint32_t name, int wide) {
    uint32_t entry = win_find_resource_common(2u, name, wide, 0u, 0);
    if (!entry) return 0u;
    uint32_t base = g_image_base ? g_image_base : 0x00400000u;
    uint32_t va = base + gr32(entry);
    uint32_t size = gr32(entry + 4u);
    if (size < 40u || !gw_valid(va, size)) return 0u;
    if (gr32(va) < 40u) return 0u;
    uint32_t width = gr32(va + 4u);
    int32_t height = (int32_t)gr32(va + 8u);
    uint16_t bpp = gr16(va + 14u);
    if (width == 0u || width > 4096u || height == 0 || height > 4096 || height < -4096) return 0u;
    if (bpp != 1u && bpp != 4u && bpp != 8u && bpp != 24u && bpp != 32u) return 0u;
    for (int i = 0; i < WIN32_MAX_BITMAPS; i++) {
        if (g_bitmaps[i].used && g_bitmaps[i].data_va == va) return g_bitmaps[i].handle;
    }
    for (int i = 0; i < WIN32_MAX_BITMAPS; i++) {
        if (g_bitmaps[i].used) continue;
        g_bitmaps[i].used = 1;
        g_bitmaps[i].handle = g_next_bitmap_handle;
        g_bitmaps[i].data_va = va;
        g_bitmaps[i].data_size = size;
        g_next_bitmap_handle += 4u;
        log_append("GDI LoadBitmap(%u) -> 0x%08X (%ux%d bpp=%u)\n",
                   (unsigned)name, g_bitmaps[i].handle, width, height, (unsigned)bpp);
        return g_bitmaps[i].handle;
    }
    return 0u;
}
static int win_load_bitmap_w(CpuState *c) {
    uint32_t name = arg(c, 1);
    uint32_t h = win_bitmap_load_resource(name, 1);
    if (!h) h = win_bitmap_load_resource(name, 0);
    return win_ret(c, 2u, h);
}
static int win_load_bitmap_a(CpuState *c) {
    uint32_t name = arg(c, 1);
    uint32_t h = win_bitmap_load_resource(name, 0);
    if (!h) h = win_bitmap_load_resource(name, 1);
    return win_ret(c, 2u, h);
}
static int win_load_image_w(CpuState *c) {
    uint32_t hinst = arg(c, 0), name = arg(c, 1), type = arg(c, 2);
    (void)hinst;
    if (type == 0u) return win_ret(c, 6u, win_bitmap_load_resource(name, 1));
    return win_ret(c, 6u, 0x00300003u);
}

/* 0.16.72: convert the installed BITMAPINFO resource into RGBA8888. */
static size_t win_bitmap_rgba(Win32Bitmap *b, uint8_t *out, size_t cap,
                              uint32_t *out_w, uint32_t *out_h) {
    if (!b || !g_tmnf_guest_base) return 0;
    uint32_t va = b->data_va, size = b->data_size;
    if (size < 40u || !gw_valid(va, size)) return 0;
    uint32_t hdr = gr32(va);
    if (hdr < 40u || hdr > size) return 0;
    uint32_t width = gr32(va + 4u);
    int32_t height = (int32_t)gr32(va + 8u);
    uint16_t bpp = gr16(va + 14u);
    uint32_t comp = gr32(va + 16u);
    uint32_t colors = gr32(va + 32u);
    if (width == 0u || width > 4096u || height == 0 || height > 4096 || height < -4096) return 0;
    int top_down = height < 0;
    uint32_t h = (uint32_t)(top_down ? -height : height);
    if (comp != 0u && comp != 3u) return 0;
    if (bpp != 1u && bpp != 4u && bpp != 8u && bpp != 24u && bpp != 32u) return 0;
    uint32_t pal_off = hdr;
    uint32_t pal_count = 0u;
    if (comp == 3u) pal_off += (bpp == 16u) ? 12u : 16u;
    if (bpp <= 8u) {
        pal_count = colors ? colors : (1u << bpp);
        if (pal_count > 256u) pal_count = 256u;
    }
    uint64_t pix_off = (uint64_t)pal_off + (uint64_t)pal_count * 4u;
    uint64_t stride = (((uint64_t)width * bpp + 31u) / 32u) * 4u;
    if (pix_off + stride * h > size) return 0;
    uint64_t needed = (uint64_t)width * h * 4u;
    if (needed > (uint64_t)((size_t)-1)) return 0;
    if (out_w) *out_w = width;
    if (out_h) *out_h = h;
    if (!out || cap < (size_t)needed) return (size_t)needed;
    const uint8_t *mem = g_tmnf_guest_base + va;
    for (uint32_t y = 0u; y < h; y++) {
        uint32_t src_row = top_down ? y : (h - 1u - y);
        const uint8_t *src = mem + pix_off + (uint64_t)src_row * stride;
        uint8_t *dst = out + (size_t)y * width * 4u;
        for (uint32_t x = 0u; x < width; x++) {
            uint8_t r = 0u, g = 0u, bl = 0u, a = 255u;
            if (bpp <= 8u) {
                uint32_t idx = 0u;
                if (bpp == 8u) idx = src[x];
                else if (bpp == 4u) idx = (uint32_t)((src[x >> 1] >> ((x & 1u) ? 0 : 4)) & 0x0Fu);
                else idx = (uint32_t)((src[x >> 3] >> (7u - (x & 7u))) & 1u);
                if (idx < pal_count) {
                    const uint8_t *pe = mem + pal_off + idx * 4u;
                    bl = pe[0]; g = pe[1]; r = pe[2];
                }
            } else if (bpp == 24u) {
                bl = src[x * 3u]; g = src[x * 3u + 1u]; r = src[x * 3u + 2u];
            } else {
                bl = src[x * 4u]; g = src[x * 4u + 1u]; r = src[x * 4u + 2u];
                a = src[x * 4u + 3u];
                if (a == 0u) a = 255u;
            }
            uint8_t *d = dst + (size_t)x * 4u;
            d[0] = r; d[1] = g; d[2] = bl; d[3] = a;
        }
    }
    return (size_t)needed;
}

static int win_load_string_w(CpuState *c) {
    uint32_t id = arg(c, 1), buf = arg(c, 2), cap = arg(c, 3);
    if (!buf || cap == 0u) return win_ret(c, 4u, 0u);
    uint32_t entry = win_find_resource_common(6u, (id >> 4) + 1u, 1, 0u, 0);
    if (!entry) { gw16(buf, 0u); return win_ret(c, 4u, 0u); }
    uint32_t base = g_image_base ? g_image_base : 0x00400000u;
    uint32_t data = base + gr32(entry);
    uint32_t size = gr32(entry + 4u);
    if (!gw_valid(data, size)) { gw16(buf, 0u); return win_ret(c, 4u, 0u); }
    uint32_t pos = 0u, idx = id & 15u;
    for (uint32_t i = 0u; i <= idx; i++) {
        if (pos + 2u > size) { gw16(buf, 0u); return win_ret(c, 4u, 0u); }
        uint32_t len = gr16(data + pos);
        pos += 2u;
        if (pos + len * 2u > size) { gw16(buf, 0u); return win_ret(c, 4u, 0u); }
        if (i == idx) {
            uint32_t n = len < cap - 1u ? len : cap - 1u;
            for (uint32_t k = 0u; k < n; k++) gw16(buf + k * 2u, gr16(data + pos + k * 2u));
            gw16(buf + n * 2u, 0u);
            return win_ret(c, 4u, n);
        }
        pos += len * 2u;
    }
    gw16(buf, 0u);
    return win_ret(c, 4u, 0u);
}
static int win_load_string_a(CpuState *c) {
    uint32_t id = arg(c, 1), buf = arg(c, 2), cap = arg(c, 3);
    if (!buf || cap == 0u) return win_ret(c, 4u, 0u);
    uint32_t entry = win_find_resource_common(6u, (id >> 4) + 1u, 1, 0u, 0);
    if (!entry) { gw8(buf, 0u); return win_ret(c, 4u, 0u); }
    uint32_t base = g_image_base ? g_image_base : 0x00400000u;
    uint32_t data = base + gr32(entry);
    uint32_t size = gr32(entry + 4u);
    if (!gw_valid(data, size)) { gw8(buf, 0u); return win_ret(c, 4u, 0u); }
    uint32_t pos = 0u, idx = id & 15u;
    for (uint32_t i = 0u; i <= idx; i++) {
        if (pos + 2u > size) { gw8(buf, 0u); return win_ret(c, 4u, 0u); }
        uint32_t len = gr16(data + pos);
        pos += 2u;
        if (pos + len * 2u > size) { gw8(buf, 0u); return win_ret(c, 4u, 0u); }
        if (i == idx) {
            uint32_t n = len < cap - 1u ? len : cap - 1u;
            for (uint32_t k = 0u; k < n; k++) {
                uint16_t ch = gr16(data + pos + k * 2u);
                gw8(buf + k, ch < 256u ? (uint8_t)ch : '?');
            }
            gw8(buf + n, 0u);
            return win_ret(c, 4u, n);
        }
        pos += len * 2u;
    }
    gw8(buf, 0u);
    return win_ret(c, 4u, 0u);
}

/* ---- dialog templates ---- */
static void win_dialog_read_string(uint32_t *pos, int wide, char *out, size_t cap) {
    uint32_t p = *pos;
    if (out && cap) out[0] = '\0';
    if (!gw_valid(p, 2u)) { *pos = p + 2u; return; }
    uint16_t first = gr16(p);
    if (first == 0u) { *pos = p + (wide ? 2u : 1u); return; }
    if (first == 0xFFFFu) {
        uint16_t ord = gr16(p + 2u);
        static const char *kSysCls[6] = { "Button", "Edit", "Static", "ListBox", "ScrollBar", "ComboBox" };
        if (out && cap) {
            if (ord >= 0x80u && ord <= 0x85u) snprintf(out, cap, "%s", kSysCls[ord - 0x80u]);
            else snprintf(out, cap, "#%u", (unsigned)ord);
        }
        *pos = p + 4u;
        return;
    }
    size_t n = 0u;
    if (wide) {
        uint32_t q = 0u;
        for (;;) {
            if (!gw_valid(p + q * 2u, 2u)) { *pos = p + q * 2u; break; }
            uint16_t ch = gr16(p + q * 2u);
            q++;
            if (ch == 0u) { *pos = p + q * 2u; break; }
            if (n + 1u < cap) {
                if (out) out[n] = ch < 128u ? (char)ch : '?';
                n++;
            }
        }
    } else {
        uint32_t q = 0u;
        for (;;) {
            if (!gw_valid(p + q, 1u)) { *pos = p + q; break; }
            uint8_t ch = gr8(p + q);
            q++;
            if (ch == 0u) { *pos = p + q; break; }
            if (n + 1u < cap) {
                if (out) out[n] = (char)ch;
                n++;
            }
        }
    }
    if (out && cap) out[n < cap ? n : cap - 1u] = '\0';
}

/* 0.16.72: dialog template units to 96-dpi pixels for the 8pt MS Shell Dlg
 * dialog font (base units 6 x 13), matching Windows' MapDialogRect. */
static int32_t win_dlg_scale_x(int32_t v) {
    int64_t n = (int64_t)v * 6;
    return (int32_t)(n >= 0 ? (n + 2) / 4 : (n - 2) / 4);
}
static int32_t win_dlg_scale_y(int32_t v) {
    int64_t n = (int64_t)v * 13;
    return (int32_t)(n >= 0 ? (n + 4) / 8 : (n - 4) / 8);
}

static uint32_t win_create_dialog_from_template(uint32_t tmpl, uint32_t parent, uint32_t proc,
                                                uint32_t lparam, int wide) {
    if (!tmpl || !gw_valid(tmpl, 26u)) return 0u;
    uint32_t pos = tmpl;
    uint16_t v0 = gr16(pos), v1 = gr16(pos + 2u);
    int ex = (v0 == 1u && v1 == 0xFFFFu);
    uint32_t style = 0u, exstyle = 0u;
    uint32_t nitems = 0u;
    int32_t x = 0, y = 0, cx = 327, cy = 148;
    if (ex) {
        exstyle = gr32(pos + 8u);
        style = gr32(pos + 12u);
        nitems = gr16(pos + 16u);
        x = (int16_t)gr16(pos + 18u); y = (int16_t)gr16(pos + 20u);
        cx = (int16_t)gr16(pos + 22u); cy = (int16_t)gr16(pos + 24u);
        pos += 26u;
    } else {
        style = gr32(pos);
        exstyle = gr32(pos + 4u);
        nitems = gr16(pos + 8u);
        x = (int16_t)gr16(pos + 10u); y = (int16_t)gr16(pos + 12u);
        cx = (int16_t)gr16(pos + 14u); cy = (int16_t)gr16(pos + 16u);
        pos += 18u;
    }
    (void)exstyle;
    char menu[128], cls[128], title[512];
    win_dialog_read_string(&pos, wide, menu, sizeof(menu));
    win_dialog_read_string(&pos, wide, cls, sizeof(cls));
    win_dialog_read_string(&pos, wide, title, sizeof(title));
    if (style & 0x40u) {
        if (ex) pos += 6u; else pos += 2u;
        char face[128];
        win_dialog_read_string(&pos, wide, face, sizeof(face));
    }
    uint32_t owner = parent;
    if (owner == 0u && (style & 0x40000000u) == 0u) {
        Win32Window *active = win_window_find(g_active_hwnd);
        if (active && active->used && active->visible &&
            (active->style & 0x40000000u) == 0u) {
            owner = active->hwnd;
        }
    }
    Win32Window *dlg = win_window_alloc(0u, owner, proc, style, 0u, 1, "#32770", title);
    if (!dlg) return 0u;
    dlg->visible = (style & 0x10000000u) ? 1 : 0;
    if (dlg->visible && (style & 0x40000000u) == 0u) g_active_hwnd = dlg->hwnd;
    if (cx > 0) dlg->w = win_dlg_scale_x(cx);
    if (cy > 0) dlg->h = win_dlg_scale_y(cy);
    dlg->x = win_dlg_scale_x(x); dlg->y = win_dlg_scale_y(y);
    win_cbt_hook_window_created(dlg->hwnd, parent, "#32770", title, style, exstyle,
                                dlg->x, dlg->y, dlg->w, dlg->h);
    uint32_t play_hwnd = 0u;
    for (uint32_t i = 0u; i < nitems && i < 256u; i++) {
        if (ex) pos = (pos + 3u) & ~3u;
        uint32_t item_style = 0u, item_ex = 0u, id = 0u;
        int32_t ix = 0, iy = 0, icx = 0, icy = 0;
        if (ex) {
            if (!gw_valid(pos, 24u)) break;
            item_ex = gr32(pos + 4u);
            item_style = gr32(pos + 8u);
            ix = (int16_t)gr16(pos + 12u); iy = (int16_t)gr16(pos + 14u);
            icx = (int16_t)gr16(pos + 16u); icy = (int16_t)gr16(pos + 18u);
            id = gr32(pos + 20u);
            pos += 24u;
        } else {
            if (!gw_valid(pos, 18u)) break;
            item_style = gr32(pos);
            item_ex = gr32(pos + 4u);
            ix = (int16_t)gr16(pos + 8u); iy = (int16_t)gr16(pos + 10u);
            icx = (int16_t)gr16(pos + 12u); icy = (int16_t)gr16(pos + 14u);
            id = gr16(pos + 16u);
            pos += 18u;
        }
        (void)item_ex;
        char icls[128], itext[512];
        win_dialog_read_string(&pos, wide, icls, sizeof(icls));
        win_dialog_read_string(&pos, wide, itext, sizeof(itext));
        if (!gw_valid(pos, 2u)) break;
        uint16_t extra = gr16(pos);
        pos += 2u + extra;
        uint32_t child = win_create_window_common(dlg->hwnd, icls, itext, item_style,
                                                  win_dlg_scale_x(ix), win_dlg_scale_y(iy),
                                                  win_dlg_scale_x(icx), win_dlg_scale_y(icy),
                                                  id, wide);
        Win32Window *cw = win_window_find(child);
        if (cw) cw->visible = (item_style & 0x10000000u) ? 1 : 0;
        if (id == 1u && strcasecmp(itext, "Play") == 0) play_hwnd = child;
    }
    if (proc) {
        uint32_t args[4] = { dlg->hwnd, 0x0110u, lparam, tmpl };
        (void)tmnf_core_call_guest(proc, args, 4);
    }
    log_append("USER32 dialog created: \"%s\" hwnd=0x%08X controls=%u\n",
               title, dlg->hwnd, (unsigned)(nitems > 256u ? 256u : nitems));
    if (play_hwnd && strcasecmp(g_exe_name, "TmForeverLauncher.exe") == 0) {
        log_append("launcher: dialog ready for input\n");
    }
    win_ui_touch();
    return dlg->hwnd;
}

/* ---- 0.16.71: launcher panel API ----
 * The app shows the launcher's dialog controls natively and sends user
 * actions back as Win32 messages, so the launcher's own MFC code validates
 * and saves the settings before its Play button hands off to TmForever.exe. */

int tmnf_win32_ui_available(void) {
    if (strcasecmp(g_exe_name, "TmForeverLauncher.exe") != 0) return 0;
    if (g_launch_pending) return 0;
    for (int i = 0; i < WIN32_MAX_WINDOWS; i++) {
        Win32Window *w = &g_windows[i];
        if (!w->used || !w->is_dialog) continue;
        if ((w->style & 0x40000000u) != 0u) continue;
        if (w->visible) return 1;
    }
    return 0;
}

uint32_t tmnf_win32_ui_generation(void) { return g_ui_generation; }

static int win_window_effectively_visible(uint32_t hwnd) {
    uint32_t cur = hwnd;
    for (int depth = 0; depth < 8 && cur; depth++) {
        Win32Window *w = win_window_find(cur);
        if (!w) break;
        if (!w->visible) return 0;
        cur = w->parent;
    }
    return 1;
}

static void win_json_raw(char *buf, size_t cap, size_t *len, const char *s) {
    if (!buf || cap == 0u || !s) return;
    size_t n = strlen(s);
    if (*len + 1u >= cap) return;
    size_t room = cap - 1u - *len;
    if (n > room) n = room;
    memcpy(buf + *len, s, n);
    *len += n;
    buf[*len] = '\0';
}
static void win_json_escaped(char *buf, size_t cap, size_t *len, const char *s) {
    win_json_raw(buf, cap, len, "\"");
    for (const unsigned char *p = (const unsigned char *)(s ? s : ""); *p; p++) {
        char tmp[8];
        if (*p == '"' || *p == '\\') { tmp[0] = '\\'; tmp[1] = (char)*p; tmp[2] = '\0'; }
        else if (*p == '\n') snprintf(tmp, sizeof(tmp), "\\n");
        else if (*p == '\r') snprintf(tmp, sizeof(tmp), "\\r");
        else if (*p == '\t') snprintf(tmp, sizeof(tmp), "\\t");
        else if (*p < 0x20u || *p >= 0x7Fu) snprintf(tmp, sizeof(tmp), "\\u%04x", (unsigned)*p);
        else { tmp[0] = (char)*p; tmp[1] = '\0'; }
        win_json_raw(buf, cap, len, tmp);
    }
    win_json_raw(buf, cap, len, "\"");
}
static void win_json_key(char *buf, size_t cap, size_t *len, const char *key) {
    win_json_raw(buf, cap, len, ",\"");
    win_json_raw(buf, cap, len, key);
    win_json_raw(buf, cap, len, "\":");
}
static void win_json_key_int(char *buf, size_t cap, size_t *len, const char *key, long long val) {
    char tmp[32];
    snprintf(tmp, sizeof(tmp), "%lld", val);
    win_json_key(buf, cap, len, key);
    win_json_raw(buf, cap, len, tmp);
}
static void win_json_key_str(char *buf, size_t cap, size_t *len, const char *key, const char *val) {
    win_json_key(buf, cap, len, key);
    win_json_escaped(buf, cap, len, val);
}

static const char *win_ui_kind(const Win32Window *w) {
    if (strcasecmp(w->cls, "Button") == 0) {
        uint32_t bs = w->style & 0x0Fu;
        if (bs == 4u || bs == 9u) return "radio";
        if (bs == 2u || bs == 3u || bs == 5u || bs == 6u) return "checkbox";
        if (bs == 7u) return "group";
        return "button";
    }
    if (strcasecmp(w->cls, "ComboBox") == 0) return "combo";
    if (strcasecmp(w->cls, "Edit") == 0) return "edit";
    if (strcasecmp(w->cls, "Static") == 0) {
        uint32_t ss = w->style & 0x1Fu;
        if (ss == 3u || ss == 0x0Eu || ss == 0x0Du) return "image";
        if (ss >= 0x10u && ss <= 0x12u) return "separator";
        return "label";
    }
    if (strcasecmp(w->cls, "SysTabControl32") == 0) return "tab";
    if (strcasecmp(w->cls, "msctls_trackbar32") == 0) return "trackbar";
    if (strcasecmp(w->cls, "msctls_progress32") == 0) return "progress";
    if (strcasecmp(w->cls, "SysIPAddress32") == 0) return "edit";
    if (strcasecmp(w->cls, "ListBox") == 0) return "list";
    return "other";
}

int tmnf_win32_ui_snapshot(char *buf, size_t cap) {
    if (!buf || cap < 2u) return 0;
    buf[0] = '\0';
    size_t len = 0;
    if (!tmnf_win32_ui_available()) {
        win_json_raw(buf, cap, &len, "{\"dialogs\":[]}");
        return (int)len;
    }
    win_json_raw(buf, cap, &len, "{\"dialogs\":[");
    int first_dlg = 1;
    for (int i = 0; i < WIN32_MAX_WINDOWS; i++) {
        Win32Window *dlg = &g_windows[i];
        if (!dlg->used || !dlg->is_dialog) continue;
        if (!win_window_effectively_visible(dlg->hwnd)) continue;
        if (!first_dlg) win_json_raw(buf, cap, &len, ",");
        first_dlg = 0;
        win_json_raw(buf, cap, &len, "{\"hwnd\":");
        char tmp[32];
        snprintf(tmp, sizeof(tmp), "%u", dlg->hwnd);
        win_json_raw(buf, cap, &len, tmp);
        win_json_key_int(buf, cap, &len, "parent", dlg->parent);
        win_json_key_str(buf, cap, &len, "title", dlg->text);
        win_json_key_int(buf, cap, &len, "child", (dlg->style & 0x40000000u) != 0u ? 1 : 0);
        win_json_key_int(buf, cap, &len, "style", (long long)dlg->style);
        win_json_key_int(buf, cap, &len, "x", dlg->x);
        win_json_key_int(buf, cap, &len, "y", dlg->y);
        win_json_key_int(buf, cap, &len, "w", dlg->w);
        win_json_key_int(buf, cap, &len, "h", dlg->h);
        win_json_raw(buf, cap, &len, ",\"controls\":[");
        int first_ctl = 1;
        for (int j = 0; j < WIN32_MAX_WINDOWS; j++) {
            Win32Window *w = &g_windows[j];
            if (!w->used || w->is_dialog) continue;
            if (w->parent != dlg->hwnd) continue;
            if (!win_window_effectively_visible(w->hwnd)) continue;
            if (!first_ctl) win_json_raw(buf, cap, &len, ",");
            first_ctl = 0;
            win_json_raw(buf, cap, &len, "{\"hwnd\":");
            snprintf(tmp, sizeof(tmp), "%u", w->hwnd);
            win_json_raw(buf, cap, &len, tmp);
            win_json_key_int(buf, cap, &len, "id", w->dlg_id);
            win_json_key_str(buf, cap, &len, "kind", win_ui_kind(w));
            win_json_key_str(buf, cap, &len, "cls", w->cls);
            win_json_key_int(buf, cap, &len, "style", (long long)w->style);
            win_json_key_str(buf, cap, &len, "text", w->text);
            win_json_key_int(buf, cap, &len, "x", w->x);
            win_json_key_int(buf, cap, &len, "y", w->y);
            win_json_key_int(buf, cap, &len, "w", w->w);
            win_json_key_int(buf, cap, &len, "h", w->h);
            win_json_key_int(buf, cap, &len, "enabled", w->enabled ? 1 : 0);
            win_json_key_int(buf, cap, &len, "checked", w->checked ? 1 : 0);
            win_json_key_int(buf, cap, &len, "password",
                             (strcasecmp(w->cls, "Edit") == 0 && (w->style & 0x20u)) ? 1 : 0);
            Win32Items *it = win_items_get(w);
            int sel = it ? it->sel : -1;
            win_json_key_int(buf, cap, &len, "sel", sel);
            win_json_key_int(buf, cap, &len, "track", w->track_pos);
            win_json_key_int(buf, cap, &len, "min", w->track_min);
            win_json_key_int(buf, cap, &len, "max", w->track_max);
            win_json_raw(buf, cap, &len, ",\"items\":[");
            if (it) {
                for (int k = 0; k < it->count; k++) {
                    if (k) win_json_raw(buf, cap, &len, ",");
                    win_json_escaped(buf, cap, &len, it->items[k]);
                }
            }
            win_json_raw(buf, cap, &len, "]}");
        }
        win_json_raw(buf, cap, &len, "]}");
    }
    win_json_raw(buf, cap, &len, "]}");
    return (int)len;
}

static void win_ui_notify_tab_change(Win32Window *w) {
    if (!w || !w->parent) return;
    if (!w->notify_ptr) w->notify_ptr = heap_alloc_size(16u, 1);
    if (!w->notify_ptr) return;
    gw32(w->notify_ptr, w->hwnd);
    gw32(w->notify_ptr + 4u, w->dlg_id);
    gw32(w->notify_ptr + 8u, (uint32_t)(int32_t)(-551)); /* TCN_SELCHANGE */
    win_queue_message_to(w->parent, 0x004Eu, w->dlg_id, w->notify_ptr);
}

int tmnf_win32_ui_click(uint32_t hwnd) {
    Win32Window *w = win_window_find(hwnd);
    if (!w || !w->used || !w->enabled) return 0;
    if (strcasecmp(w->cls, "Button") == 0) {
        uint32_t bs = w->style & 0x0Fu;
        if (bs == 2u || bs == 3u || bs == 5u || bs == 6u) {
            w->checked = w->checked ? 0 : 1;
            win_ui_touch();
            win_queue_command_notify(w, 0u);
            return 1;
        }
        if (bs == 4u || bs == 9u) {
            w->checked = 1;
            for (int i = 0; i < WIN32_MAX_WINDOWS; i++) {
                Win32Window *o = &g_windows[i];
                if (!o->used || o == w || o->parent != w->parent) continue;
                if (strcasecmp(o->cls, "Button") != 0) continue;
                uint32_t obs = o->style & 0x0Fu;
                if (obs == 4u || obs == 9u) o->checked = 0;
            }
            win_ui_touch();
            win_queue_command_notify(w, 0u);
            return 1;
        }
        if (bs == 7u) return 0; /* group box */
        win_queue_command_notify(w, 0u);
        return 1;
    }
    return 0;
}

int tmnf_win32_ui_select(uint32_t hwnd, int index) {
    Win32Window *w = win_window_find(hwnd);
    if (!w || !w->used || !w->enabled) return 0;
    Win32Items *it = win_items_get(w);
    if (!it || index < -1 || index >= it->count) return 0;
    it->sel = index;
    win_ui_touch();
    if (strcasecmp(w->cls, "SysTabControl32") == 0) win_ui_notify_tab_change(w);
    else win_queue_command_notify(w, 1u); /* CBN_SELCHANGE */
    return 1;
}

int tmnf_win32_ui_set_text(uint32_t hwnd, const char *text) {
    Win32Window *w = win_window_find(hwnd);
    if (!w || !w->used || !w->enabled) return 0;
    snprintf(w->text, sizeof(w->text), "%s", text ? text : "");
    win_ui_touch();
    return 1;
}

int tmnf_win32_ui_set_track(uint32_t hwnd, int value) {
    Win32Window *w = win_window_find(hwnd);
    if (!w || !w->used || !w->enabled) return 0;
    if (value < w->track_min) value = w->track_min;
    if (value > w->track_max) value = w->track_max;
    w->track_pos = value;
    win_ui_touch();
    return 1;
}

size_t tmnf_win32_ui_image(uint32_t hwnd, uint8_t *out, size_t cap,
                           uint32_t *out_w, uint32_t *out_h) {
    Win32Window *w = win_window_find(hwnd);
    if (!w || !w->used) return 0;
    Win32Bitmap *b = win_bitmap_find(w->image_bmp);
    if (!b) return 0;
    return win_bitmap_rgba(b, out, cap, out_w, out_h);
}

static int win_create_dialog_indirect_w(CpuState *c) {
    uint32_t tmpl = arg(c, 1), parent = arg(c, 2), proc = arg(c, 3), lparam = arg(c, 4);
    return win_ret(c, 5u, win_create_dialog_from_template(tmpl, parent, proc, lparam, 1));
}
static int win_create_dialog_indirect_a(CpuState *c) {
    uint32_t tmpl = arg(c, 1), parent = arg(c, 2), proc = arg(c, 3), lparam = arg(c, 4);
    return win_ret(c, 5u, win_create_dialog_from_template(tmpl, parent, proc, lparam, 0));
}
static int win_create_dialog_param_w(CpuState *c) {
    uint32_t name = arg(c, 1);
    uint32_t entry = win_find_resource_common(5u, name, 1, 0u, 0);
    if (!entry) return win_ret(c, 5u, 0u);
    uint32_t base = g_image_base ? g_image_base : 0x00400000u;
    uint32_t tmpl = base + gr32(entry);
    return win_ret(c, 5u, win_create_dialog_from_template(tmpl, arg(c, 2), arg(c, 3), arg(c, 4), 1));
}
static int win_get_dlg_item(CpuState *c) {
    Win32Window *w = win_find_dlg_item(arg(c, 0), arg(c, 1));
    return win_ret(c, 2u, w ? w->hwnd : 0u);
}
static uint32_t win_dlg_item_message_common(uint32_t dlg, uint32_t id, uint32_t msg,
                                            uint32_t wp, uint32_t lp, int wide) {
    Win32Window *w = win_find_dlg_item(dlg, id);
    if (!w) return 0u;
    if (!wide && (msg == 0x000Cu || msg == 0x000Du || msg == 0x0143u || msg == 0x0180u)) {
        if (msg == 0x000Cu) {
            char t[512];
            guest_cstr(lp, t, sizeof(t));
            snprintf(w->text, sizeof(w->text), "%s", t);
            win_ui_touch();
            return 1u;
        }
        if (msg == 0x0143u) {
            char t[WIN32_ITEM_LEN];
            if (!lp) return 0xFFFFFFFFu;
            guest_cstr(lp, t, sizeof(t));
            return win_items_add(w, t, -1);
        }
        if (msg == 0x000Du) {
            size_t n = strlen(w->text);
            if (lp && wp > 0u) {
                size_t k = 0u;
                for (; k + 1u < wp && w->text[k]; k++) gw8(lp + (uint32_t)k, (uint8_t)w->text[k]);
                gw8(lp + (uint32_t)k, 0u);
                return (uint32_t)k;
            }
            return (uint32_t)n;
        }
    }
    return win_control_message(w, msg, wp, lp);
}
static int win_send_dlg_item_message_w(CpuState *c) {
    return win_ret(c, 5u, win_dlg_item_message_common(arg(c, 0), arg(c, 1), arg(c, 2),
                                                      arg(c, 3), arg(c, 4), 1));
}
static int win_send_dlg_item_message_a(CpuState *c) {
    return win_ret(c, 5u, win_dlg_item_message_common(arg(c, 0), arg(c, 1), arg(c, 2),
                                                      arg(c, 3), arg(c, 4), 0));
}
static int win_get_dlg_item_text_w(CpuState *c) {
    Win32Window *w = win_find_dlg_item(arg(c, 0), arg(c, 1));
    if (!w) return win_ret(c, 4u, 0u);
    guest_write_wstr(arg(c, 2), w->text, arg(c, 3));
    return win_ret(c, 4u, (uint32_t)strlen(w->text));
}
static int win_get_dlg_item_text_a(CpuState *c) {
    Win32Window *w = win_find_dlg_item(arg(c, 0), arg(c, 1));
    if (!w) return win_ret(c, 4u, 0u);
    guest_write_cstr(arg(c, 2), w->text, arg(c, 3));
    return win_ret(c, 4u, (uint32_t)strlen(w->text));
}
static int win_set_dlg_item_text_w(CpuState *c) {
    Win32Window *w = win_find_dlg_item(arg(c, 0), arg(c, 1));
    if (w && arg(c, 2)) { char t[512]; guest_wstr(arg(c, 2), t, sizeof(t)); snprintf(w->text, sizeof(w->text), "%s", t); win_ui_touch(); }
    return win_ret(c, 3u, 1u);
}
static int win_set_dlg_item_text_a(CpuState *c) {
    Win32Window *w = win_find_dlg_item(arg(c, 0), arg(c, 1));
    if (w && arg(c, 2)) { char t[512]; guest_cstr(arg(c, 2), t, sizeof(t)); snprintf(w->text, sizeof(w->text), "%s", t); win_ui_touch(); }
    return win_ret(c, 3u, 1u);
}
static int win_check_dlg_button(CpuState *c) {
    Win32Window *w = win_find_dlg_item(arg(c, 0), arg(c, 1));
    if (w) w->checked = (uint8_t)(arg(c, 2) & 3u);
    win_ui_touch();
    return win_ret(c, 3u, 1u);
}
static int win_is_dlg_button_checked(CpuState *c) {
    Win32Window *w = win_find_dlg_item(arg(c, 0), arg(c, 1));
    return win_ret(c, 2u, w ? (w->checked ? 1u : 0u) : 0u);
}
static int win_get_dlg_item_int(CpuState *c) {
    (void)arg(c, 0); (void)arg(c, 1);
    if (arg(c, 3)) gw32(arg(c, 3), 0u);
    return win_ret(c, 4u, 0u);
}
static int win_set_dlg_item_int(CpuState *c) { return win_ret(c, 4u, 1u); }

static int win_get_class_name_w(CpuState *c) {
    char cls[64] = "";
    Win32Window *w = win_window_find(arg(c, 0));
    if (w) snprintf(cls, sizeof(cls), "%s", w->cls);
    else if (arg(c, 0) == g_main_hwnd) snprintf(cls, sizeof(cls), "TMNF");
    guest_write_wstr(arg(c, 1), cls, arg(c, 2));
    return win_ret(c, 3u, (uint32_t)strlen(cls));
}
static int win_get_class_name_a(CpuState *c) {
    char cls[64] = "";
    Win32Window *w = win_window_find(arg(c, 0));
    if (w) snprintf(cls, sizeof(cls), "%s", w->cls);
    guest_write_cstr(arg(c, 1), cls, arg(c, 2));
    return win_ret(c, 3u, (uint32_t)strlen(cls));
}
static int win_get_window_text_length_w(CpuState *c) {
    char t[512];
    win_window_get_text(arg(c, 0), t, sizeof(t));
    return win_ret(c, 1u, (uint32_t)strlen(t));
}
static int win_get_dlg_ctrl_id(CpuState *c) {
    Win32Window *w = win_window_find(arg(c, 0));
    return win_ret(c, 1u, w ? w->dlg_id : 0u);
}
static int win_get_parent(CpuState *c) {
    Win32Window *w = win_window_find(arg(c, 0));
    return win_ret(c, 1u, w ? w->parent : 0u);
}
static int win_set_active_window(CpuState *c) {
    uint32_t old = g_active_hwnd;
    g_active_hwnd = arg(c, 0);
    return win_ret(c, 1u, old);
}
static int win_get_active_window(CpuState *c) {
    (void)c;
    return win_ret_noargs(c, g_active_hwnd);
}
static int win_set_focus(CpuState *c) {
    uint32_t old = g_focus_hwnd;
    g_focus_hwnd = arg(c, 0);
    return win_ret(c, 1u, old);
}
static int win_get_focus(CpuState *c) {
    (void)c;
    return win_ret_noargs(c, g_focus_hwnd);
}
static int win_enable_window(CpuState *c) {
    Win32Window *w = win_window_find(arg(c, 0));
    int old = w ? w->enabled : 1;
    if (w) w->enabled = arg(c, 1) ? 1 : 0;
    win_ui_touch();
    return win_ret(c, 2u, old ? 1u : 0u);
}
static int win_is_window_enabled(CpuState *c) {
    Win32Window *w = win_window_find(arg(c, 0));
    return win_ret(c, 1u, (!w || w->enabled) ? 1u : 0u);
}
static int win_is_window_visible(CpuState *c) {
    Win32Window *w = win_window_find(arg(c, 0));
    return win_ret(c, 1u, (!w || w->visible) ? 1u : 0u);
}
static int win_show_window(CpuState *c) {
    uint32_t hwnd = arg(c, 0);
    Win32Window *w = win_window_find(hwnd);
    int old = w ? w->visible : 1;
    if (w) {
        w->visible = (arg(c, 1) != 0u) ? 1 : 0;
        /* 0.16.71: top-level dialogs activate when shown; MFC's modal dialog
         * owner lookup (GetSafeOwner/GetActiveWindow) needs this to give a
         * configure/advanced dialog the right parent. */
        if ((w->style & 0x40000000u) == 0u) {
            if (w->visible) g_active_hwnd = hwnd;
            else win_update_active_after_hide(hwnd);
        }
    }
    win_ui_touch();
    return win_ret(c, 2u, old ? 1u : 0u);
}
static void win_update_active_after_hide(uint32_t hidden) {
    if (g_active_hwnd != hidden) return;
    uint32_t best = 0;
    for (int i = 0; i < WIN32_MAX_WINDOWS; i++) {
        Win32Window *w = &g_windows[i];
        if (!w->used || w->hwnd == hidden) continue;
        if ((w->style & 0x40000000u) != 0u) continue;
        if (!w->visible) continue;
        if (w->hwnd > best) best = w->hwnd;
    }
    g_active_hwnd = best ? best : g_main_hwnd;
}
static void win_destroy_window_tree(uint32_t hwnd) {
    if (!hwnd) return;
    int changed = 1;
    for (int guard = 0; guard < 8 && changed; guard++) {
        changed = 0;
        for (int i = 0; i < WIN32_MAX_WINDOWS; i++) {
            Win32Window *w = &g_windows[i];
            if (!w->used || w->hwnd == hwnd || w->hwnd == g_main_hwnd) continue;
            uint32_t p = w->parent;
            int under = 0;
            for (int depth = 0; depth < 8 && p; depth++) {
                if (p == hwnd) { under = 1; break; }
                Win32Window *pw = win_window_find(p);
                if (!pw) break;
                p = pw->parent;
            }
            if (under) {
                win_items_release(w);
                w->used = 0;
                changed = 1;
            }
        }
    }
    Win32Window *self = win_window_find(hwnd);
    if (self && self->hwnd != g_main_hwnd) {
        win_items_release(self);
        self->used = 0;
    }
    win_update_active_after_hide(hwnd);
    win_ui_touch();
}
static int win_destroy_window(CpuState *c) {
    win_destroy_window_tree(arg(c, 0));
    return win_ret(c, 1u, 1u);
}
static int win_end_dialog(CpuState *c) {
    uint32_t hwnd = arg(c, 0);
    Win32Window *w = win_window_find(hwnd);
    if (w) w->visible = 0;
    win_update_active_after_hide(hwnd);
    win_ui_touch();
    return win_ret(c, 2u, 1u);
}
static int win_set_window_pos(CpuState *c) {
    uint32_t hwnd = arg(c, 0);
    uint32_t flags = arg(c, 6);
    Win32Window *w = win_window_find(hwnd);
    if (w) {
        if (!(flags & 0x0001u)) { w->w = (int32_t)arg(c, 4); w->h = (int32_t)arg(c, 5); }
        if (!(flags & 0x0002u)) { w->x = (int32_t)arg(c, 2); w->y = (int32_t)arg(c, 3); }
        /* 0.16.71: MFC shows a property page by moving it with SWP_SHOWWINDOW. */
        if (flags & 0x0040u) {
            w->visible = 1;
            if ((w->style & 0x40000000u) == 0u) g_active_hwnd = hwnd;
        }
        if (flags & 0x0080u) {
            w->visible = 0;
            win_update_active_after_hide(hwnd);
        }
        win_ui_touch();
    }
    return win_ret(c, 7u, 1u);
}
static int win_map_window_points(CpuState *c) {
    uint32_t pts = arg(c, 2), count = arg(c, 3);
    if (pts && count && gw_valid(pts, count * 8u)) {
        uint32_t n = count == 1u ? 2u : 4u;
        for (uint32_t i = 0u; i < n; i++) gw32(pts + i * 4u, gr32(pts + i * 4u));
    }
    return win_ret(c, 4u, 0u);
}
static int win_window_from_point(CpuState *c) {
    (void)arg(c, 0); (void)arg(c, 1);
    return win_ret(c, 2u, g_active_hwnd ? g_active_hwnd : g_main_hwnd);
}
static int win_call_window_proc_w(CpuState *c) {
    uint32_t proc = arg(c, 0);
    if (!proc) return win_ret(c, 5u, 0u);
    uint32_t a[4] = { arg(c, 1), arg(c, 2), arg(c, 3), arg(c, 4) };
    return win_ret(c, 5u, tmnf_core_call_guest(proc, a, 4));
}
static int win_post_message_w(CpuState *c) {
    win_queue_message_to(arg(c, 0), arg(c, 1), arg(c, 2), arg(c, 3));
    return win_ret(c, 4u, 1u);
}
static int win_post_message_a(CpuState *c) { return win_post_message_w(c); }
static int win_set_windows_hook_ex(CpuState *c) {
    uint32_t id = arg(c, 0), proc = arg(c, 1), tid = arg(c, 3);
    if (!proc) return win_ret(c, 4u, 0u);
    for (int i = 0; i < WIN32_MAX_HOOKS; i++) {
        if (g_hooks[i].used) continue;
        g_hooks[i].used = 1;
        g_hooks[i].id = (int)id;
        g_hooks[i].proc = proc;
        g_hooks[i].thread_id = tid;
        g_hooks[i].handle = g_next_hook_handle;
        g_next_hook_handle += 4u;
        log_append("USER32 SetWindowsHookEx(id=%u, proc=0x%08X) -> 0x%08X\n",
                   id, proc, g_hooks[i].handle);
        return win_ret(c, 4u, g_hooks[i].handle);
    }
    return win_ret(c, 4u, 0u);
}
static int win_unhook_windows_hook(CpuState *c) {
    uint32_t h = arg(c, 0);
    for (int i = 0; i < WIN32_MAX_HOOKS; i++) {
        if (g_hooks[i].used && g_hooks[i].handle == h) g_hooks[i].used = 0;
    }
    return win_ret(c, 1u, 1u);
}
static int win_call_next_hook(CpuState *c) {
    (void)arg(c, 0); (void)arg(c, 1); (void)arg(c, 2); (void)arg(c, 3);
    return win_ret(c, 4u, 0u);
}
/* Builds the CBT_CREATEWND/CREATESTRUCT pair in guest memory and calls every
 * WH_CBT hook with HCBT_CREATEWND (3), as Windows does after creating a
 * window. MFC reads the class, title and parent here and attaches the HWND. */
static void win_cbt_hook_window_created(uint32_t hwnd, uint32_t parent, const char *cls,
                                        const char *title, uint32_t style, uint32_t exstyle,
                                        int x, int y, int w, int h) {
    int any = 0;
    for (int i = 0; i < WIN32_MAX_HOOKS; i++)
        if (g_hooks[i].used && g_hooks[i].id == 5) any = 1;
    if (!any || !g_tmnf_guest_base) return;
    uint32_t mem = heap_alloc_size(0x500u, 1);
    if (!mem) return;
    uint32_t cs = mem, cbt = mem + 0x40u, wcls = mem + 0x80u, wtitle = mem + 0x280u;
    guest_write_wstr(wcls, cls ? cls : "", 128u);
    guest_write_wstr(wtitle, title ? title : "", 128u);
    gw32(cs + 0u, 0u);
    gw32(cs + 4u, g_image_base);
    gw32(cs + 8u, 0u);
    gw32(cs + 12u, parent);
    gw32(cs + 16u, (uint32_t)h);
    gw32(cs + 20u, (uint32_t)w);
    gw32(cs + 24u, (uint32_t)y);
    gw32(cs + 28u, (uint32_t)x);
    gw32(cs + 32u, style);
    gw32(cs + 36u, wtitle);
    gw32(cs + 40u, wcls);
    gw32(cs + 44u, exstyle);
    gw32(cbt + 0u, cs);
    gw32(cbt + 4u, 0u);
    for (int i = 0; i < WIN32_MAX_HOOKS; i++) {
        if (!g_hooks[i].used || g_hooks[i].id != 5) continue;
        uint32_t a[3] = { 3u, hwnd, cbt };
        uint32_t r = tmnf_core_call_guest(g_hooks[i].proc, a, 3);
        log_append("USER32 CBT hook proc=0x%08X hwnd=0x%08X -> 0x%08X\n",
                   g_hooks[i].proc, hwnd, r);
    }
    heap_free_block(mem);
}
static int win_is_dialog_message_w(CpuState *c) {
    (void)arg(c, 0); (void)arg(c, 1);
    return win_ret(c, 2u, 0u);
}
static int win_get_next_dlg_tab_item(CpuState *c) {
    (void)arg(c, 0); (void)arg(c, 1); (void)arg(c, 2);
    return win_ret(c, 3u, 0u);
}
static int win_unregister_class_a(CpuState *c) {
    (void)arg(c, 0); (void)arg(c, 1);
    return win_ret(c, 2u, 1u);
}
static int win_get_menu_state(CpuState *c) {
    (void)arg(c, 0); (void)arg(c, 1); (void)arg(c, 2);
    return win_ret(c, 3u, 0u);
}
static int win_get_menu_item_id(CpuState *c) {
    (void)arg(c, 0); (void)arg(c, 1);
    return win_ret(c, 2u, 0xFFFFFFFFu);
}
static int win_get_menu_check_mark_dimensions(CpuState *c) {
    return win_ret_noargs(c, 0x000F000Fu);
}
static int win_set_menu_item_bitmaps(CpuState *c) {
    (void)arg(c, 0); (void)arg(c, 1); (void)arg(c, 2); (void)arg(c, 3); (void)arg(c, 4);
    return win_ret(c, 5u, 1u);
}
static int win_gray_string_w(CpuState *c) {
    (void)arg(c, 0); (void)arg(c, 1); (void)arg(c, 2); (void)arg(c, 3); (void)arg(c, 4);
    (void)arg(c, 5); (void)arg(c, 6); (void)arg(c, 7); (void)arg(c, 8);
    return win_ret(c, 9u, 1u);
}
static int win_tabbed_text_out_w(CpuState *c) {
    (void)arg(c, 0); (void)arg(c, 1); (void)arg(c, 2); (void)arg(c, 3); (void)arg(c, 4);
    (void)arg(c, 5); (void)arg(c, 6); (void)arg(c, 7);
    return win_ret(c, 8u, 0u);
}
static int win_win_help_w(CpuState *c) {
    (void)arg(c, 0); (void)arg(c, 1); (void)arg(c, 2); (void)arg(c, 3);
    return win_ret(c, 4u, 1u);
}

/* ---- missing GDI32 / KERNEL32 / SHLWAPI / WINSPOOL entries ---- */
static int win_gdi_scale_window_ext_ex(CpuState *c) {
    (void)arg(c, 1); (void)arg(c, 2); (void)arg(c, 3); (void)arg(c, 4);
    if (arg(c, 5)) { gw32(arg(c, 5), 1u); gw32(arg(c, 5) + 4u, 1u); }
    return win_ret(c, 6u, 1u);
}
static int win_gdi_scale_viewport_ext_ex(CpuState *c) {
    (void)arg(c, 1); (void)arg(c, 2); (void)arg(c, 3); (void)arg(c, 4);
    if (arg(c, 5)) { gw32(arg(c, 5), 1u); gw32(arg(c, 5) + 4u, 1u); }
    return win_ret(c, 6u, 1u);
}
static int win_gdi_offset_viewport_org_ex(CpuState *c) {
    if (arg(c, 3)) { gw32(arg(c, 3), 0u); gw32(arg(c, 3) + 4u, 0u); }
    if (arg(c, 2)) { (void)arg(c, 2); }
    (void)arg(c, 0); (void)arg(c, 1);
    return win_ret(c, 4u, 1u);
}
static int win_gdi_rect_visible(CpuState *c) {
    (void)arg(c, 0); (void)arg(c, 1);
    return win_ret(c, 2u, 1u);
}
static int win_gdi_pt_visible(CpuState *c) {
    (void)arg(c, 0); (void)arg(c, 1); (void)arg(c, 2);
    return win_ret(c, 3u, 1u);
}
static int win_convert_default_locale(CpuState *c) {
    return win_ret(c, 1u, arg(c, 0));
}
static int win_enum_resource_languages_w(CpuState *c) {
    (void)arg(c, 0); (void)arg(c, 1); (void)arg(c, 2); (void)arg(c, 3); (void)arg(c, 4);
    return win_ret(c, 5u, 1u);
}
static int win_global_add_atom_w(CpuState *c) {
    char s[128];
    guest_wstr(arg(c, 0), s, sizeof(s));
    if (!s[0]) return win_ret(c, 1u, 0u);
    for (int i = 0; i < WIN32_MAX_ATOMS; i++) {
        if (g_atoms[i][0] && strcasecmp(g_atoms[i], s) == 0)
            return win_ret(c, 1u, 0xC001u + (uint32_t)i);
    }
    for (int i = 0; i < WIN32_MAX_ATOMS; i++) {
        if (!g_atoms[i][0]) {
            snprintf(g_atoms[i], sizeof(g_atoms[i]), "%s", s);
            return win_ret(c, 1u, 0xC001u + (uint32_t)i);
        }
    }
    return win_ret(c, 1u, 0u);
}
static int win_global_find_atom_w(CpuState *c) {
    char s[128];
    guest_wstr(arg(c, 0), s, sizeof(s));
    for (int i = 0; i < WIN32_MAX_ATOMS; i++) {
        if (g_atoms[i][0] && strcasecmp(g_atoms[i], s) == 0)
            return win_ret(c, 1u, 0xC001u + (uint32_t)i);
    }
    return win_ret(c, 1u, 0u);
}
static int win_global_delete_atom(CpuState *c) {
    uint32_t a = arg(c, 0);
    if (a >= 0xC001u && a < 0xC001u + WIN32_MAX_ATOMS)
        g_atoms[a - 0xC001u][0] = '\0';
    return win_ret(c, 1u, 0u);
}
static uint32_t win_register_window_message_id(const char *s) {
    if (!s[0]) return 0u;
    for (int i = 0; i < WIN32_MAX_REGWIN_MSGS; i++) {
        if (g_regwin_msgs[i][0] && strcasecmp(g_regwin_msgs[i], s) == 0)
            return 0xD000u + (uint32_t)i;
    }
    for (int i = 0; i < WIN32_MAX_REGWIN_MSGS; i++) {
        if (!g_regwin_msgs[i][0]) {
            snprintf(g_regwin_msgs[i], sizeof(g_regwin_msgs[i]), "%s", s);
            return 0xD000u + (uint32_t)i;
        }
    }
    return 0u;
}
static int win_register_window_message_w(CpuState *c) {
    char s[128];
    guest_wstr(arg(c, 0), s, sizeof(s));
    return win_ret(c, 1u, win_register_window_message_id(s));
}
static int win_register_window_message_a(CpuState *c) {
    char s[128];
    guest_cstr(arg(c, 0), s, sizeof(s));
    return win_ret(c, 1u, win_register_window_message_id(s));
}
static int win_get_sys_color(CpuState *c) {
    static const uint32_t kColors[25] = {
        0x00C8C8C8u, 0x00000000u, 0x00D77800u, 0x00C8C8C8u, 0x00F0F0F0u,
        0x00FFFFFFu, 0x00646464u, 0x00000000u, 0x00000000u, 0x00FFFFFFu,
        0x00C8C8C8u, 0x00F0F0F0u, 0x00808080u, 0x00D77800u, 0x00FFFFFFu,
        0x00F0F0F0u, 0x00A0A0A0u, 0x006D6D6Du, 0x00000000u, 0x00D0D0D0u,
        0x00FFFFFFu, 0x00696969u, 0x00E3E3E3u, 0x00000000u, 0x00E1FFFFu,
    };
    uint32_t idx = arg(c, 0);
    return win_ret(c, 1u, idx < 25u ? kColors[idx] : 0u);
}
static int win_get_sys_color_brush(CpuState *c) {
    uint32_t idx = arg(c, 0);
    return win_ret(c, 1u, 0x00400030u + (idx < 32u ? idx : 0u));
}
static int win_path_find_filename_w(CpuState *c) {
    uint32_t p = arg(c, 0), base = p, cur = p;
    if (!p) return win_ret(c, 1u, 0u);
    for (uint32_t i = 0u; i < 4096u; i++) {
        uint16_t ch = gr16(cur);
        if (!ch) break;
        if (ch == '\\' || ch == '/' || ch == ':') base = cur + 2u;
        cur += 2u;
    }
    return win_ret(c, 1u, base);
}
static int win_path_find_extension_w(CpuState *c) {
    uint32_t p = arg(c, 0), dot = 0u, cur = p;
    if (!p) return win_ret(c, 1u, 0u);
    for (uint32_t i = 0u; i < 4096u; i++) {
        uint16_t ch = gr16(cur);
        if (!ch) break;
        if (ch == '\\' || ch == '/' || ch == ':') dot = 0u;
        else if (ch == '.') dot = cur;
        cur += 2u;
    }
    return win_ret(c, 1u, dot ? dot : cur);
}
static int win_open_printer_w(CpuState *c) {
    if (arg(c, 2)) gw32(arg(c, 2), 0x00410001u);
    return win_ret(c, 3u, 1u);
}
static int win_close_printer(CpuState *c) { (void)arg(c, 0); return win_ret(c, 1u, 1u); }
static int win_document_properties_w(CpuState *c) {
    (void)arg(c, 0); (void)arg(c, 1); (void)arg(c, 2); (void)arg(c, 3); (void)arg(c, 4); (void)arg(c, 5);
    return win_ret(c, 6u, 0u);
}
static int win_format_message_w(CpuState *c) {
    uint32_t flags = arg(c, 0), source = arg(c, 1), msgid = arg(c, 2);
    uint32_t buf = arg(c, 4), size = arg(c, 5);
    char text[512];
    text[0] = '\0';
    if (flags & 0x00000400u) { /* FORMAT_MESSAGE_FROM_STRING */
        if (source) guest_wstr(source, text, sizeof(text));
    } else {
        const char *s = "Unknown error";
        switch (msgid) {
            case 2u: s = "The system cannot find the file specified."; break;
            case 3u: s = "The system cannot find the path specified."; break;
            case 5u: s = "Access is denied."; break;
            case 8u: s = "Not enough memory resources are available."; break;
            case 87u: s = "The parameter is incorrect."; break;
            case 1400u: s = "Invalid window handle."; break;
            default: break;
        }
        if (strcmp(s, "Unknown error") == 0) snprintf(text, sizeof(text), "Error %u", msgid);
        else snprintf(text, sizeof(text), "%s", s);
    }
    uint32_t n = (uint32_t)strlen(text);
    if (flags & 0x00000100u) { /* FORMAT_MESSAGE_ALLOCATE_BUFFER */
        uint32_t sp = heap_alloc_size((n + 1u) * 2u, 1);
        if (sp) {
            for (uint32_t i = 0u; i <= n; i++) gw16(sp + i * 2u, (uint16_t)(unsigned char)text[i]);
        }
        if (buf && gw_valid(buf, 4u)) gw32(buf, sp);
        return win_ret(c, 7u, n);
    }
    if (buf && size > 0u) {
        uint32_t k = n < size - 1u ? n : size - 1u;
        for (uint32_t i = 0u; i < k; i++) gw16(buf + i * 2u, (uint16_t)(unsigned char)text[i]);
        gw16(buf + k * 2u, 0u);
        return win_ret(c, 7u, k);
    }
    return win_ret(c, 7u, 0u);
}

/* ---- ShellExecute: stage .exe launches for the app frame loop ---- */
static void win_shell_stage_launch(const char *file, const char *params) {
    if (!file || !*file) return;
    char path[1024];
    snprintf(path, sizeof(path), "%s", file);
    size_t n = strlen(path);
    while (n > 0u && (path[n - 1u] == '"' || path[n - 1u] == ' ')) path[--n] = '\0';
    if (*path == '"') memmove(path, path + 1, strlen(path));
    if (strncasecmp(path, "http://", 7u) == 0 || strncasecmp(path, "https://", 8u) == 0 ||
        strncasecmp(path, "mailto:", 7u) == 0) {
        log_append("shell open URL (not opened in the app): %s\n", path);
        return;
    }
    const char *ext = strrchr(path, '.');
    if (!ext || strcasecmp(ext, ".exe") != 0) {
        log_append("shell open file: %s\n", path);
        return;
    }
    if (params && *params && (strstr(params, "/bench") || strstr(params, "-bench"))) {
        /* The launcher probes the GPU by running the game with /bench before
         * showing its dialog. Letting the app switch to a benchmark run here
         * would hide the launcher; report success and continue to the dialog. */
        log_append("shell launch benchmark skipped: %s %s\n", path, params);
        return;
    }
    char host[1400];
    if (!fs_resolve_host(path, host, sizeof(host), NULL, 0, 0)) {
        log_append("shell launch cannot resolve %s\n", path);
        return;
    }
    struct stat st;
    if (stat(host, &st) != 0 || S_ISDIR(st.st_mode)) {
        log_append("shell launch target missing: %s (%s)\n", path, host);
        return;
    }
    snprintf(g_launch_exe, sizeof(g_launch_exe), "%s", host);
    snprintf(g_launch_args, sizeof(g_launch_args), "%s", params ? params : "");
    g_launch_pending = 1;
    log_append("shell launch queued: %s%s%s\n", path, (params && *params) ? " " : "", params ? params : "");
}
static int win_shell_execute_ex_w(CpuState *c) {
    uint32_t info = arg(c, 0);
    if (!info || !gw_valid(info, 60u)) return win_ret(c, 1u, 0u);
    char file[1024] = "", params[1024] = "", dir[1024] = "";
    uint32_t lf = gr32(info + 16u), lp = gr32(info + 20u), ld = gr32(info + 24u);
    if (lf) guest_wstr(lf, file, sizeof(file));
    if (lp) guest_wstr(lp, params, sizeof(params));
    if (ld) guest_wstr(ld, dir, sizeof(dir));
    win_shell_stage_launch(file, params);
    if (gr32(info + 4u) & 0x00000040u) gw32(info + 56u, 0x00040001u); /* SEE_MASK_NOCLOSEPROCESS */
    gw32(info + 32u, 42u);
    return win_ret(c, 1u, 1u);
}
static int win_shell_execute_w(CpuState *c) {
    char file[1024] = "", params[1024] = "";
    if (arg(c, 2)) guest_wstr(arg(c, 2), file, sizeof(file));
    if (arg(c, 3)) guest_wstr(arg(c, 3), params, sizeof(params));
    win_shell_stage_launch(file, params);
    return win_ret(c, 6u, 42u);
}
static int win_shell_execute_a(CpuState *c) {
    char file[1024] = "", params[1024] = "";
    if (arg(c, 2)) guest_cstr(arg(c, 2), file, sizeof(file));
    if (arg(c, 3)) guest_cstr(arg(c, 3), params, sizeof(params));
    win_shell_stage_launch(file, params);
    return win_ret(c, 6u, 42u);
}

/* ---- registry: small in-memory store for launcher settings ---- */
static const char *win_reg_root_name(uint32_t h) {
    switch (h) {
        case 0x80000000u: return "HKCR";
        case 0x80000001u: return "HKCU";
        case 0x80000002u: return "HKLM";
        case 0x80000003u: return "HKU";
        default: return NULL;
    }
}
static int win_reg_key_index(uint32_t h) {
    if (h < 0x00070001u) return -1;
    uint32_t idx = h - 0x00070001u;
    if (idx < WIN32_MAX_REG_KEYS && g_reg_keys[idx].used) return (int)idx;
    return -1;
}
static int win_reg_key_path(uint32_t h, char *out, size_t cap) {
    if (!out || cap == 0u) return 0;
    const char *root = win_reg_root_name(h);
    if (root) { snprintf(out, cap, "%s", root); return 1; }
    int idx = win_reg_key_index(h);
    if (idx >= 0) { snprintf(out, cap, "%s", g_reg_keys[idx].path); return 1; }
    return 0;
}
static int win_reg_find_key(const char *path) {
    for (int i = 0; i < WIN32_MAX_REG_KEYS; i++) {
        if (g_reg_keys[i].used && strcasecmp(g_reg_keys[i].path, path) == 0) return i;
    }
    return -1;
}
static int win_reg_open_or_create(uint32_t parent, const char *sub, int create, uint32_t *out) {
    char ppath[256], path[256];
    if (!win_reg_key_path(parent, ppath, sizeof(ppath))) return 6; /* ERROR_INVALID_HANDLE */
    if (!sub) sub = "";
    while (*sub == '\\') sub++;
    if (*sub) {
        if (snprintf(path, sizeof(path), "%s\\%s", ppath, sub) >= (int)sizeof(path)) return 5;
    } else {
        snprintf(path, sizeof(path), "%s", ppath);
    }
    int idx = win_reg_find_key(path);
    if (idx < 0) {
        if (!create) {
            if (win_reg_root_name(parent) == NULL) return 2;
            /* Opening a key under HKCU creates an empty key on first use so
             * the launcher's settings reads find a stable handle. */
            if (parent != 0x80000001u) return 2;
        }
        for (int i = 0; i < WIN32_MAX_REG_KEYS; i++) {
            if (!g_reg_keys[i].used) {
                g_reg_keys[i].used = 1;
                snprintf(g_reg_keys[i].path, sizeof(g_reg_keys[i].path), "%s", path);
                idx = i;
                break;
            }
        }
        if (idx < 0) return 8;
    }
    if (out) *out = 0x00070001u + (uint32_t)idx;
    return 0;
}
static Win32RegValue *win_reg_find_value(int key, const char *name, int create) {
    if (!name) name = "";
    for (int i = 0; i < WIN32_MAX_REG_VALUES; i++) {
        if (g_reg_values[i].used && g_reg_values[i].key == key &&
            strcasecmp(g_reg_values[i].name, name) == 0)
            return &g_reg_values[i];
    }
    if (!create) return NULL;
    for (int i = 0; i < WIN32_MAX_REG_VALUES; i++) {
        if (!g_reg_values[i].used) {
            memset(&g_reg_values[i], 0, sizeof(g_reg_values[i]));
            g_reg_values[i].used = 1;
            g_reg_values[i].key = key;
            snprintf(g_reg_values[i].name, sizeof(g_reg_values[i].name), "%s", name);
            return &g_reg_values[i];
        }
    }
    return NULL;
}
static int win_reg_read_str(uint32_t p, int wide, char *out, size_t cap) {
    if (!p) { out[0] = '\0'; return 0; }
    if (wide) guest_wstr(p, out, cap);
    else guest_cstr(p, out, cap);
    return 1;
}
static int win_reg_open_key_ex_common(CpuState *c, int wide, int create) {
    uint32_t parent = arg(c, 0);
    char sub[256];
    win_reg_read_str(arg(c, 1), wide, sub, sizeof(sub));
    uint32_t handle = 0u;
    int err = win_reg_open_or_create(parent, sub, create, &handle);
    if (create) {
        if (arg(c, 7)) gw32(arg(c, 7), handle);
        if (arg(c, 8)) gw32(arg(c, 8), 1u);
        return win_ret(c, 9u, (uint32_t)err);
    }
    if (err == 0 && arg(c, 4)) gw32(arg(c, 4), handle);
    return win_ret(c, 5u, (uint32_t)err);
}
static int win_reg_open_key_ex_w(CpuState *c) { return win_reg_open_key_ex_common(c, 1, 0); }
static int win_reg_open_key_ex_a(CpuState *c) { return win_reg_open_key_ex_common(c, 0, 0); }
static int win_reg_create_key_ex_w(CpuState *c) { return win_reg_open_key_ex_common(c, 1, 1); }
static int win_reg_create_key_ex_a(CpuState *c) { return win_reg_open_key_ex_common(c, 0, 1); }
static int win_reg_open_key_common(CpuState *c, int wide, int create) {
    uint32_t parent = arg(c, 0);
    char sub[256];
    win_reg_read_str(arg(c, 1), wide, sub, sizeof(sub));
    uint32_t handle = 0u;
    int err = win_reg_open_or_create(parent, sub, create, &handle);
    if (err == 0 && arg(c, 2)) gw32(arg(c, 2), handle);
    return win_ret(c, 3u, (uint32_t)err);
}
static int win_reg_open_key_w(CpuState *c) { return win_reg_open_key_common(c, 1, 0); }
static int win_reg_open_key_a(CpuState *c) { return win_reg_open_key_common(c, 0, 0); }
static int win_reg_create_key_w(CpuState *c) { return win_reg_open_key_common(c, 1, 1); }
static int win_reg_create_key_a(CpuState *c) { return win_reg_open_key_common(c, 0, 1); }
static int win_reg_query_ex_common(CpuState *c, int wide) {
    uint32_t keyh = arg(c, 0);
    int key = win_reg_key_index(keyh);
    if (key < 0) return win_ret(c, 6u, 6u);
    char name[128];
    win_reg_read_str(arg(c, 1), wide, name, sizeof(name));
    Win32RegValue *v = win_reg_find_value(key, name, 0);
    if (!v) return win_ret(c, 6u, 2u);
    if (arg(c, 3)) gw32(arg(c, 3), v->type);
    uint32_t data = arg(c, 4), sizeptr = arg(c, 5);
    if (!sizeptr) return win_ret(c, 6u, 0u);
    uint32_t cap = gr32(sizeptr);
    if (wide || v->type != 1u) {
        if (!data || cap < v->size) {
            gw32(sizeptr, v->size);
            return win_ret(c, 6u, data ? 234u : 0u);
        }
        if (gw_valid(data, v->size)) memcpy(g_tmnf_guest_base + data, v->data, v->size);
        gw32(sizeptr, v->size);
        return win_ret(c, 6u, 0u);
    }
    char ansi[768];
    size_t n = v->size / 2u;
    if (n >= sizeof(ansi)) n = sizeof(ansi) - 1u;
    for (size_t i = 0u; i < n; i++) {
        uint16_t ch = (uint16_t)v->data[i * 2u] | ((uint16_t)v->data[i * 2u + 1u] << 8);
        ansi[i] = ch < 256u ? (char)ch : '?';
        if (ch == 0u) { n = i; break; }
    }
    ansi[n] = '\0';
    uint32_t need = (uint32_t)n + 1u;
    if (!data || cap < need) {
        gw32(sizeptr, need);
        return win_ret(c, 6u, data ? 234u : 0u);
    }
    if (gw_valid(data, need)) memcpy(g_tmnf_guest_base + data, ansi, need);
    gw32(sizeptr, need);
    return win_ret(c, 6u, 0u);
}
static int win_reg_query_value_ex_w(CpuState *c) { return win_reg_query_ex_common(c, 1); }
static int win_reg_query_value_ex_a(CpuState *c) { return win_reg_query_ex_common(c, 0); }
static int win_reg_set_ex_common(CpuState *c, int wide) {
    int key = win_reg_key_index(arg(c, 0));
    if (key < 0) return win_ret(c, 6u, 6u);
    char name[128];
    win_reg_read_str(arg(c, 1), wide, name, sizeof(name));
    Win32RegValue *v = win_reg_find_value(key, name, 1);
    if (!v) return win_ret(c, 6u, 8u);
    uint32_t type = arg(c, 3), data = arg(c, 4), size = arg(c, 5);
    v->type = type;
    if (type == 1u && !wide) {
        char s[600];
        if (data && gw_valid(data, size)) {
            size_t n = size < sizeof(s) - 1u ? size : sizeof(s) - 1u;
            for (size_t i = 0u; i < n; i++) s[i] = (char)gr8(data + (uint32_t)i);
            s[n] = '\0';
        } else s[0] = '\0';
        size_t len = strlen(s) + 1u;
        if (len * 2u > sizeof(v->data)) len = sizeof(v->data) / 2u;
        for (size_t i = 0u; i < len; i++) {
            v->data[i * 2u] = (uint8_t)(unsigned char)s[i];
            v->data[i * 2u + 1u] = 0u;
        }
        v->size = (uint32_t)(len * 2u);
        return win_ret(c, 6u, 0u);
    }
    uint32_t n = size < sizeof(v->data) ? size : (uint32_t)sizeof(v->data);
    if (data && n && gw_valid(data, n)) memcpy(v->data, g_tmnf_guest_base + data, n);
    else if (n) memset(v->data, 0, n);
    v->size = n;
    return win_ret(c, 6u, 0u);
}
static int win_reg_set_value_ex_w(CpuState *c) { return win_reg_set_ex_common(c, 1); }
static int win_reg_set_value_ex_a(CpuState *c) { return win_reg_set_ex_common(c, 0); }
static int win_reg_query_value_common(CpuState *c, int wide) {
    uint32_t keyh = arg(c, 0);
    char sub[256];
    win_reg_read_str(arg(c, 1), wide, sub, sizeof(sub));
    uint32_t use_key = keyh;
    if (sub[0]) {
        uint32_t subh = 0u;
        if (win_reg_open_or_create(keyh, sub, 0, &subh) != 0) return win_ret(c, 4u, 2u);
        use_key = subh;
    }
    int key = win_reg_key_index(use_key);
    if (key < 0) return win_ret(c, 4u, 2u);
    Win32RegValue *v = win_reg_find_value(key, "", 0);
    if (!v) return win_ret(c, 4u, 2u);
    uint32_t data = arg(c, 2), sizeptr = arg(c, 3);
    if (!data || !sizeptr) return win_ret(c, 4u, 2u);
    uint32_t cap = gr32(sizeptr);
    if (v->type == 1u && !wide) {
        char ansi[768];
        size_t n = v->size / 2u;
        if (n >= sizeof(ansi)) n = sizeof(ansi) - 1u;
        for (size_t i = 0u; i < n; i++) {
            uint16_t ch = (uint16_t)v->data[i * 2u] | ((uint16_t)v->data[i * 2u + 1u] << 8);
            ansi[i] = ch < 256u ? (char)ch : '?';
            if (!ch) { n = i; break; }
        }
        ansi[n] = '\0';
        uint32_t need = (uint32_t)n + 1u;
        if (cap < need) { gw32(sizeptr, need); return win_ret(c, 4u, 234u); }
        if (gw_valid(data, need)) memcpy(g_tmnf_guest_base + data, ansi, need);
        gw32(sizeptr, need);
        return win_ret(c, 4u, 0u);
    }
    if (cap < v->size) { gw32(sizeptr, v->size); return win_ret(c, 4u, 234u); }
    if (gw_valid(data, v->size)) memcpy(g_tmnf_guest_base + data, v->data, v->size);
    gw32(sizeptr, v->size);
    return win_ret(c, 4u, 0u);
}
static int win_reg_query_value_w(CpuState *c) { return win_reg_query_value_common(c, 1); }
static int win_reg_query_value_a(CpuState *c) { return win_reg_query_value_common(c, 0); }
static int win_reg_close_key(CpuState *c) { (void)arg(c, 0); return win_ret(c, 1u, 0u); }
static int win_reg_delete_key_common(CpuState *c, int wide) {
    uint32_t parent = arg(c, 0);
    char sub[256], ppath[256], path[256];
    win_reg_read_str(arg(c, 1), wide, sub, sizeof(sub));
    if (!win_reg_key_path(parent, ppath, sizeof(ppath))) return win_ret(c, 2u, 6u);
    snprintf(path, sizeof(path), "%s\\%s", ppath, sub);
    for (int i = 0; i < WIN32_MAX_REG_KEYS; i++) {
        if (g_reg_keys[i].used && strcasecmp(g_reg_keys[i].path, path) == 0) {
            g_reg_keys[i].used = 0;
            for (int j = 0; j < WIN32_MAX_REG_VALUES; j++)
                if (g_reg_values[j].used && g_reg_values[j].key == i) g_reg_values[j].used = 0;
            return win_ret(c, 2u, 0u);
        }
    }
    return win_ret(c, 2u, 2u);
}
static int win_reg_delete_key_w(CpuState *c) { return win_reg_delete_key_common(c, 1); }
static int win_reg_delete_key_a(CpuState *c) { return win_reg_delete_key_common(c, 0); }

static int win_variant_change_type_stub(CpuState *c) {
    (void)arg(c, 0); (void)arg(c, 1); (void)arg(c, 2); (void)arg(c, 3);
    return win_ret(c, 4u, 0u);
}

#define K_SIMPLE(name, nargs, ret) { "kernel32.dll", name, nargs, ret, NULL }
#define K_FN(name, nargs, fn) { "kernel32.dll", name, nargs, 0u, fn }
#define U_SIMPLE(name, nargs, ret) { "user32.dll", name, nargs, ret, NULL }
#define U_FN(name, nargs, fn) { "user32.dll", name, nargs, 0u, fn }
#define A_SIMPLE(name, nargs, ret) { "advapi32.dll", name, nargs, ret, NULL }
#define A_FN(name, nargs, fn) { "advapi32.dll", name, nargs, 0u, fn }
#define W_SIMPLE(name, nargs, ret) { "winmm.dll", name, nargs, ret, NULL }
#define W_FN(name, nargs, fn) { "winmm.dll", name, nargs, 0u, fn }
#define G_SIMPLE(name, nargs, ret) { "gdi32.dll", name, nargs, ret, NULL }
#define G_FN(name, nargs, fn) { "gdi32.dll", name, nargs, 0u, fn }
#define O_SIMPLE(name, nargs, ret) { "OpenAL32.dll", name, nargs, ret, NULL }
#define O_FN(name, nargs, fn) { "OpenAL32.dll", name, nargs, 0u, fn }
#define R_FN(name, nargs, fn) { "rpcrt4.dll", name, nargs, 0u, fn }
#define WI_SIMPLE(name, nargs, ret) { "wininet.dll", name, nargs, ret, NULL }
#define WI_FN(name, nargs, fn) { "wininet.dll", name, nargs, 0u, fn }
#define N_FN(name, nargs, fn) { "netapi32.dll", name, nargs, 0u, fn }
/* binkw32 exports are stdcall-decorated: the game imports them with and
 * without the leading underscore. */
#define B_FN(name, nargs, fn) \
    { "binkw32.dll", name, nargs, 0u, fn }, \
    { "binkw32.dll", "_" name, nargs, 0u, fn }
/* WS2_32 imports arrive by ordinal (e.g. #115 for WSAStartup) or by name. */
#define WS_SIMPLE(ord, name, nargs, ret) \
    { "ws2_32.dll", "ord_" #ord, nargs, ret, NULL }, \
    { "ws2_32.dll", name, nargs, ret, NULL }
#define WS_FN(ord, name, nargs, fn) \
    { "ws2_32.dll", "ord_" #ord, nargs, 0u, fn }, \
    { "ws2_32.dll", name, nargs, 0u, fn }
#define WS_NAME_FN(name, nargs, fn) { "ws2_32.dll", name, nargs, 0u, fn }
#define WS_NAME_SIMPLE(name, nargs, ret) { "ws2_32.dll", name, nargs, ret, NULL }
/* d3dx9_30.dll (April 2006 SDK) exports are stdcall with undecorated names,
 * so the name cannot carry the arg count. This table holds the exact
 * stdcall arg count for the D3DX exports the game can import. */
#define DX_FN(name, nargs, fn) { "d3dx9_30.dll", name, nargs, 0u, fn }
#define DX_SIMPLE(name, nargs, ret) { "d3dx9_30.dll", name, nargs, ret, NULL }
#define DX9_STUB(name, nargs) { "d3dx9_30.dll", name, nargs }

static const Win32Def g_defs[] = {
    /* Step 7: WebAssembly-port compatibility layer. */
    K_FN("EncodePointer", 1, win_encode_pointer),
    K_FN("DecodePointer", 1, win_decode_pointer),
    K_FN("GetStringTypeW", 4, win_get_string_type_w),
    K_FN("GetStringTypeA", 5, win_get_string_type_a),
    K_FN("LCMapStringW", 6, win_lcmap_string_w),
    K_FN("LCMapStringA", 6, win_lcmap_string_a),
    K_FN("CompareStringW", 6, win_compare_string_w),
    K_FN("CompareStringA", 6, win_compare_string_a),
    K_FN("lstrlenA", 1, win_lstrlen_a),
    K_FN("lstrlenW", 1, win_lstrlen_w),
    K_FN("lstrcmpA", 2, win_lstrcmp_a),
    K_FN("lstrcmpiW", 2, win_lstrcmpi_w),
    K_FN("lstrcpyA", 2, win_lstrcpy_a),
    K_FN("lstrcpyW", 2, win_lstrcpy_w),
    K_FN("lstrcpynW", 3, win_lstrcpyn_w),
    K_FN("lstrcatA", 2, win_lstrcat_a),
    K_FN("lstrcatW", 2, win_lstrcat_w),
    K_FN("GetFileAttributesExW", 3, win_get_file_attributes_ex_w),
    K_FN("GetFileAttributesExA", 3, win_get_file_attributes_ex_a),
    K_FN("FindFirstFileW", 2, win_find_first_file_w),
    K_FN("FindFirstFileA", 2, win_find_first_file_a),
    K_FN("FindNextFileW", 2, win_find_next_file_w),
    K_FN("FindNextFileA", 2, win_find_next_file_a),
    K_FN("FindClose", 1, win_find_close),
    K_FN("RemoveDirectoryW", 1, win_remove_directory_w),
    K_FN("RemoveDirectoryA", 1, win_remove_directory_a),
    K_FN("CreateDirectoryA", 2, win_create_directory_a),
    K_FN("CopyFileW", 3, win_copy_file_w),
    K_FN("MoveFileW", 2, win_move_file_w),
    K_FN("MoveFileExW", 3, win_move_file_ex_w),
    K_FN("GetShortPathNameW", 3, win_get_short_path_name_w),
    K_FN("GetShortPathNameA", 3, win_get_short_path_name_a),
    K_FN("GetLongPathNameW", 3, win_get_long_path_name_w),
    K_FN("GetLongPathNameA", 3, win_get_long_path_name_a),
    K_FN("GetFullPathNameW", 4, win_get_full_path_name_w),
    K_FN("GetFullPathNameA", 4, win_get_full_path_name_a),
    K_FN("GetTempPathW", 2, win_get_temp_path_w),
    K_FN("GetTempPathA", 2, win_get_temp_path_a),
    K_FN("GetTempFileNameW", 4, win_get_temp_file_name_w),
    K_FN("GetPrivateProfileStringA", 6, win_get_private_profile_string_a),
    K_FN("GetVolumeInformationW", 8, win_get_volume_information_w),
    K_FN("GetDiskFreeSpaceExW", 4, win_get_disk_free_space_ex_w),
    K_FN("GetDiskFreeSpaceW", 5, win_get_disk_free_space_w),
    K_FN("CreateFileMappingW", 6, win_create_file_mapping),
    K_FN("CreateFileMappingA", 6, win_create_file_mapping),
    K_FN("MapViewOfFile", 5, win_map_view_of_file),
    K_FN("UnmapViewOfFile", 1, win_unmap_view_of_file),
    K_FN("GetFileSizeEx", 2, win_get_file_size_ex),
    K_FN("SetFilePointerEx", 5, win_set_file_pointer_ex),
    K_FN("GetFileInformationByHandle", 2, win_get_file_information_by_handle),
    K_FN("GetTickCount64", 0, win_get_tick_count64),
    K_FN("GetSystemTimePreciseAsFileTime", 1, win_system_time_as_filetime),
    K_FN("QueryUnbiasedInterruptTime", 1, win_query_unbiased_interrupt_time),
    K_FN("QueryInterruptTime", 1, win_query_unbiased_interrupt_time),
    K_FN("QueryInterruptTimePrecise", 1, win_query_unbiased_interrupt_time),
    K_FN("GetSystemTimes", 3, win_get_system_times),
    K_FN("GetNativeSystemInfo", 1, win_get_native_system_info),
    K_SIMPLE("GetUserDefaultLangID", 0, 0x0409u),
    K_SIMPLE("GetSystemDefaultLCID", 0, 0x0409u),
    K_SIMPLE("GetUserDefaultUILanguage", 0, 0x0409u),
    K_SIMPLE("GetSystemDefaultUILanguage", 0, 0x0409u),
    K_SIMPLE("GetThreadLocale", 0, 0x0409u),
    K_SIMPLE("SetThreadLocale", 1, 1u),
    K_FN("GetModuleHandleExA", 3, win_get_module_handle_ex_a),
    K_FN("GetModuleHandleExW", 3, win_get_module_handle_ex_w),
    K_FN("GetSystemDirectoryA", 2, win_get_system_directory_a),
    K_FN("GetSystemDirectoryW", 2, win_get_system_directory_w),
    K_FN("GetWindowsDirectoryA", 2, win_get_windows_directory_a),
    K_FN("GetWindowsDirectoryW", 2, win_get_windows_directory_w),
    K_FN("GetCurrentDirectoryA", 2, win_get_current_directory_a),
    K_SIMPLE("SetCurrentDirectoryW", 1, 1u),
    K_SIMPLE("SetCurrentDirectoryA", 1, 1u),
    K_FN("IsWow64Process", 2, win_is_wow64_process),
    K_FN("GetProcessAffinityMask", 3, win_get_process_affinity_mask),
    K_SIMPLE("SetProcessAffinityMask", 2, 1u),
    K_FN("GetExitCodeProcess", 2, win_get_exit_code_process),
    K_FN("RaiseException", 4, win_raise_exception),
    K_FN("RtlUnwind", 4, win_rtl_unwind),
    K_SIMPLE("GetCurrentProcessorNumber", 0, 0u),
    K_SIMPLE("SwitchToThread", 0, 0u),
    K_SIMPLE("SetErrorMode", 1, 0u),
    K_SIMPLE("GetErrorMode", 0, 0u),
    K_SIMPLE("AddVectoredExceptionHandler", 2, 1u),
    K_SIMPLE("RemoveVectoredExceptionHandler", 1, 1u),
    K_SIMPLE("CreateSemaphoreA", 4, 0x00020005u),
    K_SIMPLE("CreateSemaphoreW", 4, 0x00020005u),
    K_SIMPLE("ReleaseSemaphore", 3, 1u),
    K_SIMPLE("WaitForMultipleObjects", 4, 0u),
    K_SIMPLE("WaitForMultipleObjectsEx", 5, 0u),
    K_SIMPLE("ReleaseMutex", 1, 1u),
    K_SIMPLE("SetHandleInformation", 3, 1u),
    K_SIMPLE("GetHandleInformation", 2, 1u),
    K_SIMPLE("GetOverlappedResult", 4, 1u),
    K_SIMPLE("DuplicateHandle", 7, 1u),
    K_SIMPLE("OpenProcess", 3, 0x00030001u),
    K_SIMPLE("InitializeSListHead", 1, 0u),
    K_SIMPLE("InterlockedPushEntrySList", 2, 0u),
    K_SIMPLE("InterlockedPopEntrySList", 1, 0u),
    K_SIMPLE("InterlockedFlushSList", 1, 0u),
    K_SIMPLE("QueryDepthSList", 1, 0u),
    K_FN("FlsAlloc", 1, win_fls_alloc),
    K_FN("FlsGetValue", 1, win_fls_get),
    K_FN("FlsSetValue", 2, win_fls_set),
    K_FN("FlsFree", 1, win_fls_free),
    K_SIMPLE("GetLogicalDrives", 0, 4u),
    K_SIMPLE("GetDriveTypeA", 1, 3u),
    K_SIMPLE("CreateToolhelp32Snapshot", 2, 0xFFFFFFFFu),
    K_SIMPLE("Process32First", 2, 0u),
    K_SIMPLE("Process32Next", 2, 0u),
    K_FN("FindResourceA", 3, win_find_resource_a),
    K_FN("FindResourceW", 3, win_find_resource_w),
    K_FN("FindResourceExW", 4, win_find_resource_ex_w),
    K_FN("LoadResource", 2, win_load_resource),
    K_FN("LockResource", 1, win_lock_resource),
    K_FN("SizeofResource", 2, win_sizeof_resource),
    K_FN("FreeResource", 1, win_free_resource),
    K_FN("FormatMessageW", 7, win_format_message_w),
    K_FN("ConvertDefaultLocale", 1, win_convert_default_locale),
    K_FN("EnumResourceLanguagesW", 5, win_enum_resource_languages_w),
    K_FN("GlobalAddAtomW", 1, win_global_add_atom_w),
    K_FN("GlobalFindAtomW", 1, win_global_find_atom_w),
    K_FN("GlobalDeleteAtom", 1, win_global_delete_atom),
    K_SIMPLE("FindFirstVolumeW", 2, 0xFFFFFFFFu),
    K_SIMPLE("FindNextVolumeW", 3, 0u),
    K_SIMPLE("FindVolumeClose", 1, 1u),
    K_SIMPLE("GetEnvironmentVariableA", 3, 0u),
    K_SIMPLE("GetEnvironmentVariableW", 3, 0u),
    K_SIMPLE("ExpandEnvironmentStringsA", 3, 0u),
    K_SIMPLE("ExpandEnvironmentStringsW", 3, 0u),
    K_SIMPLE("GetComputerNameA", 2, 1u),
    K_SIMPLE("GetComputerNameW", 2, 1u),
    K_SIMPLE("GetProcessTimes", 5, 1u),
    K_SIMPLE("GetThreadTimes", 5, 1u),
    K_SIMPLE("VirtualProtect", 4, 1u),
    K_SIMPLE("VirtualQuery", 3, 0u),
    K_SIMPLE("HeapValidate", 3, 1u),
    K_SIMPLE("HeapCompact", 2, 0u),
    K_SIMPLE("GetProcessHeaps", 2, 1u),
    K_SIMPLE("GlobalFlags", 1, 0u),
    K_SIMPLE("InterlockedExchangeAdd", 2, 0u),
    K_SIMPLE("DeviceIoControl", 8, 1u),
    K_SIMPLE("GetSystemTimeAdjustment", 3, 1u),
    K_SIMPLE("GetPrivateProfileStringW", 6, 0u),
    K_SIMPLE("WritePrivateProfileStringA", 4, 1u),
    K_SIMPLE("WritePrivateProfileStringW", 4, 1u),

    U_FN("RegisterClassW", 1, win_register_class_w),
    U_FN("RegisterClassA", 1, win_register_class_a),
    U_SIMPLE("RegisterClassExA", 1, 0u),
    U_FN("RegisterClassExW", 1, win_register_class_ex_w),
    U_FN("CreateWindowExA", 12, win_create_window_a),
    U_FN("GetWindowTextW", 3, win_get_window_text_w),
    U_FN("GetWindowTextA", 3, win_get_window_text_a),
    U_FN("SetWindowTextW", 2, win_set_window_text_w),
    U_FN("SetWindowTextA", 2, win_set_window_text_a),
    U_FN("GetWindowLongW", 2, win_get_window_long_w),
    U_FN("GetWindowLongA", 2, win_get_window_long_w),
    U_FN("SetWindowLongW", 3, win_set_window_long_w),
    U_FN("SetWindowLongA", 3, win_set_window_long_w),
    U_FN("PeekMessageW", 5, win_peak_message),
    U_FN("PeekMessageA", 5, win_peak_message),
    U_FN("GetMessageW", 4, win_get_message),
    U_FN("GetMessageA", 4, win_get_message),
    U_FN("DispatchMessageW", 1, win_dispatch_message),
    U_FN("DispatchMessageA", 1, win_dispatch_message),
    U_FN("SendMessageW", 4, win_send_message),
    U_FN("SendMessageA", 4, win_send_message),
    U_FN("SetTimer", 4, win_set_timer),
    U_FN("KillTimer", 2, win_kill_timer),
    U_SIMPLE("DefWindowProcA", 4, 0u),
    U_FN("CharUpperW", 1, win_char_upper_w),
    U_FN("CharUpperA", 1, win_char_upper_a),
    U_FN("CharLowerW", 1, win_char_lower_w),
    U_FN("SetRect", 5, win_window_text_ops),
    U_FN("SetRectEmpty", 1, win_rect_empty),
    U_FN("CopyRect", 2, win_rect_copy),
    U_FN("GetCursorPos", 1, win_cursor_pos),
    U_FN("RegisterWindowMessageW", 1, win_register_window_message_w),
    U_FN("RegisterWindowMessageA", 1, win_register_window_message_a),
    U_FN("GetSysColor", 1, win_get_sys_color),
    U_FN("GetSysColorBrush", 1, win_get_sys_color_brush),
    U_FN("SetWindowsHookExW", 4, win_set_windows_hook_ex),
    U_FN("SetWindowsHookExA", 4, win_set_windows_hook_ex),
    U_FN("UnhookWindowsHookEx", 1, win_unhook_windows_hook),
    U_FN("CallNextHookEx", 4, win_call_next_hook),
    U_FN("GetCursorInfo", 1, win_get_cursor_info),
    U_FN("GetKeyboardState", 1, win_get_keyboard_state),
    U_FN("SetKeyboardState", 1, win_set_keyboard_state),
    U_FN("GetKeyState", 1, win_get_key_state),
    U_FN("GetActiveWindow", 0, win_get_active_window),
    U_FN("GetForegroundWindow", 0, win_get_active_window),
    U_FN("GetParent", 1, win_get_parent),
    U_SIMPLE("GetWindow", 2, 0u),
    U_SIMPLE("IsWindow", 1, 1u),
    U_FN("IsWindowVisible", 1, win_is_window_visible),
    U_FN("IsWindowEnabled", 1, win_is_window_enabled),
    U_FN("DestroyWindow", 1, win_destroy_window),
    U_SIMPLE("DestroyIcon", 1, 1u),
    U_SIMPLE("DestroyCursor", 1, 1u),
    U_SIMPLE("DestroyMenu", 1, 1u),
    U_SIMPLE("SetCapture", 1, 0u),
    U_SIMPLE("ReleaseCapture", 0, 1u),
    U_SIMPLE("GetCapture", 0, 0u),
    U_SIMPLE("GetMessagePos", 0, 0u),
    U_SIMPLE("GetMessageTime", 0, 0u),
    U_FN("LoadStringW", 4, win_load_string_w),
    U_FN("LoadStringA", 4, win_load_string_a),
    U_SIMPLE("GetClassLongW", 2, 0u),
    U_SIMPLE("GetClassLongA", 2, 0u),
    U_SIMPLE("SetClassLongW", 3, 0u),
    U_SIMPLE("SetClassLongA", 3, 0u),
    U_FN("GetWindowThreadProcessId", 2, win_get_window_thread_process_id),
    U_SIMPLE("GetTopWindow", 1, 0u),
    U_SIMPLE("ScreenToClient", 2, 1u),
    U_SIMPLE("AdjustWindowRect", 3, 1u),
    U_SIMPLE("AdjustWindowRectEx", 4, 1u),
    U_SIMPLE("OffsetRect", 3, 1u),
    U_SIMPLE("InflateRect", 3, 1u),
    U_SIMPLE("PtInRect", 3, 0u),
    U_SIMPLE("EqualRect", 2, 0u),
    U_SIMPLE("IntersectRect", 3, 0u),
    U_SIMPLE("UnionRect", 3, 0u),

    U_FN("CreateDialogIndirectParamW", 5, win_create_dialog_indirect_w),
    U_FN("CreateDialogIndirectParamA", 5, win_create_dialog_indirect_a),
    U_FN("CreateDialogParamW", 5, win_create_dialog_param_w),
    U_FN("GetClassNameW", 3, win_get_class_name_w),
    U_FN("GetClassNameA", 3, win_get_class_name_a),
    U_FN("GetDlgCtrlID", 1, win_get_dlg_ctrl_id),
    U_FN("GetWindowTextLengthW", 1, win_get_window_text_length_w),
    U_FN("SendDlgItemMessageW", 5, win_send_dlg_item_message_w),
    U_FN("SendDlgItemMessageA", 5, win_send_dlg_item_message_a),
    U_FN("GetDlgItemTextW", 4, win_get_dlg_item_text_w),
    U_FN("GetDlgItemTextA", 4, win_get_dlg_item_text_a),
    U_FN("SetDlgItemTextW", 3, win_set_dlg_item_text_w),
    U_FN("SetDlgItemTextA", 3, win_set_dlg_item_text_a),
    U_FN("CheckDlgButton", 3, win_check_dlg_button),
    U_FN("IsDlgButtonChecked", 2, win_is_dlg_button_checked),
    U_FN("GetDlgItemInt", 4, win_get_dlg_item_int),
    U_FN("SetDlgItemInt", 4, win_set_dlg_item_int),
    U_FN("SetActiveWindow", 1, win_set_active_window),
    U_FN("MapWindowPoints", 4, win_map_window_points),
    U_FN("WindowFromPoint", 2, win_window_from_point),
    U_FN("CallWindowProcW", 5, win_call_window_proc_w),
    U_FN("CallWindowProcA", 5, win_call_window_proc_w),
    U_FN("PostMessageW", 4, win_post_message_w),
    U_FN("PostMessageA", 4, win_post_message_a),
    U_FN("IsDialogMessageW", 2, win_is_dialog_message_w),
    U_FN("IsDialogMessageA", 2, win_is_dialog_message_w),
    U_FN("GetNextDlgTabItem", 3, win_get_next_dlg_tab_item),
    U_FN("GrayStringW", 9, win_gray_string_w),
    U_FN("TabbedTextOutW", 8, win_tabbed_text_out_w),
    U_FN("GetMenuCheckMarkDimensions", 0, win_get_menu_check_mark_dimensions),
    U_FN("GetMenuState", 3, win_get_menu_state),
    U_FN("GetMenuItemID", 2, win_get_menu_item_id),
    U_FN("SetMenuItemBitmaps", 5, win_set_menu_item_bitmaps),
    U_FN("WinHelpW", 4, win_win_help_w),
    U_FN("UnregisterClassA", 2, win_unregister_class_a),

    A_FN("GetUserNameW", 2, win_get_user_name_w),
    A_FN("GetUserNameA", 2, win_get_user_name_a),
    A_FN("RegCreateKeyExA", 9, win_reg_create_key_ex_a),
    A_FN("RegCreateKeyExW", 9, win_reg_create_key_ex_w),
    A_FN("RegCreateKeyA", 3, win_reg_create_key_a),
    A_FN("RegCreateKeyW", 3, win_reg_create_key_w),
    A_FN("RegDeleteKeyA", 2, win_reg_delete_key_a),
    A_FN("RegDeleteKeyW", 2, win_reg_delete_key_w),
    A_SIMPLE("RegDeleteValueA", 2, 2u),
    A_SIMPLE("RegDeleteValueW", 2, 2u),
    A_SIMPLE("RegEnumKeyExA", 8, 259u),
    A_SIMPLE("RegEnumKeyExW", 8, 259u),
    A_SIMPLE("RegEnumValueA", 8, 259u),
    A_SIMPLE("RegEnumValueW", 8, 259u),
    A_SIMPLE("RegQueryInfoKeyA", 12, 0u),
    A_SIMPLE("RegQueryInfoKeyW", 12, 0u),
    A_SIMPLE("RegFlushKey", 1, 0u),
    A_FN("CryptAcquireContextA", 5, win_crypt_acquire),
    A_FN("CryptAcquireContextW", 5, win_crypt_acquire),
    A_FN("CryptGenRandom", 3, win_crypt_gen_random),
    A_FN("CryptReleaseContext", 2, win_crypt_release),
    A_FN("SystemFunction036", 2, win_rtl_gen_random),
    A_FN("RtlGenRandom", 2, win_rtl_gen_random),
    A_FN("OpenProcessToken", 3, win_open_process_token),
    A_SIMPLE("GetTokenInformation", 5, 0u),
    A_SIMPLE("LookupPrivilegeValueA", 3, 1u),
    A_SIMPLE("LookupPrivilegeValueW", 3, 1u),
    A_SIMPLE("AdjustTokenPrivileges", 6, 1u),
    A_SIMPLE("CheckTokenMembership", 3, 1u),
    A_FN("EventRegister", 4, win_event_register),
    A_FN("EventWrite", 4, win_event_write),
    A_FN("EventUnregister", 1, win_event_unregister),
    A_SIMPLE("AllocateAndInitializeSid", 11, 0u),
    A_SIMPLE("FreeSid", 1, 0u),
    A_SIMPLE("GetSecurityInfo", 8, 5u),
    A_SIMPLE("SetSecurityInfo", 7, 0u),
    A_SIMPLE("SetEntriesInAclW", 4, 5u),
    A_SIMPLE("RegisterEventSourceA", 2, 0u),
    A_SIMPLE("RegisterEventSourceW", 2, 0u),
    A_SIMPLE("DeregisterEventSource", 1, 1u),
    A_SIMPLE("ReportEventA", 9, 1u),
    A_SIMPLE("ReportEventW", 9, 1u),
    A_SIMPLE("EqualSid", 2, 1u),
    A_SIMPLE("IsValidSid", 1, 1u),
    A_SIMPLE("GetLengthSid", 1, 12u),
    A_SIMPLE("CopySid", 3, 1u),
    A_SIMPLE("InitializeSecurityDescriptor", 2, 1u),
    A_SIMPLE("SetSecurityDescriptorDacl", 4, 1u),
    A_SIMPLE("ConvertSidToStringSidW", 2, 0u),

    G_FN("CreateDIBSection", 6, win_gdi_create_dib_section),
    G_FN("GetDIBits", 7, win_gdi_get_dibits),
    G_FN("GetDeviceCaps", 2, win_gdi_get_device_caps),
    G_FN("GetTextExtentPoint32W", 4, win_gdi_text_extent),
    G_SIMPLE("CreateCompatibleDC", 1, 0x00400001u),
    G_SIMPLE("CreateCompatibleBitmap", 3, 0x00400002u),
    G_SIMPLE("CreateBitmap", 5, 0x00400002u),
    G_SIMPLE("CreateDIBitmap", 6, 0x00400002u),
    G_SIMPLE("SelectObject", 2, 0u),
    G_SIMPLE("DeleteObject", 1, 1u),
    G_SIMPLE("DeleteDC", 1, 1u),
    G_SIMPLE("CreateFontIndirectW", 1, 0x00400010u),
    G_SIMPLE("CreateFontIndirectA", 1, 0x00400010u),
    G_SIMPLE("CreateFontW", 14, 0x00400010u),
    G_SIMPLE("CreateFontA", 14, 0x00400010u),
    G_SIMPLE("CreateSolidBrush", 1, 0x00400011u),
    G_SIMPLE("CreatePen", 3, 0x00400012u),
    G_SIMPLE("SetBkMode", 2, 1u),
    G_SIMPLE("SetTextColor", 2, 0u),
    G_SIMPLE("SetBkColor", 2, 0u),
    G_SIMPLE("BitBlt", 9, 1u),
    G_SIMPLE("StretchBlt", 11, 1u),
    G_SIMPLE("StretchDIBits", 13, 0u),
    G_SIMPLE("SetDIBitsToDevice", 12, 0u),
    G_SIMPLE("SetDIBits", 7, 0u),
    G_SIMPLE("GetStockObject", 1, 0x00400020u),
    G_SIMPLE("CreatePalette", 1, 0x00400021u),
    G_SIMPLE("SelectPalette", 3, 0u),
    G_SIMPLE("RealizePalette", 1, 0u),
    G_SIMPLE("TextOutW", 5, 1u),
    G_SIMPLE("TextOutA", 5, 1u),
    G_SIMPLE("ExtTextOutW", 8, 1u),
    G_SIMPLE("ExtTextOutA", 8, 1u),
    G_SIMPLE("GetObjectW", 3, 0u),
    G_SIMPLE("GetObjectA", 3, 0u),
    G_SIMPLE("SetStretchBltMode", 2, 1u),
    G_SIMPLE("GetCurrentObject", 2, 0u),
    G_SIMPLE("GetPixel", 3, 0u),
    G_SIMPLE("SetPixel", 4, 0u),
    G_SIMPLE("SetROP2", 2, 1u),
    G_SIMPLE("GetClipBox", 2, 0u),
    G_SIMPLE("CreateRectRgn", 4, 0x00400022u),
    G_SIMPLE("SelectClipRgn", 2, 1u),
    G_SIMPLE("CombineRgn", 4, 1u),
    G_SIMPLE("GetBitmapBits", 3, 0u),
    G_FN("ScaleWindowExtEx", 6, win_gdi_scale_window_ext_ex),
    G_FN("ScaleViewportExtEx", 6, win_gdi_scale_viewport_ext_ex),
    G_FN("OffsetViewportOrgEx", 4, win_gdi_offset_viewport_org_ex),
    G_FN("RectVisible", 2, win_gdi_rect_visible),
    G_FN("PtVisible", 3, win_gdi_pt_visible),

    { "shell32.dll", "CommandLineToArgvW", 2, 0u, win_command_line_to_argv_w },
    { "shell32.dll", "ShellExecuteW", 6, 0u, win_shell_execute_w },
    { "shell32.dll", "ShellExecuteA", 6, 0u, win_shell_execute_a },
    { "shell32.dll", "ShellExecuteExW", 1, 0u, win_shell_execute_ex_w },
    { "shell32.dll", "ShellExecuteExA", 1, 0u, win_shell_execute_ex_w },
    { "shell32.dll", "SHFileOperationW", 1, 0u, NULL },
    { "shell32.dll", "SHFileOperationA", 1, 0u, NULL },
    { "shell32.dll", "SHGetSpecialFolderPathW", 4, 1u, NULL },
    { "shell32.dll", "SHGetFolderPathW", 5, 0u, win_sh_get_folder_path_w },
    { "shell32.dll", "SHGetFolderPathA", 5, 0u, win_sh_get_folder_path_a },
    { "shfolder.dll", "SHGetFolderPathW", 5, 0u, win_sh_get_folder_path_w },
    { "shfolder.dll", "SHGetFolderPathA", 5, 0u, win_sh_get_folder_path_a },

    { "version.dll", "GetFileVersionInfoSizeW", 2, 0u, NULL },
    { "version.dll", "GetFileVersionInfoSizeA", 2, 0u, NULL },
    { "version.dll", "GetFileVersionInfoW", 4, 0u, NULL },
    { "version.dll", "GetFileVersionInfoA", 4, 0u, NULL },
    { "version.dll", "VerQueryValueW", 4, 0u, NULL },
    { "version.dll", "VerQueryValueA", 4, 0u, NULL },

    { "ole32.dll", "CoInitialize", 1, 0u, win_ole_coinitialize },
    { "ole32.dll", "CoUninitialize", 0, 0u, win_ole_couninitialize },
    { "ole32.dll", "CoCreateInstance", 5, 0u, win_ole_cocreateinstance },
    { "ole32.dll", "CoInitializeEx", 2, 0u, win_ole_coinitialize_ex },
    { "ole32.dll", "CoCreateGuid", 1, 0u, win_ole_cocreate_guid },
    { "ole32.dll", "CoTaskMemAlloc", 1, 0u, win_ole_task_alloc },
    { "ole32.dll", "CoTaskMemFree", 1, 0u, win_ole_task_free },
    { "OLEAUT32.dll", "ord_2", 1, 0u, win_sys_alloc_string },
    { "OLEAUT32.dll", "ord_6", 1, 0u, win_sys_free_string },
    { "OLEAUT32.dll", "ord_8", 1, 0u, win_variant_init },
    { "OLEAUT32.dll", "ord_9", 1, 0u, win_variant_clear },
    { "OLEAUT32.dll", "ord_12", 4, 0u, win_variant_change_type_stub },
    { "OLEAUT32.dll", "SysAllocString", 1, 0u, win_sys_alloc_string },
    { "OLEAUT32.dll", "SysFreeString", 1, 0u, win_sys_free_string },
    { "OLEAUT32.dll", "SysStringLen", 1, 0u, NULL },
    { "OLEAUT32.dll", "SysStringByteLen", 1, 0u, NULL },
    { "OLEAUT32.dll", "SysAllocStringLen", 2, 0u, NULL },
    { "OLEAUT32.dll", "VariantInit", 1, 0u, win_variant_init },
    { "OLEAUT32.dll", "VariantClear", 1, 0u, win_variant_clear },
    { "OLEAUT32.dll", "VariantCopy", 2, 0u, NULL },
    { "OLEAUT32.dll", "VariantChangeType", 4, 0u, NULL },
    { "OLEAUT32.dll", "SafeArrayCreate", 3, 0u, NULL },
    { "OLEAUT32.dll", "SafeArrayDestroy", 1, 0u, NULL },
    { "OLEAUT32.dll", "SafeArrayGetLBound", 3, 0u, NULL },
    { "OLEAUT32.dll", "SafeArrayGetUBound", 3, 0u, NULL },
    { "OLEAUT32.dll", "SafeArrayAccessData", 2, 0u, NULL },
    { "OLEAUT32.dll", "SafeArrayUnaccessData", 1, 0u, NULL },

    { "comdlg32.dll", "GetOpenFileNameW", 1, 0u, NULL },
    { "shlwapi.dll", "PathFindFileNameW", 1, 0u, win_path_find_filename_w },
    { "shlwapi.dll", "PathFindExtensionW", 1, 0u, win_path_find_extension_w },
    { "winspool.drv", "OpenPrinterW", 3, 0u, win_open_printer_w },
    { "winspool.drv", "ClosePrinter", 1, 0u, win_close_printer },
    { "winspool.drv", "DocumentPropertiesW", 6, 0u, win_document_properties_w },
    { "comdlg32.dll", "GetSaveFileNameW", 1, 0u, NULL },
    { "comdlg32.dll", "GetOpenFileNameA", 1, 0u, NULL },
    { "comdlg32.dll", "GetSaveFileNameA", 1, 0u, NULL },
    { "comdlg32.dll", "CommDlgExtendedError", 0, 0u, NULL },

    { "iphlpapi.dll", "GetAdaptersInfo", 2, 0u, win_get_adapters_info },
    { "iphlpapi.dll", "GetNetworkParams", 2, 0u, win_get_network_params },
    { "iphlpapi.dll", "GetIpAddrTable", 3, 0u, win_get_ip_addr_table },
    { "iphlpapi.dll", "GetNumberOfInterfaces", 1, 0u, win_get_number_of_interfaces },
    { "iphlpapi.dll", "GetBestInterface", 2, 0u, win_get_best_interface },

    O_SIMPLE("alcOpenDevice", 1, 0x50001u),
    O_SIMPLE("alcCloseDevice", 1, 1u),
    O_SIMPLE("alcCreateContext", 3, 0x50002u),
    O_SIMPLE("alcMakeContextCurrent", 1, 1u),
    O_SIMPLE("alcDestroyContext", 1, 0u),
    O_SIMPLE("alcProcessContext", 1, 0u),
    O_SIMPLE("alcSuspendContext", 1, 0u),
    O_SIMPLE("alcGetError", 1, 0u),
    O_SIMPLE("alcIsExtensionPresent", 3, 0u),
    O_FN("alcGetString", 2, win_al_get_string),
    O_SIMPLE("alcGetIntegerv", 4, 0u),
    O_SIMPLE("alcCaptureOpenDevice", 4, 0u),
    O_SIMPLE("alcCaptureCloseDevice", 1, 1u),
    O_SIMPLE("alcCaptureStart", 1, 0u),
    O_SIMPLE("alcCaptureStop", 1, 0u),
    O_SIMPLE("alcCaptureSamples", 3, 0u),
    O_SIMPLE("alcGetCurrentContext", 0, 0u),
    O_SIMPLE("alcGetContextsDevice", 1, 0u),
    O_SIMPLE("alGetError", 0, 0u),
    O_FN("alGetString", 1, win_al_get_string),
    O_SIMPLE("alGetInteger", 1, 0u),
    O_SIMPLE("alIsExtensionPresent", 1, 0u),
    O_SIMPLE("alGetProcAddress", 1, 0u),
    O_SIMPLE("alGetEnumValue", 1, 0u),
    O_SIMPLE("alDopplerFactor", 1, 0u),
    O_SIMPLE("alDistanceModel", 1, 0u),
    O_SIMPLE("alEnable", 1, 0u),
    O_SIMPLE("alDisable", 1, 0u),
    O_SIMPLE("alIsEnabled", 1, 0u),
    O_FN("alGenBuffers", 2, win_al_gen_objects),
    O_SIMPLE("alDeleteBuffers", 2, 0u),
    O_SIMPLE("alBufferData", 4, 0u),
    O_FN("alGenSources", 2, win_al_gen_objects),
    O_SIMPLE("alDeleteSources", 2, 0u),
    O_SIMPLE("alSourcei", 3, 0u),
    O_SIMPLE("alSource3i", 4, 0u),
    O_SIMPLE("alSourcef", 3, 0u),
    O_SIMPLE("alSource3f", 4, 0u),
    O_FN("alGetSourcei", 3, win_al_get_iv),
    O_FN("alGetSourcef", 3, win_al_get_fv),
    O_FN("alSourcePlay", 1, win_al_source_play),
    O_SIMPLE("alSourceStop", 1, 0u),
    O_SIMPLE("alSourceQueueBuffers", 3, 0u),
    O_SIMPLE("alSourceUnqueueBuffers", 3, 0u),
    O_SIMPLE("alSourcePause", 1, 0u),
    O_SIMPLE("alSourceRewind", 1, 0u),
    O_SIMPLE("alSourcePlayv", 2, 0u),
    O_SIMPLE("alSourceStopv", 2, 0u),
    O_SIMPLE("alSourcePausev", 2, 0u),
    O_SIMPLE("alSourceRewindv", 2, 0u),
    O_SIMPLE("alListenerf", 2, 0u),
    O_SIMPLE("alListener3f", 4, 0u),
    O_SIMPLE("alListenerfv", 2, 0u),
    O_SIMPLE("alListeneri", 2, 0u),
    O_SIMPLE("alListener3i", 4, 0u),
    O_SIMPLE("alListeneriv", 2, 0u),
    O_SIMPLE("alGetListenerf", 2, 0u),
    O_SIMPLE("alGetListeneri", 2, 0u),
    O_SIMPLE("alGetListenerfv", 2, 0u),
    O_SIMPLE("alGetListener3f", 4, 0u),
    O_SIMPLE("alGetListeneriv", 2, 0u),
    O_SIMPLE("alGetSource3f", 5, 0u),
    O_FN("alGetSourceiv", 3, win_al_get_iv),
    O_FN("alGetSourcefv", 3, win_al_get_fv),
    O_FN("alGetBufferf", 3, win_al_get_fv),
    O_FN("alGetBufferi", 3, win_al_get_iv),
    O_FN("alGetBufferfv", 3, win_al_get_fv),
    O_FN("alGetBufferiv", 3, win_al_get_iv),
    O_SIMPLE("alBufferf", 3, 0u),
    O_SIMPLE("alBuffer3f", 4, 0u),
    O_SIMPLE("alBufferi", 3, 0u),
    O_SIMPLE("alBuffer3i", 4, 0u),
    O_SIMPLE("alSourcefv", 3, 0u),
    O_SIMPLE("alSourceiv", 3, 0u),
    O_SIMPLE("alIsSource", 1, 0u),
    O_SIMPLE("alIsBuffer", 1, 0u),
    O_SIMPLE("alDopplerVelocity", 1, 0u),
    O_SIMPLE("alSpeedOfSound", 1, 0u),

    K_SIMPLE("GetCurrentProcess", 0, 0xFFFFFFFFu),
    K_SIMPLE("GetCurrentProcessId", 0, 1000u),
    K_SIMPLE("GetCurrentThread", 0, 0xFFFFFFFEu),
    K_FN("GetCurrentThreadId", 0, win_get_current_thread_id),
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
    K_FN("GlobalReAlloc", 3, win_global_realloc),
    K_FN("GlobalLock", 1, win_global_lock),
    K_SIMPLE("GlobalUnlock", 1, 1u),
    K_FN("GlobalFree", 1, win_global_free),
    K_FN("GlobalSize", 1, win_handle_size),
    K_FN("GlobalHandle", 1, win_global_lock),
    K_FN("LocalAlloc", 2, win_local_alloc),
    K_FN("LocalReAlloc", 3, win_local_realloc),
    K_FN("LocalLock", 1, win_global_lock),
    K_SIMPLE("LocalUnlock", 1, 1u),
    K_FN("LocalFree", 1, win_local_free),
    K_FN("LocalSize", 1, win_handle_size),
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
    K_FN("WaitForSingleObject", 2, win_wait_for_single),
    K_FN("WaitForSingleObjectEx", 3, win_wait_for_single_ex),
    K_FN("Sleep", 1, win_sleep),
    K_FN("SleepEx", 2, win_sleep_ex),
    K_FN("CreateThread", 6, win_create_thread),
    K_FN("ExitThread", 1, win_exit_thread),
    K_FN("ResumeThread", 1, win_resume_thread),
    K_FN("SuspendThread", 1, win_suspend_thread),
    K_FN("TerminateThread", 2, win_terminate_thread),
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
    K_FN("DeleteFileA", 1, win_delete_file_a),
    K_SIMPLE("FindClose", 1, 1u),
    K_SIMPLE("GetDriveTypeW", 1, 3u),
    A_FN("RegOpenKeyExA", 5, win_reg_open_key_ex_a),
    A_FN("RegOpenKeyExW", 5, win_reg_open_key_ex_w),
    A_FN("RegOpenKeyA", 3, win_reg_open_key_a),
    A_FN("RegOpenKeyW", 3, win_reg_open_key_w),
    A_FN("RegQueryValueExA", 6, win_reg_query_value_ex_a),
    A_FN("RegQueryValueExW", 6, win_reg_query_value_ex_w),
    A_FN("RegQueryValueA", 4, win_reg_query_value_a),
    A_FN("RegQueryValueW", 4, win_reg_query_value_w),
    A_FN("RegSetValueExA", 6, win_reg_set_value_ex_a),
    A_FN("RegSetValueExW", 6, win_reg_set_value_ex_w),
    A_FN("RegCloseKey", 1, win_reg_close_key),
    W_FN("timeGetTime", 0, win_time_get_time),
    W_FN("timeGetDevCaps", 2, win_time_get_dev_caps),
    W_FN("timeBeginPeriod", 1, win_time_begin_period),
    W_FN("timeEndPeriod", 1, win_time_end_period),
    W_FN("mmioOpenW", 3, win_mmio_open_w),
    W_FN("mmioOpenA", 3, win_mmio_open_a),
    W_FN("mmioClose", 2, win_mmio_close),
    W_FN("mmioDescend", 4, win_mmio_descend),
    W_FN("mmioAscend", 3, win_mmio_ascend),
    W_FN("mmioRead", 3, win_mmio_read),
    W_FN("mmioSeek", 3, win_mmio_seek),
    W_FN("mmioWrite", 3, win_mmio_write),
    W_FN("mmioFlush", 2, win_mmio_flush),
    W_FN("mmioGetInfo", 3, win_mmio_get_info),
    W_FN("mmioSetInfo", 3, win_mmio_set_info),
    W_FN("mmioAdvance", 3, win_mmio_advance),
    W_FN("mmioStringToFOURCCA", 2, win_mmio_string_to_fourcc_a),
    W_FN("mmioStringToFOURCCW", 2, win_mmio_string_to_fourcc_w),
    W_SIMPLE("mmioSetBuffer", 4, 0u),
    W_SIMPLE("mmioInstallIOProcA", 3, 0u),
    W_SIMPLE("mmioInstallIOProcW", 3, 0u),
    W_SIMPLE("mmioSendMessage", 4, 0u),
    U_FN("GetSystemMetrics", 1, win_get_system_metrics),
    U_FN("RegisterClassExW", 1, win_register_class),
    U_SIMPLE("UnregisterClassW", 2, 1u),
    U_FN("CreateWindowExW", 12, win_create_window),
    U_FN("ShowWindow", 2, win_show_window),
    U_SIMPLE("UpdateWindow", 1, 1u),
    U_FN("SetWindowPos", 7, win_set_window_pos),
    U_SIMPLE("SetWindowTextW", 2, 1u),
    U_FN("GetWindowRect", 2, win_get_window_rect),
    U_FN("GetClientRect", 2, win_get_client_rect),
    U_SIMPLE("ClientToScreen", 2, 1u),
    U_SIMPLE("GetDesktopWindow", 0, 0x00010010u),
    U_FN("GetFocus", 0, win_get_focus),
    U_FN("SetFocus", 1, win_set_focus),
    U_SIMPLE("SetForegroundWindow", 1, 1u),
    U_SIMPLE("BringWindowToTop", 1, 1u),
    U_SIMPLE("IsIconic", 1, 0u),
    U_SIMPLE("GetDC", 1, 0x00200001u),
    U_SIMPLE("ReleaseDC", 2, 1u),
    U_FN("ShowCursor", 1, win_show_cursor),
    U_FN("SetCursorPos", 2, win_set_cursor_pos),
    U_SIMPLE("GetCursor", 0, 0x00300001u),
    U_SIMPLE("LoadCursorW", 2, 0x00300001u),
    U_FN("LoadBitmapW", 2, win_load_bitmap_w),
    U_FN("LoadBitmapA", 2, win_load_bitmap_a),
    U_FN("LoadImageW", 6, win_load_image_w),
    U_SIMPLE("LoadIconW", 2, 0x00300002u),
    U_SIMPLE("LoadAcceleratorsW", 2, 0u),
    U_SIMPLE("GetIconInfo", 2, 0u),
    U_FN("SetTimer", 4, win_set_timer),
    U_FN("KillTimer", 2, win_kill_timer),
    U_SIMPLE("GetWindowLongW", 2, 0u),
    U_SIMPLE("SetWindowLongW", 3, 0u),
    U_FN("PeekMessageW", 5, win_peak_message),
    U_FN("PeekMessageA", 5, win_peak_message),
    U_FN("GetMessageA", 4, win_get_message),
    U_FN("GetMessageW", 4, win_get_message),
    U_SIMPLE("TranslateMessage", 1, 0u),
    U_SIMPLE("TranslateAcceleratorW", 3, 0u),
    U_FN("DispatchMessageW", 1, win_dispatch_message),
    U_FN("DispatchMessageA", 1, win_dispatch_message),
    U_FN("SendMessageW", 4, win_send_message),
    U_SIMPLE("DefWindowProcW", 4, 0u),
    U_FN("PostQuitMessage", 1, win_post_quit),
    U_SIMPLE("PostThreadMessageA", 4, 1u),
    U_FN("MsgWaitForMultipleObjects", 5, win_msg_wait_multi),
    U_FN("GetAsyncKeyState", 1, win_get_async_key_state),
    U_SIMPLE("CharUpperW", 1, 0u),
    U_FN("MessageBoxW", 4, win_message_box_w),
    U_FN("MessageBoxA", 4, win_message_box_a),
    U_FN("DialogBoxParamW", 5, win_create_dialog_param_w),
    U_FN("EndDialog", 2, win_end_dialog),
    U_FN("GetDlgItem", 2, win_get_dlg_item),
    U_FN("EnableWindow", 2, win_enable_window),
    U_SIMPLE("FindWindowExW", 4, 0u),
    U_SIMPLE("GetProcessWindowStation", 0, 0x00400001u),
    U_SIMPLE("GetUserObjectInformationW", 5, 0u),
    U_SIMPLE("OpenClipboard", 1, 0u),
    U_SIMPLE("CloseClipboard", 0, 1u),
    U_SIMPLE("EmptyClipboard", 0, 1u),
    U_SIMPLE("GetClipboardData", 1, 0u),
    U_SIMPLE("SetClipboardData", 2, 0u),
    U_SIMPLE("IsClipboardFormatAvailable", 1, 0u),
    { "dinput8.dll", "DirectInput8Create", 5, 0u, win_direct_input8_create },
    { "ddraw.dll", "DirectDrawCreateEx", 4, 0u, win_direct_draw_create_ex },
    { "ddraw.dll", "DirectDrawCreate", 3, 0u, win_direct_draw_create },
    { "d3d9.dll", "Direct3DCreate9", 1, 0u, win_direct3d_create9 },
    { "d3d9.dll", "D3DPERF_SetOptions", 1, 0u, NULL },
    { "d3d9.dll", "D3DPERF_BeginEvent", 2, 0u, NULL },
    { "d3d9.dll", "D3DPERF_EndEvent", 0, 0u, NULL },
    { "d3d9.dll", "D3DPERF_GetStatus", 0, 0u, NULL },
    { "d3d9.dll", "D3DPERF_QueryRepeatFrame", 0, 0u, NULL },
    { "d3d9.dll", "D3DPERF_SetMarker", 2, 0u, NULL },
    { "d3d9.dll", "D3DPERF_SetRegion", 2, 0u, NULL },
    { "tmnf-internal.dll", "ThreadExit", 0, 0u, win_thread_exit },
    /* WS2_32: Winsock 2, ordinals 1..23, 51..57, 101..116 and 151 (the
     * winsock 1.1 exports the game imports by ordinal: #115 WSAStartup and
     * #116 WSACleanup were the 0.12.1 stop). */
    WS_FN(115, "WSAStartup", 2, win_wsa_startup),
    WS_FN(116, "WSACleanup", 0, win_wsa_cleanup),
    WS_FN(111, "WSAGetLastError", 0, win_wsa_get_last_error),
    WS_FN(112, "WSASetLastError", 1, win_wsa_set_last_error),
    WS_FN(23, "socket", 3, win_wsa_socket),
    WS_FN(2, "bind", 3, win_wsa_bind),
    WS_FN(4, "connect", 3, win_wsa_connect),
    WS_FN(13, "listen", 2, win_wsa_listen),
    WS_FN(1, "accept", 3, win_wsa_accept),
    WS_FN(3, "closesocket", 1, win_wsa_closesocket),
    WS_FN(16, "recv", 4, win_wsa_recv),
    WS_FN(19, "send", 4, win_wsa_send),
    WS_FN(17, "recvfrom", 6, win_wsa_recvfrom),
    WS_FN(20, "sendto", 6, win_wsa_sendto),
    WS_FN(18, "select", 5, win_wsa_select),
    WS_FN(10, "ioctlsocket", 3, win_wsa_ioctlsocket),
    WS_FN(7, "getsockopt", 5, win_wsa_getsockopt),
    WS_FN(21, "setsockopt", 5, win_wsa_setsockopt),
    WS_FN(5, "getpeername", 3, win_wsa_getpeername),
    WS_FN(6, "getsockname", 3, win_wsa_getsockname),
    WS_FN(22, "shutdown", 2, win_wsa_shutdown),
    WS_FN(52, "gethostbyname", 1, win_wsa_gethostbyname),
    WS_FN(51, "gethostbyaddr", 3, win_wsa_gethostbyaddr),
    WS_FN(57, "gethostname", 2, win_wsa_gethostname),
    WS_FN(11, "inet_addr", 1, win_wsa_inet_addr),
    WS_FN(12, "inet_ntoa", 1, win_wsa_inet_ntoa),
    WS_FN(8, "htonl", 1, win_wsa_htonl),
    WS_FN(9, "htons", 1, win_wsa_htons),
    WS_FN(14, "ntohl", 1, win_wsa_ntohl),
    WS_FN(15, "ntohs", 1, win_wsa_ntohs),
    WS_FN(53, "getprotobyname", 1, win_wsa_getprotobyname),
    WS_FN(54, "getprotobynumber", 1, win_wsa_getprotobynumber),
    WS_FN(55, "getservbyname", 2, win_wsa_getservbyname),
    WS_FN(56, "getservbyport", 2, win_wsa_getservbyport),
    WS_FN(101, "WSAAsyncSelect", 4, win_wsa_async_select),
    WS_FN(102, "WSAAsyncGetHostByAddr", 7, win_wsa_async_get_host_by_addr),
    WS_FN(103, "WSAAsyncGetHostByName", 5, win_wsa_async_get_host_by_name),
    WS_FN(104, "WSAAsyncGetProtoByNumber", 5, win_wsa_async_get_proto_by_number),
    WS_FN(105, "WSAAsyncGetProtoByName", 5, win_wsa_async_get_proto_by_name),
    WS_FN(106, "WSAAsyncGetServByPort", 6, win_wsa_async_get_serv_by_port),
    WS_FN(107, "WSAAsyncGetServByName", 6, win_wsa_async_get_serv_by_name),
    WS_FN(108, "WSACancelAsyncRequest", 1, win_wsa_async_cancel),
    WS_FN(109, "WSASetBlockingHook", 1, win_wsa_set_blocking_hook),
    WS_FN(110, "WSAUnhookBlockingHook", 0, win_wsa_unhook_blocking_hook),
    WS_FN(113, "WSACancelBlockingCall", 0, win_wsa_cancel_blocking_call),
    WS_FN(114, "WSAIsBlocking", 0, win_wsa_is_blocking),
    WS_FN(151, "__WSAFDIsSet", 2, win_wsa_fd_is_set),
    WS_NAME_FN("WSARecv", 7, win_wsa_recv_ex),
    WS_NAME_FN("WSASend", 7, win_wsa_send_ex),
    WS_NAME_FN("WSAIoctl", 9, win_wsa_ioctl),
    WS_NAME_FN("WSAEventSelect", 3, win_wsa_event_select),
    WS_NAME_FN("WSAEnumNetworkEvents", 3, win_wsa_enum_events),
    WS_NAME_FN("WSACreateEvent", 0, win_wsa_create_event),
    WS_NAME_FN("WSACloseEvent", 1, win_wsa_close_event),
    WS_NAME_FN("WSAResetEvent", 1, win_wsa_reset_event),
    WS_NAME_FN("WSASetEvent", 1, win_wsa_set_event),
    WS_NAME_FN("WSAWaitForMultipleEvents", 5, win_wsa_wait_events),
    WS_NAME_FN("WSASocketA", 6, win_wsa_socket_a),
    WS_NAME_FN("WSASocketW", 6, win_wsa_socket_a),
    WS_NAME_SIMPLE("WSAAccept", 5, WS2_INVALID_SOCKET),
    WS_NAME_SIMPLE("WSAConnect", 7, WS2_SOCKET_ERROR),
    /* RPCRT4: GUID strings, RPC string free, UUID create (0.14.0). */
    R_FN("UuidToStringA", 2, win_rpc_uuid_to_string_a),
    R_FN("UuidToStringW", 2, win_rpc_uuid_to_string_w),
    R_FN("RpcStringFreeA", 1, win_rpc_string_free_a),
    R_FN("RpcStringFreeW", 1, win_rpc_string_free_w),
    R_FN("UuidFromStringA", 2, win_rpc_uuid_from_string_a),
    R_FN("UuidFromStringW", 2, win_rpc_uuid_from_string_w),
    R_FN("UuidCreate", 1, win_rpc_uuid_create),
    R_FN("UuidCreateSequential", 1, win_rpc_uuid_create),
    R_FN("UuidCreateNil", 1, win_rpc_uuid_create_nil),
    R_FN("UuidCompare", 3, win_rpc_uuid_compare),
    R_FN("UuidEqual", 3, win_rpc_uuid_equal),
    R_FN("UuidIsNil", 2, win_rpc_uuid_is_nil),
    R_FN("UuidHash", 2, win_rpc_uuid_hash),
    /* WININET (0.16.6): real stdcall handlers with exact arg counts. The
     * game calls InternetCheckConnectionA after the menu draws; the old
     * guessed 4-arg stub corrupted the stack. Extra imports use exact
     * arg-count entries below so none fall back to the guessed count. */
    WI_FN("InternetCheckConnectionA", 3, wininet_check_connection_a),
    WI_FN("InternetCheckConnectionW", 3, wininet_check_connection_w),
    WI_FN("InternetGetConnectedState", 2, wininet_get_connected_state),
    WI_FN("InternetGetConnectedStateExA", 4, wininet_get_connected_state_ex_a),
    WI_FN("InternetGetConnectedStateExW", 4, wininet_get_connected_state_ex_w),
    WI_FN("InternetAttemptConnect", 1, wininet_attempt_connect),
    WI_FN("InternetOpenA", 5, wininet_open_a),
    WI_FN("InternetOpenW", 5, wininet_open_w),
    WI_FN("InternetOpenUrlA", 6, wininet_open_url_a),
    WI_FN("InternetOpenUrlW", 6, wininet_open_url_w),
    WI_FN("InternetCloseHandle", 1, wininet_close_handle),
    WI_FN("InternetReadFile", 4, wininet_read_file),
    WI_FN("InternetQueryOptionA", 4, wininet_query_option_a),
    WI_FN("InternetQueryOptionW", 4, wininet_query_option_w),
    WI_FN("InternetSetOptionA", 4, wininet_set_option_a),
    WI_FN("InternetSetOptionW", 4, wininet_set_option_w),
    WI_FN("InternetQueryDataAvailable", 4, wininet_query_data_available),
    WI_FN("InternetSetStatusCallback", 2, wininet_set_status_callback),
    WI_FN("InternetSetStatusCallbackA", 2, wininet_set_status_callback),
    WI_FN("InternetSetStatusCallbackW", 2, wininet_set_status_callback),
    WI_FN("HttpAddRequestHeadersA", 4, wininet_http_add_request_headers_a),
    WI_FN("HttpAddRequestHeadersW", 4, wininet_http_add_request_headers_w),
    WI_FN("InternetConnectA", 8, wininet_connect_a),
    WI_FN("InternetConnectW", 8, wininet_connect_w),
    WI_FN("HttpOpenRequestA", 8, wininet_http_open_request_a),
    WI_FN("HttpOpenRequestW", 8, wininet_http_open_request_w),
    WI_FN("HttpSendRequestA", 5, wininet_http_send_request_a),
    WI_FN("HttpSendRequestW", 5, wininet_http_send_request_w),
    WI_FN("HttpQueryInfoA", 5, wininet_http_query_info_a),
    WI_FN("HttpQueryInfoW", 5, wininet_http_query_info_w),
    WI_FN("InternetReadFileExA", 4, wininet_read_file_ex_a),
    WI_FN("InternetReadFileExW", 4, wininet_read_file_ex_w),
    WI_SIMPLE("InternetSetFilePointer", 5, 0u),
    WI_SIMPLE("InternetWriteFile", 4, 0u),
    WI_SIMPLE("InternetFindNextFileA", 2, 0u),
    WI_SIMPLE("InternetFindNextFileW", 2, 0u),
    WI_SIMPLE("InternetGetLastResponseInfoA", 3, 0u),
    WI_SIMPLE("InternetGetLastResponseInfoW", 3, 0u),
    WI_SIMPLE("InternetGetCookieA", 4, 0u),
    WI_SIMPLE("InternetGetCookieW", 4, 0u),
    WI_SIMPLE("InternetGetCookieExA", 6, 0u),
    WI_SIMPLE("InternetGetCookieExW", 6, 0u),
    WI_SIMPLE("InternetSetCookieA", 3, 0u),
    WI_SIMPLE("InternetSetCookieW", 3, 0u),
    WI_SIMPLE("InternetSetCookieExA", 5, 0u),
    WI_SIMPLE("InternetSetCookieExW", 5, 0u),
    WI_SIMPLE("InternetCrackUrlA", 4, 0u),
    WI_SIMPLE("InternetCrackUrlW", 4, 0u),
    WI_SIMPLE("InternetCreateUrlA", 4, 0u),
    WI_SIMPLE("InternetCreateUrlW", 4, 0u),
    WI_SIMPLE("InternetCanonicalizeUrlA", 4, 0u),
    WI_SIMPLE("InternetCanonicalizeUrlW", 4, 0u),
    WI_SIMPLE("InternetGoOnlineA", 3, 0u),
    WI_SIMPLE("InternetGoOnlineW", 3, 0u),
    WI_SIMPLE("InternetAutodial", 2, 0u),
    WI_SIMPLE("InternetAutodialHangup", 1, 0u),
    WI_SIMPLE("InternetDialA", 5, 0u),
    WI_SIMPLE("InternetDialW", 5, 0u),
    WI_SIMPLE("InternetHangUp", 2, 0u),
    WI_SIMPLE("HttpEndRequestA", 4, 0u),
    WI_SIMPLE("HttpEndRequestW", 4, 0u),
    WI_SIMPLE("HttpAddRequestHeadersA", 4, 0u),
    WI_SIMPLE("HttpAddRequestHeadersW", 4, 0u),
    /* NETAPI32 (0.16.36): OpenSSL's RAND_poll resolves these two when it
     * seeds its PRNG at profile creation. */
    N_FN("NetStatisticsGet", 5, win_net_statistics_get),
    N_FN("NetApiBufferFree", 1, win_net_api_buffer_free),
    /* d3dx9_30.dll (0.15.4): real stdcall handlers for the calls that
     * stopped the game (D3DXCheckVersion, D3DXGetVertexShaderProfile,
     * D3DXGetPixelShaderProfile) and, in 0.15.5, D3DXGetDriverLevel. Other
     * D3DX arg counts are in g_stub_defs below. */
    DX_FN("D3DXCheckVersion", 2, win_d3dx_check_version),
    DX_FN("D3DXGetVertexShaderProfile", 1, win_d3dx_vertex_shader_profile),
    DX_FN("D3DXGetPixelShaderProfile", 1, win_d3dx_pixel_shader_profile),
    DX_FN("D3DXGetDriverLevel", 1, win_d3dx_get_driver_level),
    DX_FN("D3DXAssembleShader", 7, win_d3dx_assemble_shader),
    /* 0.15.8 follow-up: real D3DX handlers (see win_d3dx_generic). */
    DX_FN("D3DXGetShaderInputSemantics", 3, win_d3dx_real_D3DXGetShaderInputSemantics),
    DX_FN("D3DXGetShaderOutputSemantics", 3, win_d3dx_real_D3DXGetShaderOutputSemantics),
    DX_FN("D3DXGetShaderSamplers", 3, win_d3dx_real_D3DXGetShaderSamplers),
    DX_FN("D3DXGetShaderConstantTable", 2, win_d3dx_real_D3DXGetShaderConstantTable),
    DX_FN("D3DXGetShaderConstantTableEx", 3, win_d3dx_real_D3DXGetShaderConstantTableEx),
    DX_FN("D3DXOptimizeFaces", 5, win_d3dx_real_D3DXOptimizeFaces),
    DX_FN("D3DXOptimizeVertices", 5, win_d3dx_real_D3DXOptimizeVertices),
    DX_FN("D3DXMatrixTranspose", 2, win_d3dx_real_D3DXMatrixTranspose),
    DX_FN("D3DXMatrixInverse", 3, win_d3dx_real_D3DXMatrixInverse),
    DX_FN("D3DXMatrixTranslation", 4, win_d3dx_real_D3DXMatrixTranslation),
    DX_FN("D3DXPlaneTransform", 3, win_d3dx_real_D3DXPlaneTransform),
    DX_FN("D3DXGetImageInfoFromFileInMemory", 3, win_d3dx_real_D3DXGetImageInfoFromFileInMemory),
    DX_FN("D3DXGetImageInfoFromFileA", 2, win_d3dx_real_D3DXGetImageInfoFromFileA),
    DX_FN("D3DXGetImageInfoFromFileW", 2, win_d3dx_real_D3DXGetImageInfoFromFileW),
    DX_FN("D3DXCreateTextureFromFileInMemory", 4, win_d3dx_real_D3DXCreateTextureFromFileInMemory),
    DX_FN("D3DXCreateTextureFromFileInMemoryEx", 15, win_d3dx_real_D3DXCreateTextureFromFileInMemoryEx),
    DX_FN("D3DXCreateTextureFromFileA", 3, win_d3dx_real_D3DXCreateTextureFromFileA),
    DX_FN("D3DXCreateTextureFromFileW", 3, win_d3dx_real_D3DXCreateTextureFromFileW),
    DX_FN("D3DXCreateTextureFromFileExA", 14, win_d3dx_real_D3DXCreateTextureFromFileExA),
    DX_FN("D3DXCreateTextureFromFileExW", 14, win_d3dx_real_D3DXCreateTextureFromFileExW),
    DX_FN("D3DXLoadSurfaceFromMemory", 10, win_d3dx_real_D3DXLoadSurfaceFromMemory),
    DX_FN("D3DXLoadSurfaceFromFileInMemory", 9, win_d3dx_real_D3DXLoadSurfaceFromFileInMemory),
    DX_FN("D3DXLoadSurfaceFromFileA", 8, win_d3dx_real_D3DXLoadSurfaceFromFileA),
    DX_FN("D3DXLoadSurfaceFromFileW", 8, win_d3dx_real_D3DXLoadSurfaceFromFileW),
    DX_FN("D3DXLoadSurfaceFromSurface", 8, win_d3dx_real_D3DXLoadSurfaceFromSurface),
    DX_FN("D3DXSaveSurfaceToFileInMemory", 5, win_d3dx_real_D3DXSaveSurfaceToFileInMemory),
    DX_FN("D3DXSaveSurfaceToFileA", 5, win_d3dx_real_D3DXSaveSurfaceToFileA),
    DX_FN("D3DXSaveSurfaceToFileW", 5, win_d3dx_real_D3DXSaveSurfaceToFileW),
    DX_FN("D3DXSaveTextureToFileInMemory", 4, win_d3dx_real_D3DXSaveTextureToFileInMemory),
    DX_FN("D3DXSaveTextureToFileA", 4, win_d3dx_real_D3DXSaveTextureToFileA),
    DX_FN("D3DXSaveTextureToFileW", 4, win_d3dx_real_D3DXSaveTextureToFileW),
    DX_FN("D3DXFilterTexture", 4, win_d3dx_real_D3DXFilterTexture),
    /* 0.16.0: real D3DXCompileShader, shader helpers, declarators, math,
     * buffer/texture/mesh/effect-pool creation (see TMNFD3DX.c). */
    DX_FN("D3DXCompileShader", 10, win_d3dx_compile_shader),
    DX_FN("D3DXGetShaderSize", 1, win_d3dx_real_D3DXGetShaderSize),
    DX_FN("D3DXGetShaderVersion", 1, win_d3dx_real_D3DXGetShaderVersion),
    DX_FN("D3DXFindShaderComment", 4, win_d3dx_real_D3DXFindShaderComment),
    DX_FN("D3DXDeclaratorFromFVF", 2, win_d3dx_real_D3DXDeclaratorFromFVF),
    DX_FN("D3DXFVFFromDeclarator", 2, win_d3dx_real_D3DXFVFFromDeclarator),
    DX_FN("D3DXGetDeclLength", 1, win_d3dx_real_D3DXGetDeclLength),
    DX_FN("D3DXGetDeclVertexSize", 2, win_d3dx_real_D3DXGetDeclVertexSize),
    DX_FN("D3DXGetFVFVertexSize", 1, win_d3dx_real_D3DXGetFVFVertexSize),
    DX_FN("D3DXMatrixIdentity", 1, win_d3dx_real_D3DXMatrixIdentity),
    DX_FN("D3DXMatrixMultiply", 3, win_d3dx_real_D3DXMatrixMultiply),
    DX_FN("D3DXMatrixMultiplyTranspose", 3, win_d3dx_real_D3DXMatrixMultiplyTranspose),
    DX_FN("D3DXMatrixScaling", 4, win_d3dx_real_D3DXMatrixScaling),
    DX_FN("D3DXMatrixRotationX", 2, win_d3dx_real_D3DXMatrixRotationX),
    DX_FN("D3DXMatrixRotationY", 2, win_d3dx_real_D3DXMatrixRotationY),
    DX_FN("D3DXMatrixRotationZ", 2, win_d3dx_real_D3DXMatrixRotationZ),
    DX_FN("D3DXMatrixPerspectiveFovLH", 5, win_d3dx_real_D3DXMatrixPerspectiveFovLH),
    DX_FN("D3DXMatrixOrthoLH", 5, win_d3dx_real_D3DXMatrixOrthoLH),
    DX_FN("D3DXMatrixDeterminant", 1, win_d3dx_real_D3DXMatrixDeterminant),
    DX_FN("D3DXVec2Length", 1, win_d3dx_real_D3DXVec2Length),
    DX_FN("D3DXVec2Dot", 2, win_d3dx_real_D3DXVec2Dot),
    DX_FN("D3DXVec2Normalize", 2, win_d3dx_real_D3DXVec2Normalize),
    DX_FN("D3DXVec2Add", 3, win_d3dx_real_D3DXVec2Add),
    DX_FN("D3DXVec2Subtract", 3, win_d3dx_real_D3DXVec2Subtract),
    DX_FN("D3DXVec2Scale", 3, win_d3dx_real_D3DXVec2Scale),
    DX_FN("D3DXVec2Lerp", 4, win_d3dx_real_D3DXVec2Lerp),
    DX_FN("D3DXVec2Minimize", 3, win_d3dx_real_D3DXVec2Minimize),
    DX_FN("D3DXVec2Maximize", 3, win_d3dx_real_D3DXVec2Maximize),
    DX_FN("D3DXVec3Length", 1, win_d3dx_real_D3DXVec3Length),
    DX_FN("D3DXVec3Dot", 2, win_d3dx_real_D3DXVec3Dot),
    DX_FN("D3DXVec3Cross", 3, win_d3dx_real_D3DXVec3Cross),
    DX_FN("D3DXVec3Normalize", 2, win_d3dx_real_D3DXVec3Normalize),
    DX_FN("D3DXVec3Add", 3, win_d3dx_real_D3DXVec3Add),
    DX_FN("D3DXVec3Subtract", 3, win_d3dx_real_D3DXVec3Subtract),
    DX_FN("D3DXVec3Scale", 3, win_d3dx_real_D3DXVec3Scale),
    DX_FN("D3DXVec3Lerp", 4, win_d3dx_real_D3DXVec3Lerp),
    DX_FN("D3DXVec3Minimize", 3, win_d3dx_real_D3DXVec3Minimize),
    DX_FN("D3DXVec3Maximize", 3, win_d3dx_real_D3DXVec3Maximize),
    DX_FN("D3DXVec3TransformCoord", 3, win_d3dx_real_D3DXVec3TransformCoord),
    DX_FN("D3DXVec3TransformNormal", 3, win_d3dx_real_D3DXVec3TransformNormal),
    DX_FN("D3DXVec3Transform", 3, win_d3dx_real_D3DXVec3Transform),
    DX_FN("D3DXVec4Length", 1, win_d3dx_real_D3DXVec4Length),
    DX_FN("D3DXVec4Dot", 2, win_d3dx_real_D3DXVec4Dot),
    DX_FN("D3DXVec4Normalize", 2, win_d3dx_real_D3DXVec4Normalize),
    DX_FN("D3DXVec4Add", 3, win_d3dx_real_D3DXVec4Add),
    DX_FN("D3DXVec4Subtract", 3, win_d3dx_real_D3DXVec4Subtract),
    DX_FN("D3DXVec4Scale", 3, win_d3dx_real_D3DXVec4Scale),
    DX_FN("D3DXVec4Lerp", 4, win_d3dx_real_D3DXVec4Lerp),
    DX_FN("D3DXVec4Minimize", 3, win_d3dx_real_D3DXVec4Minimize),
    DX_FN("D3DXVec4Maximize", 3, win_d3dx_real_D3DXVec4Maximize),
    DX_FN("D3DXVec4Transform", 3, win_d3dx_real_D3DXVec4Transform),
    DX_FN("D3DXCreateBuffer", 2, win_d3dx_real_D3DXCreateBuffer),
    DX_FN("D3DXCreateTexture", 8, win_d3dx_real_D3DXCreateTexture),
    DX_FN("D3DXCreateCubeTexture", 7, win_d3dx_real_D3DXCreateCubeTexture),
    DX_FN("D3DXCreateVolumeTexture", 9, win_d3dx_real_D3DXCreateVolumeTexture),
    DX_FN("D3DXCreateMesh", 6, win_d3dx_real_D3DXCreateMesh),
    DX_FN("D3DXCreateMeshFVF", 6, win_d3dx_real_D3DXCreateMeshFVF),
    DX_FN("D3DXCreateEffectPool", 1, win_d3dx_real_D3DXCreateEffectPool),
    /* binkw32: Bink 1.x video (0.15.0). Arg counts match the @N suffix
     * exactly: @4 = 1 arg, @8 = 2, @12 = 3, @16 = 4, @20 = 5, @28 = 7, @44 = 11. */
    B_FN("BinkSetSoundSystem@8", 2, win_bink_set_sound_system),
    B_FN("BinkOpen@8", 2, win_bink_open),
    B_FN("BinkClose@4", 1, win_bink_close),
    B_FN("BinkWait@4", 1, win_bink_wait),
    B_FN("BinkDoFrame@4", 1, win_bink_do_frame),
    B_FN("BinkNextFrame@4", 1, win_bink_next_frame),
    B_FN("BinkCopyToBuffer@28", 7, win_bink_copy_to_buffer),
    B_FN("BinkCopyToBufferRect@44", 11, win_bink_copy_to_buffer_rect),
    B_FN("BinkPause@8", 2, win_bink_pause),
    B_FN("BinkSetVolume@8", 2, win_bink_set_volume),
    B_FN("BinkSetPan@8", 2, win_bink_set_pan),
    B_FN("BinkSetSoundOnOff@8", 2, win_bink_set_sound_on_off),
    B_FN("BinkSetSoundTrack@8", 2, win_bink_set_sound_track),
    B_FN("BinkSetMixBins@16", 4, win_bink_set_mix_bins),
    B_FN("BinkSetMixBinVolumes@16", 4, win_bink_set_mix_bin_volumes),
    B_FN("BinkGoto@12", 3, win_bink_goto),
    B_FN("BinkSetFrameRate@8", 2, win_bink_set_frame_rate),
    B_FN("BinkSetMemory@8", 2, win_bink_set_memory),
    B_FN("BinkGetError@0", 0, win_bink_get_error),
    B_FN("BinkVersion@0", 0, win_bink_version),
    B_FN("BinkSetIOSize@4", 1, win_bink_set_io_size),
    B_FN("BinkShouldSkip@4", 1, win_bink_should_skip),
    B_FN("BinkDDSurfaceType@4", 1, win_bink_dd_surface_type),
    B_FN("BinkSetVideoOnOff@8", 2, win_bink_set_video_on_off),
    B_FN("BinkOpenDirectSound@4", 1, win_bink_open_direct_sound),
    B_FN("BinkOpenMiles@4", 1, win_bink_open_miles),
    B_FN("BinkOpenWaveOut@4", 1, win_bink_open_wave_out),
    B_FN("BinkOpenXAudio2@4", 1, win_bink_open_xaudio2),
    B_FN("BinkLogoAddress@0", 0, win_bink_logo_address),
    B_FN("BinkService@4", 1, win_bink_service),
    B_FN("BinkGetSummary@8", 2, win_bink_get_summary),
    B_FN("BinkGetRects@8", 2, win_bink_get_rects),
    B_FN("BinkRegisterFrameBuffers@12", 3, win_bink_register_frame_buffers),
    B_FN("BinkGetFrameBuffersInfo@8", 2, win_bink_get_frame_buffers_info),
    B_FN("BinkIsSoftwareCursor@12", 3, win_bink_is_software_cursor),
    B_FN("BinkCheckCursor@20", 5, win_bink_check_cursor),
    { NULL, NULL, 0, 0, NULL }
};

/* Argument counts for imported functions we only stub with a safe default.
 * They keep esp balanced on stdcall returns so one missing function does not
 * corrupt the caller's stack. OpenAL32/wsprintf are cdecl and pop no args. */
typedef struct {
    const char *dll;
    const char *name;
    uint8_t nargs;
} Win32StubDef;

static const Win32StubDef g_stub_defs[] = {
    /* KERNEL32 */
    { "kernel32.dll", "ReadFileEx", 5 }, { "kernel32.dll", "WriteFileEx", 5 },
    { "kernel32.dll", "LockFile", 5 }, { "kernel32.dll", "UnlockFile", 5 },
    { "kernel32.dll", "LockFileEx", 6 }, { "kernel32.dll", "UnlockFileEx", 5 },
    { "kernel32.dll", "SetFileInformationByHandle", 4 },
    { "kernel32.dll", "GetFinalPathNameByHandleW", 4 }, { "kernel32.dll", "GetFinalPathNameByHandleA", 4 },
    { "kernel32.dll", "CreateHardLinkW", 3 }, { "kernel32.dll", "CreateHardLinkA", 3 },
    { "kernel32.dll", "CreateSymbolicLinkW", 3 }, { "kernel32.dll", "CreateSymbolicLinkA", 3 },
    { "kernel32.dll", "GetTempFileNameA", 4 }, { "kernel32.dll", "GetVolumePathNameW", 3 },
    { "kernel32.dll", "GetVolumeNameForVolumeMountPointW", 3 },
    { "kernel32.dll", "QueryDosDeviceA", 3 }, { "kernel32.dll", "QueryDosDeviceW", 3 },
    { "kernel32.dll", "GetLogicalDriveStringsA", 2 }, { "kernel32.dll", "GetLogicalDriveStringsW", 2 },
    { "kernel32.dll", "GetDiskFreeSpaceA", 5 }, { "kernel32.dll", "CreateDirectoryExW", 3 },
    { "kernel32.dll", "SearchPathA", 6 }, { "kernel32.dll", "SearchPathW", 6 },
    { "kernel32.dll", "PeekNamedPipe", 6 }, { "kernel32.dll", "CreatePipe", 4 },
    { "kernel32.dll", "CreateNamedPipeA", 11 }, { "kernel32.dll", "CreateNamedPipeW", 11 },
    { "kernel32.dll", "ConnectNamedPipe", 2 }, { "kernel32.dll", "DisconnectNamedPipe", 1 },
    { "kernel32.dll", "WaitNamedPipeA", 2 }, { "kernel32.dll", "WaitNamedPipeW", 2 },
    { "kernel32.dll", "SetNamedPipeHandleState", 4 }, { "kernel32.dll", "TransactNamedPipe", 7 },
    { "kernel32.dll", "GetNamedPipeInfo", 5 }, { "kernel32.dll", "OpenFileMappingW", 3 },
    { "kernel32.dll", "OpenFileMappingA", 3 }, { "kernel32.dll", "MapViewOfFileEx", 6 },
    { "kernel32.dll", "FlushViewOfFile", 2 }, { "kernel32.dll", "VirtualProtectEx", 5 },
    { "kernel32.dll", "VirtualQueryEx", 4 }, { "kernel32.dll", "ReadProcessMemory", 5 },
    { "kernel32.dll", "WriteProcessMemory", 5 }, { "kernel32.dll", "VirtualLock", 2 },
    { "kernel32.dll", "VirtualUnlock", 2 }, { "kernel32.dll", "HeapSetInformation", 4 },
    { "kernel32.dll", "HeapQueryInformation", 5 }, { "kernel32.dll", "HeapLock", 1 },
    { "kernel32.dll", "HeapUnlock", 1 },
    { "kernel32.dll", "InterlockedCompareExchange64", 3 }, { "kernel32.dll", "InterlockedExchange64", 2 },
    { "kernel32.dll", "InterlockedIncrement64", 1 }, { "kernel32.dll", "InterlockedDecrement64", 1 },
    { "kernel32.dll", "InterlockedExchangeAdd64", 2 },
    { "kernel32.dll", "InitializeSRWLock", 1 }, { "kernel32.dll", "AcquireSRWLockExclusive", 1 },
    { "kernel32.dll", "ReleaseSRWLockExclusive", 1 }, { "kernel32.dll", "AcquireSRWLockShared", 1 },
    { "kernel32.dll", "ReleaseSRWLockShared", 1 }, { "kernel32.dll", "InitializeConditionVariable", 1 },
    { "kernel32.dll", "SleepConditionVariableCS", 3 }, { "kernel32.dll", "SleepConditionVariableSRW", 4 },
    { "kernel32.dll", "WakeConditionVariable", 1 }, { "kernel32.dll", "WakeAllConditionVariable", 1 },
    { "kernel32.dll", "InitOnceExecuteOnce", 4 }, { "kernel32.dll", "InitOnceBeginInitialize", 4 },
    { "kernel32.dll", "InitOnceComplete", 3 }, { "kernel32.dll", "InitOnceInitialize", 1 },
    { "kernel32.dll", "SetThreadStackGuarantee", 1 }, { "kernel32.dll", "GetCurrentThreadStackLimits", 2 },
    { "kernel32.dll", "SetThreadDescription", 2 }, { "kernel32.dll", "GetThreadDescription", 2 },
    { "kernel32.dll", "GetThreadId", 1 }, { "kernel32.dll", "GetProcessId", 1 },
    { "kernel32.dll", "TryEnterCriticalSection", 1 },
    { "kernel32.dll", "CreateWaitableTimerA", 3 }, { "kernel32.dll", "CreateWaitableTimerW", 3 },
    { "kernel32.dll", "SetWaitableTimer", 6 }, { "kernel32.dll", "CancelWaitableTimer", 1 },
    { "kernel32.dll", "GetSystemTimePreciseAsFileTime", 1 }, { "kernel32.dll", "GetSystemTimeAdjustment", 3 },
    { "kernel32.dll", "TzSpecificLocalTimeToSystemTime", 3 }, { "kernel32.dll", "SystemTimeToTzSpecificLocalTime", 3 },
    { "kernel32.dll", "FileTimeToDosDateTime", 3 }, { "kernel32.dll", "DosDateTimeToFileTime", 3 },
    { "kernel32.dll", "SetSystemTime", 1 }, { "kernel32.dll", "SetLocalTime", 1 },
    { "kernel32.dll", "GetDynamicTimeZoneInformation", 1 },
    { "kernel32.dll", "QueryThreadCycleTime", 2 }, { "kernel32.dll", "QueryProcessCycleTime", 2 },
    { "kernel32.dll", "CreateJobObjectA", 2 }, { "kernel32.dll", "CreateJobObjectW", 2 },
    { "kernel32.dll", "AssignProcessToJobObject", 2 }, { "kernel32.dll", "SetInformationJobObject", 4 },
    { "kernel32.dll", "QueryInformationJobObject", 5 }, { "kernel32.dll", "GetProcessHandleCount", 2 },
    { "kernel32.dll", "GetProcessWorkingSetSize", 3 }, { "kernel32.dll", "SetProcessWorkingSetSize", 3 },
    { "kernel32.dll", "SetEnvironmentVariableW", 2 },
    { "kernel32.dll", "SetThreadPriorityBoost", 2 }, { "kernel32.dll", "GetThreadPriorityBoost", 2 },
    { "kernel32.dll", "SetThreadIdealProcessor", 2 }, { "kernel32.dll", "GetThreadSelectorEntry", 3 },
    { "kernel32.dll", "VerifyVersionInfoA", 3 }, { "kernel32.dll", "VerifyVersionInfoW", 3 },
    { "kernel32.dll", "VerSetConditionMask", 3 },
    { "kernel32.dll", "GetLogicalProcessorInformation", 2 }, { "kernel32.dll", "GetLogicalProcessorInformationEx", 3 },
    { "kernel32.dll", "GetActiveProcessorCount", 1 }, { "kernel32.dll", "GetMaximumProcessorCount", 1 },
    { "kernel32.dll", "GetActiveProcessorGroupCount", 0 }, { "kernel32.dll", "GetMaximumProcessorGroupCount", 0 },
    { "kernel32.dll", "GetNumaHighestNodeNumber", 1 }, { "kernel32.dll", "GetSystemFirmwareTable", 4 },
    { "kernel32.dll", "EnumSystemFirmwareTables", 3 },
    { "kernel32.dll", "CreateFiber", 2 }, { "kernel32.dll", "DeleteFiber", 1 },
    { "kernel32.dll", "SwitchToFiber", 1 }, { "kernel32.dll", "ConvertThreadToFiber", 1 },
    { "kernel32.dll", "ConvertFiberToThread", 0 }, { "kernel32.dll", "CreateActCtxW", 1 },
    { "kernel32.dll", "CreateActCtxA", 1 }, { "kernel32.dll", "ActivateActCtx", 2 },
    { "kernel32.dll", "DeactivateActCtx", 2 }, { "kernel32.dll", "ReleaseActCtx", 1 },
    { "kernel32.dll", "IsValidLanguageGroup", 2 }, { "kernel32.dll", "EnumSystemLocalesW", 2 },
    { "kernel32.dll", "GetLocaleInfoEx", 4 }, { "kernel32.dll", "GetUserDefaultLocaleName", 2 },
    { "kernel32.dll", "GetSystemDefaultLocaleName", 2 }, { "kernel32.dll", "CompareStringOrdinal", 5 },
    { "kernel32.dll", "FindNLSString", 7 }, { "kernel32.dll", "FindNLSStringEx", 9 },
    { "kernel32.dll", "NormalizeString", 4 }, { "kernel32.dll", "IsNormalizedString", 3 },
    { "kernel32.dll", "FoldStringA", 5 }, { "kernel32.dll", "FoldStringW", 5 },
    { "kernel32.dll", "GetStringTypeExA", 5 }, { "kernel32.dll", "GetStringTypeExW", 5 },
    { "kernel32.dll", "GetDateFormatA", 6 }, { "kernel32.dll", "GetDateFormatW", 6 },
    { "kernel32.dll", "GetDateFormatEx", 7 }, { "kernel32.dll", "GetTimeFormatA", 6 },
    { "kernel32.dll", "GetTimeFormatW", 6 }, { "kernel32.dll", "GetTimeFormatEx", 6 },
    { "kernel32.dll", "GetNumberFormatA", 6 }, { "kernel32.dll", "GetNumberFormatW", 6 },
    { "kernel32.dll", "GetCurrencyFormatA", 6 }, { "kernel32.dll", "GetCurrencyFormatW", 6 },
    { "kernel32.dll", "IsDBCSLeadByte", 1 }, { "kernel32.dll", "IsDBCSLeadByteEx", 2 },
    { "kernel32.dll", "CharNextA", 1 }, { "kernel32.dll", "CharNextW", 1 },
    { "kernel32.dll", "lstrcpynA", 3 }, { "kernel32.dll", "lstrcmpiA", 2 },
    { "kernel32.dll", "MulDiv", 3 }, { "kernel32.dll", "GetProductInfo", 5 },
    { "kernel32.dll", "GetGeoInfoW", 6 }, { "kernel32.dll", "GetGeoInfoA", 6 },
    { "kernel32.dll", "AddDllDirectory", 1 }, { "kernel32.dll", "RemoveDllDirectory", 1 },
    { "kernel32.dll", "SetDllDirectoryA", 1 }, { "kernel32.dll", "SetDllDirectoryW", 1 },
    { "kernel32.dll", "SetDefaultDllDirectories", 1 }, { "kernel32.dll", "GetDllDirectoryW", 2 },
    { "kernel32.dll", "GetDllDirectoryA", 2 }, { "kernel32.dll", "LoadLibraryExA", 3 },
    { "kernel32.dll", "LoadLibraryExW", 3 }, { "kernel32.dll", "FreeLibraryAndExitThread", 2 },
    { "kernel32.dll", "SetFileAttributesA", 2 }, { "kernel32.dll", "SetFileAttributesW", 2 },
    { "kernel32.dll", "SetThreadErrorMode", 2 }, { "kernel32.dll", "GetThreadErrorMode", 0 },
    { "kernel32.dll", "CreateTimerQueue", 0 }, { "kernel32.dll", "CreateTimerQueueTimer", 7 },
    { "kernel32.dll", "DeleteTimerQueueTimer", 3 }, { "kernel32.dll", "DeleteTimerQueue", 1 },
    { "kernel32.dll", "ChangeTimerQueueTimer", 4 }, { "kernel32.dll", "QueueUserWorkItem", 3 },
    { "kernel32.dll", "RegisterWaitForSingleObject", 6 }, { "kernel32.dll", "UnregisterWait", 2 },
    { "kernel32.dll", "UnregisterWaitEx", 2 }, { "kernel32.dll", "CreateThreadpool", 0 },
    { "kernel32.dll", "CloseThreadpool", 1 }, { "kernel32.dll", "CreateThreadpoolWork", 3 },
    { "kernel32.dll", "SubmitThreadpoolWork", 1 }, { "kernel32.dll", "WaitForThreadpoolWorkCallbacks", 2 },
    { "kernel32.dll", "CloseThreadpoolWork", 1 }, { "kernel32.dll", "CreateThreadpoolTimer", 3 },
    { "kernel32.dll", "SetThreadpoolTimer", 4 }, { "kernel32.dll", "WaitForThreadpoolTimerCallbacks", 2 },
    { "kernel32.dll", "CloseThreadpoolTimer", 1 }, { "kernel32.dll", "TrySubmitThreadpoolCallback", 3 },
    { "kernel32.dll", "InitializeThreadpoolEnvironment", 1 }, { "kernel32.dll", "DestroyThreadpoolEnvironment", 1 },
    { "kernel32.dll", "GetSystemTimes", 3 }, { "kernel32.dll", "GetProcessTimes", 5 },
    { "kernel32.dll", "GetThreadTimes", 5 }, { "kernel32.dll", "GetSystemTimePreciseAsFileTime", 1 },
    { "kernel32.dll", "GetCurrentDirectoryW", 2 }, { "kernel32.dll", "GetCurrentDirectoryA", 2 },
    { "kernel32.dll", "OpenFileMappingW", 3 }, { "kernel32.dll", "OpenFileMappingA", 3 },
    { "kernel32.dll", "GetVolumeInformationA", 8 }, { "kernel32.dll", "GetDiskFreeSpaceExA", 4 },
    { "kernel32.dll", "GetDiskFreeSpaceExW", 4 }, { "kernel32.dll", "GetShortPathNameA", 3 },
    { "kernel32.dll", "GetLongPathNameA", 3 }, { "kernel32.dll", "GetFullPathNameA", 4 },
    { "kernel32.dll", "GetTempPathA", 2 }, { "kernel32.dll", "GetTempFileNameW", 4 },
    { "kernel32.dll", "CopyFileA", 3 }, { "kernel32.dll", "MoveFileA", 2 },
    { "kernel32.dll", "MoveFileExA", 3 }, { "kernel32.dll", "GetPrivateProfileStringW", 6 },
    { "kernel32.dll", "GetPrivateProfileIntA", 4 }, { "kernel32.dll", "GetPrivateProfileIntW", 4 },
    { "kernel32.dll", "GetPrivateProfileSectionA", 4 }, { "kernel32.dll", "GetPrivateProfileSectionW", 4 },
    { "kernel32.dll", "GetPrivateProfileSectionNamesA", 3 },
    { "kernel32.dll", "WritePrivateProfileStringA", 4 }, { "kernel32.dll", "WritePrivateProfileStringW", 4 },
    { "kernel32.dll", "GetProfileStringA", 5 }, { "kernel32.dll", "GetProfileStringW", 5 },
    { "kernel32.dll", "GetProfileIntA", 3 }, { "kernel32.dll", "GetProfileIntW", 3 },
    { "kernel32.dll", "WriteProfileStringA", 3 }, { "kernel32.dll", "WriteProfileStringW", 3 },
    { "kernel32.dll", "GetSystemWow64DirectoryA", 2 }, { "kernel32.dll", "GetSystemWow64DirectoryW", 2 },
    { "kernel32.dll", "GetSystemWindowsDirectoryA", 2 }, { "kernel32.dll", "GetSystemWindowsDirectoryW", 2 },
    { "kernel32.dll", "GetUserProfileDirectoryW", 3 }, { "kernel32.dll", "GetUserProfileDirectoryA", 3 },
    { "kernel32.dll", "CreateProcessA", 10 }, { "kernel32.dll", "CreateProcessW", 10 },
    { "kernel32.dll", "WaitForDebugEvent", 2 }, { "kernel32.dll", "ContinueDebugEvent", 3 },
    { "kernel32.dll", "DebugBreak", 0 }, { "kernel32.dll", "DebugBreakProcess", 1 },
    { "kernel32.dll", "SetThreadExecutionState", 1 },
    { "kernel32.dll", "GetSystemPowerStatus", 1 }, { "kernel32.dll", "GetPhysicallyInstalledSystemMemory", 1 },
    { "kernel32.dll", "GlobalMemoryStatusEx", 1 }, { "kernel32.dll", "GetLargePageMinimum", 0 },
    { "kernel32.dll", "GetMemoryErrorHandlingCapabilities", 1 },
    { "kernel32.dll", "GetProcessDEPPolicy", 3 }, { "kernel32.dll", "SetProcessDEPPolicy", 1 },
    { "kernel32.dll", "GetSystemDEPPolicy", 0 }, { "kernel32.dll", "GetProcessMitigationPolicy", 3 },
    { "kernel32.dll", "GetThreadErrorMode", 0 }, { "kernel32.dll", "RaiseFailFastException", 3 },
    { "kernel32.dll", "RtlCaptureContext", 1 }, { "kernel32.dll", "RtlLookupFunctionEntry", 3 },
    { "kernel32.dll", "RtlVirtualUnwind", 8 }, { "kernel32.dll", "RtlPcToFileHeader", 2 },
    { "kernel32.dll", "AddVectoredContinueHandler", 2 }, { "kernel32.dll", "RemoveVectoredContinueHandler", 1 },
    { "kernel32.dll", "SetThreadUILanguage", 1 }, { "kernel32.dll", "GetThreadUILanguage", 0 },
    { "kernel32.dll", "GetUserDefaultUILanguage", 0 }, { "kernel32.dll", "GetSystemDefaultUILanguage", 0 },
    { "kernel32.dll", "GetSystemDefaultLCID", 0 }, { "kernel32.dll", "GetSystemDefaultLangID", 0 },
    { "kernel32.dll", "GetUserDefaultLCID", 0 }, { "kernel32.dll", "GetUserDefaultLangID", 0 },
    { "kernel32.dll", "CompareStringEx", 9 }, { "kernel32.dll", "CompareStringOrdinal", 5 },
    { "kernel32.dll", "LCMapStringEx", 9 }, { "kernel32.dll", "GetLocaleInfoEx", 4 },
    { "kernel32.dll", "EnumSystemLocalesEx", 4 }, { "kernel32.dll", "IsValidLocaleName", 1 },
    { "kernel32.dll", "ResolveLocaleName", 3 },
    { "kernel32.dll", "FindFirstFileExA", 6 }, { "kernel32.dll", "FindFirstFileExW", 6 },
    { "kernel32.dll", "CreateDirectoryW", 2 }, { "kernel32.dll", "GetFileAttributesA", 1 },
    { "kernel32.dll", "GetFileAttributesW", 1 }, { "kernel32.dll", "FindClose", 1 },
    { "kernel32.dll", "MapViewOfFile", 5 }, { "kernel32.dll", "CreateFileMappingW", 6 },
    { "kernel32.dll", "CreateFileMappingA", 6 },
    { "kernel32.dll", "WaitForSingleObject", 2 }, { "kernel32.dll", "WaitForSingleObjectEx", 3 },
    { "kernel32.dll", "Sleep", 1 }, { "kernel32.dll", "SleepEx", 2 },
    { "kernel32.dll", "GetFullPathNameW", 4 }, { "kernel32.dll", "GetShortPathNameW", 3 },
    { "kernel32.dll", "GetTempPathW", 2 }, { "kernel32.dll", "GetTempFileNameW", 4 },
    { "MISSING.dll", "MissingCall", 2 },

    /* USER32 */
    { "user32.dll", "GetMessageW", 4 }, { "user32.dll", "GetMessageA", 4 },
    { "user32.dll", "PeekMessageW", 5 }, { "user32.dll", "PeekMessageA", 5 },
    { "user32.dll", "TranslateMessage", 1 }, { "user32.dll", "TranslateAcceleratorA", 3 },
    { "user32.dll", "TranslateAcceleratorW", 3 },
    { "user32.dll", "GetKeyboardLayout", 1 }, { "user32.dll", "GetKeyboardLayoutList", 2 },
    { "user32.dll", "GetKeyboardLayoutNameW", 1 }, { "user32.dll", "GetKeyboardLayoutNameA", 1 },
    { "user32.dll", "MapVirtualKeyW", 2 }, { "user32.dll", "MapVirtualKeyA", 2 },
    { "user32.dll", "MapVirtualKeyExW", 3 }, { "user32.dll", "MapVirtualKeyExA", 3 },
    { "user32.dll", "VkKeyScanW", 1 }, { "user32.dll", "VkKeyScanA", 1 },
    { "user32.dll", "VkKeyScanExW", 2 }, { "user32.dll", "VkKeyScanExA", 2 },
    { "user32.dll", "ToAscii", 5 }, { "user32.dll", "ToAsciiEx", 6 },
    { "user32.dll", "ToUnicode", 5 }, { "user32.dll", "ToUnicodeEx", 6 },
    { "user32.dll", "GetKeyNameTextW", 3 }, { "user32.dll", "GetKeyNameTextA", 3 },
    { "user32.dll", "SetKeyboardState", 1 }, { "user32.dll", "RegisterHotKey", 4 },
    { "user32.dll", "UnregisterHotKey", 2 },
    { "user32.dll", "CreateWindowA", 11 }, { "user32.dll", "CreateWindowW", 11 },
    { "user32.dll", "GetClassInfoExW", 3 }, { "user32.dll", "GetClassInfoExA", 3 },
    { "user32.dll", "GetClassInfoW", 3 }, { "user32.dll", "GetClassInfoA", 3 },
    { "user32.dll", "GetClassLongPtrW", 2 }, { "user32.dll", "GetClassLongPtrA", 2 },
    { "user32.dll", "SetClassLongPtrW", 3 }, { "user32.dll", "SetClassLongPtrA", 3 },
    { "user32.dll", "GetWindowLongPtrW", 2 }, { "user32.dll", "GetWindowLongPtrA", 2 },
    { "user32.dll", "SetWindowLongPtrW", 3 }, { "user32.dll", "SetWindowLongPtrA", 3 },
    { "user32.dll", "GetWindowTextLengthW", 1 }, { "user32.dll", "GetWindowTextLengthA", 1 },
    { "user32.dll", "MoveWindow", 6 }, { "user32.dll", "SetWindowPlacement", 2 },
    { "user32.dll", "GetWindowPlacement", 2 }, { "user32.dll", "IsZoomed", 1 },
    { "user32.dll", "GetWindowInfo", 2 }, { "user32.dll", "GetTitleBarInfo", 2 },
    { "user32.dll", "SetLayeredWindowAttributes", 4 }, { "user32.dll", "UpdateLayeredWindow", 9 },
    { "user32.dll", "GetLayeredWindowAttributes", 4 }, { "user32.dll", "SetWindowRgn", 3 },
    { "user32.dll", "GetWindowRgn", 2 }, { "user32.dll", "SetParent", 2 },
    { "user32.dll", "GetAncestor", 2 }, { "user32.dll", "GetLastActivePopup", 1 },
    { "user32.dll", "AllowSetForegroundWindow", 1 }, { "user32.dll", "LockSetForegroundWindow", 1 },
    { "user32.dll", "GetQueueStatus", 1 }, { "user32.dll", "MsgWaitForMultipleObjectsEx", 6 },
    { "user32.dll", "WaitMessage", 0 }, { "user32.dll", "PostMessageW", 4 },
    { "user32.dll", "PostMessageA", 4 }, { "user32.dll", "SendMessageTimeoutW", 7 },
    { "user32.dll", "SendMessageTimeoutA", 7 }, { "user32.dll", "SendNotifyMessageW", 4 },
    { "user32.dll", "SendNotifyMessageA", 4 }, { "user32.dll", "PostThreadMessageW", 4 },
    { "user32.dll", "GetMessageExtraInfo", 0 }, { "user32.dll", "SetMessageExtraInfo", 1 },
    { "user32.dll", "GetInputState", 0 }, { "user32.dll", "MessageBeep", 1 },
    { "user32.dll", "FlashWindow", 2 }, { "user32.dll", "FlashWindowEx", 1 },
    { "user32.dll", "LoadIconA", 2 }, { "user32.dll", "LoadCursorA", 2 },
    { "user32.dll", "LoadImageA", 6 }, { "user32.dll", "CopyIcon", 1 },
    { "user32.dll", "GetIconInfoExW", 2 }, { "user32.dll", "GetIconInfoExA", 2 },
    { "user32.dll", "DrawIcon", 4 }, { "user32.dll", "DrawIconEx", 9 },
    { "user32.dll", "LoadBitmapW", 2 }, { "user32.dll", "LoadBitmapA", 2 },
    { "user32.dll", "LoadMenuW", 2 }, { "user32.dll", "LoadMenuA", 2 },
    { "user32.dll", "CreateMenu", 0 }, { "user32.dll", "CreatePopupMenu", 0 },
    { "user32.dll", "AppendMenuW", 4 }, { "user32.dll", "AppendMenuA", 4 },
    { "user32.dll", "InsertMenuW", 5 }, { "user32.dll", "InsertMenuA", 5 },
    { "user32.dll", "ModifyMenuW", 5 }, { "user32.dll", "ModifyMenuA", 5 },
    { "user32.dll", "DeleteMenu", 3 }, { "user32.dll", "RemoveMenu", 3 },
    { "user32.dll", "SetMenu", 2 }, { "user32.dll", "GetMenu", 1 },
    { "user32.dll", "GetSubMenu", 2 }, { "user32.dll", "TrackPopupMenu", 7 },
    { "user32.dll", "TrackPopupMenuEx", 6 }, { "user32.dll", "CheckMenuItem", 3 },
    { "user32.dll", "EnableMenuItem", 3 }, { "user32.dll", "SetMenuItemInfoW", 4 },
    { "user32.dll", "SetMenuItemInfoA", 4 }, { "user32.dll", "GetMenuItemInfoW", 4 },
    { "user32.dll", "GetMenuItemInfoA", 4 }, { "user32.dll", "DrawMenuBar", 1 },
    { "user32.dll", "GetSystemMenu", 2 }, { "user32.dll", "GetMenuItemCount", 1 },
    { "user32.dll", "SystemParametersInfoW", 4 }, { "user32.dll", "SystemParametersInfoA", 4 },
    { "user32.dll", "DrawTextW", 5 }, { "user32.dll", "DrawTextA", 5 },
    { "user32.dll", "DrawTextExW", 6 }, { "user32.dll", "DrawTextExA", 6 },
    { "user32.dll", "FillRect", 3 }, { "user32.dll", "FrameRect", 3 },
    { "user32.dll", "InvalidateRect", 3 }, { "user32.dll", "ValidateRect", 2 },
    { "user32.dll", "RedrawWindow", 4 }, { "user32.dll", "BeginPaint", 2 },
    { "user32.dll", "EndPaint", 2 }, { "user32.dll", "GetUpdateRect", 3 },
    { "user32.dll", "GetDCEx", 3 }, { "user32.dll", "GetWindowDC", 1 },
    { "user32.dll", "SetCursor", 1 }, { "user32.dll", "ClipCursor", 1 },
    { "user32.dll", "GetClipCursor", 1 }, { "user32.dll", "CreateDialogParamW", 5 },
    { "user32.dll", "CreateDialogParamA", 5 }, { "user32.dll", "DialogBoxParamA", 5 },
    { "user32.dll", "IsDialogMessageW", 2 }, { "user32.dll", "IsDialogMessageA", 2 },
    { "user32.dll", "GetDlgItemTextW", 4 }, { "user32.dll", "GetDlgItemTextA", 4 },
    { "user32.dll", "SetDlgItemTextW", 3 }, { "user32.dll", "SetDlgItemTextA", 3 },
    { "user32.dll", "GetDlgItemInt", 4 }, { "user32.dll", "SetDlgItemInt", 4 },
    { "user32.dll", "CheckDlgButton", 3 }, { "user32.dll", "IsDlgButtonChecked", 2 },
    { "user32.dll", "SendDlgItemMessageW", 5 }, { "user32.dll", "SendDlgItemMessageA", 5 },
    { "user32.dll", "GetDlgCtrlID", 1 }, { "user32.dll", "GetWindowThreadProcessId", 2 },
    { "user32.dll", "AttachThreadInput", 3 }, { "user32.dll", "RegisterClipboardFormatW", 1 },
    { "user32.dll", "RegisterClipboardFormatA", 1 }, { "user32.dll", "GetClipboardFormatNameW", 4 },
    { "user32.dll", "GetClipboardFormatNameA", 4 }, { "user32.dll", "EnumClipboardFormats", 1 },
    { "user32.dll", "CountClipboardFormats", 0 }, { "user32.dll", "EnumWindows", 2 },
    { "user32.dll", "EnumChildWindows", 3 }, { "user32.dll", "EnumThreadWindows", 3 },
    { "user32.dll", "EnumDesktopWindows", 3 }, { "user32.dll", "GetPropW", 2 },
    { "user32.dll", "GetPropA", 2 }, { "user32.dll", "SetPropW", 3 },
    { "user32.dll", "SetPropA", 3 }, { "user32.dll", "RemovePropW", 2 },
    { "user32.dll", "RemovePropA", 2 }, { "user32.dll", "GetRawInputData", 6 },
    { "user32.dll", "RegisterRawInputDevices", 3 }, { "user32.dll", "GetRawInputDeviceList", 3 },
    { "user32.dll", "GetRawInputDeviceInfoW", 4 }, { "user32.dll", "GetRawInputDeviceInfoA", 4 },
    { "user32.dll", "ChangeDisplaySettingsW", 2 }, { "user32.dll", "ChangeDisplaySettingsA", 2 },
    { "user32.dll", "ChangeDisplaySettingsExW", 5 }, { "user32.dll", "ChangeDisplaySettingsExA", 5 },
    { "user32.dll", "EnumDisplaySettingsW", 3 }, { "user32.dll", "EnumDisplaySettingsA", 3 },
    { "user32.dll", "EnumDisplaySettingsExW", 4 }, { "user32.dll", "EnumDisplaySettingsExA", 4 },
    { "user32.dll", "GetMonitorInfoW", 2 }, { "user32.dll", "GetMonitorInfoA", 2 },
    { "user32.dll", "MonitorFromWindow", 2 }, { "user32.dll", "MonitorFromRect", 2 },
    { "user32.dll", "MonitorFromPoint", 3 }, { "user32.dll", "EnumDisplayMonitors", 4 },
    { "user32.dll", "GetGuiResources", 2 }, { "user32.dll", "BlockInput", 1 },
    { "user32.dll", "SetProcessDPIAware", 0 }, { "user32.dll", "IsProcessDPIAware", 0 },
    { "user32.dll", "FindWindowW", 2 }, { "user32.dll", "FindWindowA", 2 },
    { "user32.dll", "FindWindowExA", 4 }, { "user32.dll", "GetWindowThreadProcessId", 2 },
    { "user32.dll", "GetWindowModuleFileNameW", 3 }, { "user32.dll", "GetWindowModuleFileNameA", 3 },
    { "user32.dll", "SetWindowPos", 7 }, { "user32.dll", "SetWindowTextA", 2 },
    { "user32.dll", "SetWindowTextW", 2 }, { "user32.dll", "GetWindowRect", 2 },
    { "user32.dll", "GetClientRect", 2 }, { "user32.dll", "ClientToScreen", 2 },
    { "user32.dll", "GetDesktopWindow", 0 }, { "user32.dll", "GetFocus", 0 },
    { "user32.dll", "SetFocus", 1 }, { "user32.dll", "ShowCursor", 1 },
    { "user32.dll", "SetCursorPos", 2 }, { "user32.dll", "SetTimer", 4 },
    { "user32.dll", "KillTimer", 2 }, { "user32.dll", "GetWindowLongW", 2 },
    { "user32.dll", "GetWindowLongA", 2 }, { "user32.dll", "SetWindowLongW", 3 },
    { "user32.dll", "SetWindowLongA", 3 }, { "user32.dll", "GetAsyncKeyState", 1 },
    { "user32.dll", "CharUpperW", 1 }, { "user32.dll", "CharLowerW", 1 },
    { "user32.dll", "CharUpperA", 1 }, { "user32.dll", "CharLowerA", 1 },
    { "user32.dll", "MessageBoxW", 4 }, { "user32.dll", "MessageBoxA", 4 },
    { "user32.dll", "DefWindowProcW", 4 }, { "user32.dll", "DefWindowProcA", 4 },

    /* GDI32 */
    { "gdi32.dll", "GetDCOrgEx", 2 }, { "gdi32.dll", "SaveDC", 1 },
    { "gdi32.dll", "RestoreDC", 2 }, { "gdi32.dll", "SetMapMode", 2 },
    { "gdi32.dll", "GetMapMode", 1 }, { "gdi32.dll", "SetWindowOrgEx", 5 },
    { "gdi32.dll", "SetViewportOrgEx", 5 }, { "gdi32.dll", "SetBrushOrgEx", 4 },
    { "gdi32.dll", "GetBrushOrgEx", 2 }, { "gdi32.dll", "GetWindowOrgEx", 2 },
    { "gdi32.dll", "GetViewportOrgEx", 2 }, { "gdi32.dll", "SetWindowExtEx", 4 },
    { "gdi32.dll", "SetViewportExtEx", 4 }, { "gdi32.dll", "GetWindowExtEx", 2 },
    { "gdi32.dll", "GetViewportExtEx", 2 }, { "gdi32.dll", "CreateBrushIndirect", 1 },
    { "gdi32.dll", "CreateHatchBrush", 2 }, { "gdi32.dll", "CreatePatternBrush", 1 },
    { "gdi32.dll", "CreatePenIndirect", 1 }, { "gdi32.dll", "CreateDIBPatternBrushPt", 2 },
    { "gdi32.dll", "ExtCreatePen", 5 }, { "gdi32.dll", "GetDIBColorTable", 4 },
    { "gdi32.dll", "SetDIBColorTable", 4 }, { "gdi32.dll", "GetNearestPaletteIndex", 2 },
    { "gdi32.dll", "GetPaletteEntries", 4 }, { "gdi32.dll", "SetPaletteEntries", 4 },
    { "gdi32.dll", "ResizePalette", 2 }, { "gdi32.dll", "AnimatePalette", 4 },
    { "gdi32.dll", "CreateHalftonePalette", 1 }, { "gdi32.dll", "GetSystemPaletteEntries", 4 },
    { "gdi32.dll", "GetSystemPaletteUse", 1 }, { "gdi32.dll", "GetTextColor", 1 },
    { "gdi32.dll", "GetBkColor", 1 }, { "gdi32.dll", "GetBkMode", 1 },
    { "gdi32.dll", "GetTextExtentPoint32A", 4 }, { "gdi32.dll", "GetTextExtentPointA", 4 },
    { "gdi32.dll", "GetTextExtentExPointW", 7 }, { "gdi32.dll", "GetCharABCWidthsW", 4 },
    { "gdi32.dll", "GetCharABCWidthsA", 4 }, { "gdi32.dll", "GetFontLanguageInfo", 1 },
    { "gdi32.dll", "GetGlyphOutlineW", 8 }, { "gdi32.dll", "GetGlyphOutlineA", 8 },
    { "gdi32.dll", "GetKerningPairsW", 3 }, { "gdi32.dll", "GetOutlineTextMetricsW", 3 },
    { "gdi32.dll", "GetTextMetricsW", 2 }, { "gdi32.dll", "GetTextMetricsA", 2 },
    { "gdi32.dll", "GetTextFaceW", 3 }, { "gdi32.dll", "SetTextAlign", 2 },
    { "gdi32.dll", "GetTextAlign", 1 }, { "gdi32.dll", "SetTextJustification", 3 },
    { "gdi32.dll", "GdiFlush", 0 }, { "gdi32.dll", "GdiSetBatchLimit", 1 },
    { "gdi32.dll", "GdiGetBatchLimit", 0 }, { "gdi32.dll", "GdiAlphaBlend", 11 },
    { "gdi32.dll", "AlphaBlend", 11 }, { "gdi32.dll", "TransparentBlt", 11 },
    { "gdi32.dll", "MaskBlt", 12 }, { "gdi32.dll", "PlgBlt", 10 },
    { "gdi32.dll", "PatBlt", 6 }, { "gdi32.dll", "InvertRect", 2 },
    { "gdi32.dll", "FillRgn", 3 }, { "gdi32.dll", "FrameRgn", 5 },
    { "gdi32.dll", "PaintRgn", 2 }, { "gdi32.dll", "BeginPath", 1 },
    { "gdi32.dll", "EndPath", 1 }, { "gdi32.dll", "CloseFigure", 1 },
    { "gdi32.dll", "StrokePath", 1 }, { "gdi32.dll", "FillPath", 1 },
    { "gdi32.dll", "StrokeAndFillPath", 1 }, { "gdi32.dll", "GetClipRgn", 2 },
    { "gdi32.dll", "ExtSelectClipRgn", 3 }, { "gdi32.dll", "OffsetRgn", 3 },
    { "gdi32.dll", "GetRgnBox", 2 }, { "gdi32.dll", "PtInRegion", 3 },
    { "gdi32.dll", "RectInRegion", 2 }, { "gdi32.dll", "CreateRectRgnIndirect", 1 },
    { "gdi32.dll", "CreateEllipticRgn", 4 }, { "gdi32.dll", "CreateEllipticRgnIndirect", 1 },
    { "gdi32.dll", "CreatePolygonRgn", 3 }, { "gdi32.dll", "CreatePolyPolygonRgn", 4 },
    { "gdi32.dll", "MoveToEx", 4 }, { "gdi32.dll", "LineTo", 3 },
    { "gdi32.dll", "Polyline", 3 }, { "gdi32.dll", "Polygon", 3 },
    { "gdi32.dll", "PolyPolyline", 4 }, { "gdi32.dll", "PolyPolygon", 4 },
    { "gdi32.dll", "PolyBezier", 3 }, { "gdi32.dll", "PolyBezierTo", 3 },
    { "gdi32.dll", "Arc", 9 }, { "gdi32.dll", "Chord", 9 },
    { "gdi32.dll", "Pie", 9 }, { "gdi32.dll", "Rectangle", 5 },
    { "gdi32.dll", "RoundRect", 7 }, { "gdi32.dll", "Ellipse", 5 },
    { "gdi32.dll", "AngleArc", 6 }, { "gdi32.dll", "SetArcDirection", 2 },
    { "gdi32.dll", "SetPixelV", 4 }, { "gdi32.dll", "CreateBitmapIndirect", 1 },
    { "gdi32.dll", "GetBitmapDimensionEx", 2 }, { "gdi32.dll", "SetBitmapDimensionEx", 4 },
    { "gdi32.dll", "SetBitmapBits", 3 }, { "gdi32.dll", "StartDocW", 2 },
    { "gdi32.dll", "StartDocA", 2 }, { "gdi32.dll", "EndDoc", 1 },
    { "gdi32.dll", "StartPage", 1 }, { "gdi32.dll", "EndPage", 1 },
    { "gdi32.dll", "AbortDoc", 1 }, { "gdi32.dll", "SetAbortProc", 2 },
    { "gdi32.dll", "Escape", 5 }, { "gdi32.dll", "ExtEscape", 6 },
    { "gdi32.dll", "ChoosePixelFormat", 2 }, { "gdi32.dll", "DescribePixelFormat", 5 },
    { "gdi32.dll", "SetPixelFormat", 3 }, { "gdi32.dll", "SwapBuffers", 1 },
    { "gdi32.dll", "SetDCBrushColor", 2 }, { "gdi32.dll", "GetDCBrushColor", 1 },
    { "gdi32.dll", "SetDCPenColor", 2 }, { "gdi32.dll", "GetDCPenColor", 1 },
    { "gdi32.dll", "AddFontResourceW", 1 }, { "gdi32.dll", "AddFontResourceA", 1 },
    { "gdi32.dll", "RemoveFontResourceW", 1 }, { "gdi32.dll", "RemoveFontResourceA", 1 },
    { "gdi32.dll", "EnumFontFamiliesExW", 5 }, { "gdi32.dll", "EnumFontFamiliesExA", 5 },
    { "gdi32.dll", "GetTextCharset", 1 }, { "gdi32.dll", "CreateEnhMetaFileW", 2 },
    { "gdi32.dll", "CreateEnhMetaFileA", 2 }, { "gdi32.dll", "CloseEnhMetaFile", 1 },
    { "gdi32.dll", "DeleteEnhMetaFile", 1 }, { "gdi32.dll", "GdiComment", 3 },
    { "gdi32.dll", "GetDeviceCaps", 2 }, { "gdi32.dll", "GetDIBits", 7 },
    { "gdi32.dll", "CreateDIBSection", 6 }, { "gdi32.dll", "CreateCompatibleDC", 1 },
    { "gdi32.dll", "CreateCompatibleBitmap", 3 }, { "gdi32.dll", "SelectObject", 2 },
    { "gdi32.dll", "DeleteObject", 1 }, { "gdi32.dll", "DeleteDC", 1 },
    { "gdi32.dll", "GetStockObject", 1 }, { "gdi32.dll", "BitBlt", 9 },
    { "gdi32.dll", "StretchBlt", 11 }, { "gdi32.dll", "StretchDIBits", 13 },

    /* ADVAPI32 */
    { "advapi32.dll", "RegSetValueA", 5 }, { "advapi32.dll", "RegSetValueW", 5 },
    { "advapi32.dll", "RegEnumKeyA", 4 }, { "advapi32.dll", "RegEnumKeyW", 4 },
    { "advapi32.dll", "RegQueryMultipleValuesW", 5 }, { "advapi32.dll", "RegQueryMultipleValuesA", 5 },
    { "advapi32.dll", "RegSaveKeyW", 3 }, { "advapi32.dll", "RegSaveKeyA", 3 },
    { "advapi32.dll", "RegRestoreKeyW", 3 }, { "advapi32.dll", "RegRestoreKeyA", 3 },
    { "advapi32.dll", "RegLoadKeyW", 3 }, { "advapi32.dll", "RegLoadKeyA", 3 },
    { "advapi32.dll", "RegUnLoadKeyW", 2 }, { "advapi32.dll", "RegUnLoadKeyA", 2 },
    { "advapi32.dll", "RegNotifyChangeKeyValue", 5 }, { "advapi32.dll", "RegGetValueW", 7 },
    { "advapi32.dll", "RegGetValueA", 7 }, { "advapi32.dll", "RegDeleteTreeW", 2 },
    { "advapi32.dll", "RegDeleteTreeA", 2 }, { "advapi32.dll", "RegCopyTreeW", 3 },
    { "advapi32.dll", "RegCopyTreeA", 3 },
    { "advapi32.dll", "OpenSCManagerA", 3 }, { "advapi32.dll", "OpenSCManagerW", 3 },
    { "advapi32.dll", "CloseServiceHandle", 1 }, { "advapi32.dll", "OpenServiceA", 3 },
    { "advapi32.dll", "OpenServiceW", 3 }, { "advapi32.dll", "QueryServiceStatusEx", 4 },
    { "advapi32.dll", "QueryServiceStatus", 2 }, { "advapi32.dll", "StartServiceA", 3 },
    { "advapi32.dll", "StartServiceW", 3 }, { "advapi32.dll", "ControlService", 3 },
    { "advapi32.dll", "CreateServiceW", 11 }, { "advapi32.dll", "CreateServiceA", 11 },
    { "advapi32.dll", "DeleteService", 1 }, { "advapi32.dll", "OpenEventLogA", 2 },
    { "advapi32.dll", "OpenEventLogW", 2 }, { "advapi32.dll", "CloseEventLog", 1 },
    { "advapi32.dll", "ReadEventLogA", 7 }, { "advapi32.dll", "ReadEventLogW", 7 },
    { "advapi32.dll", "GetNumberOfEventLogRecords", 2 }, { "advapi32.dll", "GetOldestEventLogRecord", 2 },
    { "advapi32.dll", "NotifyChangeEventLog", 2 },
    { "advapi32.dll", "InitializeAcl", 3 }, { "advapi32.dll", "AddAccessAllowedAce", 4 },
    { "advapi32.dll", "AddAccessDeniedAce", 4 }, { "advapi32.dll", "AddAccessAllowedAceEx", 6 },
    { "advapi32.dll", "AddAccessDeniedAceEx", 6 }, { "advapi32.dll", "DeleteAce", 2 },
    { "advapi32.dll", "GetAce", 3 }, { "advapi32.dll", "FindFirstFreeAce", 2 },
    { "advapi32.dll", "SetSecurityDescriptorOwner", 3 }, { "advapi32.dll", "SetSecurityDescriptorGroup", 3 },
    { "advapi32.dll", "SetSecurityDescriptorSacl", 4 }, { "advapi32.dll", "GetSecurityDescriptorDacl", 4 },
    { "advapi32.dll", "GetSecurityDescriptorOwner", 3 }, { "advapi32.dll", "GetSecurityDescriptorGroup", 3 },
    { "advapi32.dll", "GetSecurityDescriptorSacl", 4 }, { "advapi32.dll", "IsValidSecurityDescriptor", 1 },
    { "advapi32.dll", "SetFileSecurityW", 3 }, { "advapi32.dll", "SetFileSecurityA", 3 },
    { "advapi32.dll", "GetFileSecurityW", 5 }, { "advapi32.dll", "GetFileSecurityA", 5 },
    { "advapi32.dll", "GetNamedSecurityInfoW", 8 }, { "advapi32.dll", "GetNamedSecurityInfoA", 8 },
    { "advapi32.dll", "SetNamedSecurityInfoW", 7 }, { "advapi32.dll", "SetNamedSecurityInfoA", 7 },
    { "advapi32.dll", "ImpersonateSelf", 1 }, { "advapi32.dll", "RevertToSelf", 0 },
    { "advapi32.dll", "DuplicateToken", 3 }, { "advapi32.dll", "DuplicateTokenEx", 6 },
    { "advapi32.dll", "SetThreadToken", 2 }, { "advapi32.dll", "OpenThreadToken", 4 },
    { "advapi32.dll", "AccessCheck", 7 }, { "advapi32.dll", "LookupAccountNameW", 7 },
    { "advapi32.dll", "LookupAccountNameA", 7 }, { "advapi32.dll", "LookupAccountSidW", 7 },
    { "advapi32.dll", "LookupAccountSidA", 7 }, { "advapi32.dll", "GetSidSubAuthority", 2 },
    { "advapi32.dll", "GetSidSubAuthorityCount", 1 }, { "advapi32.dll", "GetSidIdentifierAuthority", 1 },
    { "advapi32.dll", "IsWellKnownSid", 2 }, { "advapi32.dll", "ConvertStringSidToSidW", 2 },
    { "advapi32.dll", "ConvertStringSidToSidA", 2 }, { "advapi32.dll", "GetWindowsAccountDomainSid", 2 },
    { "advapi32.dll", "CreateWellKnownSid", 4 },
    { "advapi32.dll", "SystemFunction040", 3 }, { "advapi32.dll", "SystemFunction041", 3 },
    { "advapi32.dll", "RtlEncryptMemory", 3 }, { "advapi32.dll", "RtlDecryptMemory", 3 },
    { "advapi32.dll", "RtlGenRandom", 2 },
    { "advapi32.dll", "GetUserNameExW", 2 }, { "advapi32.dll", "GetUserNameExA", 2 },
    { "advapi32.dll", "GetComputerNameExW", 3 }, { "advapi32.dll", "GetComputerNameExA", 3 },
    { "advapi32.dll", "ExitWindowsEx", 2 }, { "advapi32.dll", "LockWorkStation", 0 },
    { "advapi32.dll", "FindFirstChangeNotificationW", 3 }, { "advapi32.dll", "FindFirstChangeNotificationA", 3 },
    { "advapi32.dll", "FindNextChangeNotification", 1 }, { "advapi32.dll", "FindCloseChangeNotification", 1 },
    { "advapi32.dll", "ReadDirectoryChangesW", 8 },
    { "advapi32.dll", "EventActivityIdControl", 2 }, { "advapi32.dll", "EventWriteTransfer", 6 },
    { "advapi32.dll", "EventSetInformation", 4 }, { "advapi32.dll", "EventEnabled", 2 },
    { "advapi32.dll", "EventWriteString", 5 }, { "advapi32.dll", "EventWriteEx", 8 },
    { "advapi32.dll", "EventRegister", 4 }, { "advapi32.dll", "EventWrite", 4 },
    { "advapi32.dll", "CryptCreateHash", 5 }, { "advapi32.dll", "CryptHashData", 4 },
    { "advapi32.dll", "CryptGetHashParam", 5 }, { "advapi32.dll", "CryptDestroyHash", 1 },
    { "advapi32.dll", "CryptDeriveKey", 5 }, { "advapi32.dll", "CryptDestroyKey", 1 },
    { "advapi32.dll", "CryptEncrypt", 7 }, { "advapi32.dll", "CryptDecrypt", 7 },
    { "advapi32.dll", "CryptImportKey", 6 }, { "advapi32.dll", "CryptExportKey", 6 },
    { "advapi32.dll", "CryptSetKeyParam", 4 }, { "advapi32.dll", "CryptGetKeyParam", 5 },
    { "advapi32.dll", "CryptSetHashParam", 4 }, { "advapi32.dll", "CryptGetProvParam", 5 },
    { "advapi32.dll", "CryptSetProvParam", 4 },

    /* SHELL32 / SHFOLDER / VERSION */
    { "shell32.dll", "SHGetFolderPathAndSubDirW", 6 }, { "shell32.dll", "SHGetKnownFolderPath", 4 },
    { "shell32.dll", "SHCreateDirectoryExW", 3 }, { "shell32.dll", "SHCreateDirectoryExA", 3 },
    { "shell32.dll", "SHBrowseForFolderW", 1 }, { "shell32.dll", "SHBrowseForFolderA", 1 },
    { "shell32.dll", "SHGetPathFromIDListW", 2 }, { "shell32.dll", "SHGetPathFromIDListA", 2 },
    { "shell32.dll", "SHGetSpecialFolderLocation", 3 }, { "shell32.dll", "ShellExecuteExW", 1 },
    { "shell32.dll", "ShellExecuteExA", 1 }, { "shell32.dll", "Shell_NotifyIconW", 2 },
    { "shell32.dll", "Shell_NotifyIconA", 2 }, { "shell32.dll", "ExtractIconW", 3 },
    { "shell32.dll", "ExtractIconA", 3 }, { "shell32.dll", "ExtractIconExW", 5 },
    { "shell32.dll", "ExtractIconExA", 5 }, { "shell32.dll", "DragQueryFileW", 4 },
    { "shell32.dll", "DragQueryFileA", 4 }, { "shell32.dll", "DragQueryPoint", 2 },
    { "shell32.dll", "DragFinish", 1 }, { "shell32.dll", "DragAcceptFiles", 2 },
    { "shell32.dll", "SHGetFileInfoW", 5 }, { "shell32.dll", "SHGetFileInfoA", 5 },
    { "shell32.dll", "SHGetDiskFreeSpaceExW", 4 }, { "shell32.dll", "SHGetDiskFreeSpaceExA", 4 },
    { "shell32.dll", "SHChangeNotify", 4 }, { "shell32.dll", "SHAddToRecentDocs", 2 },
    { "shell32.dll", "DuplicateIcon", 1 }, { "shell32.dll", "FindExecutableW", 3 },
    { "shell32.dll", "FindExecutableA", 3 }, { "shell32.dll", "IsUserAnAdmin", 0 },
    { "shell32.dll", "SHGetSpecialFolderPathA", 4 }, { "shell32.dll", "SHGetFolderPathA", 5 },
    { "version.dll", "GetFileVersionInfoSizeExW", 3 }, { "version.dll", "GetFileVersionInfoSizeExA", 3 },
    { "version.dll", "GetFileVersionInfoExW", 5 }, { "version.dll", "GetFileVersionInfoExA", 5 },
    { "version.dll", "VerLanguageNameW", 3 }, { "version.dll", "VerLanguageNameA", 3 },

    /* OLE32 / OLEAUT32 */
    { "ole32.dll", "CoCreateInstanceEx", 6 }, { "ole32.dll", "CoGetClassObject", 5 },
    { "ole32.dll", "CoRegisterClassObject", 5 }, { "ole32.dll", "CoRevokeClassObject", 1 },
    { "ole32.dll", "CoSetProxyBlanket", 10 }, { "ole32.dll", "CoInitializeSecurity", 9 },
    { "ole32.dll", "CoTaskMemRealloc", 2 }, { "ole32.dll", "CoGetMalloc", 2 },
    { "ole32.dll", "CoFreeUnusedLibraries", 0 }, { "ole32.dll", "OleInitialize", 1 },
    { "ole32.dll", "OleUninitialize", 0 }, { "ole32.dll", "CLSIDFromString", 2 },
    { "ole32.dll", "CLSIDFromProgID", 2 }, { "ole32.dll", "StringFromCLSID", 2 },
    { "ole32.dll", "StringFromGUID2", 3 }, { "ole32.dll", "CoCreateFreeThreadedMarshaler", 2 },
    { "ole32.dll", "CreateStreamOnHGlobal", 3 }, { "ole32.dll", "CoGetCurrentProcess", 0 },
    { "ole32.dll", "CoWaitForMultipleHandles", 5 },
    { "OLEAUT32.dll", "SysReAllocString", 2 }, { "OLEAUT32.dll", "SysReAllocStringLen", 3 },
    { "OLEAUT32.dll", "SysAllocStringByteLen", 2 }, { "OLEAUT32.dll", "VariantCopyInd", 2 },
    { "OLEAUT32.dll", "VariantChangeTypeEx", 5 }, { "OLEAUT32.dll", "DispGetIDsOfNames", 4 },
    { "OLEAUT32.dll", "DispInvoke", 6 }, { "OLEAUT32.dll", "DispGetParam", 5 },
    { "OLEAUT32.dll", "DispFreeException", 1 }, { "OLEAUT32.dll", "GetErrorInfo", 2 },
    { "OLEAUT32.dll", "SetErrorInfo", 2 }, { "OLEAUT32.dll", "CreateErrorInfo", 1 },
    { "OLEAUT32.dll", "LoadTypeLib", 2 }, { "OLEAUT32.dll", "LoadTypeLibEx", 3 },
    { "OLEAUT32.dll", "RegisterTypeLib", 3 }, { "OLEAUT32.dll", "UnRegisterTypeLib", 7 },
    { "OLEAUT32.dll", "SafeArrayCreateVector", 3 }, { "OLEAUT32.dll", "SafeArrayCopy", 2 },
    { "OLEAUT32.dll", "SafeArrayLock", 1 }, { "OLEAUT32.dll", "SafeArrayUnlock", 1 },
    { "OLEAUT32.dll", "SafeArrayPutElement", 3 }, { "OLEAUT32.dll", "SafeArrayGetElement", 3 },
    { "OLEAUT32.dll", "SafeArrayPtrOfIndex", 2 }, { "OLEAUT32.dll", "SafeArrayGetDim", 1 },
    { "OLEAUT32.dll", "SafeArrayGetElemsize", 1 }, { "OLEAUT32.dll", "SafeArrayGetVartype", 2 },
    { "OLEAUT32.dll", "VarBstrCat", 3 }, { "OLEAUT32.dll", "VarBstrCmp", 5 },
    { "OLEAUT32.dll", "VarBstrFromR8", 5 }, { "OLEAUT32.dll", "VarBstrToR8", 3 },
    { "OLEAUT32.dll", "VarFormat", 7 }, { "OLEAUT32.dll", "VarParseNumFromStr", 4 },
    { "OLEAUT32.dll", "VarNumFromParseNum", 4 }, { "OLEAUT32.dll", "SystemTimeToVariantTime", 2 },
    { "OLEAUT32.dll", "VariantTimeToSystemTime", 2 }, { "OLEAUT32.dll", "VariantTimeToDosDateTime", 3 },
    { "OLEAUT32.dll", "DosDateTimeToVariantTime", 2 }, { "OLEAUT32.dll", "ord_3", 2 },
    { "OLEAUT32.dll", "ord_4", 3 }, { "OLEAUT32.dll", "ord_5", 1 },
    { "OLEAUT32.dll", "ord_7", 2 }, { "OLEAUT32.dll", "ord_8", 2 },

    /* COMDLG32 */
    { "comdlg32.dll", "ChooseColorW", 1 }, { "comdlg32.dll", "ChooseColorA", 1 },
    { "comdlg32.dll", "ChooseFontW", 1 }, { "comdlg32.dll", "ChooseFontA", 1 },
    { "comdlg32.dll", "PrintDlgW", 1 }, { "comdlg32.dll", "PrintDlgA", 1 },
    { "comdlg32.dll", "PrintDlgExW", 1 }, { "comdlg32.dll", "PrintDlgExA", 1 },
    { "comdlg32.dll", "PageSetupDlgW", 1 }, { "comdlg32.dll", "GetFileTitleW", 3 },
    { "comdlg32.dll", "GetFileTitleA", 3 },

    /* IPHLPAPI */
    { "iphlpapi.dll", "GetIfTable", 3 }, { "iphlpapi.dll", "GetIfEntry", 1 },
    { "iphlpapi.dll", "GetIpForwardTable", 3 }, { "iphlpapi.dll", "GetTcpTable", 3 },
    { "iphlpapi.dll", "GetUdpTable", 3 }, { "iphlpapi.dll", "GetNumberOfInterfaces", 1 },
    { "iphlpapi.dll", "GetInterfaceInfo", 2 }, { "iphlpapi.dll", "GetAdaptersAddresses", 5 },
    { "iphlpapi.dll", "NotifyAddrChange", 2 }, { "iphlpapi.dll", "NotifyRouteChange", 2 },
    { "iphlpapi.dll", "CancelIPChangeNotify", 1 }, { "iphlpapi.dll", "GetBestInterface", 2 },
    { "iphlpapi.dll", "GetBestRoute", 3 }, { "iphlpapi.dll", "SendARP", 4 },
    { "iphlpapi.dll", "IcmpCreateFile", 0 }, { "iphlpapi.dll", "IcmpCloseHandle", 1 },
    { "iphlpapi.dll", "IcmpSendEcho", 8 }, { "iphlpapi.dll", "GetExtendedTcpTable", 6 },
    { "iphlpapi.dll", "GetExtendedUdpTable", 6 }, { "iphlpapi.dll", "GetTcp6Table", 3 },
    { "iphlpapi.dll", "GetUdp6Table", 3 },

    /* D3D9 extra */
    { "d3d9.dll", "Direct3DCreate9Ex", 2 }, { "d3d9.dll", "D3DPERF_BeginEvent", 2 },
    { "d3d9.dll", "D3DPERF_EndEvent", 0 }, { "d3d9.dll", "D3DPERF_GetStatus", 0 },
    { "d3d9.dll", "D3DPERF_QueryRepeatFrame", 0 }, { "d3d9.dll", "D3DPERF_SetMarker", 2 },
    { "d3d9.dll", "D3DPERF_SetOptions", 1 }, { "d3d9.dll", "D3DPERF_SetRegion", 2 },

    /* DINPUT8 extra */
    { "dinput8.dll", "DirectInput8Create", 5 },

    /* WINMM extra */
    { "winmm.dll", "timeBeginPeriod", 1 }, { "winmm.dll", "timeEndPeriod", 1 },
    { "winmm.dll", "timeGetDevCaps", 2 }, { "winmm.dll", "mmioOpenW", 3 },
    { "winmm.dll", "mmioOpenA", 3 }, { "winmm.dll", "mmioClose", 2 },
    { "winmm.dll", "mmioDescend", 4 }, { "winmm.dll", "mmioAscend", 3 },
    { "winmm.dll", "mmioRead", 3 }, { "winmm.dll", "mmioSeek", 3 },
    { "winmm.dll", "mmioSetBuffer", 4 }, { "winmm.dll", "mmioWrite", 3 },
    { "winmm.dll", "mmioFlush", 2 }, { "winmm.dll", "mmioGetInfo", 3 },
    { "winmm.dll", "mmioSetInfo", 3 }, { "winmm.dll", "mmioAdvance", 3 },
    { "winmm.dll", "mmioStringToFOURCCA", 2 }, { "winmm.dll", "mmioStringToFOURCCW", 2 },

    /* d3dx9_30.dll (April 2006 SDK): exact stdcall arg counts for the D3DX
     * exports the game can import. Undecorated names cannot carry @N, so
     * these keep the stack balanced. D3DXCheckVersion,
     * D3DXGetVertexShaderProfile, D3DXGetPixelShaderProfile and (0.15.5)
     * D3DXGetDriverLevel have real handlers in g_defs above; every other
     * d3dx9_30 export has its exact count here, so none hit the guessed 4
     * (0.15.5: counts corrected from the DirectX 9 SDK headers, e.g.
     * D3DXLoadSurfaceFromMemory is 10, D3DXAssembleShader is 7, and the
     * missing D3DXFilterTexture, viewport, plane and vector array exports
     * are now listed). */
    DX9_STUB("D3DXGetErrorStringA", 3), DX9_STUB("D3DXGetErrorStringW", 3),
    DX9_STUB("D3DXCreateBuffer", 2), DX9_STUB("D3DXDebugMute", 1),
    /* image info and texture/surface loaders are real handlers in g_defs above. */
    DX9_STUB("D3DXGetImageInfoFromResourceA", 3), DX9_STUB("D3DXGetImageInfoFromResourceW", 3),
    /* texture requirements and creation */
    DX9_STUB("D3DXCheckTextureRequirements", 7),
    DX9_STUB("D3DXCheckCubeTextureRequirements", 6),
    DX9_STUB("D3DXCheckVolumeTextureRequirements", 8),
    DX9_STUB("D3DXCreateTexture", 8),
    DX9_STUB("D3DXCreateTextureFromResourceA", 4), DX9_STUB("D3DXCreateTextureFromResourceW", 4),
    DX9_STUB("D3DXCreateTextureFromResourceExA", 15), DX9_STUB("D3DXCreateTextureFromResourceExW", 15),
    DX9_STUB("D3DXCreateCubeTexture", 7),
    DX9_STUB("D3DXCreateCubeTextureFromFileA", 3), DX9_STUB("D3DXCreateCubeTextureFromFileW", 3),
    DX9_STUB("D3DXCreateCubeTextureFromFileExA", 13), DX9_STUB("D3DXCreateCubeTextureFromFileExW", 13),
    DX9_STUB("D3DXCreateCubeTextureFromFileInMemory", 4),
    DX9_STUB("D3DXCreateCubeTextureFromFileInMemoryEx", 14),
    DX9_STUB("D3DXCreateCubeTextureFromResourceA", 4), DX9_STUB("D3DXCreateCubeTextureFromResourceW", 4),
    DX9_STUB("D3DXCreateCubeTextureFromResourceExA", 14), DX9_STUB("D3DXCreateCubeTextureFromResourceExW", 14),
    DX9_STUB("D3DXCreateVolumeTexture", 9),
    DX9_STUB("D3DXCreateVolumeTextureFromFileA", 3), DX9_STUB("D3DXCreateVolumeTextureFromFileW", 3),
    DX9_STUB("D3DXCreateVolumeTextureFromFileExA", 15), DX9_STUB("D3DXCreateVolumeTextureFromFileExW", 15),
    DX9_STUB("D3DXCreateVolumeTextureFromFileInMemory", 4),
    DX9_STUB("D3DXCreateVolumeTextureFromFileInMemoryEx", 16),
    DX9_STUB("D3DXCreateVolumeTextureFromResourceA", 4), DX9_STUB("D3DXCreateVolumeTextureFromResourceW", 4),
    DX9_STUB("D3DXCreateVolumeTextureFromResourceExA", 16), DX9_STUB("D3DXCreateVolumeTextureFromResourceExW", 16),
    DX9_STUB("D3DXCreateTextureShader", 2),
    /* surfaces (load/save are real handlers in g_defs above) */
    DX9_STUB("D3DXLoadSurfaceFromResourceA", 9), DX9_STUB("D3DXLoadSurfaceFromResourceW", 9),
    DX9_STUB("D3DXFillTexture", 3), DX9_STUB("D3DXFillTextureTX", 2),
    DX9_STUB("D3DXFillCubeTexture", 3), DX9_STUB("D3DXFillCubeTextureTX", 2),
    DX9_STUB("D3DXFillVolumeTexture", 3), DX9_STUB("D3DXFillVolumeTextureTX", 2),
    DX9_STUB("D3DXComputeNormalMap", 6),
    /* volumes */
    DX9_STUB("D3DXLoadVolumeFromFileA", 8), DX9_STUB("D3DXLoadVolumeFromFileW", 8),
    DX9_STUB("D3DXLoadVolumeFromFileInMemory", 9),
    DX9_STUB("D3DXLoadVolumeFromMemory", 11),
    DX9_STUB("D3DXLoadVolumeFromResourceA", 9), DX9_STUB("D3DXLoadVolumeFromResourceW", 9),
    DX9_STUB("D3DXLoadVolumeFromVolume", 8),
    DX9_STUB("D3DXSaveVolumeToFileA", 5), DX9_STUB("D3DXSaveVolumeToFileW", 5),
    DX9_STUB("D3DXSaveVolumeToFileInMemory", 5),
    /* shaders */
    /* D3DXAssembleShader has a real handler in g_defs above (0.15.6). */
    DX9_STUB("D3DXAssembleShaderFromFileA", 6), DX9_STUB("D3DXAssembleShaderFromFileW", 6),
    DX9_STUB("D3DXAssembleShaderFromResourceA", 7), DX9_STUB("D3DXAssembleShaderFromResourceW", 7),
    /* D3DXCompileShader (HLSL) stays an arg-count stub; introspection is real. */
    DX9_STUB("D3DXCompileShader", 10),
    DX9_STUB("D3DXCompileShaderFromFileA", 9), DX9_STUB("D3DXCompileShaderFromFileW", 9),
    DX9_STUB("D3DXCompileShaderFromResourceA", 10), DX9_STUB("D3DXCompileShaderFromResourceW", 10),
    DX9_STUB("D3DXDisassembleShader", 4),
    DX9_STUB("D3DXDisassembleEffect", 3),
    DX9_STUB("D3DXPreprocessShader", 6),
    DX9_STUB("D3DXPreprocessShaderFromFileA", 5), DX9_STUB("D3DXPreprocessShaderFromFileW", 5),
    DX9_STUB("D3DXPreprocessShaderFromResourceA", 6), DX9_STUB("D3DXPreprocessShaderFromResourceW", 6),
    DX9_STUB("D3DXGetShaderSize", 1), DX9_STUB("D3DXGetShaderVersion", 1),
    DX9_STUB("D3DXFindShaderComment", 4),
    DX9_STUB("D3DXGetDeclLength", 1), DX9_STUB("D3DXGetDeclVertexSize", 2),
    DX9_STUB("D3DXGetFVFVertexSize", 1),
    DX9_STUB("D3DXDeclaratorFromFVF", 2), DX9_STUB("D3DXFVFFromDeclarator", 2),
    /* effects */
    DX9_STUB("D3DXCreateEffect", 9), DX9_STUB("D3DXCreateEffectEx", 10),
    DX9_STUB("D3DXCreateEffectFromFileA", 8), DX9_STUB("D3DXCreateEffectFromFileW", 8),
    DX9_STUB("D3DXCreateEffectFromFileExA", 9), DX9_STUB("D3DXCreateEffectFromFileExW", 9),
    DX9_STUB("D3DXCreateEffectFromResourceA", 9), DX9_STUB("D3DXCreateEffectFromResourceW", 9),
    DX9_STUB("D3DXCreateEffectFromResourceExA", 10), DX9_STUB("D3DXCreateEffectFromResourceExW", 10),
    DX9_STUB("D3DXCreateEffectCompiler", 7),
    DX9_STUB("D3DXCreateEffectCompilerFromFileA", 6), DX9_STUB("D3DXCreateEffectCompilerFromFileW", 6),
    DX9_STUB("D3DXCreateEffectCompilerFromResourceA", 7), DX9_STUB("D3DXCreateEffectCompilerFromResourceW", 7),
    DX9_STUB("D3DXCreateEffectPool", 1),
    /* fonts, sprites, lines, render targets, 3D text */
    DX9_STUB("D3DXCreateFontA", 12), DX9_STUB("D3DXCreateFontW", 12),
    DX9_STUB("D3DXCreateFontIndirectA", 3), DX9_STUB("D3DXCreateFontIndirectW", 3),
    DX9_STUB("D3DXCreateSprite", 2), DX9_STUB("D3DXCreateLine", 2),
    DX9_STUB("D3DXCreateRenderToSurface", 7), DX9_STUB("D3DXCreateRenderToEnvMap", 7),
    DX9_STUB("D3DXCreateTextA", 8), DX9_STUB("D3DXCreateTextW", 8),
    /* math */
    DX9_STUB("D3DXCreateMatrixStack", 2),
    DX9_STUB("D3DXColorAdjustContrast", 3), DX9_STUB("D3DXColorAdjustSaturation", 3),
    DX9_STUB("D3DXFresnelTerm", 2),
    DX9_STUB("D3DXFloat32To16Array", 3), DX9_STUB("D3DXFloat16To32Array", 3),
    DX9_STUB("D3DXMatrixIdentity", 1), DX9_STUB("D3DXMatrixIsIdentity", 1),
    DX9_STUB("D3DXMatrixDeterminant", 1),
    DX9_STUB("D3DXMatrixMultiply", 3),
    DX9_STUB("D3DXMatrixMultiplyTranspose", 3),
    DX9_STUB("D3DXMatrixDecompose", 4),
    DX9_STUB("D3DXMatrixScaling", 4),
    DX9_STUB("D3DXMatrixRotationX", 2), DX9_STUB("D3DXMatrixRotationY", 2),
    DX9_STUB("D3DXMatrixRotationZ", 2), DX9_STUB("D3DXMatrixRotationAxis", 3),
    DX9_STUB("D3DXMatrixRotationQuaternion", 2),
    DX9_STUB("D3DXMatrixRotationYawPitchRoll", 4),
    DX9_STUB("D3DXMatrixTransformation", 7), DX9_STUB("D3DXMatrixTransformation2D", 7),
    DX9_STUB("D3DXMatrixAffineTransformation", 5), DX9_STUB("D3DXMatrixAffineTransformation2D", 5),
    DX9_STUB("D3DXMatrixLookAtLH", 4), DX9_STUB("D3DXMatrixLookAtRH", 4),
    DX9_STUB("D3DXMatrixPerspectiveLH", 5), DX9_STUB("D3DXMatrixPerspectiveRH", 5),
    DX9_STUB("D3DXMatrixPerspectiveFovLH", 5), DX9_STUB("D3DXMatrixPerspectiveFovRH", 5),
    DX9_STUB("D3DXMatrixPerspectiveOffCenterLH", 7), DX9_STUB("D3DXMatrixPerspectiveOffCenterRH", 7),
    DX9_STUB("D3DXMatrixOrthoLH", 5), DX9_STUB("D3DXMatrixOrthoRH", 5),
    DX9_STUB("D3DXMatrixOrthoOffCenterLH", 7), DX9_STUB("D3DXMatrixOrthoOffCenterRH", 7),
    DX9_STUB("D3DXMatrixShadow", 3), DX9_STUB("D3DXMatrixReflect", 2),
    DX9_STUB("D3DXVec2Length", 1), DX9_STUB("D3DXVec2Dot", 2), DX9_STUB("D3DXVec2Normalize", 2),
    DX9_STUB("D3DXVec2Add", 3), DX9_STUB("D3DXVec2Subtract", 3), DX9_STUB("D3DXVec2Scale", 3),
    DX9_STUB("D3DXVec2Lerp", 4), DX9_STUB("D3DXVec2Minimize", 3), DX9_STUB("D3DXVec2Maximize", 3),
    DX9_STUB("D3DXVec2BaryCentric", 6), DX9_STUB("D3DXVec2CatmullRom", 6),
    DX9_STUB("D3DXVec2Hermite", 6),
    DX9_STUB("D3DXVec2TransformCoord", 3), DX9_STUB("D3DXVec2TransformNormal", 3),
    DX9_STUB("D3DXVec2Transform", 3),
    DX9_STUB("D3DXVec2TransformCoordArray", 6), DX9_STUB("D3DXVec2TransformNormalArray", 6),
    DX9_STUB("D3DXVec2TransformArray", 6),
    DX9_STUB("D3DXVec3Length", 1), DX9_STUB("D3DXVec3Dot", 2), DX9_STUB("D3DXVec3Cross", 3),
    DX9_STUB("D3DXVec3Normalize", 2), DX9_STUB("D3DXVec3Add", 3), DX9_STUB("D3DXVec3Subtract", 3),
    DX9_STUB("D3DXVec3Scale", 3), DX9_STUB("D3DXVec3Lerp", 4), DX9_STUB("D3DXVec3Minimize", 3),
    DX9_STUB("D3DXVec3Maximize", 3),
    DX9_STUB("D3DXVec3BaryCentric", 6), DX9_STUB("D3DXVec3CatmullRom", 6),
    DX9_STUB("D3DXVec3Hermite", 6),
    DX9_STUB("D3DXVec3TransformCoord", 3),
    DX9_STUB("D3DXVec3TransformNormal", 3), DX9_STUB("D3DXVec3Transform", 3),
    DX9_STUB("D3DXVec3TransformCoordArray", 6), DX9_STUB("D3DXVec3TransformNormalArray", 6),
    DX9_STUB("D3DXVec3TransformArray", 6),
    DX9_STUB("D3DXVec3Unproject", 6), DX9_STUB("D3DXVec3Project", 6),
    DX9_STUB("D3DXVec3UnprojectArray", 9), DX9_STUB("D3DXVec3ProjectArray", 9),
    DX9_STUB("D3DXVec4Length", 1), DX9_STUB("D3DXVec4Dot", 2), DX9_STUB("D3DXVec4Normalize", 2),
    DX9_STUB("D3DXVec4Add", 3), DX9_STUB("D3DXVec4Subtract", 3), DX9_STUB("D3DXVec4Scale", 3),
    DX9_STUB("D3DXVec4Lerp", 4), DX9_STUB("D3DXVec4Minimize", 3), DX9_STUB("D3DXVec4Maximize", 3),
    DX9_STUB("D3DXVec4BaryCentric", 6), DX9_STUB("D3DXVec4CatmullRom", 6),
    DX9_STUB("D3DXVec4Transform", 3), DX9_STUB("D3DXVec4Cross", 4),
    DX9_STUB("D3DXVec4Hermite", 6), DX9_STUB("D3DXVec4TransformArray", 6),
    DX9_STUB("D3DXQuaternionLength", 1), DX9_STUB("D3DXQuaternionDot", 2),
    DX9_STUB("D3DXQuaternionNormalize", 2), DX9_STUB("D3DXQuaternionIdentity", 1),
    DX9_STUB("D3DXQuaternionRotationMatrix", 2), DX9_STUB("D3DXQuaternionRotationAxis", 3),
    DX9_STUB("D3DXQuaternionRotationYawPitchRoll", 4), DX9_STUB("D3DXQuaternionMultiply", 3),
    DX9_STUB("D3DXQuaternionSlerp", 4), DX9_STUB("D3DXQuaternionSquad", 6),
    DX9_STUB("D3DXQuaternionSquadSetup", 7), DX9_STUB("D3DXQuaternionBaryCentric", 6),
    DX9_STUB("D3DXQuaternionToAxisAngle", 3), DX9_STUB("D3DXQuaternionInverse", 2),
    DX9_STUB("D3DXQuaternionConjugate", 2), DX9_STUB("D3DXQuaternionExp", 2),
    DX9_STUB("D3DXQuaternionLn", 2),
    DX9_STUB("D3DXPlaneNormalize", 2), DX9_STUB("D3DXPlaneDot", 2),
    DX9_STUB("D3DXPlaneDotCoord", 2), DX9_STUB("D3DXPlaneDotNormal", 2),
    DX9_STUB("D3DXPlaneFromPointNormal", 3), DX9_STUB("D3DXPlaneFromPoints", 4),
    DX9_STUB("D3DXPlaneIntersectLine", 4),
    DX9_STUB("D3DXPlaneTransformArray", 6),
    /* meshes */
    DX9_STUB("D3DXCreateMesh", 6), DX9_STUB("D3DXCreateMeshFVF", 6),
    DX9_STUB("D3DXCreateBox", 6), DX9_STUB("D3DXCreateSphere", 6),
    DX9_STUB("D3DXCreateCylinder", 8), DX9_STUB("D3DXCreateTorus", 7),
    DX9_STUB("D3DXCreatePolygon", 5), DX9_STUB("D3DXCreateTeapot", 3),
    DX9_STUB("D3DXCreateNPatchMesh", 2), DX9_STUB("D3DXCreatePatchMesh", 7),
    DX9_STUB("D3DXCreatePMeshFromStream", 7), DX9_STUB("D3DXCreateSPMesh", 5),
    DX9_STUB("D3DXCreateSkinInfo", 4), DX9_STUB("D3DXCreateSkinInfoFVF", 4),
    DX9_STUB("D3DXCreateSkinInfoFromBlendedMesh", 4),
    DX9_STUB("D3DXComputeNormals", 2),
    DX9_STUB("D3DXComputeTangent", 6), DX9_STUB("D3DXComputeTangentFrame", 2),
    DX9_STUB("D3DXComputeTangentFrameEx", 16),
    DX9_STUB("D3DXComputeBoundingSphere", 5), DX9_STUB("D3DXComputeBoundingBox", 5),
    DX9_STUB("D3DXCleanMesh", 6), DX9_STUB("D3DXConcatenateMeshes", 8),
    DX9_STUB("D3DXConvertMeshSubsetToSingleStrip", 5), DX9_STUB("D3DXConvertMeshSubsetToStrips", 7),
    DX9_STUB("D3DXGenerateOutputDecl", 2), DX9_STUB("D3DXGeneratePMesh", 7),
    DX9_STUB("D3DXSimplifyMesh", 7), DX9_STUB("D3DXSplitMesh", 9),
    DX9_STUB("D3DXValidMesh", 3), DX9_STUB("D3DXValidPatchMesh", 4),
    DX9_STUB("D3DXWeldVertices", 7),
    DX9_STUB("D3DXSphereBoundProbe", 4), DX9_STUB("D3DXBoxBoundProbe", 4),
    DX9_STUB("D3DXRectPatchSize", 3), DX9_STUB("D3DXTriPatchSize", 3),
    DX9_STUB("D3DXTessellateNPatches", 6), DX9_STUB("D3DXTessellateRectPatch", 5),
    DX9_STUB("D3DXTessellateTriPatch", 5),
    DX9_STUB("D3DXLoadMeshFromXA", 8), DX9_STUB("D3DXLoadMeshFromXW", 8),
    DX9_STUB("D3DXLoadMeshFromXInMemory", 9),
    DX9_STUB("D3DXLoadMeshFromXResource", 10),
    DX9_STUB("D3DXLoadMeshFromXof", 8),
    DX9_STUB("D3DXSaveMeshToXA", 7), DX9_STUB("D3DXSaveMeshToXW", 7),
    DX9_STUB("D3DXIntersect", 10), DX9_STUB("D3DXIntersectSubset", 11),
    DX9_STUB("D3DXIntersectTri", 8),
    DX9_STUB("D3DXLoadMeshHierarchyFromXA", 7), DX9_STUB("D3DXLoadMeshHierarchyFromXW", 7),
    DX9_STUB("D3DXLoadMeshHierarchyFromXInMemory", 8),
    DX9_STUB("D3DXSaveMeshHierarchyToFileA", 5), DX9_STUB("D3DXSaveMeshHierarchyToFileW", 5),
    DX9_STUB("D3DXLoadSkinMeshFromXof", 9), DX9_STUB("D3DXLoadPatchMeshFromXof", 7),
    DX9_STUB("D3DXFrameAppendChild", 2), DX9_STUB("D3DXFrameCalculateBoundingSphere", 3),
    DX9_STUB("D3DXFrameDestroy", 2), DX9_STUB("D3DXFrameFind", 2),
    DX9_STUB("D3DXFrameNumNamedMatrices", 1), DX9_STUB("D3DXFrameRegisterNamedMatrices", 2),
    /* animation and fragment linkers */
    DX9_STUB("D3DXCreateAnimationController", 5),
    DX9_STUB("D3DXCreateCompressedAnimationSet", 7),
    DX9_STUB("D3DXCreateKeyframedAnimationSet", 7),
    DX9_STUB("D3DXCreateFragmentLinker", 3), DX9_STUB("D3DXCreateFragmentLinkerEx", 4),
    /* spherical harmonics */
    DX9_STUB("D3DXSHAdd", 4), DX9_STUB("D3DXSHDot", 3),
    DX9_STUB("D3DXSHEvalConeLight", 9), DX9_STUB("D3DXSHEvalDirection", 3),
    DX9_STUB("D3DXSHEvalDirectionalLight", 8), DX9_STUB("D3DXSHEvalHemisphereLight", 7),
    DX9_STUB("D3DXSHEvalSphericalLight", 9),
    DX9_STUB("D3DXSHMultiply2", 3), DX9_STUB("D3DXSHMultiply3", 3), DX9_STUB("D3DXSHMultiply4", 3),
    DX9_STUB("D3DXSHProjectCubeMap", 5), DX9_STUB("D3DXSHRotate", 4),
    DX9_STUB("D3DXSHRotateZ", 4), DX9_STUB("D3DXSHScale", 4),
    /* WININET arg counts: exact stdcall counts for every common export so
     * a missing WININET import never falls back to the guessed 4 args. */
    { "wininet.dll", "InternetCheckConnectionA", 3 }, { "wininet.dll", "InternetCheckConnectionW", 3 },
    { "wininet.dll", "InternetGetConnectedState", 2 },
    { "wininet.dll", "InternetGetConnectedStateExA", 4 }, { "wininet.dll", "InternetGetConnectedStateExW", 4 },
    { "wininet.dll", "InternetAttemptConnect", 1 },
    { "wininet.dll", "InternetOpenA", 5 }, { "wininet.dll", "InternetOpenW", 5 },
    { "wininet.dll", "InternetOpenUrlA", 6 }, { "wininet.dll", "InternetOpenUrlW", 6 },
    { "wininet.dll", "InternetCloseHandle", 1 },
    { "wininet.dll", "InternetReadFile", 4 }, { "wininet.dll", "InternetReadFileExA", 4 },
    { "wininet.dll", "InternetReadFileExW", 4 },
    { "wininet.dll", "InternetQueryOptionA", 4 }, { "wininet.dll", "InternetQueryOptionW", 4 },
    { "wininet.dll", "InternetSetOptionA", 4 }, { "wininet.dll", "InternetSetOptionW", 4 },
    { "wininet.dll", "InternetQueryDataAvailable", 4 },
    { "wininet.dll", "InternetSetStatusCallback", 2 },
    { "wininet.dll", "InternetConnectA", 8 }, { "wininet.dll", "InternetConnectW", 8 },
    { "wininet.dll", "HttpOpenRequestA", 8 }, { "wininet.dll", "HttpOpenRequestW", 8 },
    { "wininet.dll", "HttpSendRequestA", 5 }, { "wininet.dll", "HttpSendRequestW", 5 },
    { "wininet.dll", "HttpQueryInfoA", 5 }, { "wininet.dll", "HttpQueryInfoW", 5 },
    { "wininet.dll", "HttpEndRequestA", 4 }, { "wininet.dll", "HttpEndRequestW", 4 },
    { "wininet.dll", "HttpAddRequestHeadersA", 4 }, { "wininet.dll", "HttpAddRequestHeadersW", 4 },
    { "wininet.dll", "InternetSetFilePointer", 5 }, { "wininet.dll", "InternetWriteFile", 4 },
    { "wininet.dll", "InternetFindNextFileA", 2 }, { "wininet.dll", "InternetFindNextFileW", 2 },
    { "wininet.dll", "InternetGetLastResponseInfoA", 3 }, { "wininet.dll", "InternetGetLastResponseInfoW", 3 },
    { "wininet.dll", "InternetGetCookieA", 4 }, { "wininet.dll", "InternetGetCookieW", 4 },
    { "wininet.dll", "InternetGetCookieExA", 6 }, { "wininet.dll", "InternetGetCookieExW", 6 },
    { "wininet.dll", "InternetSetCookieA", 3 }, { "wininet.dll", "InternetSetCookieW", 3 },
    { "wininet.dll", "InternetSetCookieExA", 5 }, { "wininet.dll", "InternetSetCookieExW", 5 },
    { "wininet.dll", "InternetCrackUrlA", 4 }, { "wininet.dll", "InternetCrackUrlW", 4 },
    { "wininet.dll", "InternetCreateUrlA", 4 }, { "wininet.dll", "InternetCreateUrlW", 4 },
    { "wininet.dll", "InternetCanonicalizeUrlA", 4 }, { "wininet.dll", "InternetCanonicalizeUrlW", 4 },
    { "wininet.dll", "InternetGoOnlineA", 3 }, { "wininet.dll", "InternetGoOnlineW", 3 },
    { "wininet.dll", "InternetAutodial", 2 }, { "wininet.dll", "InternetAutodialHangup", 1 },
    { "wininet.dll", "InternetDialA", 5 }, { "wininet.dll", "InternetDialW", 5 },
    { "wininet.dll", "InternetHangUp", 2 },

    { NULL, NULL, 0 }
};

static const Win32Def *find_def_in(const Win32Def *defs, const char *dll, const char *name) {
    for (int i = 0; defs[i].name; i++) {
        if (strcasecmp(defs[i].dll, dll) == 0 && strcasecmp(defs[i].name, name) == 0) {
            return &defs[i];
        }
    }
    return NULL;
}

static const Win32Def *find_def(const char *dll, const char *name) {
    const Win32Def *d = find_def_in(g_defs, dll, name);
    if (d) return d;
    /* OLEAUT32 imports arrive by ordinal (#2, #6) or as ord_2/ord_6. */
    if (name && name[0] == '#') {
        char alt[32];
        snprintf(alt, sizeof(alt), "ord_%s", name + 1);
        d = find_def_in(g_defs, dll, alt);
        if (d) return d;
    }
    return NULL;
}

static const Win32StubDef *find_stub_def(const char *dll, const char *name) {
    for (int i = 0; g_stub_defs[i].name; i++) {
        if (strcasecmp(g_stub_defs[i].dll, dll) == 0 && strcasecmp(g_stub_defs[i].name, name) == 0) {
            return &g_stub_defs[i];
        }
    }
    if (name && name[0] == '#') {
        char alt[32];
        snprintf(alt, sizeof(alt), "ord_%s", name + 1);
        for (int i = 0; g_stub_defs[i].name; i++) {
            if (strcasecmp(g_stub_defs[i].dll, dll) == 0 && strcasecmp(g_stub_defs[i].name, alt) == 0) {
                return &g_stub_defs[i];
            }
        }
    }
    return NULL;
}

static void record_missing(const char *dll, const char *name) {
    char key[128];
    snprintf(key, sizeof(key), "%s!%s", dll, name);
    for (int i = 0; i < g_missing_distinct; i++) {
        if (strcasecmp(g_missing_names[i], key) == 0) {
            g_missing_counts[i]++;
            return;
        }
    }
    if (g_missing_distinct < WIN32_MAX_MISSING) {
        snprintf(g_missing_names[g_missing_distinct], sizeof(g_missing_names[0]), "%s", key);
        g_missing_counts[g_missing_distinct] = 1u;
        g_missing_distinct++;
    }
}

static void win_format_args(const uint32_t *args, uint32_t nargs, char *buf, size_t cap);

void tmnf_win32_log_summary(void) {
    if (g_last20_count > 0) {
        log_append("last 20 calls:\n");
        int start = g_last20_count < 20 ? 0 : g_last20_next;
        for (int i = 0; i < g_last20_count; i++) {
            const WinRecentCall *rc = &g_last20[(start + i) % 20];
            const Win32Import *imp = rc->thunk_id < (uint32_t)g_import_count
                                         ? &g_imports[rc->thunk_id] : NULL;
            char argbuf[160];
            win_format_args(rc->args, rc->nargs, argbuf, sizeof(argbuf));
            log_append("  #%d %s!%s args=(%s) ret=0x%08X\n",
                       rc->call_no, imp ? imp->dll : "?", imp ? imp->name : "?", argbuf, rc->ret);
        }
    }
    if (g_missing_distinct > 0) {
        log_append("missing Win32 call summary (%llu calls, %d distinct, safe defaults returned):\n",
                   (unsigned long long)g_missing_total, g_missing_distinct);
        for (int i = 0; i < g_missing_distinct; i++) {
            log_append("  %s x%u\n", g_missing_names[i], g_missing_counts[i]);
        }
    } else {
        log_append("missing Win32 call summary: none\n");
    }
    if (g_d3dx_import_count > 0) {
        log_append("d3dx9_30.dll imports (%d):", g_d3dx_import_count);
        for (int i = 0; i < g_d3dx_import_count; i++) {
            const char *kind = g_d3dx_import_kinds[i] == 'F' ? "implemented" :
                               (g_d3dx_import_kinds[i] == 'S' ? "arg-count stub" : "unknown");
            log_append(" %s(%s)", g_d3dx_imports[i], kind);
        }
        log_append("\n");
    }
}

void tmnf_win32_reset_launch(const char *game_root, const char *exe_path, const char *arguments) {
    memset(g_imports, 0, sizeof(g_imports));
    g_import_count = 0;
    g_implemented_imports = 0;
    g_call_count = 0;
    g_missing_calls = 0;
    memset(g_last20, 0, sizeof(g_last20));
    g_last20_count = 0; g_last20_next = 0;
    memset(g_fault_calls, 0, sizeof(g_fault_calls));
    g_fault_call_count = 0; g_fault_call_next = 0;
    g_last_error = 0;
    g_last_read_image[0] = '\0';
    g_last_read_sound[0] = '\0';
    fs_dir_cache_clear();
    memset(g_tls_used, 0, sizeof(g_tls_used));
    memset(g_tls, 0, sizeof(g_tls));
    memset(g_fls_used, 0, sizeof(g_fls_used));
    memset(g_fls, 0, sizeof(g_fls));
    g_heap_next = WIN32_HEAP_START;
    heap_freelist_reset();
    g_heap_fail_logs = 0;
    g_heap_allocs = 0u; g_heap_frees = 0u;
    g_heap_alloc_bytes = 0u; g_heap_free_bytes = 0u;
    g_heap_read_bytes = 0u;
    g_alloc_site_n = 0;
    g_alloc_call_eip = 0u;
    g_alloc_call_api = NULL;
    g_alloc_in_win32_call = 0;
    memset(g_epoch_calls, 0, sizeof(g_epoch_calls));
    g_slow_openal_logs = 0;
    g_map_view_count = 0;
    g_va_logs = 0;
    g_vf_logs = 0;
    g_map_view_logs = 0;
    g_unmap_view_logs = 0;
    g_gfattr_diag_logs = 0;
    g_find_long_logs = 0;
    g_file_open_logs = 0;
    for (int i = 0; i < WIN32_MAX_FILES; i++) {
        if (g_files[i]) { fclose(g_files[i]); g_files[i] = NULL; }
        g_file_readonly[i] = 0;
    }
    win_mmio_reset();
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
    g_quit_delivered = 0;
    memset(g_threads, 0, sizeof(g_threads));
    g_current_thread = 0;
    g_threads[0].used = 1;
    g_threads[0].state = WIN32_THREAD_READY;
    g_threads[0].handle = 0xFFFFFFFEu;
    g_threads[0].id = 1004u;
    g_threads[0].wait_target = 0xFFFFFFFFu;
    g_next_thread_id = 1005u;
    memset(g_timers, 0, sizeof(g_timers));
    g_next_timer_id = 1u;
    g_oa_device = NULL;
    g_oa_context = NULL;
    g_oa_str_count = 0;
    memset(g_oa_str_text, 0, sizeof(g_oa_str_text));
    tmnf_dinput8_reset();
    tmnf_d3dx_reset_state();
    g_main_wndproc = 0u;
    g_main_title[0] = '\0';
    g_cursor_x = 400;
    g_cursor_y = 300;
    g_cursor_show = 0;
    g_cursor_display_count = 0;
    memset(g_key_state, 0, sizeof(g_key_state));
    g_input_msg_head = 0;
    g_input_msg_count = 0;
    g_input_read_logs = 0;
    g_input_dispatch_logs = 0;
    g_cursor_log_x = -1;
    g_cursor_log_y = -1;
    g_window_userdata = 0u;
    g_window_style = 0u;
    g_rand_seed = 1u;
    g_temp_seq = 0u;
    g_wsa_started = 0;
    g_wsa_last_error = 0u;
    g_wsa_ntoa_ptr = 0u;
    ws2_shutdown_all();
    memset(&g_seh, 0, sizeof(g_seh));
    g_seh_raise_logs = 0u;
    g_seh_return_logs = 0u;
    g_seh_unwind_logs = 0u;
    g_ws2_hostent_ptr = 0u;
    g_ws2_accept_log_ms = -1.0e9;
    g_ws2_select_log_ms = -1.0e9;
    g_ws2_io_tx_last = 0u;
    g_ws2_io_rx_last = 0u;
    g_ws2_io_log_ms = -1.0e9;
    wininet_reset();
    g_gdi_bits_ptr = 0u;
    g_gdi_bits_size = 0u;
    g_missing_total = 0;
    g_missing_distinct = 0;
    g_d3dx_import_count = 0;
    memset(g_d3dx_imports, 0, sizeof(g_d3dx_imports));
    memset(g_d3dx_import_kinds, 0, sizeof(g_d3dx_import_kinds));
    g_gpa_distinct = 0;
    g_startup_loop_detected = 0;
    memset(g_gpa_names, 0, sizeof(g_gpa_names));
    memset(g_gpa_counts, 0, sizeof(g_gpa_counts));
    memset(g_gpa_eips, 0, sizeof(g_gpa_eips));
    memset(g_name_addr_logged, 0, sizeof(g_name_addr_logged));
    g_locale_info_logs = 0;
    g_pointer_cookie = (uint32_t)(now_ms() * 1000.0) ^ 0x9E3779B9u;
    if (g_pointer_cookie == 0u) g_pointer_cookie = 0x6D2B79F5u;
    memset(g_missing_names, 0, sizeof(g_missing_names));
    memset(g_missing_counts, 0, sizeof(g_missing_counts));
    for (int i = 0; i < WIN32_MAX_FINDS; i++) {
        if (g_finds[i].used) close_find_slot(i);
    }
    for (int i = 0; i < WIN32_MAX_MAPPINGS; i++) {
        if (g_mappings[i].data) { free(g_mappings[i].data); g_mappings[i].data = NULL; }
        g_mappings[i].size = 0u;
    }
    g_perf_base_us = (uint64_t)(now_ms() * 1000.0);
    g_game_root[0] = '\0';
    if (game_root) snprintf(g_game_root, sizeof(g_game_root), "%s", game_root);
    g_image_base = 0x00400000u;
    const char *base = exe_path ? exe_path : "TmForever.exe";
    for (const char *p = base; *p; p++) {
        if (*p == '\\' || *p == '/') base = p + 1;
    }
    if (!*base) base = "TmForever.exe";
    snprintf(g_exe_name, sizeof(g_exe_name), "%s", base);
    /* 0.16.71: the launcher's Configuration dialog parses every translation
     * .mo file inside its WM_INITDIALOG callback (~100M guest instructions),
     * which exceeds the game's 50M/2s re-entrant callback budget. */
    if (strcasecmp(g_exe_name, "TmForeverLauncher.exe") == 0)
        tmnf_core_set_guest_call_budget(1000000000ULL, 30.0);
    else
        tmnf_core_set_guest_call_budget(50000000ULL, 2.0);
    snprintf(g_module_win, sizeof(g_module_win), "C:\\TrackMania\\%s", g_exe_name);
    snprintf(g_cmd_args, sizeof(g_cmd_args), "%s", arguments ? arguments : "");
    g_launch_pending = 0;
    g_launch_exe[0] = '\0';
    g_launch_args[0] = '\0';
    win32_reset_ui_state();
    if (g_tmnf_guest_base) {
        char cmd[280];
        snprintf(cmd, sizeof(cmd), "\"%s\"%s%s", g_module_win,
                 g_cmd_args[0] ? " " : "", g_cmd_args);
        guest_write_cstr(WIN32_CMD_A, cmd, 1024u);
        guest_write_wstr(WIN32_CMD_W, cmd, 1024u);
        gw8(WIN32_ENV_A, 0u); gw8(WIN32_ENV_A + 1u, 0u);
        gw16(WIN32_ENV_W, 0u); gw16(WIN32_ENV_W + 2u, 0u);
    }
}

void tmnf_win32_reset(const char *game_root) {
    tmnf_win32_reset_launch(game_root, NULL, NULL);
}

int tmnf_win32_launch_pending(void) {
    return g_launch_pending;
}

int tmnf_win32_take_launch_request(char *exe_path, size_t exe_cap,
                                   char *arguments, size_t args_cap) {
    if (!g_launch_pending) return 0;
    if (exe_path && exe_cap > 0u) snprintf(exe_path, exe_cap, "%s", g_launch_exe);
    if (arguments && args_cap > 0u) snprintf(arguments, args_cap, "%s", g_launch_args);
    g_launch_pending = 0;
    return 1;
}

void tmnf_win32_set_image_base(uint32_t image_base) {
    g_image_base = image_base ? image_base : 0x00400000u;
}

void tmnf_win32_set_log(char *buf, size_t cap) {
    g_log = buf;
    g_log_cap = cap;
    g_log_len = 0u;
    g_d3dx_src_seen_count = 0;
    memset(g_d3dx_src_seen, 0, sizeof(g_d3dx_src_seen));
    if (buf && cap > 0u) {
        buf[cap - 1u] = '\0';
        g_log_len = strlen(buf);
    }
}

/* 0.15.8: TMNFCore's startup_log_append writes straight into g_startup_log,
 * which left g_log_len behind. The next log_append then wrote at the stale
 * offset and overwrote the [game] fault lines. Recompute the length from
 * the buffer. */
void tmnf_win32_log_resync(char *buf, size_t cap) {
    if (!buf) return;
    g_log = buf;
    g_log_cap = cap;
    size_t len = 0u;
    if (cap > 0u) {
        while (len < cap - 1u && buf[len] != '\0') len++;
        buf[cap - 1u] = '\0';
    }
    g_log_len = len;
}

/* 0.16.44: TMNFCore already knows the length after vsnprintf, so log writes
 * no longer rescan the whole 2 MB startup log on every line. */
void tmnf_win32_log_commit(char *buf, size_t cap, size_t used) {
    if (!buf || cap == 0u) return;
    g_log = buf;
    g_log_cap = cap;
    if (used >= cap) used = cap - 1u;
    buf[used] = '\0';
    g_log_len = used;
}

size_t tmnf_win32_log_length(void) {
    return g_log_len;
}

static int stdcall_nargs_from_name(const char *name, uint32_t *out);

uint32_t tmnf_win32_register_import(const char *dll, const char *name) {
    if (!dll || !name) return 0u;
    for (int i = 0; i < g_import_count; i++) {
        if (strcasecmp(g_imports[i].dll, dll) == 0 && strcasecmp(g_imports[i].name, name) == 0) {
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
    imp->logged = 0u;
    imp->gpa_logged = 0u;
    /* 0.16.45: resolve the dispatch properties once at registration so the
     * hot thunk does not repeat name comparisons for every call. */
    imp->is_cdecl = (uint8_t)(is_cdecl_name(dll, name) ? 1 : 0);
    imp->is_openal = (uint8_t)(imp->def && strcasecmp(dll, "OpenAL32.dll") == 0 ? 1 : 0);
    imp->openal_get_error = (uint8_t)(imp->is_openal && strcasecmp(name, "alGetError") == 0 ? 1 : 0);
    imp->fast_kind = 0u;
    if (strcasecmp(dll, "kernel32.dll") == 0) {
        if (strcasecmp(name, "GetLastError") == 0) imp->fast_kind = WIN32_FAST_GET_LAST_ERROR;
        else if (strcasecmp(name, "SetLastError") == 0) imp->fast_kind = WIN32_FAST_SET_LAST_ERROR;
        else if (strcasecmp(name, "TlsGetValue") == 0) imp->fast_kind = WIN32_FAST_TLS_GET;
        else if (strcasecmp(name, "TlsSetValue") == 0) imp->fast_kind = WIN32_FAST_TLS_SET;
        else if (strcasecmp(name, "FlsGetValue") == 0) imp->fast_kind = WIN32_FAST_FLS_GET;
        else if (strcasecmp(name, "FlsSetValue") == 0) imp->fast_kind = WIN32_FAST_FLS_SET;
        else if (strcasecmp(name, "QueryPerformanceCounter") == 0) imp->fast_kind = WIN32_FAST_QPC;
        else if (strcasecmp(name, "QueryPerformanceFrequency") == 0) imp->fast_kind = WIN32_FAST_QPC_FREQ;
        else if (strcasecmp(name, "GetTickCount") == 0) imp->fast_kind = WIN32_FAST_GET_TICK_COUNT;
        else if (strcasecmp(name, "EncodePointer") == 0) imp->fast_kind = WIN32_FAST_ENCODE_POINTER;
        else if (strcasecmp(name, "DecodePointer") == 0) imp->fast_kind = WIN32_FAST_DECODE_POINTER;
        else if (strcasecmp(name, "EnterCriticalSection") == 0) imp->fast_kind = WIN32_FAST_ENTER_CS;
        else if (strcasecmp(name, "LeaveCriticalSection") == 0) imp->fast_kind = WIN32_FAST_LEAVE_CS;
        else if (strcasecmp(name, "InterlockedIncrement") == 0) imp->fast_kind = WIN32_FAST_INTERLOCKED_INC;
        else if (strcasecmp(name, "InterlockedDecrement") == 0) imp->fast_kind = WIN32_FAST_INTERLOCKED_DEC;
        else if (strcasecmp(name, "InterlockedExchange") == 0) imp->fast_kind = WIN32_FAST_INTERLOCKED_XCHG;
        else if (strcasecmp(name, "InterlockedCompareExchange") == 0) imp->fast_kind = WIN32_FAST_INTERLOCKED_CMPXCHG;
    }
    const Win32StubDef *sdef = imp->def ? NULL : find_stub_def(dll, name);
    imp->has_stub = (uint8_t)(sdef ? 1 : 0);
    uint32_t nargs = imp->def ? imp->def->nargs : (sdef ? sdef->nargs : 4u);
    int name_nargs = 0;
    if (!imp->def && !imp->is_cdecl) {
        uint32_t decorated = 0u;
        if (stdcall_nargs_from_name(name, &decorated)) {
            nargs = decorated;
            name_nargs = 1;
        }
    }
    imp->nargs = nargs;
    imp->name_nargs = (uint8_t)name_nargs;
    imp->args_shown = imp->def ? imp->def->nargs
                               : (name_nargs ? nargs : (sdef ? sdef->nargs : 8u));
    if (imp->def) g_implemented_imports++;
    if (dll && strncasecmp(dll, "d3dx9", 5u) == 0 && g_d3dx_import_count < WIN32_MAX_D3DX_IMPORTS) {
        /* Remember every d3dx9 import the exe uses and how its args pop. */
        snprintf(g_d3dx_imports[g_d3dx_import_count], sizeof(g_d3dx_imports[0]), "%s", name);
        g_d3dx_import_kinds[g_d3dx_import_count] = imp->def ? 'F' : (sdef ? 'S' : 'U');
        g_d3dx_import_count++;
    }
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
    if (!line || !g_log || g_log_cap == 0u || g_log_len >= g_log_cap - 1u) return;
    size_t n = strlen(line);
    size_t room = g_log_cap - 1u - g_log_len;
    if (n > room) n = room;
    if (n == 0u) return;
    memcpy(g_log + g_log_len, line, n);
    g_log_len += n;
    g_log[g_log_len] = '\0';
}

uint32_t tmnf_win32_heap_alloc(uint32_t size, int zero) {
    return heap_alloc_size(size, zero);
}

void tmnf_win32_heap_free(uint32_t ptr) {
    heap_free_block(ptr);
}

static void win_format_args(const uint32_t *args, uint32_t nargs, char *buf, size_t cap) {
    size_t used = 0u;
    buf[0] = '\0';
    uint32_t show = nargs < 8u ? nargs : 8u;
    for (uint32_t i = 0u; i < show; i++) {
        int n = snprintf(buf + used, cap - used, "%s0x%08X", i ? "," : "", args[i]);
        if (n < 0 || (size_t)n >= cap - used) break;
        used += (size_t)n;
    }
}

static void remember_recent_call(int call_no, uint32_t thunk_id, uint32_t ret,
                                 const uint32_t *args, uint32_t nargs) {
    WinRecentCall *rc = &g_last20[g_last20_next];
    rc->call_no = call_no;
    rc->thunk_id = thunk_id;
    rc->ret = ret;
    uint32_t n = nargs > 8u ? 8u : nargs;
    rc->nargs = (uint8_t)n;
    for (uint32_t i = 0u; i < n; i++) rc->args[i] = args[i];
    g_last20_next = (g_last20_next + 1) % 20;
    if (g_last20_count < 20) g_last20_count++;
}

static WinFaultEntry *fault_entry_push(void) {
    WinFaultEntry *e = &g_fault_calls[g_fault_call_next];
    g_fault_call_next = (g_fault_call_next + 1) % WIN32_FAULT_CALLS;
    if (g_fault_call_count < WIN32_FAULT_CALLS) g_fault_call_count++;
    return e;
}

static void remember_fault_win32(int call_no, uint32_t thunk_id, uint32_t caller_ret) {
    WinFaultEntry *e = fault_entry_push();
    e->kind = 1u;
    e->call_no = call_no;
    e->a = thunk_id;
    e->b = 0xFFFFFFFFu;
    e->ret = caller_ret;
}

void tmnf_win32_note_d3d9_call(uint32_t obj_type, uint32_t slot, uint32_t ret) {
    WinFaultEntry *e = fault_entry_push();
    e->kind = 2u;
    e->a = slot;
    e->b = obj_type;
    e->ret = ret;
}

void tmnf_win32_note_hle_call(const char *line) {
    if (!line || !*line) return;
    WinFaultEntry *e = fault_entry_push();
    e->kind = 0u;
    snprintf(e->text, sizeof(e->text), "%s", line);
}

/* Copies the last Win32 or D3D9 calls (oldest first, one per line) into out
 * for the startup fault report. Returns how many lines were written. */
int tmnf_win32_fault_calls(char *out, size_t cap) {
    if (!out || cap == 0u) return 0;
    out[0] = '\0';
    int n = g_fault_call_count < WIN32_FAULT_CALLS ? g_fault_call_count : WIN32_FAULT_CALLS;
    if (n <= 0) return 0;
    int start = g_fault_call_count < WIN32_FAULT_CALLS ? 0 : g_fault_call_next;
    size_t used = 0u;
    for (int i = 0; i < n; i++) {
        const WinFaultEntry *e = &g_fault_calls[(start + i) % WIN32_FAULT_CALLS];
        char line[160];
        if (e->kind == 1u) {
            const Win32Import *imp = e->a < (uint32_t)g_import_count ? &g_imports[e->a] : NULL;
            snprintf(line, sizeof(line), "Win32 #%d %.40s!%.64s ret=0x%08X",
                     e->call_no, imp ? imp->dll : "?", imp ? imp->name : "?", e->ret);
        } else if (e->kind == 2u) {
            const char *iface = e->b == 0u ? "IDirect3D9" :
                                (e->b == 1u ? "IDirect3DDevice9" : "object");
            snprintf(line, sizeof(line), "D3D9 %s slot=%u ret=0x%08X",
                     iface, (unsigned)e->a, e->ret);
        } else {
            snprintf(line, sizeof(line), "%s", e->text);
        }
        int k = snprintf(out + used, cap - used, "  %s\n", line);
        if (k < 0 || (size_t)k >= cap - used) break;
        used += (size_t)k;
    }
    return n;
}

static uint32_t win32_missing_result(const char *dll, const char *name) {
    if (!name) return 0u;
    if (strncasecmp(name, "Reg", 3u) == 0) return 2u;
    if (strncasecmp(name, "Direct", 6u) == 0 || strncasecmp(name, "D3D", 3u) == 0 ||
        strncasecmp(name, "CoInitialize", 12u) == 0 || strncasecmp(name, "CoCreate", 8u) == 0 ||
        strncasecmp(name, "CoTask", 6u) == 0 || strncasecmp(name, "CoUninitialize", 14u) == 0 ||
        strncasecmp(name, "CoGet", 5u) == 0 || strncasecmp(name, "CoSet", 5u) == 0) {
        return 0x80004005u;
    }
    if (dll && (strcasecmp(dll, "ddraw.dll") == 0 || strcasecmp(dll, "d3d9.dll") == 0 ||
                strcasecmp(dll, "ole32.dll") == 0)) {
        return 0x80004005u;
    }
    return 0u;
}

/* Stdcall imports carry the argument byte count in their decorated name:
 * Foo@8 is 2 args, Foo@12 is 3. The guessed 4 popped 16 bytes and corrupted
 * the caller's stack (binkw32.dll!BinkSetSoundSystem@8 was the 0.14.0 stop). */
static int stdcall_nargs_from_name(const char *name, uint32_t *out) {
    if (!name) return 0;
    const char *at = strrchr(name, '@');
    if (!at || !at[1]) return 0;
    uint32_t bytes = 0u;
    for (const char *p = at + 1; *p; p++) {
        if (*p < '0' || *p > '9') return 0;
        bytes = bytes * 10u + (uint32_t)(*p - '0');
        if (bytes > 4096u) return 0;
    }
    if (bytes == 0u || (bytes % 4u) != 0u) return 0;
    *out = bytes / 4u;
    return 1;
}

static void win_read_args(CpuState *c, uint32_t nargs, uint32_t out[8]) {
    uint32_t n = nargs > 8u ? 8u : nargs;
    if (n == 0u) return;
    uint32_t esp = c->gpr[REG_ESP];
    uint32_t base = esp + 4u;
    if (base < esp || !gw_valid(base, n * 4u)) {
        for (uint32_t i = 0u; i < n; i++) out[i] = 0u;
        return;
    }
    const uint8_t *p = g_tmnf_guest_base + base;
    for (uint32_t i = 0u; i < n; i++) {
        out[i] = (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
                 ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
        p += 4;
    }
}

/* 0.16.59: inline fast path for the most frequent kernel32 calls. The first
 * call still goes through the generic path so it is logged once. */
static int win32_fast_dispatch(CpuState *c, uint32_t thunk_id, Win32Import *imp) {
    if (!imp || !imp->fast_kind || !imp->logged) return 0;
    g_call_count++;
    if (thunk_id < WIN32_MAX_IMPORTS) g_epoch_calls[thunk_id]++;
    uint32_t esp = c->gpr[REG_ESP];
    /* Read only the stack arguments this call actually consumes: the 0-arg
     * GetLastError/GetTickCount make up most calls and used to read four
     * unused arguments from guest memory every time. */
    uint32_t narg_read = 0u;
    switch (imp->fast_kind) {
        case WIN32_FAST_GET_LAST_ERROR:
        case WIN32_FAST_GET_TICK_COUNT:
            narg_read = 0u;
            break;
        case WIN32_FAST_SET_LAST_ERROR:
        case WIN32_FAST_TLS_GET:
        case WIN32_FAST_FLS_GET:
        case WIN32_FAST_QPC:
        case WIN32_FAST_QPC_FREQ:
        case WIN32_FAST_ENCODE_POINTER:
        case WIN32_FAST_DECODE_POINTER:
        case WIN32_FAST_ENTER_CS:
        case WIN32_FAST_LEAVE_CS:
        case WIN32_FAST_INTERLOCKED_INC:
        case WIN32_FAST_INTERLOCKED_DEC:
            narg_read = 1u;
            break;
        case WIN32_FAST_TLS_SET:
        case WIN32_FAST_FLS_SET:
        case WIN32_FAST_INTERLOCKED_XCHG:
            narg_read = 2u;
            break;
        case WIN32_FAST_INTERLOCKED_CMPXCHG:
            narg_read = 3u;
            break;
        default:
            return 0;
    }
    uint32_t ret = 0u, a0 = 0u, a1 = 0u, a2 = 0u;
    uint32_t need = 4u + narg_read * 4u;
    if (g_tmnf_guest_base && esp < g_tmnf_guest_size &&
        g_tmnf_guest_size - esp >= need) {
        const uint8_t *p = g_tmnf_guest_base + esp;
        __builtin_memcpy(&ret, p, 4u);
        if (narg_read >= 1u) __builtin_memcpy(&a0, p + 4u, 4u);
        if (narg_read >= 2u) __builtin_memcpy(&a1, p + 8u, 4u);
        if (narg_read >= 3u) __builtin_memcpy(&a2, p + 12u, 4u);
    } else {
        ret = win_fast_rd32(esp);
        if (narg_read >= 1u) a0 = win_fast_rd32(esp + 4u);
        if (narg_read >= 2u) a1 = win_fast_rd32(esp + 8u);
        if (narg_read >= 3u) a2 = win_fast_rd32(esp + 12u);
    }
    uint32_t eax = 0u, nargs = 0u;
    switch (imp->fast_kind) {
        case WIN32_FAST_GET_LAST_ERROR:
            eax = g_last_error;
            break;
        case WIN32_FAST_SET_LAST_ERROR:
            nargs = 1u;
            g_last_error = a0;
            win_fast_wr32(TEB_DEFAULT_ADDR + 0x34u, a0);
            break;
        case WIN32_FAST_TLS_GET:
            nargs = 1u;
            eax = a0 < 64u ? g_tls[a0] : 0u;
            break;
        case WIN32_FAST_TLS_SET:
            nargs = 2u;
            eax = 1u;
            if (a0 < 64u) {
                g_tls[a0] = a1;
                win_fast_wr32(TEB_DEFAULT_ADDR + 0xE10u + a0 * 4u, a1);
            }
            break;
        case WIN32_FAST_FLS_GET:
            nargs = 1u;
            eax = (a0 < 1024u && g_fls_used[a0]) ? g_fls[a0] : 0u;
            break;
        case WIN32_FAST_FLS_SET:
            nargs = 2u;
            if (a0 < 1024u && g_fls_used[a0]) { g_fls[a0] = a1; eax = 1u; }
            break;
        case WIN32_FAST_QPC:
            nargs = 1u;
            if (a0) win_fast_wr64(a0, win_monotonic_us() + 1ULL);
            eax = 1u;
            break;
        case WIN32_FAST_QPC_FREQ:
            nargs = 1u;
            if (a0) win_fast_wr64(a0, 1000000ULL);
            eax = 1u;
            break;
        case WIN32_FAST_GET_TICK_COUNT:
            eax = (uint32_t)(win_monotonic_us() / 1000ULL);
            break;
        case WIN32_FAST_ENCODE_POINTER:
        case WIN32_FAST_DECODE_POINTER:
            nargs = 1u;
            eax = a0 ^ g_pointer_cookie;
            break;
        case WIN32_FAST_ENTER_CS:
        case WIN32_FAST_LEAVE_CS:
            nargs = 1u;
            eax = 0u;
            break;
        case WIN32_FAST_INTERLOCKED_INC: {
            nargs = 1u;
            uint32_t v = win_fast_rd32(a0) + 1u;
            win_fast_wr32(a0, v);
            eax = v;
            break;
        }
        case WIN32_FAST_INTERLOCKED_DEC: {
            nargs = 1u;
            uint32_t v = win_fast_rd32(a0) - 1u;
            win_fast_wr32(a0, v);
            eax = v;
            break;
        }
        case WIN32_FAST_INTERLOCKED_XCHG: {
            nargs = 2u;
            uint32_t old = win_fast_rd32(a0);
            win_fast_wr32(a0, a1);
            eax = old;
            break;
        }
        case WIN32_FAST_INTERLOCKED_CMPXCHG: {
            nargs = 3u;
            uint32_t old = win_fast_rd32(a0);
            if (old == a2) win_fast_wr32(a0, a1);
            eax = old;
            break;
        }
        default:
            return 0;
    }
    c->gpr[REG_EAX] = eax;
    c->gpr[REG_ESP] = esp + 4u + nargs * 4u;
    c->eip = ret;
    return 1;
}

int tmnf_win32_try_fast_thunk(void *cpu, uint32_t thunk_id) {
    if (!cpu || thunk_id >= (uint32_t)g_import_count) return 0;
    return win32_fast_dispatch((CpuState *)cpu, thunk_id, &g_imports[thunk_id]);
}

int tmnf_win32_thunk(void *context, void *cpu_ptr, uint32_t thunk_id) {
    (void)context;
    CpuState *c = (CpuState *)cpu_ptr;
    if (thunk_id == WIN32_SEH_RETURN_THUNK_ID) return win_seh_return(c);
    if (thunk_id >= (uint32_t)g_import_count) {
        log_append("missing Win32 thunk #%u (not registered)\n", thunk_id);
        c->stop_reason = STOP_UNIMPL;
        return 0;
    }
    Win32Import *imp = &g_imports[thunk_id];
    if (win32_fast_dispatch(c, thunk_id, imp)) return 1;
    g_call_count++;
    int call_no = g_call_count;
    uint32_t caller_ret = gr32(c->gpr[REG_ESP]);
    uint32_t args[8];
    win_read_args(c, imp->args_shown, args);
    int should_log = 0;
    if (!imp->logged) {
        imp->logged = 1u;
        should_log = 1;
    }
    uint32_t in_eax = c->gpr[REG_EAX];
    int handled = 1;
    /* 0.16.34: the allocation-site report attributes every heap block made by
     * this call to the guest return address and the import name. */
    uint32_t saved_call_eip = g_alloc_call_eip;
    const char *saved_call_api = g_alloc_call_api;
    g_alloc_call_eip = caller_ret;
    g_alloc_call_api = imp->name;
    g_alloc_in_win32_call++;
    if (thunk_id < WIN32_MAX_IMPORTS) g_epoch_calls[thunk_id]++;
    remember_fault_win32(call_no, thunk_id, caller_ret);

    if (imp->is_openal) {
        if (imp->openal_get_error) {
            handled = win_ret_cdecl(c, (uint32_t)alGetError());
        } else {
            /* 0.16.49: the phone log had 100 ms+ win32_us spikes with no API
             * name behind them (AVAudioEngine connect/restart blocking inside
             * an OpenAL call). Time the calls that can reach the backend and
             * log the slow ones; alGet* polls stay untimed on the hot path. */
            int timed = (strncmp(imp->name, "alGet", 5) != 0 &&
                         strncmp(imp->name, "alcGet", 6) != 0);
            double started_ms = timed ? now_ms() : 0.0;
            handled = (int)win_openal_dispatch(c, imp->name);
            if (timed) {
                double elapsed_ms = now_ms() - started_ms;
                if (elapsed_ms >= 5.0 && g_slow_openal_logs < 64) {
                    g_slow_openal_logs++;
                    log_append("[win32] slow OpenAL %s %.1f ms ret=0x%08X\n",
                               imp->name, elapsed_ms, c->gpr[REG_EAX]);
                }
            }
        }
    } else if (!imp->def) {
        g_missing_calls++;
        g_missing_total++;
        record_missing(imp->dll, imp->name);
        char argbuf[160];
        win_format_args(args, imp->args_shown, argbuf, sizeof(argbuf));
        uint32_t fail = imp->is_cdecl ? 0u : win32_missing_result(imp->dll, imp->name);
        log_append("WARNING missing Win32 call: %s!%s args=(%s) -> %s stub nargs=%u%s ret=0x%08X\n",
                   imp->dll, imp->name, argbuf,
                   imp->is_cdecl ? "cdecl" : (imp->name_nargs ? "stdcall-from-name" : (imp->has_stub ? "stdcall" : "stdcall-guessed")),
                   imp->nargs, (imp->has_stub || imp->is_cdecl || imp->name_nargs) ? "" : " (guessed)", fail);
        if (imp->name_nargs) {
            log_append("Win32 call %s!%s: @%u in the name -> nargs=%u (corrected, not the guessed 4)\n",
                       imp->dll, imp->name, imp->nargs * 4u, imp->nargs);
        }
        if (imp->is_cdecl) handled = win_ret_cdecl(c, fail);
        else handled = win_ret(c, imp->nargs, fail);
    } else if (imp->def->fn) {
        handled = imp->def->fn(c);
    } else if (imp->is_cdecl) {
        handled = win_ret_cdecl(c, imp->def->ret);
    } else {
        handled = win_ret(c, imp->def->nargs, imp->def->ret);
    }
    uint32_t ret_val = c->gpr[REG_EAX];
    g_alloc_in_win32_call--;
    g_alloc_call_eip = saved_call_eip;
    g_alloc_call_api = saved_call_api;
    remember_recent_call(call_no, thunk_id, ret_val, args, imp->args_shown);
    if (should_log) {
        char argbuf[160];
        win_format_args(args, imp->args_shown, argbuf, sizeof(argbuf));
        log_append("Win32 call #%d %s!%s args=(%s) ret=0x%08X (in_eax=0x%08X)\n",
                   call_no, imp->dll, imp->name, argbuf, ret_val, in_eax);
    }
    return handled;
}



static uint32_t win_self_call(CpuState *c, uint32_t thunk_addr, const uint32_t *args, int nargs) {
    uint32_t thunk_id = (thunk_addr - THUNK_BASE_ADDR) / THUNK_STRIDE;
    uint32_t esp = 0x00100000u;
    gw32(esp, 0x00001000u);
    for (int i = 0; i < nargs; i++) gw32(esp + 4u + (uint32_t)i * 4u, args ? args[i] : 0u);
    memset(c, 0, sizeof(*c));
    c->gpr[REG_ESP] = esp;
    (void)tmnf_win32_thunk(NULL, c, thunk_id);
    return c->gpr[REG_EAX];
}

int tmnf_win32_fls_self_test(char *log, size_t log_cap) {
    if (log && log_cap > 0u) log[0] = '\0';
    uint8_t *saved_base = g_tmnf_guest_base;
    uint32_t saved_size = g_tmnf_guest_size;
    uint8_t *temp = (uint8_t *)calloc(1u, 2u * 1024u * 1024u);
    if (!temp) {
        if (log) snprintf(log, log_cap, "Fls self-test FAIL: no temp guest memory");
        return 0;
    }
    g_tmnf_guest_base = temp;
    g_tmnf_guest_size = 2u * 1024u * 1024u;
    tmnf_win32_reset(NULL);
    uint32_t th_fls_alloc = tmnf_win32_register_import("KERNEL32.dll", "FlsAlloc");
    uint32_t th_fls_set = tmnf_win32_register_import("KERNEL32.dll", "FlsSetValue");
    uint32_t th_fls_get = tmnf_win32_register_import("KERNEL32.dll", "FlsGetValue");
    uint32_t th_fls_free = tmnf_win32_register_import("KERNEL32.dll", "FlsFree");
    uint32_t th_tls_alloc = tmnf_win32_register_import("KERNEL32.dll", "TlsAlloc");
    uint32_t th_tls_set = tmnf_win32_register_import("KERNEL32.dll", "TlsSetValue");
    CpuState c;
    uint32_t args[4];
    args[0] = 0u;
    uint32_t idx = win_self_call(&c, th_fls_alloc, args, 1);
    args[0] = idx; args[1] = 0x06003A40u;
    uint32_t set_ok = win_self_call(&c, th_fls_set, args, 2);
    args[0] = idx;
    uint32_t got1 = win_self_call(&c, th_fls_get, args, 1);
    args[0] = idx;
    uint32_t got1b = win_self_call(&c, th_fls_get, args, 1);
    uint32_t tls_idx = win_self_call(&c, th_tls_alloc, NULL, 0);
    args[0] = tls_idx; args[1] = 0xDEADBEEFu;
    uint32_t tls_ok = win_self_call(&c, th_tls_set, args, 2);
    args[0] = idx;
    uint32_t got2 = win_self_call(&c, th_fls_get, args, 1);
    args[0] = idx;
    uint32_t free_ok = win_self_call(&c, th_fls_free, args, 1);
    args[0] = idx;
    uint32_t got3 = win_self_call(&c, th_fls_get, args, 1);
    int pass = (idx != 0xFFFFFFFFu && set_ok == 1u && got1 == 0x06003A40u &&
                got1b == 0x06003A40u && tls_ok == 1u && got2 == 0x06003A40u &&
                free_ok == 1u && got3 == 0u);
    if (log && log_cap > 0u) {
        snprintf(log, log_cap,
                 "Fls self-test %s: FlsAlloc=%u FlsSetValue=%u FlsGetValue=0x%08X "
                 "FlsGetValue(again)=0x%08X FlsGetValue(after TlsSetValue)=0x%08X "
                 "FlsFree=%u FlsGetValue(after free)=0x%08X",
                 pass ? "PASS" : "FAIL", idx, set_ok, got1, got1b, got2, free_ok, got3);
    }
    g_tmnf_guest_base = saved_base;
    g_tmnf_guest_size = saved_size;
    free(temp);
    return pass;
}

static uint32_t openal_self_proc(uint32_t th_gpa, uint32_t hmod, const char *name, uint32_t name_addr) {
    guest_write_cstr(name_addr, name, 48u);
    uint32_t args[2];
    args[0] = hmod;
    args[1] = name_addr;
    CpuState c;
    return win_self_call(&c, th_gpa, args, 2);
}

int tmnf_win32_openal_self_test(char *log, size_t log_cap) {
    if (log && log_cap > 0u) log[0] = '\0';
    uint8_t *saved_base = g_tmnf_guest_base;
    uint32_t saved_size = g_tmnf_guest_size;
    uint8_t *temp = (uint8_t *)calloc(1u, 2u * 1024u * 1024u);
    if (!temp) {
        if (log && log_cap > 0u) snprintf(log, log_cap, "OpenAL self-test FAIL: no temp guest memory");
        return 0;
    }
    g_tmnf_guest_base = temp;
    g_tmnf_guest_size = 2u * 1024u * 1024u;
    tmnf_win32_reset(NULL);
    tmnf_audio_clear_log();

    CpuState c;
    uint32_t th_load = tmnf_win32_register_import("KERNEL32.dll", "LoadLibraryA");
    uint32_t th_gpa = tmnf_win32_register_import("KERNEL32.dll", "GetProcAddress");
    uint32_t name_addr = 0x00090000u;
    uint32_t args[8];
    guest_write_cstr(name_addr, "OPENAL32.dll", 64u);
    args[0] = name_addr;
    uint32_t hmod = win_self_call(&c, th_load, args, 1);

    static const char *const proc_names[] = {
        "alcOpenDevice", "alcCreateContext", "alcMakeContextCurrent",
        "alcDestroyContext", "alcCloseDevice",
        "alGetError", "alGetString",
        "alGenBuffers", "alBufferData", "alDeleteBuffers",
        "alGenSources", "alSourcei", "alSourcef", "alSourcePlay",
        "alGetSourcei", "alSourceStop", "alDeleteSources"
    };
    enum { OPENAL_PROC_COUNT = 17 };
    uint32_t th[OPENAL_PROC_COUNT];
    int resolved = 0;
    for (int i = 0; i < OPENAL_PROC_COUNT; i++) {
        th[i] = openal_self_proc(th_gpa, hmod, proc_names[i],
                                 0x00090200u + (uint32_t)i * 48u);
        if (th[i]) resolved++;
    }

    uint32_t device = 0u, context = 0u, current = 0u, err0 = 1u;
    char version[64];
    version[0] = '\0';
    if (hmod && resolved == OPENAL_PROC_COUNT) {
        args[0] = 0u;
        device = win_self_call(&c, th[0], args, 1);
        args[0] = device; args[1] = 0u;
        context = win_self_call(&c, th[1], args, 2);
        args[0] = context;
        current = win_self_call(&c, th[2], args, 1);
        err0 = win_self_call(&c, th[5], NULL, 0);
    }
    if (err0 == 0u) {
        args[0] = AL_VERSION;
        uint32_t vp = win_self_call(&c, th[6], args, 1);
        if (vp) guest_cstr(vp, version, sizeof(version));
    }

    uint32_t pbuf = 0x00091000u, psrc = 0x00091004u, pstate = 0x00091008u;
    uint32_t pcm = 0x00092000u;
    const uint32_t rate = 44100u, samples = 11025u;
    uint32_t buf = 0u, src = 0u, state = 0u, err_buf = 1u, err_play = 1u;
    if (err0 == 0u) {
        args[0] = 1u; args[1] = pbuf;
        (void)win_self_call(&c, th[7], args, 2);
        buf = gr32(pbuf);
        for (uint32_t i = 0u; i < samples; i++) {
            int16_t s = ((i / 50u) & 1u) ? (int16_t)6000 : (int16_t)-6000;
            gw16(pcm + i * 2u, (uint16_t)s);
        }
        args[0] = buf; args[1] = AL_FORMAT_MONO16; args[2] = pcm;
        args[3] = samples * 2u; args[4] = rate;
        (void)win_self_call(&c, th[8], args, 5);
        err_buf = win_self_call(&c, th[5], NULL, 0);
        args[0] = 1u; args[1] = psrc;
        (void)win_self_call(&c, th[10], args, 2);
        src = gr32(psrc);
        args[0] = src; args[1] = AL_BUFFER; args[2] = buf;
        (void)win_self_call(&c, th[11], args, 3);
        float gain = 0.2f;
        uint32_t gain_bits;
        memcpy(&gain_bits, &gain, sizeof(gain_bits));
        args[0] = src; args[1] = AL_GAIN; args[2] = gain_bits;
        (void)win_self_call(&c, th[12], args, 3);
        args[0] = src;
        (void)win_self_call(&c, th[13], args, 1);
        args[0] = src; args[1] = AL_SOURCE_STATE; args[2] = pstate;
        (void)win_self_call(&c, th[14], args, 3);
        state = gr32(pstate);
        err_play = win_self_call(&c, th[5], NULL, 0);
    }

    const char *alog = tmnf_audio_last_log();
    int alog_ok = (alog && strstr(alog, "[audio] source") && strstr(alog, "start")) ? 1 : 0;
    int version_ok = (strcmp(version, "1.1") == 0) ? 1 : 0;
    int pass = (hmod != 0u && resolved == OPENAL_PROC_COUNT &&
                device != 0u && context != 0u && current == 1u &&
                buf != 0u && src != 0u && state == (uint32_t)AL_PLAYING &&
                err0 == 0u && err_buf == 0u && err_play == 0u &&
                version_ok && alog_ok) ? 1 : 0;
    if (log && log_cap > 0u) {
        snprintf(log, log_cap,
                 "OpenAL self-test %s: LoadLibrary=0x%08X GetProcAddress=%d/%d "
                 "device=0x%08X context=0x%08X current=%u buffer=%u source=%u "
                 "state=0x%04X error=%u version=\"%s\" audio_log=%s (%s)\n",
                 pass ? "PASS" : "FAIL", hmod, resolved, (int)OPENAL_PROC_COUNT,
                 device, context, current, buf, src, state, err_play, version,
                 alog_ok ? "PASS" : "FAIL",
                 alog_ok ? "audio PASS: source start logged" : "audio log missing");
    }

    if (hmod && resolved == OPENAL_PROC_COUNT) {
        args[0] = src; (void)win_self_call(&c, th[15], args, 1);
        args[0] = 1u; args[1] = psrc; (void)win_self_call(&c, th[16], args, 2);
        args[0] = 1u; args[1] = pbuf; (void)win_self_call(&c, th[9], args, 2);
        args[0] = 0u; (void)win_self_call(&c, th[2], args, 1);
        args[0] = context; (void)win_self_call(&c, th[3], args, 1);
        args[0] = device; (void)win_self_call(&c, th[4], args, 1);
    }
    tmnf_win32_reset(NULL);
    g_tmnf_guest_base = saved_base;
    g_tmnf_guest_size = saved_size;
    free(temp);
    return pass;
}

int tmnf_win32_loop_self_test(char *log, size_t log_cap) {
    if (log && log_cap > 0u) log[0] = '\0';
    uint8_t *saved_base = g_tmnf_guest_base;
    uint32_t saved_size = g_tmnf_guest_size;
    uint8_t *temp = (uint8_t *)calloc(1u, 2u * 1024u * 1024u);
    if (!temp) {
        if (log && log_cap > 0u) snprintf(log, log_cap, "Win32 loop self-test FAIL: no temp guest memory");
        return 0;
    }
    g_tmnf_guest_base = temp;
    g_tmnf_guest_size = 2u * 1024u * 1024u;
    tmnf_win32_reset(NULL);

    uint32_t th_peek_w = tmnf_win32_register_import("user32.dll", "PeekMessageW");
    uint32_t th_peek_a = tmnf_win32_register_import("user32.dll", "PeekMessageA");
    uint32_t th_get_a = tmnf_win32_register_import("user32.dll", "GetMessageA");
    uint32_t th_get_w = tmnf_win32_register_import("user32.dll", "GetMessageW");
    uint32_t th_disp_w = tmnf_win32_register_import("user32.dll", "DispatchMessageW");
    uint32_t th_disp_a = tmnf_win32_register_import("user32.dll", "DispatchMessageA");
    uint32_t th_set_timer = tmnf_win32_register_import("user32.dll", "SetTimer");
    uint32_t th_kill_timer = tmnf_win32_register_import("user32.dll", "KillTimer");
    uint32_t th_post_quit = tmnf_win32_register_import("user32.dll", "PostQuitMessage");
    uint32_t th_sleep = tmnf_win32_register_import("kernel32.dll", "Sleep");
    uint32_t th_wait = tmnf_win32_register_import("kernel32.dll", "WaitForSingleObject");
    uint32_t th_tick = tmnf_win32_register_import("kernel32.dll", "GetTickCount");
    uint32_t th_qpc = tmnf_win32_register_import("kernel32.dll", "QueryPerformanceCounter");
    (void)th_get_w;

    CpuState c;
    uint32_t msg = 0x00080000u;
    uint32_t qpc_addr = 0x00080040u;
    uint32_t args[8];
    args[0] = msg; args[1] = 0u; args[2] = 0u; args[3] = 0u; args[4] = 1u;
    uint32_t peek_w_empty = win_self_call(&c, th_peek_w, args, 5);
    uint32_t peek_a_empty = win_self_call(&c, th_peek_a, args, 5);
    args[0] = msg; args[1] = 0u; args[2] = 0u; args[3] = 0u;
    uint32_t get_first = win_self_call(&c, th_get_a, args, 4);
    uint32_t get_first_msg = gr32(msg + 4u);
    args[0] = 0u; args[1] = 0u; args[2] = 50u; args[3] = 0u;
    uint32_t timer_id = win_self_call(&c, th_set_timer, args, 4);
    args[0] = 0u; args[1] = timer_id;
    uint32_t kill_first = win_self_call(&c, th_kill_timer, args, 2);
    uint32_t kill_again = win_self_call(&c, th_kill_timer, args, 2);

    double start_ms = now_ms();
    uint32_t tick_start = win_self_call(&c, th_tick, NULL, 0);
    args[0] = qpc_addr;
    (void)win_self_call(&c, th_qpc, args, 1);
    uint64_t qpc_start = gr64(qpc_addr);

    int iterations = 1000;
    int peek_zero = 1, get_one = 1, timer_ok = 1, sleep_ok = 1, wait_ok = 1;
    for (int i = 0; i < iterations; i++) {
        args[0] = msg; args[1] = 0u; args[2] = 0u; args[3] = 0u; args[4] = 1u;
        if (win_self_call(&c, th_peek_w, args, 5) != 0u) peek_zero = 0;
        if ((i & 1) == 0) {
            if (win_self_call(&c, th_peek_a, args, 5) != 0u) peek_zero = 0;
        }
        args[0] = msg; args[1] = 0u; args[2] = 0u; args[3] = 0u;
        uint32_t gm = win_self_call(&c, th_get_a, args, 4);
        if (gm != 1u || gr32(msg + 4u) != 0u) get_one = 0;
        args[0] = msg;
        (void)win_self_call(&c, (i & 1) ? th_disp_a : th_disp_w, args, 1);
        args[0] = 0u; args[1] = 0u; args[2] = 50u; args[3] = 0u;
        uint32_t id = win_self_call(&c, th_set_timer, args, 4);
        args[0] = 0u; args[1] = id;
        if (id == 0u || win_self_call(&c, th_kill_timer, args, 2) != 1u) timer_ok = 0;
        args[0] = 1u;
        if (win_self_call(&c, th_sleep, args, 1) != 0u) sleep_ok = 0;
        args[0] = 0u; args[1] = 0u;
        if (win_self_call(&c, th_wait, args, 2) != 0u) wait_ok = 0;
        (void)win_self_call(&c, th_tick, NULL, 0);
        args[0] = qpc_addr;
        (void)win_self_call(&c, th_qpc, args, 1);
    }
    double elapsed_ms = now_ms() - start_ms;
    uint32_t tick_end = win_self_call(&c, th_tick, NULL, 0);
    args[0] = qpc_addr;
    (void)win_self_call(&c, th_qpc, args, 1);
    uint64_t qpc_end = gr64(qpc_addr);
    if (tick_end <= tick_start) {
        double until = now_ms() + 1.0;
        while (now_ms() < until) { }
        tick_end = win_self_call(&c, th_tick, NULL, 0);
        elapsed_ms = now_ms() - start_ms;
    }

    args[0] = 0u;
    (void)win_self_call(&c, th_post_quit, args, 1);
    args[0] = msg; args[1] = 0u; args[2] = 0u; args[3] = 0u; args[4] = 1u;
    uint32_t peek_quit = win_self_call(&c, th_peek_w, args, 5);
    uint32_t peek_quit_msg = gr32(msg + 4u);
    uint32_t peek_after_quit = win_self_call(&c, th_peek_w, args, 5);
    args[0] = 0u;
    (void)win_self_call(&c, th_post_quit, args, 1);
    args[0] = msg; args[1] = 0u; args[2] = 0u; args[3] = 0u;
    uint32_t get_quit = win_self_call(&c, th_get_a, args, 4);
    uint32_t get_quit_msg = gr32(msg + 4u);
    uint32_t get_quit_after = win_self_call(&c, th_get_a, args, 4);

    int pass = (peek_w_empty == 0u && peek_a_empty == 0u &&
                get_first == 1u && get_first_msg == 0u &&
                timer_id != 0u && kill_first == 1u && kill_again == 0u &&
                peek_zero && get_one && timer_ok && sleep_ok && wait_ok &&
                elapsed_ms < 500.0 && tick_end > tick_start && qpc_end > qpc_start &&
                peek_quit == 1u && peek_quit_msg == 0x0012u && peek_after_quit == 0u &&
                get_quit == 0u && get_quit_msg == 0x0012u && get_quit_after == 1u) ? 1 : 0;

    if (log && log_cap > 0u) {
        snprintf(log, log_cap,
                 "Win32 loop self-test %s: iterations=%d elapsed_ms=%.2f "
                 "tick=%u->%u qpc=%llu->%llu peek_remove=%u get_ret=%u get_kind=0x%04X "
                 "timer_id=%u kill=%u kill_again=%u quit_peek=%u quit_get=%u",
                 pass ? "PASS" : "FAIL", iterations, elapsed_ms,
                 tick_start, tick_end,
                 (unsigned long long)qpc_start, (unsigned long long)qpc_end,
                 peek_w_empty, get_first, get_first_msg,
                 timer_id, kill_first, kill_again, peek_quit, get_quit);
    }

    tmnf_win32_reset(NULL);
    g_tmnf_guest_base = saved_base;
    g_tmnf_guest_size = saved_size;
    free(temp);
    return pass;
}

int tmnf_win32_fs_self_test(const char *game_root, char *log, size_t log_cap) {
    if (log && log_cap > 0u) log[0] = '\0';
    if (!game_root || !*game_root) {
        if (log && log_cap > 0u) snprintf(log, log_cap, "Win32 fs self-test FAIL: no game root");
        return 0;
    }
    char gd_dir[1200], skins_dir[1200], game_file[1400];
    mkdir(game_root, 0755);
    snprintf(gd_dir, sizeof(gd_dir), "%s/GameData", game_root);
    snprintf(skins_dir, sizeof(skins_dir), "%s/GameData/Skins", game_root);
    mkdir(gd_dir, 0755);
    mkdir(skins_dir, 0755);
    snprintf(game_file, sizeof(game_file), "%s/GameData/Skins/Demo Case File.gbx", game_root);
    FILE *setup = fopen(game_file, "wb");
    if (!setup) {
        if (log && log_cap > 0u) snprintf(log, log_cap, "Win32 fs self-test FAIL: cannot create test game file");
        return 0;
    }
    fwrite("UnpackedGameData", 1u, 16u, setup);
    fclose(setup);
    char nadeo_file[1400];
    snprintf(nadeo_file, sizeof(nadeo_file), "%s/Nadeo.ini", game_root);
    FILE *nsetup = fopen(nadeo_file, "wb");
    if (nsetup) {
        fwrite("NadeoIniData", 1u, 12u, nsetup);
        fclose(nsetup);
    }
    /* 0.16.30: Skins\Avatars\Flags is a dotless folder, the one the game's
     * "*.*" browse must find to install the flag avatars. */
    char avatars_dir[1400], flags_dir[1400], avatar_file[1500];
    snprintf(avatars_dir, sizeof(avatars_dir), "%s/GameData/Skins/Avatars", game_root);
    snprintf(flags_dir, sizeof(flags_dir), "%s/GameData/Skins/Avatars/Flags", game_root);
    mkdir(avatars_dir, 0755);
    mkdir(flags_dir, 0755);
    snprintf(avatar_file, sizeof(avatar_file), "%s/GameData/Skins/Avatars/Flags/USA.dds", game_root);
    FILE *avatar_setup = fopen(avatar_file, "wb");
    if (avatar_setup) {
        fwrite("DDS ", 1u, 4u, avatar_setup);
        fclose(avatar_setup);
    }
    /* 0.16.35: the user's Documents\TmForever\Scores folder is a real folder
     * under the game root, not an alias of the game root itself. */
    char scores_dir[1400];
    snprintf(scores_dir, sizeof(scores_dir), "%s/Scores", game_root);
    mkdir(scores_dir, 0755);
    /* 0.16.37: the shared ProgramData\TmForever tree lives below the game root
     * as Manialinks\ChallengeMusics (the menu browses it after profile
     * creation). An unanchored path aliased that browse onto the game root,
     * where a folder of the same name made Browse recurse on itself. */
    char manialinks_dir[1400], chmusics_dir[1500], chmusic_file[1600];
    snprintf(manialinks_dir, sizeof(manialinks_dir), "%s/Manialinks", game_root);
    snprintf(chmusics_dir, sizeof(chmusics_dir), "%s/ChallengeMusics", manialinks_dir);
    mkdir(manialinks_dir, 0755);
    mkdir(chmusics_dir, 0755);
    snprintf(chmusic_file, sizeof(chmusic_file), "%s/deep.gbx", chmusics_dir);
    FILE *music_setup = fopen(chmusic_file, "wb");
    if (music_setup) {
        fwrite("MusicCache", 1u, 10u, music_setup);
        fclose(music_setup);
    }
    /* A folder outside any known root: its "*.*" browse names the folder
     * itself (parent of the wildcard), not the game root. */
    char extra_dir[1400], extra_file[1500];
    snprintf(extra_dir, sizeof(extra_dir), "%s/ExtraMusic", game_root);
    mkdir(extra_dir, 0755);
    snprintf(extra_file, sizeof(extra_file), "%s/list.gbx", extra_dir);
    FILE *extra_setup = fopen(extra_file, "wb");
    if (extra_setup) {
        fwrite("ExtraMusic", 1u, 10u, extra_setup);
        fclose(extra_setup);
    }

    uint8_t *saved_base = g_tmnf_guest_base;
    uint32_t saved_size = g_tmnf_guest_size;
    uint8_t *temp = (uint8_t *)calloc(1u, 2u * 1024u * 1024u);
    if (!temp) {
        if (log && log_cap > 0u) snprintf(log, log_cap, "Win32 fs self-test FAIL: no temp guest memory");
        return 0;
    }
    g_tmnf_guest_base = temp;
    g_tmnf_guest_size = 2u * 1024u * 1024u;
    tmnf_win32_reset(game_root);

    uint32_t th_cf_w = tmnf_win32_register_import("kernel32.dll", "CreateFileW");
    uint32_t th_cf_a = tmnf_win32_register_import("kernel32.dll", "CreateFileA");
    uint32_t th_read = tmnf_win32_register_import("kernel32.dll", "ReadFile");
    uint32_t th_write = tmnf_win32_register_import("kernel32.dll", "WriteFile");
    uint32_t th_size = tmnf_win32_register_import("kernel32.dll", "GetFileSize");
    uint32_t th_seek = tmnf_win32_register_import("kernel32.dll", "SetFilePointer");
    uint32_t th_ftime = tmnf_win32_register_import("kernel32.dll", "GetFileTime");
    uint32_t th_attr_w = tmnf_win32_register_import("kernel32.dll", "GetFileAttributesW");
    uint32_t th_close = tmnf_win32_register_import("kernel32.dll", "CloseHandle");
    uint32_t th_mkdir_w = tmnf_win32_register_import("kernel32.dll", "CreateDirectoryW");
    uint32_t th_find_w = tmnf_win32_register_import("kernel32.dll", "FindFirstFileW");
    uint32_t th_findnext_w = tmnf_win32_register_import("kernel32.dll", "FindNextFileW");
    uint32_t th_find_close = tmnf_win32_register_import("kernel32.dll", "FindClose");
    uint32_t th_temp_w = tmnf_win32_register_import("kernel32.dll", "GetTempFileNameW");
    uint32_t th_curdir_w = tmnf_win32_register_import("kernel32.dll", "GetCurrentDirectoryW");
    uint32_t th_modfile_w = tmnf_win32_register_import("kernel32.dll", "GetModuleFileNameW");

    uint32_t p_gamedata = 0x00090000u;
    uint32_t p_config_w = 0x00090200u;
    uint32_t p_config_a = 0x00090400u;
    uint32_t p_subdir = 0x00090600u;
    uint32_t p_findpat = 0x00090800u;
    uint32_t p_tempdir = 0x00090A00u;
    uint32_t p_tempout = 0x00090C00u;
    uint32_t p_curbuf = 0x00090E00u;
    uint32_t p_modbuf = 0x00091000u;
    uint32_t p_buf1 = 0x00092000u;
    uint32_t p_buf2 = 0x00093000u;
    uint32_t p_payload = 0x00094000u;
    uint32_t p_read = 0x00094100u;
    uint32_t p_wrote = 0x00094104u;
    uint32_t p_prefix = 0x00094108u;
    uint32_t p_findout = 0x00095000u;
    uint32_t p_nadeo_docs = 0x00095280u;
    uint32_t p_nadeo_doubled = 0x00095400u;
    uint32_t p_docs_dir = 0x00095800u;
    uint32_t p_buf3 = 0x00096000u;
    uint32_t p_wild_avatars = 0x00097000u;
    uint32_t p_wild_flags = 0x00097200u;
    uint32_t p_ftime = 0x00097400u;
    uint32_t p_scores_dir = 0x00097600u;
    uint32_t p_scores_alias = 0x00097800u;
    uint32_t p_pdata_dir = 0x00097C00u;
    uint32_t p_pdata_alias = 0x00098000u;
    uint32_t p_pdata_wild = 0x00098400u;
    uint32_t p_extra_wild = 0x00098800u;
    const char *payload = "SavedConfigData-123";

    guest_write_wstr(p_gamedata, "C:\\TrackMania\\GAMEDATA\\SKINS\\demo case file.gbx", 260u);
    guest_write_wstr(p_config_w, "C:\\TrackMania\\Config\\Default.Input.Gbx", 260u);
    guest_write_cstr(p_config_a, "c:\\trackmania\\config\\DEFAULT.INPUT.gbx", 260u);
    guest_write_wstr(p_subdir, "C:\\TrackMania\\CONFIG\\SubFolder", 260u);
    guest_write_wstr(p_findpat, "C:\\TrackMania\\CONFIG\\default.input.gbx", 260u);
    guest_write_wstr(p_tempdir, "C:\\Users\\Player\\AppData\\Local\\Temp", 260u);
    guest_write_wstr(p_prefix, "tmn", 16u);
    guest_write_cstr(p_payload, payload, 32u);
    guest_write_wstr(p_nadeo_docs, "C:\\Users\\Player\\Documents\\TrackMania\\Nadeo.ini", 260u);
    guest_write_wstr(p_nadeo_doubled,
                     "C:\\var\\mobile\\Containers\\Data\\Application\\abc\\Documents\\Data\\Application\\def\\"
                     "Library\\Application Support\\TMNFNative\\Game\\TrackMania\\Nadeo.ini", 260u);
    guest_write_wstr(p_docs_dir, "C:\\Users\\Player\\Documents", 260u);
    guest_write_wstr(p_wild_avatars, "C:\\TrackMania\\GameData\\Skins\\Avatars\\*.*", 260u);
    guest_write_wstr(p_wild_flags, "C:\\TrackMania\\GameData\\Skins\\Avatars\\Flags\\*.*", 260u);
    guest_write_wstr(p_scores_dir, "C:\\Users\\Player\\Documents\\TmForever\\Scores", 260u);
    guest_write_wstr(p_scores_alias,
                     "C:\\Users\\Player\\Documents\\TmForever\\Scores\\GameData\\Skins\\Demo Case File.gbx", 260u);
    guest_write_wstr(p_pdata_dir, "C:\\ProgramData\\TmForever\\Manialinks\\ChallengeMusics", 260u);
    guest_write_wstr(p_pdata_alias,
                     "C:\\ProgramData\\TmForever\\Manialinks\\ChallengeMusics\\GameData\\Skins\\Demo Case File.gbx", 260u);
    guest_write_wstr(p_pdata_wild, "C:\\ProgramData\\TmForever\\Manialinks\\ChallengeMusics\\*.*", 260u);
    guest_write_wstr(p_extra_wild, "C:\\Anything\\ExtraMusic\\*.*", 260u);

    CpuState c;
    uint32_t args[8];
    args[0] = p_gamedata; args[1] = 0x80000000u; args[2] = 1u; args[3] = 0u;
    args[4] = 3u; args[5] = 0x80u; args[6] = 0u;
    uint32_t gh = win_self_call(&c, th_cf_w, args, 7);
    int ci_open = (gh != 0xFFFFFFFFu && gh != 0u) ? 1 : 0;
    uint32_t read_ret = 0u, read_bytes = 0u, size_val = 0u, seek_val = 0xFFFFFFFFu;
    int filetime_ok = 0;
    uint32_t ft_ret = 0u;
    if (ci_open) {
        args[0] = gh; args[1] = p_buf1; args[2] = 64u; args[3] = p_read; args[4] = 0u;
        read_ret = win_self_call(&c, th_read, args, 5);
        read_bytes = gr32(p_read);
        args[0] = gh; args[1] = 0u;
        size_val = win_self_call(&c, th_size, args, 2);
        args[0] = gh; args[1] = 0u; args[2] = 0u; args[3] = 0u;
        seek_val = win_self_call(&c, th_seek, args, 4);
        /* 0.16.31: CSystemManagerFile::GetTimeWrite asks for only the
         * last-write FILETIME: GetFileTime(h, NULL, NULL, &out).
         * 0.16.32: the read-only GameData asset reports the browser port's
         * fixed asset FILETIME so the checksum cache stays valid. */
        gw32(p_ftime, 0u);
        gw32(p_ftime + 4u, 0u);
        args[0] = gh; args[1] = 0u; args[2] = 0u; args[3] = p_ftime;
        ft_ret = win_self_call(&c, th_ftime, args, 4);
        uint64_t got_ft = (uint64_t)gr32(p_ftime) | ((uint64_t)gr32(p_ftime + 4u) << 32);
        filetime_ok = (ft_ret == 1u && got_ft == WIN32_ASSET_FILETIME) ? 1 : 0;
        args[0] = gh;
        (void)win_self_call(&c, th_close, args, 1);
    }
    int data_match = (read_ret == 1u && read_bytes == 16u &&
                      memcmp(temp + p_buf1, "UnpackedGameData", 16) == 0) ? 1 : 0;

    args[0] = p_gamedata;
    uint32_t gattr = win_self_call(&c, th_attr_w, args, 1);
    int readonly_ok = ((gattr & 0x01u) != 0u && (gattr & 0x10u) == 0u) ? 1 : 0;

    args[0] = p_gamedata; args[1] = 0xC0000000u; args[2] = 1u; args[3] = 0u;
    args[4] = 3u; args[5] = 0x80u; args[6] = 0u;
    uint32_t ro_h = win_self_call(&c, th_cf_w, args, 7);
    uint32_t ro_write = 1u;
    uint32_t ro_wrote = 99u;
    int ro_blocked = 0;
    if (ro_h != 0xFFFFFFFFu && ro_h != 0u) {
        args[0] = ro_h; args[1] = p_payload; args[2] = 5u; args[3] = p_wrote; args[4] = 0u;
        ro_write = win_self_call(&c, th_write, args, 5);
        ro_wrote = gr32(p_wrote);
        args[0] = ro_h;
        (void)win_self_call(&c, th_close, args, 1);
        ro_blocked = (ro_write == 0u && ro_wrote == 0u) ? 1 : 0;
    }

    args[0] = p_config_w; args[1] = 0xC0000000u; args[2] = 1u; args[3] = 0u;
    args[4] = 2u; args[5] = 0x80u; args[6] = 0u;
    uint32_t ch = win_self_call(&c, th_cf_w, args, 7);
    uint32_t write_ok = 0u, wrote = 0u;
    if (ch != 0xFFFFFFFFu && ch != 0u) {
        args[0] = ch; args[1] = p_payload; args[2] = 19u; args[3] = p_wrote; args[4] = 0u;
        write_ok = win_self_call(&c, th_write, args, 5);
        wrote = gr32(p_wrote);
        args[0] = ch;
        (void)win_self_call(&c, th_close, args, 1);
    }

    args[0] = p_config_a; args[1] = 0x80000000u; args[2] = 1u; args[3] = 0u;
    args[4] = 3u; args[5] = 0x80u; args[6] = 0u;
    uint32_t ch2 = win_self_call(&c, th_cf_a, args, 7);
    int case_open = (ch2 != 0xFFFFFFFFu && ch2 != 0u) ? 1 : 0;
    int config_time_ok = 0;
    uint32_t cfg_read = 0u, cfg_bytes = 0u, cfg_size = 0u, cfg_seek = 0xFFFFFFFFu;
    if (case_open) {
        args[0] = ch2; args[1] = p_buf2; args[2] = 64u; args[3] = p_read; args[4] = 0u;
        cfg_read = win_self_call(&c, th_read, args, 5);
        cfg_bytes = gr32(p_read);
        args[0] = ch2; args[1] = 0u;
        cfg_size = win_self_call(&c, th_size, args, 2);
        args[0] = ch2; args[1] = 0u; args[2] = 0u; args[3] = 0u;
        cfg_seek = win_self_call(&c, th_seek, args, 4);
        gw32(p_ftime, 0u);
        gw32(p_ftime + 4u, 0u);
        args[0] = ch2; args[1] = 0u; args[2] = 0u; args[3] = p_ftime;
        uint32_t cft_ret = win_self_call(&c, th_ftime, args, 4);
        char cfg_host[1400];
        snprintf(cfg_host, sizeof(cfg_host), "%s/Config/Default.Input.Gbx", game_root);
        struct stat cst;
        uint64_t want_cft = 0u;
        if (stat(cfg_host, &cst) == 0)
            want_cft = ((uint64_t)cst.st_mtime + 11644473600ULL) * 10000000ULL;
        uint64_t got_cft = (uint64_t)gr32(p_ftime) | ((uint64_t)gr32(p_ftime + 4u) << 32);
        config_time_ok = (cft_ret == 1u && want_cft != 0u && got_cft == want_cft) ? 1 : 0;
        args[0] = ch2;
        (void)win_self_call(&c, th_close, args, 1);
    }
    int config_roundtrip = (ch != 0xFFFFFFFFu && ch != 0u && write_ok == 1u && wrote == 19u &&
                            case_open && cfg_read == 1u && cfg_bytes == 19u &&
                            cfg_size == 19u && cfg_seek == 0u &&
                            memcmp(temp + p_buf2, payload, 19) == 0) ? 1 : 0;

    args[0] = p_subdir; args[1] = 0u;
    uint32_t mkdir_ok = win_self_call(&c, th_mkdir_w, args, 2);
    args[0] = p_subdir;
    uint32_t dattr = win_self_call(&c, th_attr_w, args, 1);
    int dir_ok = (mkdir_ok == 1u && (dattr & 0x10u) != 0u) ? 1 : 0;

    args[0] = p_findpat; args[1] = p_findout;
    uint32_t fh = win_self_call(&c, th_find_w, args, 2);
    char found[260];
    found[0] = '\0';
    int find_ok = 0;
    if (fh != 0xFFFFFFFFu && fh != 0u) {
        guest_wstr(p_findout + 44u, found, sizeof(found));
        find_ok = (strcasecmp(found, "Default.Input.Gbx") == 0) ? 1 : 0;
        args[0] = fh;
        (void)win_self_call(&c, th_find_close, args, 1);
    }

    /* 0.16.30: "*.*" must find the dotless Flags folder (and USA.dds in it),
     * as the game's ScanDiskForAvatars browse does at Skins\Avatars. */
    int wildcard_dir = 0;
    args[0] = p_wild_avatars; args[1] = p_findout;
    uint32_t wfh = win_self_call(&c, th_find_w, args, 2);
    if (wfh != 0xFFFFFFFFu && wfh != 0u) {
        for (int i = 0; i < 32; i++) {
            char name[260];
            name[0] = '\0';
            guest_wstr(p_findout + 44u, name, sizeof(name));
            uint32_t attr = gr32(p_findout);
            if (strcasecmp(name, "Flags") == 0 && (attr & 0x10u) != 0u) {
                wildcard_dir = 1;
                break;
            }
            args[0] = wfh; args[1] = p_findout;
            if (win_self_call(&c, th_findnext_w, args, 2) == 0u) break;
        }
        args[0] = wfh;
        (void)win_self_call(&c, th_find_close, args, 1);
    }
    int wildcard_dds = 0;
    args[0] = p_wild_flags; args[1] = p_findout;
    uint32_t wfh2 = win_self_call(&c, th_find_w, args, 2);
    if (wfh2 != 0xFFFFFFFFu && wfh2 != 0u) {
        for (int i = 0; i < 32; i++) {
            char name[260];
            name[0] = '\0';
            guest_wstr(p_findout + 44u, name, sizeof(name));
            uint32_t attr = gr32(p_findout);
            if (strcasecmp(name, "USA.dds") == 0 && (attr & 0x10u) == 0u) {
                wildcard_dds = 1;
                break;
            }
            args[0] = wfh2; args[1] = p_findout;
            if (win_self_call(&c, th_findnext_w, args, 2) == 0u) break;
        }
        args[0] = wfh2;
        (void)win_self_call(&c, th_find_close, args, 1);
    }

    args[0] = p_tempdir; args[1] = p_prefix; args[2] = 0u; args[3] = p_tempout;
    uint32_t temp_num = win_self_call(&c, th_temp_w, args, 4);
    int temp_ok = 0;
    if (temp_num != 0u) {
        args[0] = p_tempout;
        uint32_t tattr = win_self_call(&c, th_attr_w, args, 1);
        temp_ok = (tattr != 0xFFFFFFFFu && (tattr & 0x10u) == 0u) ? 1 : 0;
    }

    args[0] = 260u; args[1] = p_curbuf;
    uint32_t cur_ret = win_self_call(&c, th_curdir_w, args, 2);
    char cur[260];
    cur[0] = '\0';
    if (cur_ret && cur_ret < 260u) guest_wstr(p_curbuf, cur, sizeof(cur));
    int current_ok = (cur_ret > 0u && strstr(cur, "TrackMania") != NULL) ? 1 : 0;

    args[0] = 0u; args[1] = p_modbuf; args[2] = 260u;
    uint32_t mod_ret = win_self_call(&c, th_modfile_w, args, 3);
    char mod[260];
    mod[0] = '\0';
    if (mod_ret && mod_ret < 260u) guest_wstr(p_modbuf, mod, sizeof(mod));
    int module_ok = (mod_ret > 0u && find_case(mod, "TmForever.exe") != NULL) ? 1 : 0;

    int nadeo_read = 0;
    args[0] = p_nadeo_docs; args[1] = 0x80000000u; args[2] = 1u; args[3] = 0u;
    args[4] = 3u; args[5] = 0x80u; args[6] = 0u;
    uint32_t nh = win_self_call(&c, th_cf_w, args, 7);
    if (nh != 0xFFFFFFFFu && nh != 0u) {
        args[0] = nh; args[1] = p_buf3; args[2] = 64u; args[3] = p_read; args[4] = 0u;
        (void)win_self_call(&c, th_read, args, 5);
        uint32_t nb = gr32(p_read);
        args[0] = nh; (void)win_self_call(&c, th_close, args, 1);
        nadeo_read = (nb == 12u && memcmp(temp + p_buf3, "NadeoIniData", 12) == 0) ? 1 : 0;
    }
    int doubled_read = 0;
    args[0] = p_nadeo_doubled; args[1] = 0x80000000u; args[2] = 1u; args[3] = 0u;
    args[4] = 3u; args[5] = 0x80u; args[6] = 0u;
    uint32_t dh = win_self_call(&c, th_cf_w, args, 7);
    if (dh != 0xFFFFFFFFu && dh != 0u) {
        args[0] = dh; args[1] = p_buf3; args[2] = 64u; args[3] = p_read; args[4] = 0u;
        (void)win_self_call(&c, th_read, args, 5);
        uint32_t db = gr32(p_read);
        args[0] = dh; (void)win_self_call(&c, th_close, args, 1);
        doubled_read = (db == 12u && memcmp(temp + p_buf3, "NadeoIniData", 12) == 0) ? 1 : 0;
    }
    args[0] = p_docs_dir;
    uint32_t docs_attr = win_self_call(&c, th_attr_w, args, 1);
    int docs_dir = ((docs_attr & 0x10u) != 0u) ? 1 : 0;

    /* 0.16.35: Documents\TmForever\Scores is <root>/Scores (a folder), and a
     * path below it must not collapse onto the game root's GameData. */
    args[0] = p_scores_dir;
    uint32_t scores_attr = win_self_call(&c, th_attr_w, args, 1);
    int scores_dir_ok = ((scores_attr & 0x10u) != 0u) ? 1 : 0;
    args[0] = p_scores_alias;
    uint32_t scores_alias_attr = win_self_call(&c, th_attr_w, args, 1);
    int scores_alias_ok = (scores_alias_attr == 0xFFFFFFFFu) ? 1 : 0;

    /* 0.16.37: ProgramData\TmForever is anchored like Documents\TmForever:
     * Manialinks\ChallengeMusics is a real folder under the game root, a path
     * below it does not alias onto the root's GameData, and its "*.*" browse
     * lists that folder instead of the game root. */
    args[0] = p_pdata_dir;
    uint32_t pdata_attr = win_self_call(&c, th_attr_w, args, 1);
    int pdata_dir_ok = ((pdata_attr & 0x10u) != 0u) ? 1 : 0;
    args[0] = p_pdata_alias;
    uint32_t pdata_alias_attr = win_self_call(&c, th_attr_w, args, 1);
    int pdata_alias_ok = (pdata_alias_attr == 0xFFFFFFFFu) ? 1 : 0;
    int pdata_wild_ok = 0;
    args[0] = p_pdata_wild; args[1] = p_findout;
    uint32_t pfh = win_self_call(&c, th_find_w, args, 2);
    if (pfh != 0xFFFFFFFFu && pfh != 0u) {
        for (int i = 0; i < 32; i++) {
            char name[260];
            name[0] = '\0';
            guest_wstr(p_findout + 44u, name, sizeof(name));
            uint32_t attr = gr32(p_findout);
            if (strcasecmp(name, "deep.gbx") == 0 && (attr & 0x10u) == 0u) {
                pdata_wild_ok = 1;
                break;
            }
            args[0] = pfh; args[1] = p_findout;
            if (win_self_call(&c, th_findnext_w, args, 2) == 0u) break;
        }
        args[0] = pfh;
        (void)win_self_call(&c, th_find_close, args, 1);
    }
    int extra_wild_ok = 0;
    args[0] = p_extra_wild; args[1] = p_findout;
    uint32_t efh = win_self_call(&c, th_find_w, args, 2);
    if (efh != 0xFFFFFFFFu && efh != 0u) {
        for (int i = 0; i < 32; i++) {
            char name[260];
            name[0] = '\0';
            guest_wstr(p_findout + 44u, name, sizeof(name));
            if (strcasecmp(name, "list.gbx") == 0) {
                extra_wild_ok = 1;
                break;
            }
            args[0] = efh; args[1] = p_findout;
            if (win_self_call(&c, th_findnext_w, args, 2) == 0u) break;
        }
        args[0] = efh;
        (void)win_self_call(&c, th_find_close, args, 1);
    }

    int pass = (ci_open && data_match && size_val == 16u && seek_val == 0u &&
                filetime_ok && readonly_ok && ro_blocked && config_roundtrip &&
                config_time_ok && case_open && dir_ok && find_ok && wildcard_dir &&
                wildcard_dds && temp_ok && current_ok && module_ok &&
                nadeo_read && doubled_read && docs_dir && scores_dir_ok &&
                scores_alias_ok && pdata_dir_ok && pdata_alias_ok &&
                pdata_wild_ok && extra_wild_ok) ? 1 : 0;
    if (log && log_cap > 0u) {
        snprintf(log, log_cap,
                 "Win32 fs self-test %s: game_data_read=%d bytes=%u size=%u ci_open=%d "
                 "filetime_ok=%d readonly=0x%02X ro_write_blocked=%d case_open=%d "
                 "config_roundtrip=%u config_time_ok=%d dir=%d find=%d find_name=\"%s\" "
                 "wildcard_dir=%d wildcard_dds=%d temp_file=%d current_ok=%d "
                 "module_ok=%d nadeo=%d doubled=%d docs_dir=%d scores_dir=%d scores_alias=%d "
                 "pdata_dir=%d pdata_alias=%d pdata_wild=%d extra_wild=%d",
                 pass ? "PASS" : "FAIL", data_match, read_bytes, size_val, ci_open,
                 filetime_ok, gattr, ro_blocked, case_open, cfg_bytes, config_time_ok,
                 dir_ok, find_ok, found, wildcard_dir, wildcard_dds, temp_ok,
                 current_ok, module_ok, nadeo_read, doubled_read, docs_dir,
                 scores_dir_ok, scores_alias_ok, pdata_dir_ok, pdata_alias_ok,
                 pdata_wild_ok, extra_wild_ok);
    }
    tmnf_win32_reset(NULL);
    g_tmnf_guest_base = saved_base;
    g_tmnf_guest_size = saved_size;
    free(temp);
    return pass;
}

/* 0.16.40: a pack file larger than 64 MB (Packs\stadium.pak) must map its
 * whole contents, not fall back to a zeroed 64 KB mapping. */
int tmnf_win32_mapping_self_test(char *log, size_t log_cap) {
    if (log && log_cap > 0u) log[0] = '\0';
    const char *tmp = getenv("TMPDIR");
    if (!tmp || !*tmp) tmp = "/tmp";
    char root[900], gamedata[1000], file[1100];
    snprintf(root, sizeof(root), "%s/tmnf-map-test-%d", tmp, (int)getpid());
    snprintf(gamedata, sizeof(gamedata), "%s/GameData", root);
    snprintf(file, sizeof(file), "%s/BigMapTest.bin", gamedata);
    mkdir(root, 0755);
    mkdir(gamedata, 0755);
    const uint32_t file_size = 65u * 1024u * 1024u + 123u;
    const uint8_t head[8] = { 'T', 'M', 'N', 'F', 'M', 'A', 'P', '1' };
    const uint8_t tail[8] = { 'M', 'A', 'P', 'E', 'N', 'D', '!', '!' };
    FILE *fp = fopen(file, "wb");
    int file_ok = 0;
    if (fp) {
        if (fwrite(head, 1u, 8u, fp) == 8u &&
            fseek(fp, (long)(file_size - 8u), SEEK_SET) == 0 &&
            fwrite(tail, 1u, 8u, fp) == 8u) file_ok = 1;
        fclose(fp);
    }
    if (!file_ok) {
        remove(file);
        rmdir(gamedata);
        rmdir(root);
        if (log && log_cap > 0u) snprintf(log, log_cap, "Win32 mapping self-test FAIL: cannot create test file");
        return 0;
    }
    uint8_t *saved_base = g_tmnf_guest_base;
    uint32_t saved_size = g_tmnf_guest_size;
    uint8_t *temp = (uint8_t *)calloc(1u, 160u * 1024u * 1024u);
    if (!temp) {
        remove(file);
        rmdir(gamedata);
        rmdir(root);
        if (log && log_cap > 0u) snprintf(log, log_cap, "Win32 mapping self-test FAIL: no temp guest memory");
        return 0;
    }
    g_tmnf_guest_base = temp;
    g_tmnf_guest_size = 160u * 1024u * 1024u;
    tmnf_win32_reset(root);
    uint32_t th_cf = tmnf_win32_register_import("kernel32.dll", "CreateFileW");
    uint32_t th_map = tmnf_win32_register_import("kernel32.dll", "CreateFileMappingW");
    uint32_t th_view = tmnf_win32_register_import("kernel32.dll", "MapViewOfFile");
    uint32_t th_unmap = tmnf_win32_register_import("kernel32.dll", "UnmapViewOfFile");
    uint32_t th_close = tmnf_win32_register_import("kernel32.dll", "CloseHandle");
    uint32_t p_path = 0x00090000u;
    guest_write_wstr(p_path, "C:\\TrackMania\\GameData\\BigMapTest.bin", 260u);
    CpuState c;
    uint32_t args[8];
    memset(args, 0, sizeof(args));
    args[0] = p_path; args[1] = 0x80000000u; args[2] = 1u; args[3] = 0u;
    args[4] = 3u; args[5] = 0x80u; args[6] = 0u;
    uint32_t fh = win_self_call(&c, th_cf, args, 7);
    int open_ok = (fh != 0u && fh != 0xFFFFFFFFu) ? 1 : 0;
    int map_ok = 0, head_ok = 0, tail_ok = 0;
    uint32_t view = 0u;
    if (open_ok) {
        memset(args, 0, sizeof(args));
        args[0] = fh; args[1] = 0u; args[2] = 2u; args[3] = 0u; args[4] = 0u; args[5] = 0u;
        uint32_t mh = win_self_call(&c, th_map, args, 6);
        map_ok = mh ? 1 : 0;
        if (map_ok) {
            memset(args, 0, sizeof(args));
            args[0] = mh; args[1] = 4u; args[2] = 0u; args[3] = 0u; args[4] = 0u;
            view = win_self_call(&c, th_view, args, 5);
            if (view && gw_valid(view, file_size)) {
                head_ok = memcmp(temp + view, head, 8u) == 0 ? 1 : 0;
                tail_ok = memcmp(temp + view + file_size - 8u, tail, 8u) == 0 ? 1 : 0;
            }
            if (view) {
                args[0] = view;
                (void)win_self_call(&c, th_unmap, args, 1);
            }
            args[0] = mh;
            (void)win_self_call(&c, th_close, args, 1);
        }
        args[0] = fh;
        (void)win_self_call(&c, th_close, args, 1);
    }
    int pass = (open_ok && map_ok && view && head_ok && tail_ok) ? 1 : 0;
    if (log && log_cap > 0u) {
        snprintf(log, log_cap,
                 "Win32 mapping self-test %s: open=%d map=%d view=%u bytes=%u head=%d tail=%d",
                 pass ? "PASS" : "FAIL", open_ok, map_ok, view, file_size, head_ok, tail_ok);
    }
    tmnf_win32_reset(NULL);
    g_tmnf_guest_base = saved_base;
    g_tmnf_guest_size = saved_size;
    free(temp);
    remove(file);
    rmdir(gamedata);
    rmdir(root);
    return pass;
}

uint32_t x86_run(uint32_t max_steps);

static void thread_emit8(uint8_t *mem, uint32_t *pc, uint8_t b) {
    mem[(*pc)++] = b;
}
static void thread_emit32(uint8_t *mem, uint32_t *pc, uint32_t v) {
    mem[(*pc)++] = (uint8_t)v;
    mem[(*pc)++] = (uint8_t)(v >> 8);
    mem[(*pc)++] = (uint8_t)(v >> 16);
    mem[(*pc)++] = (uint8_t)(v >> 24);
}

int tmnf_win32_thread_self_test(char *log, size_t log_cap) {
    if (log && log_cap > 0u) log[0] = '\0';
    uint8_t *saved_base = g_tmnf_guest_base;
    uint32_t saved_size = g_tmnf_guest_size;
    const uint32_t mem_size = 8u * 1024u * 1024u;
    uint8_t *mem = (uint8_t *)calloc(1u, mem_size);
    if (!mem) {
        if (log && log_cap > 0u) snprintf(log, log_cap, "Win32 thread self-test FAIL: no temp guest memory");
        return 0;
    }
    if (!tmnf_core_init(mem, mem_size)) {
        if (log && log_cap > 0u) snprintf(log, log_cap, "Win32 thread self-test FAIL: core init failed");
        free(mem);
        return 0;
    }
    tmnf_win32_reset(NULL);

    const uint32_t MAIN_CODE = 0x00401000u;
    const uint32_t WORKER_CODE = 0x00401100u;
    const uint32_t p_marker = 0x00402000u;
    const uint32_t p_marker_snap = 0x00402004u;
    const uint32_t p_code_before = 0x00402008u;
    const uint32_t p_code_after = 0x0040200Cu;
    const uint32_t p_wait_ret = 0x00402010u;
    const uint32_t p_resume_ret = 0x00402014u;
    const uint32_t p_before_ret = 0x00402018u;
    const uint32_t p_after_ret = 0x0040201Cu;
    const uint32_t p_tid = 0x00402020u;

    uint32_t th_create = tmnf_win32_register_import("kernel32.dll", "CreateThread");
    uint32_t th_wait = tmnf_win32_register_import("kernel32.dll", "WaitForSingleObject");
    uint32_t th_exitcode = tmnf_win32_register_import("kernel32.dll", "GetExitCodeThread");
    uint32_t th_resume = tmnf_win32_register_import("kernel32.dll", "ResumeThread");

    uint32_t pc = MAIN_CODE;
    thread_emit8(mem, &pc, 0x68); thread_emit32(mem, &pc, p_tid);
    thread_emit8(mem, &pc, 0x6A); thread_emit8(mem, &pc, 0x04);
    thread_emit8(mem, &pc, 0x68); thread_emit32(mem, &pc, p_marker);
    thread_emit8(mem, &pc, 0x68); thread_emit32(mem, &pc, WORKER_CODE);
    thread_emit8(mem, &pc, 0x6A); thread_emit8(mem, &pc, 0x00);
    thread_emit8(mem, &pc, 0x6A); thread_emit8(mem, &pc, 0x00);
    thread_emit8(mem, &pc, 0xB8); thread_emit32(mem, &pc, th_create);
    thread_emit8(mem, &pc, 0xFF); thread_emit8(mem, &pc, 0xD0);
    thread_emit8(mem, &pc, 0x89); thread_emit8(mem, &pc, 0xC3);
    thread_emit8(mem, &pc, 0xA1); thread_emit32(mem, &pc, p_marker);
    thread_emit8(mem, &pc, 0xA3); thread_emit32(mem, &pc, p_marker_snap);
    thread_emit8(mem, &pc, 0x68); thread_emit32(mem, &pc, p_code_before);
    thread_emit8(mem, &pc, 0x53);
    thread_emit8(mem, &pc, 0xB8); thread_emit32(mem, &pc, th_exitcode);
    thread_emit8(mem, &pc, 0xFF); thread_emit8(mem, &pc, 0xD0);
    thread_emit8(mem, &pc, 0xA3); thread_emit32(mem, &pc, p_before_ret);
    thread_emit8(mem, &pc, 0x53);
    thread_emit8(mem, &pc, 0xB8); thread_emit32(mem, &pc, th_resume);
    thread_emit8(mem, &pc, 0xFF); thread_emit8(mem, &pc, 0xD0);
    thread_emit8(mem, &pc, 0xA3); thread_emit32(mem, &pc, p_resume_ret);
    thread_emit8(mem, &pc, 0x6A); thread_emit8(mem, &pc, 0xFF);
    thread_emit8(mem, &pc, 0x53);
    thread_emit8(mem, &pc, 0xB8); thread_emit32(mem, &pc, th_wait);
    thread_emit8(mem, &pc, 0xFF); thread_emit8(mem, &pc, 0xD0);
    thread_emit8(mem, &pc, 0xA3); thread_emit32(mem, &pc, p_wait_ret);
    thread_emit8(mem, &pc, 0x68); thread_emit32(mem, &pc, p_code_after);
    thread_emit8(mem, &pc, 0x53);
    thread_emit8(mem, &pc, 0xB8); thread_emit32(mem, &pc, th_exitcode);
    thread_emit8(mem, &pc, 0xFF); thread_emit8(mem, &pc, 0xD0);
    thread_emit8(mem, &pc, 0xA3); thread_emit32(mem, &pc, p_after_ret);
    thread_emit8(mem, &pc, 0xB8); thread_emit32(mem, &pc, 0x600Du);
    thread_emit8(mem, &pc, 0xF4);

    pc = WORKER_CODE;
    thread_emit8(mem, &pc, 0x8B); thread_emit8(mem, &pc, 0x44);
    thread_emit8(mem, &pc, 0x24); thread_emit8(mem, &pc, 0x04);
    thread_emit8(mem, &pc, 0xC7); thread_emit8(mem, &pc, 0x00);
    thread_emit32(mem, &pc, 0x12345678u);
    thread_emit8(mem, &pc, 0xB8); thread_emit32(mem, &pc, 2u);
    thread_emit8(mem, &pc, 0xC2); thread_emit8(mem, &pc, 0x04);
    thread_emit8(mem, &pc, 0x00);

    CpuState *cpu = (CpuState *)(mem + CPU_STATE_ADDR);
    cpu->eflags = 0x00000202u;
    cpu->fs_base = TEB_DEFAULT_ADDR;
    cpu->gpr[REG_ESP] = 0x003FF000u;
    cpu->gpr[REG_EBP] = 0x003FF000u;
    cpu->eip = MAIN_CODE;

    TmnfCoreCallbacks cbs;
    memset(&cbs, 0, sizeof(cbs));
    cbs.thunk = tmnf_win32_thunk;
    tmnf_core_set_callbacks(&cbs);
    tmnf_core_clear_frame_stop();
    uint32_t stop = STOP_LIMIT;
    for (int round = 0; round < 64; round++) {
        stop = x86_run(2000000u);
        if (stop == STOP_YIELD || stop == STOP_LIMIT) {
            cpu->stop_reason = STOP_LIMIT;
            continue;
        }
        break;
    }
    tmnf_core_set_callbacks(NULL);

    uint32_t final_eax = cpu->gpr[REG_EAX];
    uint32_t marker = gr32(p_marker);
    uint32_t marker_snap = gr32(p_marker_snap);
    uint32_t code_before = gr32(p_code_before);
    uint32_t code_after = gr32(p_code_after);
    uint32_t wait_ret = gr32(p_wait_ret);
    uint32_t resume_ret = gr32(p_resume_ret);
    uint32_t before_ret = gr32(p_before_ret);
    uint32_t after_ret = gr32(p_after_ret);
    uint32_t tid = gr32(p_tid);
    int pass = (stop == STOP_HLT && final_eax == 0x600Du &&
                marker == 0x12345678u && marker_snap == 0u &&
                code_before == WIN32_STILL_ACTIVE && code_after == 2u &&
                wait_ret == 0u && resume_ret == 1u &&
                before_ret == 1u && after_ret == 1u && tid != 0u) ? 1 : 0;
    if (log && log_cap > 0u) {
        snprintf(log, log_cap,
                 "Win32 thread self-test %s: marker=0x%08X before_marker=0x%08X "
                 "before_code=%u after_code=%u wait_ret=%u resume_ret=%u "
                 "eax=0x%08X stop=%u tid=%u",
                 pass ? "PASS" : "FAIL", marker, marker_snap, code_before, code_after,
                 wait_ret, resume_ret, final_eax, stop, tid);
    }
    tmnf_win32_reset(NULL);
    g_tmnf_guest_base = saved_base;
    g_tmnf_guest_size = saved_size;
    free(mem);
    return pass;
}

typedef struct {
    int exec_calls;
    int clear_calls;
    uint32_t last_eip;
} JitHookProbe;

static int jit_probe_exec(void *context, CpuState *c, uint32_t stop_eip,
                          uint64_t stop_insn, int depth, uint16_t threshold) {
    (void)stop_eip;
    (void)stop_insn;
    (void)depth;
    (void)threshold;
    JitHookProbe *p = (JitHookProbe *)context;
    if (!p) return 0;
    p->exec_calls++;
    if (c) p->last_eip = c->eip;
    return 0; /* fall back to the interpreter */
}
static void jit_probe_clear(void *context) {
    JitHookProbe *p = (JitHookProbe *)context;
    if (p) p->clear_calls++;
}

int tmnf_jit_hook_self_test(char *log, size_t log_cap) {
    if (log && log_cap > 0u) log[0] = '\0';
    uint8_t *saved_base = g_tmnf_guest_base;
    uint32_t saved_size = g_tmnf_guest_size;
    const uint32_t mem_size = 8u * 1024u * 1024u;
    uint8_t *mem = (uint8_t *)calloc(1u, mem_size);
    if (!mem) {
        if (log && log_cap > 0u) snprintf(log, log_cap, "JIT hook self-test FAIL: no temp guest memory");
        return 0;
    }
    if (!tmnf_core_init(mem, mem_size)) {
        if (log && log_cap > 0u) snprintf(log, log_cap, "JIT hook self-test FAIL: core init failed");
        free(mem);
        return 0;
    }
    const uint32_t code = 0x00401000u;
    uint32_t pc = code;
    thread_emit8(mem, &pc, 0xB8); thread_emit32(mem, &pc, 0x5A5Au);
    thread_emit8(mem, &pc, 0xF4);

    CpuState *cpu = (CpuState *)(mem + CPU_STATE_ADDR);
    cpu->eflags = 0x00000202u;
    cpu->fs_base = TEB_DEFAULT_ADDR;
    cpu->gpr[REG_ESP] = 0x003FF000u;
    cpu->gpr[REG_EBP] = 0x003FF000u;
    cpu->eip = code;

    JitHookProbe probe;
    memset(&probe, 0, sizeof(probe));
    x86_set_jit_hook(&probe, jit_probe_exec, jit_probe_clear);
    uint32_t stop = x86_run(64u);
    x86_jit_clear_hook();
    x86_set_jit_hook(NULL, NULL, NULL);
    uint32_t final_eax = cpu->gpr[REG_EAX];
    int pass = (stop == STOP_HLT && final_eax == 0x5A5Au &&
                probe.exec_calls >= 1 && probe.last_eip == code &&
                probe.clear_calls == 1) ? 1 : 0;
    if (log && log_cap > 0u) {
        snprintf(log, log_cap,
                 "JIT hook self-test %s: execute_calls=%d last_eip=0x%08X "
                 "clear_calls=%d eax=0x%08X stop=%u",
                 pass ? "PASS" : "FAIL", probe.exec_calls, probe.last_eip,
                 probe.clear_calls, final_eax, stop);
    }
    g_tmnf_guest_base = saved_base;
    g_tmnf_guest_size = saved_size;
    free(mem);
    return pass;
}

int tmnf_win32_compat_self_test(char *log, size_t log_cap) {
    if (log && log_cap > 0u) log[0] = '\0';
    uint8_t *saved_base = g_tmnf_guest_base;
    uint32_t saved_size = g_tmnf_guest_size;
    uint8_t *temp = (uint8_t *)calloc(1u, 2u * 1024u * 1024u);
    if (!temp) {
        if (log && log_cap > 0u) snprintf(log, log_cap, "Win32 compat self-test FAIL: no temp guest memory");
        return 0;
    }
    g_tmnf_guest_base = temp;
    g_tmnf_guest_size = 2u * 1024u * 1024u;
    tmnf_win32_reset(NULL);
    uint32_t th_caps = tmnf_win32_register_import("winmm.dll", "timeGetDevCaps");
    uint32_t th_begin = tmnf_win32_register_import("winmm.dll", "timeBeginPeriod");
    uint32_t th_end = tmnf_win32_register_import("winmm.dll", "timeEndPeriod");
    uint32_t th_dd_ex = tmnf_win32_register_import("ddraw.dll", "DirectDrawCreateEx");
    uint32_t th_dd = tmnf_win32_register_import("ddraw.dll", "DirectDrawCreate");
    uint32_t th_show_cursor = tmnf_win32_register_import("user32.dll", "ShowCursor");
    CpuState c;
    uint32_t args[8];
    uint32_t p_caps = 0x00090000u;
    uint32_t p_out = 0x00090100u;
    args[0] = p_caps; args[1] = 8u;
    uint32_t caps_ret = win_self_call(&c, th_caps, args, 2);
    uint32_t caps_min = gr32(p_caps), caps_max = gr32(p_caps + 4u);
    args[0] = 1u;
    uint32_t begin_ret = win_self_call(&c, th_begin, args, 1);
    args[0] = 1u;
    uint32_t end_ret = win_self_call(&c, th_end, args, 1);
    gw32(p_out, 0xDEADBEEFu);
    args[0] = 0u; args[1] = p_out; args[2] = 0u; args[3] = 0u;
    uint32_t ddex = win_self_call(&c, th_dd_ex, args, 4);
    uint32_t out_ex = gr32(p_out);
    gw32(p_out, 0xDEADBEEFu);
    args[0] = 0u; args[1] = p_out; args[2] = 0u;
    uint32_t dd = win_self_call(&c, th_dd, args, 3);
    uint32_t out_dd = gr32(p_out);
    /* The object's IDirectDraw7 vtable must resolve GetAvailableVidMem
     * (slot 23) so the game reads the full 512 MB card. */
    uint32_t ddraw_vidmem_ok = (out_ex == DDRAW_OBJ_ADDR && out_dd == DDRAW_OBJ_ADDR &&
                                gr32(out_ex) == DDRAW_VTABLE_ADDR &&
                                gr32(gr32(out_ex) + 23u * 4u) != 0u) ? 1 : 0;
    /* 0.16.38: ShowCursor returns the display counter it changes; the menu
     * hides the cursor by looping until the result is negative. */
    args[0] = 1u;
    int32_t sc_show = (int32_t)win_self_call(&c, th_show_cursor, args, 1);
    args[0] = 0u;
    int32_t sc_hide0 = (int32_t)win_self_call(&c, th_show_cursor, args, 1);
    args[0] = 0u;
    int32_t sc_hide1 = (int32_t)win_self_call(&c, th_show_cursor, args, 1);
    args[0] = 0u;
    int32_t sc_hide2 = (int32_t)win_self_call(&c, th_show_cursor, args, 1);
    args[0] = 1u;
    int32_t sc_back1 = (int32_t)win_self_call(&c, th_show_cursor, args, 1);
    args[0] = 1u;
    int32_t sc_back2 = (int32_t)win_self_call(&c, th_show_cursor, args, 1);
    int show_cursor_ok = (sc_show == 1 && sc_hide0 == 0 && sc_hide1 == -1 &&
                          sc_hide2 == -2 && sc_back1 == -1 && sc_back2 == 0) ? 1 : 0;
    int pass = (caps_ret == 0u && caps_min == 1u && caps_max == 1000000u &&
                begin_ret == 0u && end_ret == 0u &&
                ddex == 0u && out_ex == DDRAW_OBJ_ADDR && ddraw_vidmem_ok &&
                dd == 0u && out_dd == DDRAW_OBJ_ADDR && show_cursor_ok) ? 1 : 0;
    if (log && log_cap > 0u) {
        snprintf(log, log_cap,
                 "Win32 compat self-test %s: timeGetDevCaps=%u/%u/%u timeBeginPeriod=%u "
                 "timeEndPeriod=%u DirectDrawCreateEx=0x%08X out_ex=0x%08X "
                 "DirectDrawCreate=0x%08X out_dd=0x%08X ddraw_vidmem_ok=%u show_cursor=%d",
                 pass ? "PASS" : "FAIL", caps_ret, caps_min, caps_max, begin_ret,
                 end_ret, ddex, out_ex, dd, out_dd, ddraw_vidmem_ok, show_cursor_ok);
    }
    tmnf_win32_reset(NULL);
    g_tmnf_guest_base = saved_base;
    g_tmnf_guest_size = saved_size;
    free(temp);
    return pass;
}

/* 0.16.24: touch/on-screen input state: the cursor in the 800x600 client,
 * key state through GetAsyncKeyState / GetKeyState / GetKeyboardState /
 * SetCursorPos, and the queued Win32 input messages (WM_KEYDOWN/UP, WM_CHAR,
 * WM_MOUSEMOVE, WM_LBUTTONDOWN/UP, ...) read back through PeekMessage. */
int tmnf_win32_input_self_test(char *log, size_t log_cap) {
    if (log && log_cap > 0u) log[0] = '\0';
    uint8_t *saved_base = g_tmnf_guest_base;
    uint32_t saved_size = g_tmnf_guest_size;
    uint8_t *temp = (uint8_t *)calloc(1u, 2u * 1024u * 1024u);
    if (!temp) {
        if (log && log_cap > 0u) snprintf(log, log_cap, "Win32 input self-test FAIL: no temp guest memory");
        return 0;
    }
    g_tmnf_guest_base = temp;
    g_tmnf_guest_size = 2u * 1024u * 1024u;
    tmnf_win32_reset(NULL);
    static char wlog[16384];
    wlog[0] = '\0';
    tmnf_win32_set_log(wlog, sizeof(wlog));

    uint32_t th_cursor = tmnf_win32_register_import("user32.dll", "GetCursorPos");
    uint32_t th_setcursor = tmnf_win32_register_import("user32.dll", "SetCursorPos");
    uint32_t th_async = tmnf_win32_register_import("user32.dll", "GetAsyncKeyState");
    uint32_t th_keystate = tmnf_win32_register_import("user32.dll", "GetKeyState");
    uint32_t th_kbstate = tmnf_win32_register_import("user32.dll", "GetKeyboardState");
    uint32_t th_peek = tmnf_win32_register_import("user32.dll", "PeekMessageW");

    CpuState c;
    uint32_t args[8];
    uint32_t p_pt = 0x00090000u, p_keys = 0x00090100u, p_msg = 0x00090300u;

    /* Pointer: the overlay sets the client cursor, GetCursorPos reads it back
     * and SetCursorPos moves it. */
    tmnf_win32_input_mouse_move(640, 480);
    memset(args, 0, sizeof(args));
    args[0] = p_pt;
    uint32_t cur_ret = win_self_call(&c, th_cursor, args, 1);
    uint32_t cur_x = gr32(p_pt), cur_y = gr32(p_pt + 4u);
    memset(args, 0, sizeof(args));
    args[0] = 100u; args[1] = 200u;
    uint32_t setcur_ret = win_self_call(&c, th_setcursor, args, 2);
    memset(args, 0, sizeof(args));
    args[0] = p_pt;
    (void)win_self_call(&c, th_cursor, args, 1);
    uint32_t cur_x2 = gr32(p_pt), cur_y2 = gr32(p_pt + 4u);
    int cursor_ok = (cur_ret == 1u && cur_x == 640u && cur_y == 480u &&
                     setcur_ret == 1u && cur_x2 == 100u && cur_y2 == 200u) ? 1 : 0;

    /* Key state: down then up (Enter, VK 0x0D, scan 0x1C). */
    tmnf_win32_input_key(0x0Du, 0x1Cu, 0, 1);
    memset(args, 0, sizeof(args));
    args[0] = 0x0Du;
    uint32_t async_down = win_self_call(&c, th_async, args, 1);
    args[0] = 0x0Du;
    uint32_t key_down = win_self_call(&c, th_keystate, args, 1);
    memset(args, 0, sizeof(args));
    args[0] = p_keys;
    uint32_t kb_ret = win_self_call(&c, th_kbstate, args, 1);
    uint8_t kb_enter = gr8(p_keys + 0x0Du);
    tmnf_win32_input_key(0x0Du, 0x1Cu, 0, 0);
    memset(args, 0, sizeof(args));
    args[0] = 0x0Du;
    uint32_t async_up = win_self_call(&c, th_async, args, 1);
    memset(args, 0, sizeof(args));
    args[0] = p_keys;
    (void)win_self_call(&c, th_kbstate, args, 1);
    uint8_t kb_enter_up = gr8(p_keys + 0x0Du);
    int keys_ok = (async_down == 0x8001u && key_down == 0x8000u && kb_ret == 1u &&
                   kb_enter == 0x80u && async_up == 0u && kb_enter_up == 0u) ? 1 : 0;

    /* Message queue: the move, the key down/up, the character and the click
     * arrive in order and PeekMessage with PM_REMOVE returns each one. */
    tmnf_win32_input_char('a');
    tmnf_win32_input_mouse_button(0, 1);
    tmnf_win32_input_mouse_button(0, 0);
    uint32_t got_msg[8], got_wp[8], got_lp[8];
    int got_n = 0;
    for (int i = 0; i < 8; i++) {
        memset(args, 0, sizeof(args));
        args[0] = p_msg; args[1] = 0u; args[2] = 0u; args[3] = 0u; args[4] = 1u;
        uint32_t r = win_self_call(&c, th_peek, args, 5);
        if (!r) break;
        got_msg[got_n] = gr32(p_msg + 4u);
        got_wp[got_n] = gr32(p_msg + 8u);
        got_lp[got_n] = gr32(p_msg + 12u);
        got_n++;
    }
    uint32_t move_lp = ((uint32_t)480u << 16) | 640u;
    uint32_t click_lp = ((uint32_t)200u << 16) | 100u; /* cursor moved to 100,200 */
    int msg_ok = (got_n == 6 &&
                  got_msg[0] == 0x0200u && got_wp[0] == 0u && got_lp[0] == move_lp &&
                  got_msg[1] == 0x0100u && got_wp[1] == 0x0Du && ((got_lp[1] >> 16) & 0xFFu) == 0x1Cu &&
                  got_msg[2] == 0x0101u && got_wp[2] == 0x0Du &&
                  got_msg[3] == 0x0102u && got_wp[3] == 0x61u &&
                  got_msg[4] == 0x0201u && got_wp[4] == 1u && got_lp[4] == click_lp &&
                  got_msg[5] == 0x0202u && got_wp[5] == 0u && got_lp[5] == click_lp) ? 1 : 0;

    /* Release all clears held keys and buttons and queues their ups. */
    tmnf_win32_input_key(0x25u, 0xCBu, 1, 1); /* left arrow, extended */
    tmnf_win32_input_mouse_button(1, 1);      /* right button */
    tmnf_win32_input_release_all();
    memset(args, 0, sizeof(args));
    args[0] = 0x25u;
    uint32_t rel_arrow = win_self_call(&c, th_async, args, 1);
    memset(args, 0, sizeof(args));
    args[0] = 0x02u;
    uint32_t rel_right = win_self_call(&c, th_async, args, 1);
    int ups = 0;
    for (int i = 0; i < 8; i++) {
        memset(args, 0, sizeof(args));
        args[0] = p_msg; args[1] = 0u; args[2] = 0u; args[3] = 0u; args[4] = 1u;
        if (!win_self_call(&c, th_peek, args, 5)) break;
        uint32_t m = gr32(p_msg + 4u);
        if (m == 0x0101u || m == 0x0205u) ups++;
    }
    int release_ok = (rel_arrow == 0u && rel_right == 0u && ups >= 2) ? 1 : 0;

    int log_ok = (strstr(wlog, "input read GetCursorPos -> 640,480") != NULL &&
                  strstr(wlog, "input SetCursorPos(100,200)") != NULL &&
                  strstr(wlog, "input read GetAsyncKeyState(0x0D) -> 0x8001") != NULL &&
                  strstr(wlog, "input read GetKeyState(0x0D) -> 0x8000") != NULL &&
                  strstr(wlog, "input read GetKeyboardState -> 1 keys down first=0x0D") != NULL) ? 1 : 0;

    int pass = (cursor_ok && keys_ok && msg_ok && release_ok && log_ok) ? 1 : 0;
    if (log && log_cap > 0u) {
        snprintf(log, log_cap,
                 "Win32 input self-test %s: cursor_ok=%d keys_ok=%d msg_ok=%d release_ok=%d "
                 "log_ok=%d messages=%d cursor=%u,%u setcursor=%u,%u async=0x%04X/0x%04X "
                 "msg0=0x%04X msg1=0x%04X msg2=0x%04X msg3=0x%04X msg4=0x%04X msg5=0x%04X",
                 pass ? "PASS" : "FAIL", cursor_ok, keys_ok, msg_ok, release_ok, log_ok,
                 got_n, cur_x, cur_y, cur_x2, cur_y2, async_down, async_up,
                 got_n > 0 ? got_msg[0] : 0u, got_n > 1 ? got_msg[1] : 0u,
                 got_n > 2 ? got_msg[2] : 0u, got_n > 3 ? got_msg[3] : 0u,
                 got_n > 4 ? got_msg[4] : 0u, got_n > 5 ? got_msg[5] : 0u);
    }
    tmnf_win32_set_log(NULL, 0);
    tmnf_win32_reset(NULL);
    g_tmnf_guest_base = saved_base;
    g_tmnf_guest_size = saved_size;
    free(temp);
    return pass;
}

/* 0.16.7: WINMM mmioOpenW takes 3 stdcall args, opens a game RIFF/WAVE file
 * through the game root and supports the chunk walk (mmioDescend/Ascend/
 * Read/Seek/Close). Verifies the stack pop and data bytes. */
static void win_test_put32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}
int tmnf_win32_winmm_self_test(const char *game_root, char *log, size_t log_cap) {
    if (log && log_cap > 0u) log[0] = '\0';
    if (!game_root || !*game_root) {
        if (log && log_cap > 0u) snprintf(log, log_cap, "WINMM self-test FAIL: no game root");
        return 0;
    }
    char dir1[1200], dir2[1200], path[1400];
    snprintf(dir1, sizeof(dir1), "%s/GameData", game_root);
    mkdir(dir1, 0755);
    snprintf(dir2, sizeof(dir2), "%s/GameData/Sounds", game_root);
    mkdir(dir2, 0755);
    snprintf(path, sizeof(path), "%s/GameData/Sounds/Test.wav", game_root);
    uint8_t wav[48];
    memset(wav, 0, sizeof(wav));
    memcpy(wav + 0u, "RIFF", 4u);
    win_test_put32(wav + 4u, 40u);
    memcpy(wav + 8u, "WAVE", 4u);
    memcpy(wav + 12u, "fmt ", 4u);
    win_test_put32(wav + 16u, 16u);
    win_test_put32(wav + 20u, 1u);
    win_test_put32(wav + 24u, 1u);
    win_test_put32(wav + 28u, 22050u);
    win_test_put32(wav + 32u, 44100u);
    win_test_put32(wav + 36u, 2u);
    win_test_put32(wav + 40u, 16u);
    memcpy(wav + 36u, "data", 4u);
    win_test_put32(wav + 40u, 4u);
    memcpy(wav + 44u, "ABCD", 4u);
    FILE *fp = fopen(path, "wb");
    if (!fp) {
        if (log && log_cap > 0u) snprintf(log, log_cap, "WINMM self-test FAIL: cannot create test file");
        return 0;
    }
    fwrite(wav, 1u, sizeof(wav), fp);
    fclose(fp);

    uint8_t *saved_base = g_tmnf_guest_base;
    uint32_t saved_size = g_tmnf_guest_size;
    uint8_t *temp = (uint8_t *)calloc(1u, 2u * 1024u * 1024u);
    if (!temp) {
        if (log && log_cap > 0u) snprintf(log, log_cap, "WINMM self-test FAIL: no temp guest memory");
        return 0;
    }
    g_tmnf_guest_base = temp;
    g_tmnf_guest_size = 2u * 1024u * 1024u;
    tmnf_win32_reset(game_root);
    uint32_t th_open = tmnf_win32_register_import("winmm.dll", "mmioOpenW");
    uint32_t th_descend = tmnf_win32_register_import("winmm.dll", "mmioDescend");
    uint32_t th_ascend = tmnf_win32_register_import("winmm.dll", "mmioAscend");
    uint32_t th_read = tmnf_win32_register_import("winmm.dll", "mmioRead");
    uint32_t th_seek = tmnf_win32_register_import("winmm.dll", "mmioSeek");
    uint32_t th_close = tmnf_win32_register_import("winmm.dll", "mmioClose");
    CpuState c;
    uint32_t args[8];
    uint32_t p_path = 0x00090000u, ck_riff = 0x00090100u, ck_fmt = 0x00090140u,
             ck_data = 0x00090180u, p_buf = 0x00090200u;
    const uint32_t esp_base = 0x00100000u;
    guest_write_wstr(p_path, "C:\\TrackMania\\GameData\\Sounds\\Test.wav", 260u);
    args[0] = p_path; args[1] = 0u; args[2] = 0u;
    uint32_t h = win_self_call(&c, th_open, args, 3);
    int open_esp_ok = (c.gpr[REG_ESP] == esp_base + (3u + 1u) * 4u) ? 1 : 0;
    int open_ok = (h != 0u) ? 1 : 0;
    int riff_ok = 0, fmt_ok = 0, ascend_esp_ok = 0, data_ok = 0, seek_ok = 0, close_ok = 0;
    if (open_ok) {
        gzero(ck_riff, 20u);
        args[0] = h; args[1] = ck_riff; args[2] = 0u; args[3] = 0x20u;
        uint32_t r = win_self_call(&c, th_descend, args, 4);
        riff_ok = (r == 0u && gr32(ck_riff) == 0x46464952u &&
                   gr32(ck_riff + 8u) == 0x45564157u && gr32(ck_riff + 4u) == 40u) ? 1 : 0;
        int descend_esp_ok = (c.gpr[REG_ESP] == esp_base + (4u + 1u) * 4u) ? 1 : 0;
        gzero(ck_fmt, 20u);
        gw32(ck_fmt, 0x20746D66u); /* 'fmt ' */
        args[0] = h; args[1] = ck_fmt; args[2] = ck_riff; args[3] = 0x10u;
        r = win_self_call(&c, th_descend, args, 4);
        fmt_ok = (r == 0u && gr32(ck_fmt) == 0x20746D66u && gr32(ck_fmt + 4u) == 16u &&
                  descend_esp_ok) ? 1 : 0;
        if (fmt_ok) {
            args[0] = h; args[1] = ck_fmt; args[2] = 0u;
            r = win_self_call(&c, th_ascend, args, 3);
            ascend_esp_ok = (r == 0u && c.gpr[REG_ESP] == esp_base + (3u + 1u) * 4u) ? 1 : 0;
        }
        gzero(ck_data, 20u);
        gw32(ck_data, 0x61746164u); /* 'data' */
        args[0] = h; args[1] = ck_data; args[2] = ck_riff; args[3] = 0x10u;
        r = win_self_call(&c, th_descend, args, 4);
        if (r == 0u && gr32(ck_data) == 0x61746164u && gr32(ck_data + 4u) == 4u) {
            args[0] = h; args[1] = p_buf; args[2] = 4u;
            uint32_t got = win_self_call(&c, th_read, args, 3);
            int read_esp_ok = (c.gpr[REG_ESP] == esp_base + (3u + 1u) * 4u) ? 1 : 0;
            data_ok = (got == 4u && gr8(p_buf) == 'A' && gr8(p_buf + 1u) == 'B' &&
                       gr8(p_buf + 2u) == 'C' && gr8(p_buf + 3u) == 'D' && read_esp_ok) ? 1 : 0;
            args[0] = h; args[1] = 44u; args[2] = 0u;
            uint32_t sp = win_self_call(&c, th_seek, args, 3);
            args[0] = h; args[1] = p_buf; args[2] = 4u;
            got = win_self_call(&c, th_read, args, 3);
            seek_ok = (sp == 44u && got == 4u && gr8(p_buf) == 'A') ? 1 : 0;
        }
        args[0] = h; args[1] = 0u;
        uint32_t cr = win_self_call(&c, th_close, args, 2);
        close_ok = (cr == 0u && c.gpr[REG_ESP] == esp_base + (2u + 1u) * 4u) ? 1 : 0;
    }
    int pass = (open_ok && open_esp_ok && riff_ok && fmt_ok && ascend_esp_ok &&
                data_ok && seek_ok && close_ok) ? 1 : 0;
    if (log && log_cap > 0u) {
        snprintf(log, log_cap,
                 "WINMM self-test %s: handle=0x%08X open_ok=%d open_esp_ok=%d riff_ok=%d "
                 "fmt_ok=%d ascend_esp_ok=%d data_ok=%d seek_ok=%d close_ok=%d",
                 pass ? "PASS" : "FAIL", h, open_ok, open_esp_ok, riff_ok, fmt_ok,
                 ascend_esp_ok, data_ok, seek_ok, close_ok);
    }
    tmnf_win32_reset(NULL);
    g_tmnf_guest_base = saved_base;
    g_tmnf_guest_size = saved_size;
    free(temp);
    return pass;
}

int tmnf_win32_ws2_self_test(char *log, size_t log_cap) {
    if (log && log_cap > 0u) log[0] = '\0';
    uint8_t *saved_base = g_tmnf_guest_base;
    uint32_t saved_size = g_tmnf_guest_size;
    uint32_t saved_heap = tmnf_win32_heap_mark();
    uint8_t *temp = (uint8_t *)calloc(1u, 128u * 1024u * 1024u);
    if (!temp) {
        if (log && log_cap > 0u) snprintf(log, log_cap, "WS2 self-test FAIL: no temp guest memory");
        return 0;
    }
    g_tmnf_guest_base = temp;
    g_tmnf_guest_size = 128u * 1024u * 1024u;
    tmnf_win32_reset(NULL);
    tmnf_win32_heap_rewind(0u);
    uint32_t th_startup = tmnf_win32_register_import("WS2_32.dll", "#115");
    uint32_t th_cleanup = tmnf_win32_register_import("WS2_32.dll", "#116");
    uint32_t th_socket = tmnf_win32_register_import("WS2_32.dll", "#23");
    uint32_t th_bind = tmnf_win32_register_import("WS2_32.dll", "#2");
    uint32_t th_listen = tmnf_win32_register_import("WS2_32.dll", "#13");
    uint32_t th_accept = tmnf_win32_register_import("WS2_32.dll", "#1");
    uint32_t th_close = tmnf_win32_register_import("WS2_32.dll", "#3");
    uint32_t th_connect = tmnf_win32_register_import("WS2_32.dll", "#4");
    uint32_t th_gethost = tmnf_win32_register_import("WS2_32.dll", "#52");
    uint32_t th_hostname = tmnf_win32_register_import("WS2_32.dll", "#57");
    uint32_t th_last_error = tmnf_win32_register_import("WS2_32.dll", "#111");
    uint32_t th_htons = tmnf_win32_register_import("WS2_32.dll", "#9");
    uint32_t th_htonl = tmnf_win32_register_import("WS2_32.dll", "#8");
    uint32_t th_send = tmnf_win32_register_import("WS2_32.dll", "#19");
    uint32_t th_recv = tmnf_win32_register_import("WS2_32.dll", "#16");
    uint32_t th_sendto = tmnf_win32_register_import("WS2_32.dll", "#20");
    uint32_t th_recvfrom = tmnf_win32_register_import("WS2_32.dll", "#17");
    uint32_t th_select = tmnf_win32_register_import("WS2_32.dll", "#18");
    uint32_t th_ioctl = tmnf_win32_register_import("WS2_32.dll", "#10");
    uint32_t th_getsockname = tmnf_win32_register_import("WS2_32.dll", "#6");
    uint32_t th_getpeername = tmnf_win32_register_import("WS2_32.dll", "#5");
    uint32_t th_wsarecv = tmnf_win32_register_import("WS2_32.dll", "WSARecv");
    uint32_t th_wsasend = tmnf_win32_register_import("WS2_32.dll", "WSASend");
    CpuState c;
    uint32_t args[8];
    uint32_t wsa = 0x00090000u;
    memset(temp + wsa, 0xFF, 400u);
    args[0] = 0x0202u; args[1] = wsa;
    uint32_t startup_ret = win_self_call(&c, th_startup, args, 2);
    uint32_t esp_after_startup = c.gpr[REG_ESP];
    uint32_t wVersion = gr16(wsa + 0u), wHigh = gr16(wsa + 2u);
    char desc[64], status[64];
    guest_cstr(wsa + 4u, desc, sizeof(desc));
    guest_cstr(wsa + 261u, status, sizeof(status));
    uint32_t maxSockets = gr16(wsa + 390u), maxUdp = gr16(wsa + 392u);
    uint32_t vendor = gr32(wsa + 396u);
    int cleared = 1;
    for (uint32_t i = 0u; i < 400u; i++) {
        if (temp[wsa + i] == 0xFFu) { cleared = 0; break; }
    }
    uint32_t cleanup_ret = win_self_call(&c, th_cleanup, NULL, 0);
    uint32_t esp_after_cleanup = c.gpr[REG_ESP];
    uint32_t cleanup_again = win_self_call(&c, th_cleanup, NULL, 0);
    args[0] = 0x0202u; args[1] = wsa;
    (void)win_self_call(&c, th_startup, args, 2);

    /* Local TCP listener and non-blocking client over loopback. */
    uint32_t sa = 0x00090200u;
    gzero(sa, 16u);
    gw16(sa + 0u, 2u);
    gw8(sa + 2u, 0u); gw8(sa + 3u, 0u);
    gw8(sa + 4u, 127u); gw8(sa + 7u, 1u);
    args[0] = 2u; args[1] = 1u; args[2] = 0u;
    uint32_t listen_sock = win_self_call(&c, th_socket, args, 3);
    uint32_t last_err = win_self_call(&c, th_last_error, NULL, 0);
    args[0] = listen_sock; args[1] = sa; args[2] = 16u;
    uint32_t bind_ret = win_self_call(&c, th_bind, args, 3);
    args[0] = listen_sock; args[1] = 4u;
    uint32_t listen_ret = win_self_call(&c, th_listen, args, 2);
    uint32_t peername_sa = 0x00090280u;
    gzero(peername_sa, 16u);
    args[0] = listen_sock; args[1] = peername_sa; args[2] = 0u;
    uint32_t getsockname_ret = win_self_call(&c, th_getsockname, args, 3);
    uint16_t listen_port = (uint16_t)(((uint32_t)gr8(peername_sa + 2u) << 8) | gr8(peername_sa + 3u));
    uint32_t accept_bad = win_self_call(&c, th_accept, (uint32_t[]){ listen_sock, 0u, 0u }, 3);
    uint32_t accept_err = win_self_call(&c, th_last_error, NULL, 0);
    int accept_wouldblock_ok = (accept_bad == 0xFFFFFFFFu && accept_err == 10035u) ? 1 : 0;

    uint32_t conn_sa = 0x00090300u;
    gzero(conn_sa, 16u);
    gw16(conn_sa + 0u, 2u);
    gw8(conn_sa + 2u, (uint8_t)(listen_port >> 8));
    gw8(conn_sa + 3u, (uint8_t)(listen_port & 0xFFu));
    gw8(conn_sa + 4u, 127u); gw8(conn_sa + 7u, 1u);
    args[0] = 2u; args[1] = 1u; args[2] = 0u;
    uint32_t conn_sock = win_self_call(&c, th_socket, args, 3);
    uint32_t fionbio = 0x00090380u;
    gw32(fionbio, 1u);
    args[0] = conn_sock; args[1] = 0x8004667Eu; args[2] = fionbio;
    (void)win_self_call(&c, th_ioctl, args, 3);
    args[0] = conn_sock; args[1] = conn_sa; args[2] = 16u;
    uint32_t connect_ret = win_self_call(&c, th_connect, args, 3);
    uint32_t connect_err = win_self_call(&c, th_last_error, NULL, 0);
    int connect_started = (connect_ret == 0u ||
                           (connect_ret == 0xFFFFFFFFu && connect_err == 10035u)) ? 1 : 0;
    uint32_t fdset = 0x00090400u;
    uint32_t readable_sa = 0x00090440u;
    gzero(readable_sa, 16u);
    int tcp_ready_ok = 0;
    for (int i = 0; i < 400 && connect_started; i++) {
        gw32(fdset, 1u);
        gw32(fdset + 4u, conn_sock);
        args[0] = 0u; args[1] = 0u; args[2] = fdset; args[3] = 0u; args[4] = 0u;
        uint32_t sel = win_self_call(&c, th_select, args, 5);
        if (sel >= 1u) { tcp_ready_ok = 1; break; }
        usleep(5000);
    }
    args[0] = listen_sock; args[1] = 0u; args[2] = 0u;
    uint32_t accepted_sock = 0xFFFFFFFFu;
    for (int i = 0; i < 100; i++) {
        args[0] = listen_sock; args[1] = readable_sa; args[2] = 0u;
        accepted_sock = win_self_call(&c, th_accept, args, 3);
        if (accepted_sock != 0xFFFFFFFFu) break;
        usleep(5000);
    }
    uint32_t ping_buf = 0x00090500u;
    uint32_t pong_buf = 0x00090520u;
    uint32_t wsa_bufs = 0x00090540u;
    uint32_t wsa_count = 0x00090580u;
    uint32_t wsa_flags = 0x00090584u;
    guest_write_cstr(ping_buf, "ping", 16u);
    guest_write_cstr(pong_buf, "pong", 16u);
    gw32(wsa_bufs + 0u, 4u);
    gw32(wsa_bufs + 4u, ping_buf);
    gw32(wsa_count, 0xDEADBEEFu);
    args[0] = conn_sock; args[1] = wsa_bufs; args[2] = 1u; args[3] = wsa_count;
    args[4] = 0u; args[5] = 0u; args[6] = 0u;
    uint32_t wsasend_ret = win_self_call(&c, th_wsasend, args, 7);
    int wsasend_ok = (wsasend_ret == 0u && gr32(wsa_count) == 4u) ? 1 : 0;

    uint32_t recv_buf = 0x00090600u;
    gzero(recv_buf, 64u);
    gw32(wsa_bufs + 0u, 16u);
    gw32(wsa_bufs + 4u, recv_buf);
    gw32(wsa_count, 0xDEADBEEFu);
    gw32(wsa_flags, 0u);
    int wsarecv_ok = 0;
    for (int i = 0; i < 200; i++) {
        args[0] = accepted_sock; args[1] = wsa_bufs; args[2] = 1u; args[3] = wsa_count;
        args[4] = wsa_flags; args[5] = 0u; args[6] = 0u;
        uint32_t rr = win_self_call(&c, th_wsarecv, args, 7);
        if (rr == 0u) {
            if (gr32(wsa_count) == 4u && memcmp(temp + recv_buf, "ping", 4u) == 0) wsarecv_ok = 1;
            break;
        }
        uint32_t e = win_self_call(&c, th_last_error, NULL, 0);
        if (e != 10035u) break;
        usleep(5000);
    }
    args[0] = accepted_sock; args[1] = pong_buf; args[2] = 4u; args[3] = 0u;
    uint32_t send_ret = win_self_call(&c, th_send, args, 4);
    uint32_t back_buf = 0x00090680u;
    gzero(back_buf, 32u);
    int recv_ok = 0;
    for (int i = 0; i < 200; i++) {
        args[0] = conn_sock; args[1] = back_buf; args[2] = 16u; args[3] = 0u;
        uint32_t rr = win_self_call(&c, th_recv, args, 4);
        if (rr == 4u && memcmp(temp + back_buf, "pong", 4u) == 0) { recv_ok = 1; break; }
        if (rr == 0xFFFFFFFFu) {
            uint32_t e = win_self_call(&c, th_last_error, NULL, 0);
            if (e != 10035u) break;
        }
        usleep(5000);
    }
    uint32_t peer_sa = 0x00090700u;
    gzero(peer_sa, 16u);
    args[0] = conn_sock; args[1] = peer_sa; args[2] = 0u;
    uint32_t getpeername_ret = win_self_call(&c, th_getpeername, args, 3);
    int peer_ok = (getpeername_ret == 0u && gr16(peer_sa) == 2u &&
                   gr8(peer_sa + 4u) == 127u && gr8(peer_sa + 7u) == 1u &&
                   (uint16_t)((gr8(peer_sa + 2u) << 8) | gr8(peer_sa + 3u)) == listen_port) ? 1 : 0;
    int tcp_ok = (listen_sock != 0u && listen_sock != 0xFFFFFFFFu && last_err == 0u &&
                  bind_ret == 0u && listen_ret == 0u && getsockname_ret == 0u &&
                  listen_port != 0u && connect_started && tcp_ready_ok &&
                  accepted_sock != 0xFFFFFFFFu && wsasend_ok && wsarecv_ok &&
                  send_ret == 4u && recv_ok && peer_ok) ? 1 : 0;
    args[0] = accepted_sock; (void)win_self_call(&c, th_close, args, 1);
    args[0] = conn_sock; (void)win_self_call(&c, th_close, args, 1);
    args[0] = listen_sock; (void)win_self_call(&c, th_close, args, 1);

    /* UDP sendto/recvfrom over loopback. */
    uint32_t udp_sa = 0x00090800u;
    gzero(udp_sa, 16u);
    gw16(udp_sa + 0u, 2u);
    gw8(udp_sa + 4u, 127u); gw8(udp_sa + 7u, 1u);
    args[0] = 2u; args[1] = 2u; args[2] = 0u;
    uint32_t udp_a = win_self_call(&c, th_socket, args, 3);
    args[0] = udp_a; args[1] = udp_sa; args[2] = 16u;
    uint32_t udp_bind = win_self_call(&c, th_bind, args, 3);
    uint32_t udp_name = 0x00090840u;
    gzero(udp_name, 16u);
    args[0] = udp_a; args[1] = udp_name; args[2] = 0u;
    uint32_t udp_name_ret = win_self_call(&c, th_getsockname, args, 3);
    uint16_t udp_port = (uint16_t)(((uint32_t)gr8(udp_name + 2u) << 8) | gr8(udp_name + 3u));
    gw8(udp_sa + 2u, (uint8_t)(udp_port >> 8));
    gw8(udp_sa + 3u, (uint8_t)(udp_port & 0xFFu));
    args[0] = 2u; args[1] = 2u; args[2] = 0u;
    uint32_t udp_b = win_self_call(&c, th_socket, args, 3);
    uint32_t udp_msg = 0x00090900u;
    guest_write_cstr(udp_msg, "udp!", 8u);
    args[0] = udp_b; args[1] = udp_msg; args[2] = 4u; args[3] = 0u;
    args[4] = udp_sa; args[5] = 16u;
    uint32_t udp_send_ret = win_self_call(&c, th_sendto, args, 6);
    uint32_t udp_recv_buf = 0x00090940u;
    uint32_t udp_from = 0x00090980u;
    uint32_t udp_from_len = 0x000909C0u;
    gzero(udp_recv_buf, 32u);
    gzero(udp_from, 16u);
    int udp_ok = 0;
    for (int i = 0; i < 200; i++) {
        args[0] = udp_a; args[1] = udp_recv_buf; args[2] = 16u; args[3] = 0u;
        args[4] = udp_from; args[5] = udp_from_len;
        uint32_t rr = win_self_call(&c, th_recvfrom, args, 6);
        if (rr == 4u && memcmp(temp + udp_recv_buf, "udp!", 4u) == 0 &&
            gr16(udp_from) == 2u) { udp_ok = 1; break; }
        if (rr == 0xFFFFFFFFu) {
            uint32_t e = win_self_call(&c, th_last_error, NULL, 0);
            if (e != 10035u) break;
        }
        usleep(5000);
    }
    udp_ok = (udp_ok && udp_bind == 0u && udp_name_ret == 0u && udp_send_ret == 4u &&
              udp_port != 0u && udp_a != 0u && udp_b != 0u && udp_a != 0xFFFFFFFFu &&
              udp_b != 0xFFFFFFFFu) ? 1 : 0;
    args[0] = udp_a; (void)win_self_call(&c, th_close, args, 1);
    args[0] = udp_b; (void)win_self_call(&c, th_close, args, 1);

    /* Host names: localhost and the local host name resolve, an invalid name
     * fails with WSAHOST_NOT_FOUND. */
    uint32_t phost = 0x00090A00u;
    memset(temp + phost, 0xAA, 64u);
    args[0] = phost; args[1] = 64u;
    uint32_t hostname_ret = win_self_call(&c, th_hostname, args, 2);
    int hostname_ok = (hostname_ret == 0u && temp[phost] == 't' && temp[phost + 1u] == 'm' &&
                       temp[phost + 2u] == 'n' && temp[phost + 3u] == 'f' &&
                       temp[phost + 4u] == 0u && temp[phost + 10u] == 0xAAu) ? 1 : 0;
    uint32_t pname = 0x00090B00u;
    guest_write_cstr(pname, "localhost", 64u);
    args[0] = pname;
    uint32_t host_ret = win_self_call(&c, th_gethost, args, 1);
    int hostent_ok = 0;
    if (host_ret != 0u && gw_valid(host_ret, 16u)) {
        uint32_t hname = gr32(host_ret + 0u);
        uint32_t alist = gr32(host_ret + 12u);
        char hn[64];
        hn[0] = '\0';
        if (hname && gw_valid(hname, 1u)) guest_cstr(hname, hn, sizeof(hn));
        uint32_t addr = (alist && gw_valid(alist, 4u)) ? gr32(alist) : 0u;
        hostent_ok = (gr16(host_ret + 8u) == 2u && gr16(host_ret + 10u) == 4u &&
                      strcmp(hn, "localhost") == 0 && addr && gw_valid(addr, 4u) &&
                      gr8(addr) == 127u && gr8(addr + 1u) == 0u &&
                      gr8(addr + 2u) == 0u && gr8(addr + 3u) == 1u) ? 1 : 0;
    }
    uint32_t pname_local = 0x00090B40u;
    guest_write_cstr(pname_local, "tmnf", 64u);
    args[0] = pname_local;
    uint32_t local_host_ret = win_self_call(&c, th_gethost, args, 1);
    uint32_t pname_bad = 0x00090B80u;
    guest_write_cstr(pname_bad, "no-such-host.invalid", 64u);
    args[0] = pname_bad;
    uint32_t bad_host = win_self_call(&c, th_gethost, args, 1);
    uint32_t bad_host_err = win_self_call(&c, th_last_error, NULL, 0);
    int dns_ok = (hostent_ok && local_host_ret != 0u && bad_host == 0u && bad_host_err == 11001u) ? 1 : 0;

    args[0] = 0x1234u;
    uint32_t htons_ret = win_self_call(&c, th_htons, args, 1);
    args[0] = 0x12345678u;
    uint32_t htonl_ret = win_self_call(&c, th_htonl, args, 1);

    int esp_ok = (esp_after_startup == 0x00100000u + (2u + 1u) * 4u &&
                  esp_after_cleanup == 0x00100000u + (0u + 1u) * 4u) ? 1 : 0;
    int pass = (startup_ret == 0u && wVersion == 0x0202u && wHigh == 0x0202u &&
                strcmp(desc, "WinSock 2.0") == 0 && strcmp(status, "Running") == 0 &&
                maxSockets == 16u && maxUdp == 1472u && vendor == 0u && cleared &&
                cleanup_ret == 0u && esp_ok && cleanup_again == 0xFFFFFFFFu &&
                accept_wouldblock_ok && tcp_ok && udp_ok && dns_ok &&
                htons_ret == 0x3412u && htonl_ret == 0x78563412u) ? 1 : 0;
    if (log && log_cap > 0u) {
        snprintf(log, log_cap,
                 "WS2 self-test %s: WSAStartup=%u v=%04X/%04X desc=\"%s\" status=\"%s\" "
                 "maxSockets=%u maxUdp=%u vendor=%u cleared=%d WSACleanup=%u again=0x%08X "
                 "esp_ok=%d listen=%u accept_wouldblock_ok=%d accept_err=%u tcp_ok=%d udp_ok=%d "
                 "dns_ok=%d hostent_ok=%d hostname_ok=%d htons=0x%04X htonl=0x%08X "
                 "connect_started=%d connect_err=%u",
                 pass ? "PASS" : "FAIL", startup_ret, wVersion, wHigh, desc, status,
                 maxSockets, maxUdp, vendor, cleared, cleanup_ret, cleanup_again,
                 esp_ok, listen_ret, accept_wouldblock_ok, accept_err, tcp_ok, udp_ok,
                 dns_ok, hostent_ok, hostname_ok, htons_ret, htonl_ret,
                 connect_started, connect_err);
    }
    tmnf_win32_reset(NULL);
    g_tmnf_guest_base = saved_base;
    g_tmnf_guest_size = saved_size;
    tmnf_win32_heap_rewind(saved_heap);
    free(temp);
    return pass;
}

int tmnf_win32_rpc_self_test(char *log, size_t log_cap) {
    if (log && log_cap > 0u) log[0] = '\0';
    uint8_t *saved_base = g_tmnf_guest_base;
    uint32_t saved_size = g_tmnf_guest_size;
    /* 128 MB: the guest heap starts at WIN32_HEAP_START (0x02000000), so the
     * test memory must cover it for the UuidToStringA string block. */
    uint8_t *temp = (uint8_t *)calloc(1u, 128u * 1024u * 1024u);
    if (!temp) {
        if (log && log_cap > 0u) snprintf(log, log_cap, "RPCRT4 self-test FAIL: no temp guest memory");
        return 0;
    }
    g_tmnf_guest_base = temp;
    g_tmnf_guest_size = 128u * 1024u * 1024u;
    tmnf_win32_reset(NULL);
    uint32_t th_to_str = tmnf_win32_register_import("rpcrt4.dll", "UuidToStringA");
    uint32_t th_free = tmnf_win32_register_import("rpcrt4.dll", "RpcStringFreeA");
    uint32_t th_from_str = tmnf_win32_register_import("rpcrt4.dll", "UuidFromStringA");
    uint32_t th_create = tmnf_win32_register_import("rpcrt4.dll", "UuidCreate");
    CpuState c;
    uint32_t args[4];
    uint32_t guid = 0x00090000u, out_ptr = 0x00090040u, out_guid = 0x00090080u, made = 0x000900C0u;
    static const uint8_t raw[16] = {
        0x78, 0x56, 0x34, 0x12, 0xBC, 0x9A, 0xF0, 0xDE,
        0x12, 0x34, 0x56, 0x78, 0x9A, 0xBC, 0xDE, 0xF0
    };
    for (int i = 0; i < 16; i++) gw8(guid + (uint32_t)i, raw[i]);
    gw32(out_ptr, 0xDEADBEEFu);
    args[0] = guid; args[1] = out_ptr;
    uint32_t to_ret = win_self_call(&c, th_to_str, args, 2);
    uint32_t to_esp = c.gpr[REG_ESP];
    uint32_t str_ptr = gr32(out_ptr);
    char got[64];
    got[0] = '\0';
    if (str_ptr) guest_cstr(str_ptr, got, sizeof(got));
    const char *want = "12345678-9abc-def0-1234-56789abcdef0";
    args[0] = out_ptr;
    uint32_t free_ret = win_self_call(&c, th_free, args, 1);
    uint32_t free_esp = c.gpr[REG_ESP];
    uint32_t ptr_after_free = gr32(out_ptr);
    gw32(out_guid, 0u);
    args[0] = str_ptr; args[1] = out_guid;
    uint32_t from_ret = win_self_call(&c, th_from_str, args, 2);
    int from_ok = 1;
    for (int i = 0; i < 16; i++) {
        if (gr8(out_guid + (uint32_t)i) != raw[i]) { from_ok = 0; break; }
    }
    args[0] = made;
    uint32_t create_ret = win_self_call(&c, th_create, args, 1);
    uint32_t ver = gr8(made + 7u) & 0xF0u;
    uint32_t variant = gr8(made + 8u) & 0xC0u;
    int esp_ok = (to_esp == 0x00100000u + (2u + 1u) * 4u &&
                  free_esp == 0x00100000u + (1u + 1u) * 4u) ? 1 : 0;
    int pass = (to_ret == 0u && str_ptr != 0u && strcmp(got, want) == 0 &&
                free_ret == 0u && ptr_after_free == 0u &&
                from_ret == 0u && from_ok &&
                create_ret == 0u && ver == 0x40u && variant == 0x80u &&
                esp_ok) ? 1 : 0;
    if (log && log_cap > 0u) {
        snprintf(log, log_cap,
                 "RPCRT4 self-test %s: UuidToStringA=%u \"%s\" RpcStringFreeA=%u cleared=%d "
                 "UuidFromStringA=%u bytes=%d UuidCreate=%u version=0x%02X variant=0x%02X esp_ok=%d",
                 pass ? "PASS" : "FAIL", to_ret, got, free_ret, ptr_after_free == 0u ? 1 : 0,
                 from_ret, from_ok, create_ret, ver, variant, esp_ok);
    }
    tmnf_win32_reset(NULL);
    g_tmnf_guest_base = saved_base;
    g_tmnf_guest_size = saved_size;
    free(temp);
    return pass;
}

/* 0.16.36: OpenSSL's RAND_poll seeds its PRNG with NetStatisticsGet; the
 * out buffer must be a real, zeroed guest block of at least
 * sizeof(STAT_WORKSTATION_0) (216), NetApiBufferFree must give it back, and
 * both calls (5 and 1 stdcall args) must leave esp balanced. GetCursorInfo
 * is also resolved by RAND_poll and called with one argument. */
int tmnf_win32_netapi_self_test(char *log, size_t log_cap) {
    if (log && log_cap > 0u) log[0] = '\0';
    uint8_t *saved_base = g_tmnf_guest_base;
    uint32_t saved_size = g_tmnf_guest_size;
    uint8_t *temp = (uint8_t *)calloc(1u, 128u * 1024u * 1024u);
    if (!temp) {
        if (log && log_cap > 0u) snprintf(log, log_cap, "NETAPI32 self-test FAIL: no temp guest memory");
        return 0;
    }
    g_tmnf_guest_base = temp;
    g_tmnf_guest_size = 128u * 1024u * 1024u;
    tmnf_win32_reset(NULL);
    uint32_t th_stats = tmnf_win32_register_import("NETAPI32.DLL", "NetStatisticsGet");
    uint32_t th_free = tmnf_win32_register_import("NETAPI32.DLL", "NetApiBufferFree");
    uint32_t th_size = tmnf_win32_register_import("kernel32.dll", "HeapSize");
    uint32_t th_cursor_info = tmnf_win32_register_import("user32.dll", "GetCursorInfo");
    CpuState c;
    uint32_t args[8];
    uint32_t svc = 0x00090000u, out_ptr = 0x00090400u, ci = 0x00090500u;
    guest_write_wstr(svc, "LanmanWorkstation", 32u);
    gw32(out_ptr, 0xDEADBEEFu);
    memset(args, 0, sizeof(args));
    args[0] = 0u; args[1] = svc; args[2] = 0u; args[3] = 0u; args[4] = out_ptr;
    uint32_t stats_ret = win_self_call(&c, th_stats, args, 5);
    uint32_t stats_esp = c.gpr[REG_ESP];
    uint32_t buf = gr32(out_ptr);
    uint32_t zero_sum = 0u;
    if (buf) {
        for (uint32_t i = 0u; i < 216u; i++) zero_sum += gr8(buf + i);
    }
    memset(args, 0, sizeof(args));
    args[2] = buf;
    uint32_t size_before = win_self_call(&c, th_size, args, 3);
    args[0] = buf;
    uint32_t free_ret = win_self_call(&c, th_free, args, 1);
    uint32_t free_esp = c.gpr[REG_ESP];
    memset(args, 0, sizeof(args));
    args[2] = buf;
    uint32_t size_after = win_self_call(&c, th_size, args, 3);
    /* The second RAND_poll call uses LanmanServer; it also gets a block and
     * frees it (the free list may hand back the same address). */
    guest_write_wstr(svc, "LanmanServer", 32u);
    gw32(out_ptr, 0xDEADBEEFu);
    memset(args, 0, sizeof(args));
    args[0] = 0u; args[1] = svc; args[2] = 0u; args[3] = 0u; args[4] = out_ptr;
    uint32_t stats2_ret = win_self_call(&c, th_stats, args, 5);
    uint32_t buf2 = gr32(out_ptr);
    args[0] = buf2;
    (void)win_self_call(&c, th_free, args, 1);
    memset(args, 0, sizeof(args));
    args[2] = buf2;
    uint32_t size_after2 = win_self_call(&c, th_size, args, 3);
    gw32(ci, 20u);
    gw32(ci + 8u, 0xCAFEBABEu);
    args[0] = ci;
    uint32_t ci_ret = win_self_call(&c, th_cursor_info, args, 1);
    uint32_t ci_esp = c.gpr[REG_ESP];
    int cursor_ok = (ci_ret == 1u && ci_esp == 0x00100000u + (1u + 1u) * 4u &&
                     gr32(ci) == 20u && gr32(ci + 8u) == 0u) ? 1 : 0;
    int esp_ok = (stats_esp == 0x00100000u + (5u + 1u) * 4u &&
                  free_esp == 0x00100000u + (1u + 1u) * 4u) ? 1 : 0;
    int pass = (stats_ret == 0u && buf != 0u && buf != 0xDEADBEEFu &&
                zero_sum == 0u && size_before == 512u &&
                free_ret == 0u && size_after == 0u &&
                stats2_ret == 0u && buf2 != 0u && size_after2 == 0u &&
                esp_ok && cursor_ok) ? 1 : 0;
    if (log && log_cap > 0u) {
        snprintf(log, log_cap,
                 "NETAPI32 self-test %s: NetStatisticsGet=%u buf=%d zero=%d size=%u "
                 "NetApiBufferFree=%u freed=%d server=%d esp_ok=%d cursor_info=%d",
                 pass ? "PASS" : "FAIL", stats_ret, buf != 0u ? 1 : 0,
                 zero_sum == 0u ? 1 : 0, size_before, free_ret,
                 size_after == 0u ? 1 : 0,
                 (stats2_ret == 0u && buf2 != 0u && size_after2 == 0u) ? 1 : 0,
                 esp_ok, cursor_ok);
    }
    tmnf_win32_reset(NULL);
    g_tmnf_guest_base = saved_base;
    g_tmnf_guest_size = saved_size;
    free(temp);
    return pass;
}

int tmnf_win32_bink_self_test(char *log, size_t log_cap) {
    if (log && log_cap > 0u) log[0] = '\0';
    uint8_t *saved_base = g_tmnf_guest_base;
    uint32_t saved_size = g_tmnf_guest_size;
    uint8_t *temp = (uint8_t *)calloc(1u, 2u * 1024u * 1024u);
    if (!temp) {
        if (log && log_cap > 0u) snprintf(log, log_cap, "BINK self-test FAIL: no temp guest memory");
        return 0;
    }
    g_tmnf_guest_base = temp;
    g_tmnf_guest_size = 2u * 1024u * 1024u;
    tmnf_win32_reset(NULL);
    uint32_t th_sound = tmnf_win32_register_import("binkw32.dll", "BinkSetSoundSystem@8");
    uint32_t th_unknown = tmnf_win32_register_import("binkw32.dll", "UnknownThing@12");
    uint32_t th_under = tmnf_win32_register_import("binkw32.dll", "_BinkSetSoundSystem@8");
    uint32_t th_open = tmnf_win32_register_import("binkw32.dll", "BinkOpen@8");
    uint32_t th_plain = tmnf_win32_register_import("foo.dll", "NoAtName");
    CpuState c;
    uint32_t args[8];
    args[0] = 0x11112222u; args[1] = 0x33334444u;
    uint32_t sound_ret = win_self_call(&c, th_sound, args, 2);
    uint32_t sound_esp = c.gpr[REG_ESP];
    args[0] = 0xAAAA0001u; args[1] = 0xAAAA0002u; args[2] = 0xAAAA0003u;
    uint32_t unknown_ret = win_self_call(&c, th_unknown, args, 3);
    uint32_t unknown_esp = c.gpr[REG_ESP];
    args[0] = 0x11112222u; args[1] = 0x33334444u;
    uint32_t under_ret = win_self_call(&c, th_under, args, 2);
    uint32_t under_esp = c.gpr[REG_ESP];
    uint32_t name_ptr = 0x00090000u;
    guest_write_cstr(name_ptr, "intro.bik", 64u);
    args[0] = name_ptr; args[1] = 0u;
    uint32_t open_ret = win_self_call(&c, th_open, args, 2);
    uint32_t open_esp = c.gpr[REG_ESP];
    args[0] = 1u; args[1] = 2u; args[2] = 3u; args[3] = 4u;
    uint32_t plain_ret = win_self_call(&c, th_plain, args, 4);
    uint32_t plain_esp = c.gpr[REG_ESP];
    int stack_ok = (sound_esp == 0x00100000u + 3u * 4u &&
                    unknown_esp == 0x00100000u + 4u * 4u &&
                    under_esp == 0x00100000u + 3u * 4u &&
                    open_esp == 0x00100000u + 3u * 4u &&
                    plain_esp == 0x00100000u + 5u * 4u) ? 1 : 0;
    int pass = (sound_ret == 1u && unknown_ret == 0u && under_ret == 1u &&
                open_ret == 0u && plain_ret == 0u && stack_ok) ? 1 : 0;
    if (log && log_cap > 0u) {
        snprintf(log, log_cap,
                 "BINK self-test %s: BinkSetSoundSystem=%u esp=0x%X UnknownThing@12=%u esp=0x%X "
                 "underscore=%u esp=0x%X BinkOpen=%u esp=0x%X plain_guess=%u esp=0x%X stack_ok=%d",
                 pass ? "PASS" : "FAIL", sound_ret, sound_esp, unknown_ret, unknown_esp,
                 under_ret, under_esp, open_ret, open_esp, plain_ret, plain_esp, stack_ok);
    }
    tmnf_win32_reset(NULL);
    g_tmnf_guest_base = saved_base;
    g_tmnf_guest_size = saved_size;
    free(temp);
    return pass;
}

int tmnf_win32_d3dx_self_test(char *log, size_t log_cap) {
    if (log && log_cap > 0u) log[0] = '\0';
    uint8_t *saved_base = g_tmnf_guest_base;
    uint32_t saved_size = g_tmnf_guest_size;
    /* The guest heap starts at WIN32_HEAP_START (0x02000000), so the test
     * memory must cover it for the shader profile string. */
    uint8_t *temp = (uint8_t *)calloc(1u, 128u * 1024u * 1024u);
    if (!temp) {
        if (log && log_cap > 0u) snprintf(log, log_cap, "D3DX self-test FAIL: no temp guest memory");
        return 0;
    }
    g_tmnf_guest_base = temp;
    g_tmnf_guest_size = 128u * 1024u * 1024u;
    tmnf_win32_reset(NULL);
    uint32_t th_check = tmnf_win32_register_import("d3dx9_30.dll", "D3DXCheckVersion");
    uint32_t th_vs = tmnf_win32_register_import("d3dx9_30.dll", "D3DXGetVertexShaderProfile");
    uint32_t th_ps = tmnf_win32_register_import("d3dx9_30.dll", "D3DXGetPixelShaderProfile");
    uint32_t th_driver = tmnf_win32_register_import("d3dx9_30.dll", "D3DXGetDriverLevel");
    uint32_t th_matrix = tmnf_win32_register_import("d3dx9_30.dll", "D3DXMatrixMultiply");
    uint32_t th_texex = tmnf_win32_register_import("d3dx9_30.dll", "D3DXCreateTextureFromFileExA");
    uint32_t th_filter = tmnf_win32_register_import("d3dx9_30.dll", "D3DXFilterTexture");
    uint32_t th_surfmem = tmnf_win32_register_import("d3dx9_30.dll", "D3DXLoadSurfaceFromMemory");
    uint32_t th_surffilemem = tmnf_win32_register_import("d3dx9_30.dll", "D3DXLoadSurfaceFromFileInMemory");
    uint32_t th_vecproj = tmnf_win32_register_import("d3dx9_30.dll", "D3DXVec3Project");
    uint32_t th_assemble = tmnf_win32_register_import("d3dx9_30.dll", "D3DXAssembleShader");
    uint32_t th_font = tmnf_win32_register_import("d3dx9_30.dll", "D3DXCreateFontA");
    uint32_t th_unknown = tmnf_win32_register_import("d3dx9_30.dll", "D3DXNotInTable");
    CpuState c;
    uint32_t args[16];
    memset(args, 0, sizeof(args));
    args[0] = 32u; args[1] = 30u;
    uint32_t check_ok = win_self_call(&c, th_check, args, 2);
    uint32_t check_ok_esp = c.gpr[REG_ESP];
    args[0] = 32u; args[1] = 29u;
    uint32_t check_bad = win_self_call(&c, th_check, args, 2);
    uint32_t check_bad_esp = c.gpr[REG_ESP];
    args[0] = 0x000A1440u;
    uint32_t vs_ptr = win_self_call(&c, th_vs, args, 1);
    uint32_t vs_esp = c.gpr[REG_ESP];
    char vs[32] = "";
    if (vs_ptr) guest_cstr(vs_ptr, vs, sizeof(vs));
    uint32_t ps_ptr = win_self_call(&c, th_ps, args, 1);
    uint32_t ps_esp = c.gpr[REG_ESP];
    char ps[32] = "";
    if (ps_ptr) guest_cstr(ps_ptr, ps, sizeof(ps));
    uint32_t driver_level = win_self_call(&c, th_driver, args, 1);
    uint32_t driver_esp = c.gpr[REG_ESP];
    (void)win_self_call(&c, th_matrix, args, 3);
    uint32_t m_esp = c.gpr[REG_ESP];
    (void)win_self_call(&c, th_texex, args, 14);
    uint32_t tex_esp = c.gpr[REG_ESP];
    (void)win_self_call(&c, th_filter, args, 4);
    uint32_t filter_esp = c.gpr[REG_ESP];
    (void)win_self_call(&c, th_surfmem, args, 10);
    uint32_t surfmem_esp = c.gpr[REG_ESP];
    (void)win_self_call(&c, th_surffilemem, args, 9);
    uint32_t surffilemem_esp = c.gpr[REG_ESP];
    (void)win_self_call(&c, th_vecproj, args, 6);
    uint32_t vecproj_esp = c.gpr[REG_ESP];
    (void)win_self_call(&c, th_assemble, args, 7);
    uint32_t assemble_esp = c.gpr[REG_ESP];
    (void)win_self_call(&c, th_font, args, 12);
    uint32_t font_esp = c.gpr[REG_ESP];
    (void)win_self_call(&c, th_unknown, args, 4);
    uint32_t u_esp = c.gpr[REG_ESP];
    int arg_counts_ok = (filter_esp == 0x00100000u + 5u * 4u &&
                         surfmem_esp == 0x00100000u + 11u * 4u &&
                         surffilemem_esp == 0x00100000u + 10u * 4u &&
                         vecproj_esp == 0x00100000u + 7u * 4u &&
                         assemble_esp == 0x00100000u + 8u * 4u &&
                         font_esp == 0x00100000u + 13u * 4u) ? 1 : 0;
    int stack_ok = (check_ok_esp == 0x00100000u + 3u * 4u &&
                    check_bad_esp == 0x00100000u + 3u * 4u &&
                    vs_esp == 0x00100000u + 2u * 4u &&
                    ps_esp == 0x00100000u + 2u * 4u &&
                    driver_esp == 0x00100000u + 2u * 4u &&
                    m_esp == 0x00100000u + 4u * 4u &&
                    tex_esp == 0x00100000u + 15u * 4u &&
                    filter_esp == 0x00100000u + 5u * 4u &&
                    surfmem_esp == 0x00100000u + 11u * 4u &&
                    surffilemem_esp == 0x00100000u + 10u * 4u &&
                    vecproj_esp == 0x00100000u + 7u * 4u &&
                    assemble_esp == 0x00100000u + 8u * 4u &&
                    font_esp == 0x00100000u + 13u * 4u &&
                    u_esp == 0x00100000u + 5u * 4u) ? 1 : 0;
    int pass = (check_ok == 0u && check_bad == 0x80004005u &&
                vs_ptr != 0u && strcmp(vs, "vs_2_0") == 0 &&
                ps_ptr != 0u && strcmp(ps, "ps_2_0") == 0 &&
                driver_level == 900u &&
                stack_ok && arg_counts_ok) ? 1 : 0;
    if (log && log_cap > 0u) {
        snprintf(log, log_cap,
                 "D3DX self-test %s: D3DXCheckVersion(32,30)=0x%08X esp=0x%X (32,29)=0x%08X esp=0x%X "
                 "vs=\"%s\" esp=0x%X ps=\"%s\" esp=0x%X driver=%u esp=0x%X matrix_esp=0x%X "
                 "tex_ex_esp=0x%X filter_esp=0x%X surfmem_esp=0x%X surffilemem_esp=0x%X vecproj_esp=0x%X "
                 "assemble_esp=0x%X font_esp=0x%X unknown_esp=0x%X stack_ok=%d arg_counts=%d",
                 pass ? "PASS" : "FAIL", check_ok, check_ok_esp, check_bad, check_bad_esp,
                 vs, vs_esp, ps, ps_esp, driver_level, driver_esp, m_esp, tex_esp,
                 filter_esp, surfmem_esp, surffilemem_esp, vecproj_esp, assemble_esp, font_esp, u_esp,
                 stack_ok, arg_counts_ok);
    }
    tmnf_win32_reset(NULL);
    g_tmnf_guest_base = saved_base;
    g_tmnf_guest_size = saved_size;
    free(temp);
    return pass;
}

/* 0.15.6: D3DXAssembleShader assembles a small vs_2_0 shader, returns a D3DX
 * buffer through ppShader (7 args popped) and the buffer exposes the vs_2_0
 * bytecode (0xFFFE0200 first, 0x0000FFFF last) through GetBufferPointer /
 * GetBufferSize. */
int tmnf_win32_d3dx_assemble_self_test(char *log, size_t log_cap) {
    if (log && log_cap > 0u) log[0] = '\0';
    uint8_t *saved_base = g_tmnf_guest_base;
    uint32_t saved_size = g_tmnf_guest_size;
    uint8_t *temp = (uint8_t *)calloc(1u, 128u * 1024u * 1024u);
    if (!temp) {
        if (log && log_cap > 0u) snprintf(log, log_cap, "D3DX assemble self-test FAIL: no temp guest memory");
        return 0;
    }
    g_tmnf_guest_base = temp;
    g_tmnf_guest_size = 128u * 1024u * 1024u;
    tmnf_win32_reset(NULL);
    static const char shader[] =
        "vs_2_0\n"
        "dcl_position v0\n"
        "dcl_texcoord v1\n"
        "def c0, 1.0, 2.0, 3.0, 4.0\n"
        "mov oPos, v0\n"
        "mov oT0, v1\n";
    uint32_t src_ptr = 0x00320000u;
    uint32_t pp_shader = 0x00321000u, pp_errors = 0x00321004u;
    uint32_t out_ptr = 0x00321008u;
    uint32_t len = (uint32_t)strlen(shader);
    for (uint32_t i = 0u; i < len; i++) gw8(src_ptr + i, (uint8_t)shader[i]);
    gw8(src_ptr + len, 0u);
    gw32(pp_shader, 0xDEADBEEFu);
    gw32(pp_errors, 0xDEADBEEFu);
    gw32(out_ptr, 0u);
    uint32_t th_asm = tmnf_win32_register_import("d3dx9_30.dll", "D3DXAssembleShader");
    CpuState c;
    uint32_t args[8];
    memset(args, 0, sizeof(args));
    args[0] = src_ptr; args[1] = len; args[5] = pp_shader; args[6] = pp_errors;
    uint32_t hr = win_self_call(&c, th_asm, args, 7);
    uint32_t esp = c.gpr[REG_ESP];
    uint32_t buf_obj = gr32(pp_shader);
    uint32_t err_obj = gr32(pp_errors);
    uint32_t data_ptr = 0u, data_size = 0u, tok_count = 0u;
    uint32_t ptr_esp = 0u, size_esp = 0u;
    int buf_abi_ok = 0;
    if (buf_obj) {
        memset(&c, 0, sizeof(c));
        uint32_t e2 = 0x00100000u;
        gw32(e2, 0x00001000u);
        gw32(e2 + 4u, buf_obj);
        /* ID3DXBuffer::GetBufferPointer takes no args and returns the
         * pointer in eax: the canary at [esp+8] must stay untouched. */
        gw32(e2 + 8u, 0xDEADBEEFu);
        c.gpr[REG_ESP] = e2;
        (void)tmnf_d3d9_dispatch_hle(&c, (uint8_t)(0x80u + 3u));
        data_ptr = c.gpr[REG_EAX];
        ptr_esp = c.gpr[REG_ESP];
        uint32_t canary = gr32(e2 + 8u);
        memset(&c, 0, sizeof(c));
        e2 = 0x00100000u;
        gw32(e2, 0x00001000u);
        gw32(e2 + 4u, buf_obj);
        gw32(e2 + 8u, 0xDEADBEEFu);
        c.gpr[REG_ESP] = e2;
        (void)tmnf_d3d9_dispatch_hle(&c, (uint8_t)(0x80u + 4u));
        data_size = c.gpr[REG_EAX];
        size_esp = c.gpr[REG_ESP];
        buf_abi_ok = (ptr_esp == e2 + 8u && size_esp == e2 + 8u &&
                      canary == 0xDEADBEEFu && gr32(e2 + 8u) == 0xDEADBEEFu &&
                      data_ptr >= 0x1000u && data_ptr < g_tmnf_guest_size) ? 1 : 0;
        if (data_ptr && data_size >= 4u) tok_count = data_size / 4u;
    }
    uint32_t t_ver = data_ptr ? gr32(data_ptr) : 0u;
    uint32_t t_dcl = data_ptr ? gr32(data_ptr + 4u) : 0u;
    uint32_t t_dcl2 = data_ptr ? gr32(data_ptr + 16u) : 0u;
    uint32_t t_usage = data_ptr ? gr32(data_ptr + 20u) : 0u;
    uint32_t t_def = data_ptr ? gr32(data_ptr + 28u) : 0u;
    uint32_t t_mov = data_ptr ? gr32(data_ptr + 52u) : 0u;
    uint32_t t_src = data_ptr ? gr32(data_ptr + 60u) : 0u;
    uint32_t t_end = (data_ptr && tok_count > 0u) ? gr32(data_ptr + (tok_count - 1u) * 4u) : 0u;
    int pass = (hr == 0u && esp == 0x00100000u + 8u * 4u && buf_obj != 0u && err_obj == 0u &&
                buf_abi_ok && data_size == 20u * 4u && tok_count == 20u &&
                t_ver == 0xFFFE0200u && t_dcl == 0x0200001Fu &&
                t_dcl2 == 0x0200001Fu && t_usage == 5u &&
                t_def == 0x05000051u && t_mov == 0x02000001u &&
                t_src == 0x10E40000u && t_end == 0x0000FFFFu) ? 1 : 0;
    if (log && log_cap > 0u) {
        snprintf(log, log_cap,
                 "D3DX assemble self-test %s: hr=0x%08X esp=0x%X tokens=%u bytes=%u "
                 "first=0x%08X dcl=0x%08X usage=%u def=0x%08X mov=0x%08X src=0x%08X end=0x%08X buffer=0x%08X "
                 "buf_abi=%d ptr_esp=0x%X size_esp=0x%X",
                 pass ? "PASS" : "FAIL", hr, esp, tok_count, data_size,
                 t_ver, t_dcl, t_usage, t_def, t_mov, t_src, t_end, buf_obj,
                 buf_abi_ok, ptr_esp, size_esp);
    }
    tmnf_win32_reset(NULL);
    g_tmnf_guest_base = saved_base;
    g_tmnf_guest_size = saved_size;
    free(temp);
    return pass;
}

/* 0.15.7: the game's own 382-byte shader uses the dot version vs.1.1,
 * dcl_position0 / dcl_texcoord0, m4x4, dp4 and mov. Assemble it with the
 * exact D3DXAssembleShader handler, check the vs_1_1 token stream (0xFFFE0101
 * first, 0x0000FFFF last, M4X4 20, DP4 9, MOV 1, DCLs for v0 and v1) and
 * translate it with tmnf_translate_dx9_shader to valid Metal. */
int tmnf_win32_d3dx_dot_self_test(char *log, size_t log_cap) {
    if (log && log_cap > 0u) log[0] = '\0';
    uint8_t *saved_base = g_tmnf_guest_base;
    uint32_t saved_size = g_tmnf_guest_size;
    uint8_t *temp = (uint8_t *)calloc(1u, 128u * 1024u * 1024u);
    if (!temp) {
        if (log && log_cap > 0u) snprintf(log, log_cap, "D3DX assemble dot self-test FAIL: no temp guest memory");
        return 0;
    }
    g_tmnf_guest_base = temp;
    g_tmnf_guest_size = 128u * 1024u * 1024u;
    tmnf_win32_reset(NULL);
    static const char shader[] =
        "vs.1.1\n"
        "dcl_position0 v0\n"
        "dcl_texcoord0 v1\n"
        "// Decl(Position, v0)\n"
        "// Decl(TexCoord0, v1)\n"
        "// Load(VisualPrCamera, c0 , c3 )\n"
        "// Load(VisualPrProjector1, c4 , c6 )\n"
        "\n"
        "; Transform position to projection space\n"
        "m4x4 oPos, v0, c0\n"
        "; Projected cube texture : (x,y,z,w) (Zarb : oT0.w should be written)\n"
        "dp4 oT0.x, v0, c4\n"
        "dp4 oT0.y, v0, c5\n"
        "dp4 oT0.zw, v0, c6\n"
        "mov oT1, v1\n"
        "\n";
    uint32_t src_ptr = 0x00320000u;
    uint32_t pp_shader = 0x00321000u, pp_errors = 0x00321004u, out_ptr = 0x00321008u;
    uint32_t len = (uint32_t)strlen(shader);
    for (uint32_t i = 0u; i < len; i++) gw8(src_ptr + i, (uint8_t)shader[i]);
    gw8(src_ptr + len, 0u);
    gw32(pp_shader, 0xDEADBEEFu);
    gw32(pp_errors, 0xDEADBEEFu);
    gw32(out_ptr, 0u);
    uint32_t th_asm = tmnf_win32_register_import("d3dx9_30.dll", "D3DXAssembleShader");
    CpuState c;
    uint32_t args[8];
    memset(args, 0, sizeof(args));
    args[0] = src_ptr; args[1] = len; args[5] = pp_shader; args[6] = pp_errors;
    uint32_t hr = win_self_call(&c, th_asm, args, 7);
    uint32_t esp = c.gpr[REG_ESP];
    uint32_t buf_obj = gr32(pp_shader);
    uint32_t err_obj = gr32(pp_errors);
    uint32_t data_ptr = 0u, data_size = 0u, tok_count = 0u;
    uint32_t ptr_esp = 0u, size_esp = 0u;
    int buf_abi_ok = 0;
    if (buf_obj) {
        memset(&c, 0, sizeof(c));
        uint32_t e2 = 0x00100000u;
        gw32(e2, 0x00001000u);
        gw32(e2 + 4u, buf_obj);
        /* ID3DXBuffer::GetBufferPointer takes no args and returns the
         * pointer in eax: the canary at [esp+8] must stay untouched. */
        gw32(e2 + 8u, 0xDEADBEEFu);
        c.gpr[REG_ESP] = e2;
        (void)tmnf_d3d9_dispatch_hle(&c, (uint8_t)(0x80u + 3u));
        data_ptr = c.gpr[REG_EAX];
        ptr_esp = c.gpr[REG_ESP];
        uint32_t canary = gr32(e2 + 8u);
        memset(&c, 0, sizeof(c));
        e2 = 0x00100000u;
        gw32(e2, 0x00001000u);
        gw32(e2 + 4u, buf_obj);
        gw32(e2 + 8u, 0xDEADBEEFu);
        c.gpr[REG_ESP] = e2;
        (void)tmnf_d3d9_dispatch_hle(&c, (uint8_t)(0x80u + 4u));
        data_size = c.gpr[REG_EAX];
        size_esp = c.gpr[REG_ESP];
        buf_abi_ok = (ptr_esp == e2 + 8u && size_esp == e2 + 8u &&
                      canary == 0xDEADBEEFu && gr32(e2 + 8u) == 0xDEADBEEFu &&
                      data_ptr >= 0x1000u && data_ptr < g_tmnf_guest_size) ? 1 : 0;
        if (data_ptr && data_size >= 4u) {
            tok_count = data_size / 4u;
            if (tok_count > 2048u) tok_count = 2048u;
        }
    }
    uint32_t host_tokens[2048];
    uint32_t n = 0u;
    for (; n < tok_count; n++) host_tokens[n] = gr32(data_ptr + n * 4u);
    uint32_t t_first = n ? host_tokens[0] : 0u;
    uint32_t t_end = n ? host_tokens[n - 1u] : 0u;
    int dcl_count = 0, dcl_v0 = 0, dcl_v1 = 0, m4x4_count = 0, dp4_count = 0, mov_count = 0;
    uint32_t i = 1u;
    while (i < n) {
        uint32_t inst = host_tokens[i];
        if (inst == 0x0000FFFFu) break;
        uint32_t op = inst & 0xFFFFu;
        uint32_t pc = (inst >> 24) & 0xFu;
        if (i + 1u + pc > n) break;
        if (op == 31u && pc >= 2u) {
            dcl_count++;
            uint32_t dst = host_tokens[i + 2u];
            int rt = (int)(((dst >> 28) & 7u) | ((dst >> 8) & 0x18u));
            int rn = (int)(dst & 0x7FFu);
            if (rt == 1 && rn == 0) dcl_v0 = 1;
            if (rt == 1 && rn == 1) dcl_v1 = 1;
        } else if (op == 20u) m4x4_count++;
        else if (op == 9u) dp4_count++;
        else if (op == 1u) mov_count++;
        i += 1u + pc;
    }
    char msl[4096], slog[512];
    msl[0] = '\0';
    slog[0] = '\0';
    int translated = (n >= 2u) ? tmnf_translate_dx9_shader(host_tokens, n, 0, msl, sizeof(msl), slog, sizeof(slog)) : 0;
    int msl_ok = (translated && strstr(msl, "dot(in.v0, vc[0])") != NULL &&
                  strstr(msl, "out.position") != NULL && strstr(msl, "out.uv") != NULL) ? 1 : 0;
    int pass = (hr == 0u && esp == 0x00100000u + 8u * 4u && buf_obj != 0u && err_obj == 0u &&
                buf_abi_ok &&
                t_first == 0xFFFE0101u && t_end == 0x0000FFFFu &&
                dcl_count == 2 && dcl_v0 && dcl_v1 &&
                m4x4_count == 1 && dp4_count == 3 && mov_count == 1 &&
                translated && msl_ok) ? 1 : 0;
    if (log && log_cap > 0u) {
        snprintf(log, log_cap,
                 "D3DX assemble dot self-test %s: hr=0x%08X esp=0x%X tokens=%u bytes=%u first=0x%08X end=0x%08X "
                 "dcl=%d(v0=%d,v1=%d) m4x4=%d dp4=%d mov=%d translated=%d msl=%d "
                 "buf_abi=%d ptr_esp=0x%X size_esp=0x%X",
                 pass ? "PASS" : "FAIL", hr, esp, n, data_size, t_first, t_end,
                 dcl_count, dcl_v0, dcl_v1, m4x4_count, dp4_count, mov_count, translated, msl_ok,
                 buf_abi_ok, ptr_esp, size_esp);
    }
    tmnf_win32_reset(NULL);
    g_tmnf_guest_base = saved_base;
    g_tmnf_guest_size = saved_size;
    free(temp);
    return pass;
}


/* ==========================================================================
 * 0.16.0 self-tests: real D3DXCompileShader, shader helpers, vertex
 * declarators, matrix/vector math, buffer/texture/mesh/effect-pool calls.
 * ========================================================================== */

void x86_set_recomp(int enabled);

static uint8_t *t_d3dx_guest_begin(uint8_t **saved_base, uint32_t *saved_size) {
    *saved_base = g_tmnf_guest_base;
    *saved_size = g_tmnf_guest_size;
    uint8_t *temp = (uint8_t *)calloc(1u, 128u * 1024u * 1024u);
    if (!temp) return NULL;
    g_tmnf_guest_base = temp;
    g_tmnf_guest_size = 128u * 1024u * 1024u;
    tmnf_win32_reset(NULL);
    return temp;
}
static void t_d3dx_guest_end(uint8_t *temp, uint8_t *saved_base, uint32_t saved_size) {
    tmnf_win32_reset(NULL);
    g_tmnf_guest_base = saved_base;
    g_tmnf_guest_size = saved_size;
    free(temp);
}
static void t_d3dx_wf(uint32_t addr, float v) {
    uint32_t b;
    memcpy(&b, &v, 4u);
    gw32(addr, b);
}
static float t_d3dx_rf(uint32_t addr) {
    uint32_t b = gr32(addr);
    float v;
    memcpy(&v, &b, 4u);
    return v;
}
static int t_d3dx_fe(float a, float b) {
    float d = a - b;
    if (d < 0.0f) d = -d;
    return d < 1e-4f;
}
static int t_d3dx_esp(CpuState *c, uint32_t nargs) {
    return c->gpr[REG_ESP] == 0x00100000u + (nargs + 1u) * 4u;
}
static void t_d3dx_puts(uint32_t addr, const char *s) {
    uint32_t i = 0u;
    for (; s[i]; i++) gw8(addr + i, (uint8_t)s[i]);
    gw8(addr + i, 0u);
}
static int t_d3dx_buffer_abi(uint32_t obj, uint32_t *out_ptr, uint32_t *out_size) {
    CpuState c;
    uint32_t e = 0x00100000u, canary = 0xDEADBEEFu;
    memset(&c, 0, sizeof(c));
    gw32(e, 0x00001000u); gw32(e + 4u, obj); gw32(e + 8u, canary);
    c.gpr[REG_ESP] = e;
    (void)tmnf_d3d9_dispatch_hle(&c, (uint8_t)(0x80u + 3u));
    uint32_t ptr = c.gpr[REG_EAX], esp1 = c.gpr[REG_ESP], c1 = gr32(e + 8u);
    memset(&c, 0, sizeof(c));
    gw32(e, 0x00001000u); gw32(e + 4u, obj); gw32(e + 8u, canary);
    c.gpr[REG_ESP] = e;
    (void)tmnf_d3d9_dispatch_hle(&c, (uint8_t)(0x80u + 4u));
    uint32_t sz = c.gpr[REG_EAX], esp2 = c.gpr[REG_ESP], c2 = gr32(e + 8u);
    if (out_ptr) *out_ptr = ptr;
    if (out_size) *out_size = sz;
    return (esp1 == e + 8u && esp2 == e + 8u && c1 == canary && c2 == canary &&
            ptr >= 0x1000u && ptr < g_tmnf_guest_size && sz > 0u) ? 1 : 0;
}
static uint32_t t_d3dx_mesh_call(uint32_t mesh, uint32_t slot, const uint32_t *margs, int nargs) {
    uint32_t vt = gr32(mesh);
    if (!vt || vt >= g_tmnf_guest_size) return 0xFFFFFFFFu;
    uint32_t fn = gr32(vt + slot * 4u);
    uint32_t ca[8];
    memset(ca, 0, sizeof(ca));
    ca[0] = mesh;
    for (int i = 0; i < nargs && i < 7; i++) ca[i + 1] = margs ? margs[i] : 0u;
    return tmnf_core_call_guest(fn, ca, nargs + 1);
}

int tmnf_win32_d3dx_compile_self_test(char *log, size_t log_cap) {
    if (log && log_cap > 0u) log[0] = '\0';
    uint8_t *saved_base = NULL;
    uint32_t saved_size = 0u;
    uint8_t *temp = t_d3dx_guest_begin(&saved_base, &saved_size);
    if (!temp) {
        if (log && log_cap > 0u) snprintf(log, log_cap, "D3DX compile self-test FAIL: no temp guest memory");
        return 0;
    }
    static char wlog[32768];
    wlog[0] = '\0';
    (void)tmnf_d3d9_direct3d_create9(0x20u);
    tmnf_win32_set_log(wlog, sizeof(wlog));
    uint32_t th_compile = tmnf_win32_register_import("d3dx9_30.dll", "D3DXCompileShader");
    uint32_t th_size = tmnf_win32_register_import("d3dx9_30.dll", "D3DXGetShaderSize");
    uint32_t th_ver = tmnf_win32_register_import("d3dx9_30.dll", "D3DXGetShaderVersion");
    uint32_t th_comment = tmnf_win32_register_import("d3dx9_30.dll", "D3DXFindShaderComment");
    static const char vs_src[] =
        "vs.1.1\n"
        "dcl_position0 v0\n"
        "dcl_texcoord0 v1\n"
        "m4x4 oPos, v0, c0\n"
        "mov oT0, v1\n";
    static const char ps_src[] = "ps.1.1\nmov r0, v0\n";
    static const char bad_src[] = "vs_1_1\nnotanop oPos, v0\n";
    static const char nover_src[] = "mov oPos, v0\n";
    uint32_t src_vs = 0x00320000u, src_ps = 0x00321000u, src_bad = 0x00322000u, src_nover = 0x00323000u;
    uint32_t prof_vs = 0x00324000u, prof_ps = 0x00324020u;
    uint32_t pp_shader = 0x00325000u, pp_errors = 0x00325004u, pp_ctable = 0x00325008u;
    uint32_t pp_data = 0x00325010u, pp_size = 0x00325014u;
    t_d3dx_puts(src_vs, vs_src);
    t_d3dx_puts(src_ps, ps_src);
    t_d3dx_puts(src_bad, bad_src);
    t_d3dx_puts(src_nover, nover_src);
    t_d3dx_puts(prof_vs, "vs_1_1");
    t_d3dx_puts(prof_ps, "ps_1_1");

    CpuState c;
    uint32_t a[16];
    int esp_ok = 1;
    int vs_ok = 0, ps_ok = 0, err_ok = 0, prof_ok = 0;
    int size_ok = 0, ver_ok = 0, comment_ok = 0, table_ok = 0, log_ok = 0;
    uint32_t bad_hr = 0u, first_tok = 0u, data_size = 0u;
    int bad_null = 0;

    /* vs_1_1 compile through D3DXCompileShader (10 args) with a constant table. */
    memset(a, 0, sizeof(a));
    gw32(pp_shader, 0xDEADBEEFu); gw32(pp_errors, 0xDEADBEEFu); gw32(pp_ctable, 0xDEADBEEFu);
    a[0] = src_vs; a[1] = (uint32_t)strlen(vs_src); a[5] = prof_vs;
    a[7] = pp_shader; a[8] = pp_errors; a[9] = pp_ctable;
    uint32_t hr = win_self_call(&c, th_compile, a, 10);
    if (!t_d3dx_esp(&c, 10u)) esp_ok = 0;
    uint32_t sh_obj = gr32(pp_shader), err_obj = gr32(pp_errors), ct_obj = gr32(pp_ctable);
    uint32_t data_ptr = 0u;
    int abi = sh_obj ? t_d3dx_buffer_abi(sh_obj, &data_ptr, &data_size) : 0;
    first_tok = data_ptr ? gr32(data_ptr) : 0u;
    uint32_t last_tok = (data_ptr && data_size >= 8u) ? gr32(data_ptr + data_size - 4u) : 0u;
    if (hr == 0u && sh_obj != 0u && err_obj == 0u && ct_obj != 0u && abi &&
        data_size > 0u && first_tok == 0xFFFE0101u && last_tok == 0x0000FFFFu) vs_ok = 1;
    if (ct_obj) table_ok = (gr32(ct_obj) != 0u && gr32(ct_obj + 12u) != 0u) ? 1 : 0;
    if (data_ptr) {
        memset(a, 0, sizeof(a));
        a[0] = data_ptr;
        uint32_t sz = win_self_call(&c, th_size, a, 1);
        if (!t_d3dx_esp(&c, 1u)) esp_ok = 0;
        size_ok = (sz == data_size) ? 1 : 0;
        a[0] = data_ptr;
        uint32_t ver = win_self_call(&c, th_ver, a, 1);
        if (!t_d3dx_esp(&c, 1u)) esp_ok = 0;
        ver_ok = (ver == 0xFFFE0101u) ? 1 : 0;
        memset(a, 0, sizeof(a));
        gw32(pp_data, 0xDEADBEEFu); gw32(pp_size, 0xDEADBEEFu);
        a[0] = data_ptr; a[1] = 0x12345678u; a[2] = pp_data; a[3] = pp_size;
        uint32_t chr = win_self_call(&c, th_comment, a, 4);
        if (!t_d3dx_esp(&c, 4u)) esp_ok = 0;
        int c_ok = (chr == 1u && gr32(pp_data) == 0u && gr32(pp_size) == 0u) ? 1 : 0;
        /* Synthetic shader with a comment block: version, comment(3), fourcc, 2 data, end. */
        uint32_t syn = 0x00326000u;
        gw32(syn + 0u, 0xFFFE0101u);
        gw32(syn + 4u, 0x0003FFFEu);
        gw32(syn + 8u, 0x12345678u);
        gw32(syn + 12u, 0xAAAAAAAAu);
        gw32(syn + 16u, 0xBBBBBBBBu);
        gw32(syn + 20u, 0x0000FFFFu);
        memset(a, 0, sizeof(a));
        gw32(pp_data, 0u); gw32(pp_size, 0u);
        a[0] = syn; a[1] = 0x12345678u; a[2] = pp_data; a[3] = pp_size;
        uint32_t chr2 = win_self_call(&c, th_comment, a, 4);
        if (!t_d3dx_esp(&c, 4u)) esp_ok = 0;
        int c2_ok = (chr2 == 0u && gr32(pp_data) == syn + 12u && gr32(pp_size) == 8u) ? 1 : 0;
        memset(a, 0, sizeof(a));
        a[0] = syn;
        uint32_t ssz = win_self_call(&c, th_size, a, 1);
        if (!t_d3dx_esp(&c, 1u)) esp_ok = 0;
        comment_ok = (c_ok && c2_ok && ssz == 24u) ? 1 : 0;
    }

    /* ps_1_1 compile (no constant table). */
    memset(a, 0, sizeof(a));
    gw32(pp_shader, 0xDEADBEEFu); gw32(pp_errors, 0xDEADBEEFu);
    a[0] = src_ps; a[1] = (uint32_t)strlen(ps_src); a[5] = prof_ps;
    a[7] = pp_shader; a[8] = pp_errors;
    hr = win_self_call(&c, th_compile, a, 10);
    if (!t_d3dx_esp(&c, 10u)) esp_ok = 0;
    sh_obj = gr32(pp_shader); err_obj = gr32(pp_errors);
    data_ptr = 0u; data_size = 0u;
    if (sh_obj && t_d3dx_buffer_abi(sh_obj, &data_ptr, &data_size)) {
        first_tok = data_ptr ? gr32(data_ptr) : 0u;
        if (hr == 0u && err_obj == 0u && data_size > 0u && first_tok == 0xFFFF0101u) ps_ok = 1;
    }

    /* Syntax error: failure code, null shader, non-null error buffer. */
    memset(a, 0, sizeof(a));
    gw32(pp_shader, 0xDEADBEEFu); gw32(pp_errors, 0xDEADBEEFu);
    a[0] = src_bad; a[1] = (uint32_t)strlen(bad_src); a[5] = prof_vs;
    a[7] = pp_shader; a[8] = pp_errors;
    bad_hr = win_self_call(&c, th_compile, a, 10);
    if (!t_d3dx_esp(&c, 10u)) esp_ok = 0;
    sh_obj = gr32(pp_shader); err_obj = gr32(pp_errors);
    bad_null = (sh_obj == 0u) ? 1 : 0;
    {
        uint32_t ep = 0u, es = 0u;
        int eabi = err_obj ? t_d3dx_buffer_abi(err_obj, &ep, &es) : 0;
        err_ok = (bad_hr == 0x8876086Cu && bad_null && err_obj != 0u && eabi) ? 1 : 0;
    }

    /* Source without a version line: the profile is prepended (vs_1_1). */
    memset(a, 0, sizeof(a));
    gw32(pp_shader, 0xDEADBEEFu); gw32(pp_errors, 0xDEADBEEFu);
    a[0] = src_nover; a[1] = (uint32_t)strlen(nover_src); a[5] = prof_vs;
    a[7] = pp_shader; a[8] = pp_errors;
    hr = win_self_call(&c, th_compile, a, 10);
    if (!t_d3dx_esp(&c, 10u)) esp_ok = 0;
    sh_obj = gr32(pp_shader); err_obj = gr32(pp_errors);
    data_ptr = 0u; data_size = 0u;
    if (hr == 0u && sh_obj && err_obj == 0u && t_d3dx_buffer_abi(sh_obj, &data_ptr, &data_size)) {
        first_tok = data_ptr ? gr32(data_ptr) : 0u;
        prof_ok = (data_size > 0u && first_tok == 0xFFFE0101u) ? 1 : 0;
    }

    log_ok = (strstr(wlog, "D3DXCompileShader") != NULL && strstr(wlog, "bytes=") != NULL &&
              strstr(wlog, "version=0xFFFE0101") != NULL) ? 1 : 0;
    int pass = (vs_ok && ps_ok && err_ok && prof_ok && size_ok && ver_ok &&
                comment_ok && table_ok && esp_ok && log_ok) ? 1 : 0;
    if (log && log_cap > 0u) {
        snprintf(log, log_cap,
                 "D3DX compile self-test %s: vs_ok=%d ps_ok=%d err_ok=%d prof_ok=%d size_ok=%d "
                 "ver_ok=%d comment_ok=%d table_ok=%d esp_ok=%d log_ok=%d bad_hr=0x%08X bad_null=%d bytes=%u version=0x%08X",
                 pass ? "PASS" : "FAIL", vs_ok, ps_ok, err_ok, prof_ok, size_ok, ver_ok,
                 comment_ok, table_ok, esp_ok, log_ok, bad_hr, bad_null, data_size, first_tok);
    }
    tmnf_win32_set_log(NULL, 0);
    t_d3dx_guest_end(temp, saved_base, saved_size);
    return pass;
}


int tmnf_win32_d3dx_math_self_test(char *log, size_t log_cap) {
    if (log && log_cap > 0u) log[0] = '\0';
    uint8_t *saved_base = NULL;
    uint32_t saved_size = 0u;
    uint8_t *temp = t_d3dx_guest_begin(&saved_base, &saved_size);
    if (!temp) {
        if (log && log_cap > 0u) snprintf(log, log_cap, "D3DX math self-test FAIL: no temp guest memory");
        return 0;
    }
    uint32_t th_ident = tmnf_win32_register_import("d3dx9_30.dll", "D3DXMatrixIdentity");
    uint32_t th_mul = tmnf_win32_register_import("d3dx9_30.dll", "D3DXMatrixMultiply");
    uint32_t th_mult = tmnf_win32_register_import("d3dx9_30.dll", "D3DXMatrixMultiplyTranspose");
    uint32_t th_trans = tmnf_win32_register_import("d3dx9_30.dll", "D3DXMatrixTranspose");
    uint32_t th_scale = tmnf_win32_register_import("d3dx9_30.dll", "D3DXMatrixScaling");
    uint32_t th_rotx = tmnf_win32_register_import("d3dx9_30.dll", "D3DXMatrixRotationX");
    uint32_t th_per = tmnf_win32_register_import("d3dx9_30.dll", "D3DXMatrixPerspectiveFovLH");
    uint32_t th_ortho = tmnf_win32_register_import("d3dx9_30.dll", "D3DXMatrixOrthoLH");
    uint32_t th_det = tmnf_win32_register_import("d3dx9_30.dll", "D3DXMatrixDeterminant");
    uint32_t th_v3norm = tmnf_win32_register_import("d3dx9_30.dll", "D3DXVec3Normalize");
    uint32_t th_v3len = tmnf_win32_register_import("d3dx9_30.dll", "D3DXVec3Length");
    uint32_t th_v3dot = tmnf_win32_register_import("d3dx9_30.dll", "D3DXVec3Dot");
    uint32_t th_v3cross = tmnf_win32_register_import("d3dx9_30.dll", "D3DXVec3Cross");
    uint32_t th_v3add = tmnf_win32_register_import("d3dx9_30.dll", "D3DXVec3Add");
    uint32_t th_v3sub = tmnf_win32_register_import("d3dx9_30.dll", "D3DXVec3Subtract");
    uint32_t th_v3scale = tmnf_win32_register_import("d3dx9_30.dll", "D3DXVec3Scale");
    uint32_t th_v3lerp = tmnf_win32_register_import("d3dx9_30.dll", "D3DXVec3Lerp");
    uint32_t th_v3min = tmnf_win32_register_import("d3dx9_30.dll", "D3DXVec3Minimize");
    uint32_t th_v3max = tmnf_win32_register_import("d3dx9_30.dll", "D3DXVec3Maximize");
    uint32_t th_v3tc = tmnf_win32_register_import("d3dx9_30.dll", "D3DXVec3TransformCoord");
    uint32_t th_v3tn = tmnf_win32_register_import("d3dx9_30.dll", "D3DXVec3TransformNormal");
    uint32_t th_v3t = tmnf_win32_register_import("d3dx9_30.dll", "D3DXVec3Transform");
    uint32_t th_v2norm = tmnf_win32_register_import("d3dx9_30.dll", "D3DXVec2Normalize");
    uint32_t th_v2len = tmnf_win32_register_import("d3dx9_30.dll", "D3DXVec2Length");
    uint32_t th_v4norm = tmnf_win32_register_import("d3dx9_30.dll", "D3DXVec4Normalize");
    uint32_t th_v4len = tmnf_win32_register_import("d3dx9_30.dll", "D3DXVec4Length");
    uint32_t th_v4t = tmnf_win32_register_import("d3dx9_30.dll", "D3DXVec4Transform");
    CpuState c;
    uint32_t a[16];
    int esp_ok = 1, mat_ok = 1, vec_ok = 1, fpu_ok = 1;
    uint32_t base = 0x00330000u;
    uint32_t i_out = base + 0x000u, s_out = base + 0x040u, m_out = base + 0x080u;
    uint32_t mt_out = base + 0x0C0u, ma = base + 0x100u, mb = base + 0x140u;
    uint32_t p_out = base + 0x180u, o_out = base + 0x1C0u, r_out = base + 0x200u, t_out = base + 0x240u;
    uint32_t v3a = base + 0x400u, v3b = base + 0x410u, v3c = base + 0x420u, vo = base + 0x430u;
    uint32_t v3p = base + 0x440u, v3q = base + 0x450u, mtx = base + 0x500u;
    uint32_t v2a = base + 0x480u, v2o = base + 0x490u, v4a = base + 0x4A0u, v4o = base + 0x4B0u;
    uint32_t v4p = base + 0x4C0u, v4t = base + 0x4D0u;

    /* Identity */
    memset(a, 0, sizeof(a));
    a[0] = i_out;
    uint32_t r = win_self_call(&c, th_ident, a, 1);
    if (!t_d3dx_esp(&c, 1u) || r != i_out) { esp_ok = 0; mat_ok = 0; }
    for (uint32_t i = 0u; i < 16u; i++) {
        float want = (i % 5u == 0u) ? 1.0f : 0.0f;
        if (!t_d3dx_fe(t_d3dx_rf(i_out + i * 4u), want)) mat_ok = 0;
    }
    /* Scaling */
    memset(a, 0, sizeof(a));
    a[0] = s_out; a[1] = 0x40000000u; a[2] = 0x40400000u; a[3] = 0x40800000u;
    (void)win_self_call(&c, th_scale, a, 4);
    if (!t_d3dx_esp(&c, 4u)) esp_ok = 0;
    if (!t_d3dx_fe(t_d3dx_rf(s_out), 2.0f) || !t_d3dx_fe(t_d3dx_rf(s_out + 20u), 3.0f) ||
        !t_d3dx_fe(t_d3dx_rf(s_out + 40u), 4.0f) || !t_d3dx_fe(t_d3dx_rf(s_out + 60u), 1.0f)) mat_ok = 0;
    /* A = identity, B = translation(1,2,3) */
    memset(a, 0, sizeof(a));
    a[0] = ma;
    (void)win_self_call(&c, th_ident, a, 1);
    if (!t_d3dx_esp(&c, 1u)) esp_ok = 0;
    for (uint32_t i = 0u; i < 16u; i++) t_d3dx_wf(mb + i * 4u, (i % 5u == 0u) ? 1.0f : 0.0f);
    t_d3dx_wf(mb + 48u, 1.0f); t_d3dx_wf(mb + 52u, 2.0f); t_d3dx_wf(mb + 56u, 3.0f);
    memset(a, 0, sizeof(a));
    a[0] = m_out; a[1] = ma; a[2] = mb;
    (void)win_self_call(&c, th_mul, a, 3);
    if (!t_d3dx_esp(&c, 3u)) esp_ok = 0;
    if (!t_d3dx_fe(t_d3dx_rf(m_out + 48u), 1.0f) || !t_d3dx_fe(t_d3dx_rf(m_out + 52u), 2.0f) ||
        !t_d3dx_fe(t_d3dx_rf(m_out + 56u), 3.0f) || !t_d3dx_fe(t_d3dx_rf(m_out + 60u), 1.0f)) mat_ok = 0;
    memset(a, 0, sizeof(a));
    a[0] = mt_out; a[1] = ma; a[2] = mb;
    (void)win_self_call(&c, th_mult, a, 3);
    if (!t_d3dx_esp(&c, 3u)) esp_ok = 0;
    if (!t_d3dx_fe(t_d3dx_rf(mt_out + 12u), 1.0f) || !t_d3dx_fe(t_d3dx_rf(mt_out + 28u), 2.0f) ||
        !t_d3dx_fe(t_d3dx_rf(mt_out + 44u), 3.0f) || !t_d3dx_fe(t_d3dx_rf(mt_out + 60u), 1.0f)) mat_ok = 0;
    memset(a, 0, sizeof(a));
    a[0] = t_out; a[1] = mb;
    (void)win_self_call(&c, th_trans, a, 2);
    if (!t_d3dx_esp(&c, 2u)) esp_ok = 0;
    if (!t_d3dx_fe(t_d3dx_rf(t_out + 12u), 1.0f) || !t_d3dx_fe(t_d3dx_rf(t_out + 28u), 2.0f) ||
        !t_d3dx_fe(t_d3dx_rf(t_out + 44u), 3.0f) || !t_d3dx_fe(t_d3dx_rf(t_out + 60u), 1.0f)) mat_ok = 0;
    /* PerspectiveFovLH(pi/2, 2, 1, 100) */
    memset(a, 0, sizeof(a));
    a[0] = p_out; a[1] = 0x3FC90FDBu; a[2] = 0x40000000u; a[3] = 0x3F800000u; a[4] = 0x42C80000u;
    (void)win_self_call(&c, th_per, a, 5);
    if (!t_d3dx_esp(&c, 5u)) esp_ok = 0;
    if (!t_d3dx_fe(t_d3dx_rf(p_out), 0.5f) || !t_d3dx_fe(t_d3dx_rf(p_out + 20u), 1.0f) ||
        !t_d3dx_fe(t_d3dx_rf(p_out + 40u), 100.0f / 99.0f) ||
        !t_d3dx_fe(t_d3dx_rf(p_out + 44u), 1.0f) ||
        !t_d3dx_fe(t_d3dx_rf(p_out + 56u), -100.0f / 99.0f) ||
        !t_d3dx_fe(t_d3dx_rf(p_out + 60u), 0.0f)) mat_ok = 0;
    /* OrthoLH(2, 4, 1, 5) */
    memset(a, 0, sizeof(a));
    a[0] = o_out; a[1] = 0x40000000u; a[2] = 0x40800000u; a[3] = 0x3F800000u; a[4] = 0x40A00000u;
    (void)win_self_call(&c, th_ortho, a, 5);
    if (!t_d3dx_esp(&c, 5u)) esp_ok = 0;
    if (!t_d3dx_fe(t_d3dx_rf(o_out), 1.0f) || !t_d3dx_fe(t_d3dx_rf(o_out + 20u), 0.5f) ||
        !t_d3dx_fe(t_d3dx_rf(o_out + 40u), 0.25f) ||
        !t_d3dx_fe(t_d3dx_rf(o_out + 56u), -0.25f) ||
        !t_d3dx_fe(t_d3dx_rf(o_out + 60u), 1.0f)) mat_ok = 0;
    /* RotationX(pi/2) */
    memset(a, 0, sizeof(a));
    a[0] = r_out; a[1] = 0x3FC90FDBu;
    (void)win_self_call(&c, th_rotx, a, 2);
    if (!t_d3dx_esp(&c, 2u)) esp_ok = 0;
    if (!t_d3dx_fe(t_d3dx_rf(r_out + 20u), 0.0f) || !t_d3dx_fe(t_d3dx_rf(r_out + 24u), 1.0f) ||
        !t_d3dx_fe(t_d3dx_rf(r_out + 36u), -1.0f) || !t_d3dx_fe(t_d3dx_rf(r_out + 40u), 0.0f)) mat_ok = 0;
    /* Determinant of the translation matrix -> float in ST(0) */
    memset(a, 0, sizeof(a));
    a[0] = mb;
    (void)win_self_call(&c, th_det, a, 1);
    if (!t_d3dx_esp(&c, 1u)) esp_ok = 0;
    if (c.fpu_top != 7u || !t_d3dx_fe((float)c.fpu_st[c.fpu_top], 1.0f)) { fpu_ok = 0; mat_ok = 0; }

    /* Vectors */
    t_d3dx_wf(v3a, 3.0f); t_d3dx_wf(v3a + 4u, 4.0f); t_d3dx_wf(v3a + 8u, 0.0f);
    t_d3dx_wf(v3b, 1.0f); t_d3dx_wf(v3b + 4u, 0.0f); t_d3dx_wf(v3b + 8u, 0.0f);
    t_d3dx_wf(v3c, 0.0f); t_d3dx_wf(v3c + 4u, 1.0f); t_d3dx_wf(v3c + 8u, 0.0f);
    memset(a, 0, sizeof(a));
    a[0] = vo; a[1] = v3a;
    (void)win_self_call(&c, th_v3norm, a, 2);
    if (!t_d3dx_esp(&c, 2u)) esp_ok = 0;
    if (!t_d3dx_fe(t_d3dx_rf(vo), 0.6f) || !t_d3dx_fe(t_d3dx_rf(vo + 4u), 0.8f) ||
        !t_d3dx_fe(t_d3dx_rf(vo + 8u), 0.0f)) vec_ok = 0;
    memset(a, 0, sizeof(a));
    a[0] = v3a;
    (void)win_self_call(&c, th_v3len, a, 1);
    if (!t_d3dx_esp(&c, 1u)) esp_ok = 0;
    if (c.fpu_top != 7u || !t_d3dx_fe((float)c.fpu_st[c.fpu_top], 5.0f)) { fpu_ok = 0; vec_ok = 0; }
    memset(a, 0, sizeof(a));
    a[0] = v3a; a[1] = v3b;
    (void)win_self_call(&c, th_v3dot, a, 2);
    if (!t_d3dx_esp(&c, 2u)) esp_ok = 0;
    if (c.fpu_top != 7u || !t_d3dx_fe((float)c.fpu_st[c.fpu_top], 3.0f)) { fpu_ok = 0; vec_ok = 0; }
    memset(a, 0, sizeof(a));
    a[0] = vo; a[1] = v3b; a[2] = v3c;
    (void)win_self_call(&c, th_v3cross, a, 3);
    if (!t_d3dx_esp(&c, 3u)) esp_ok = 0;
    if (!t_d3dx_fe(t_d3dx_rf(vo), 0.0f) || !t_d3dx_fe(t_d3dx_rf(vo + 4u), 0.0f) ||
        !t_d3dx_fe(t_d3dx_rf(vo + 8u), 1.0f)) vec_ok = 0;
    t_d3dx_wf(v3p, 1.0f); t_d3dx_wf(v3p + 4u, 2.0f); t_d3dx_wf(v3p + 8u, 3.0f);
    t_d3dx_wf(v3q, 4.0f); t_d3dx_wf(v3q + 4u, 5.0f); t_d3dx_wf(v3q + 8u, 6.0f);
    memset(a, 0, sizeof(a));
    a[0] = vo; a[1] = v3p; a[2] = v3q;
    (void)win_self_call(&c, th_v3add, a, 3);
    if (!t_d3dx_esp(&c, 3u)) esp_ok = 0;
    if (!t_d3dx_fe(t_d3dx_rf(vo), 5.0f) || !t_d3dx_fe(t_d3dx_rf(vo + 4u), 7.0f) ||
        !t_d3dx_fe(t_d3dx_rf(vo + 8u), 9.0f)) vec_ok = 0;
    memset(a, 0, sizeof(a));
    a[0] = vo; a[1] = v3p; a[2] = v3q;
    (void)win_self_call(&c, th_v3sub, a, 3);
    if (!t_d3dx_esp(&c, 3u)) esp_ok = 0;
    if (!t_d3dx_fe(t_d3dx_rf(vo), -3.0f) || !t_d3dx_fe(t_d3dx_rf(vo + 4u), -3.0f) ||
        !t_d3dx_fe(t_d3dx_rf(vo + 8u), -3.0f)) vec_ok = 0;
    memset(a, 0, sizeof(a));
    a[0] = vo; a[1] = v3p; a[2] = 0x40000000u;
    (void)win_self_call(&c, th_v3scale, a, 3);
    if (!t_d3dx_esp(&c, 3u)) esp_ok = 0;
    if (!t_d3dx_fe(t_d3dx_rf(vo), 2.0f) || !t_d3dx_fe(t_d3dx_rf(vo + 4u), 4.0f) ||
        !t_d3dx_fe(t_d3dx_rf(vo + 8u), 6.0f)) vec_ok = 0;
    memset(a, 0, sizeof(a));
    t_d3dx_wf(v3c, 0.0f); t_d3dx_wf(v3c + 4u, 0.0f); t_d3dx_wf(v3c + 8u, 0.0f);
    t_d3dx_wf(v3q, 10.0f); t_d3dx_wf(v3q + 4u, 20.0f); t_d3dx_wf(v3q + 8u, 30.0f);
    a[0] = vo; a[1] = v3c; a[2] = v3q; a[3] = 0x3F000000u;
    (void)win_self_call(&c, th_v3lerp, a, 4);
    if (!t_d3dx_esp(&c, 4u)) esp_ok = 0;
    if (!t_d3dx_fe(t_d3dx_rf(vo), 5.0f) || !t_d3dx_fe(t_d3dx_rf(vo + 4u), 10.0f) ||
        !t_d3dx_fe(t_d3dx_rf(vo + 8u), 15.0f)) vec_ok = 0;
    t_d3dx_wf(v3p, 1.0f); t_d3dx_wf(v3p + 4u, 5.0f); t_d3dx_wf(v3p + 8u, 3.0f);
    t_d3dx_wf(v3q, 4.0f); t_d3dx_wf(v3q + 4u, 2.0f); t_d3dx_wf(v3q + 8u, 6.0f);
    memset(a, 0, sizeof(a));
    a[0] = vo; a[1] = v3p; a[2] = v3q;
    (void)win_self_call(&c, th_v3min, a, 3);
    if (!t_d3dx_esp(&c, 3u)) esp_ok = 0;
    if (!t_d3dx_fe(t_d3dx_rf(vo), 1.0f) || !t_d3dx_fe(t_d3dx_rf(vo + 4u), 2.0f) ||
        !t_d3dx_fe(t_d3dx_rf(vo + 8u), 3.0f)) vec_ok = 0;
    memset(a, 0, sizeof(a));
    a[0] = vo; a[1] = v3p; a[2] = v3q;
    (void)win_self_call(&c, th_v3max, a, 3);
    if (!t_d3dx_esp(&c, 3u)) esp_ok = 0;
    if (!t_d3dx_fe(t_d3dx_rf(vo), 4.0f) || !t_d3dx_fe(t_d3dx_rf(vo + 4u), 5.0f) ||
        !t_d3dx_fe(t_d3dx_rf(vo + 8u), 6.0f)) vec_ok = 0;
    for (uint32_t i = 0u; i < 16u; i++) t_d3dx_wf(mtx + i * 4u, (i % 5u == 0u) ? 1.0f : 0.0f);
    t_d3dx_wf(mtx + 48u, 5.0f);
    t_d3dx_wf(v3p, 1.0f); t_d3dx_wf(v3p + 4u, 2.0f); t_d3dx_wf(v3p + 8u, 3.0f);
    memset(a, 0, sizeof(a));
    a[0] = vo; a[1] = v3p; a[2] = mtx;
    (void)win_self_call(&c, th_v3tc, a, 3);
    if (!t_d3dx_esp(&c, 3u)) esp_ok = 0;
    if (!t_d3dx_fe(t_d3dx_rf(vo), 6.0f) || !t_d3dx_fe(t_d3dx_rf(vo + 4u), 2.0f) ||
        !t_d3dx_fe(t_d3dx_rf(vo + 8u), 3.0f)) vec_ok = 0;
    memset(a, 0, sizeof(a));
    a[0] = vo; a[1] = v3p; a[2] = mtx;
    (void)win_self_call(&c, th_v3tn, a, 3);
    if (!t_d3dx_esp(&c, 3u)) esp_ok = 0;
    if (!t_d3dx_fe(t_d3dx_rf(vo), 1.0f) || !t_d3dx_fe(t_d3dx_rf(vo + 4u), 2.0f) ||
        !t_d3dx_fe(t_d3dx_rf(vo + 8u), 3.0f)) vec_ok = 0;
    memset(a, 0, sizeof(a));
    a[0] = vo + 0x20u; a[1] = v3p; a[2] = mtx;
    (void)win_self_call(&c, th_v3t, a, 3);
    if (!t_d3dx_esp(&c, 3u)) esp_ok = 0;
    if (!t_d3dx_fe(t_d3dx_rf(vo + 0x20u), 6.0f) || !t_d3dx_fe(t_d3dx_rf(vo + 0x2Cu), 1.0f)) vec_ok = 0;
    t_d3dx_wf(v2a, 3.0f); t_d3dx_wf(v2a + 4u, 4.0f);
    memset(a, 0, sizeof(a));
    a[0] = v2o; a[1] = v2a;
    (void)win_self_call(&c, th_v2norm, a, 2);
    if (!t_d3dx_esp(&c, 2u)) esp_ok = 0;
    if (!t_d3dx_fe(t_d3dx_rf(v2o), 0.6f) || !t_d3dx_fe(t_d3dx_rf(v2o + 4u), 0.8f)) vec_ok = 0;
    memset(a, 0, sizeof(a));
    a[0] = v2a;
    (void)win_self_call(&c, th_v2len, a, 1);
    if (!t_d3dx_esp(&c, 1u)) esp_ok = 0;
    if (c.fpu_top != 7u || !t_d3dx_fe((float)c.fpu_st[c.fpu_top], 5.0f)) { fpu_ok = 0; vec_ok = 0; }
    t_d3dx_wf(v4a, 1.0f); t_d3dx_wf(v4a + 4u, 2.0f); t_d3dx_wf(v4a + 8u, 2.0f); t_d3dx_wf(v4a + 12u, 0.0f);
    memset(a, 0, sizeof(a));
    a[0] = v4o; a[1] = v4a;
    (void)win_self_call(&c, th_v4norm, a, 2);
    if (!t_d3dx_esp(&c, 2u)) esp_ok = 0;
    if (!t_d3dx_fe(t_d3dx_rf(v4o), 1.0f / 3.0f) || !t_d3dx_fe(t_d3dx_rf(v4o + 4u), 2.0f / 3.0f) ||
        !t_d3dx_fe(t_d3dx_rf(v4o + 8u), 2.0f / 3.0f)) vec_ok = 0;
    memset(a, 0, sizeof(a));
    a[0] = v4a;
    (void)win_self_call(&c, th_v4len, a, 1);
    if (!t_d3dx_esp(&c, 1u)) esp_ok = 0;
    if (c.fpu_top != 7u || !t_d3dx_fe((float)c.fpu_st[c.fpu_top], 3.0f)) { fpu_ok = 0; vec_ok = 0; }
    t_d3dx_wf(v4p, 1.0f); t_d3dx_wf(v4p + 4u, 2.0f); t_d3dx_wf(v4p + 8u, 3.0f); t_d3dx_wf(v4p + 12u, 1.0f);
    memset(a, 0, sizeof(a));
    a[0] = v4t; a[1] = v4p; a[2] = mtx;
    (void)win_self_call(&c, th_v4t, a, 3);
    if (!t_d3dx_esp(&c, 3u)) esp_ok = 0;
    if (!t_d3dx_fe(t_d3dx_rf(v4t), 6.0f) || !t_d3dx_fe(t_d3dx_rf(v4t + 4u), 2.0f) ||
        !t_d3dx_fe(t_d3dx_rf(v4t + 8u), 3.0f) || !t_d3dx_fe(t_d3dx_rf(v4t + 12u), 1.0f)) vec_ok = 0;

    int pass = (esp_ok && mat_ok && vec_ok && fpu_ok) ? 1 : 0;
    if (log && log_cap > 0u) {
        snprintf(log, log_cap, "D3DX math self-test %s: esp_ok=%d mat_ok=%d vec_ok=%d fpu_ok=%d",
                 pass ? "PASS" : "FAIL", esp_ok, mat_ok, vec_ok, fpu_ok);
    }
    t_d3dx_guest_end(temp, saved_base, saved_size);
    return pass;
}


int tmnf_win32_d3dx_decl_self_test(char *log, size_t log_cap) {
    if (log && log_cap > 0u) log[0] = '\0';
    uint8_t *saved_base = NULL;
    uint32_t saved_size = 0u;
    uint8_t *temp = t_d3dx_guest_begin(&saved_base, &saved_size);
    if (!temp) {
        if (log && log_cap > 0u) snprintf(log, log_cap, "D3DX decl self-test FAIL: no temp guest memory");
        return 0;
    }
    uint32_t th_decl = tmnf_win32_register_import("d3dx9_30.dll", "D3DXDeclaratorFromFVF");
    uint32_t th_fvf = tmnf_win32_register_import("d3dx9_30.dll", "D3DXFVFFromDeclarator");
    uint32_t th_len = tmnf_win32_register_import("d3dx9_30.dll", "D3DXGetDeclLength");
    uint32_t th_vsize = tmnf_win32_register_import("d3dx9_30.dll", "D3DXGetDeclVertexSize");
    uint32_t th_fvfsize = tmnf_win32_register_import("d3dx9_30.dll", "D3DXGetFVFVertexSize");
    uint32_t th_buf = tmnf_win32_register_import("d3dx9_30.dll", "D3DXCreateBuffer");
    (void)tmnf_d3d9_direct3d_create9(0x20u);
    CpuState c;
    uint32_t a[16];
    int esp_ok = 1, decl_ok = 0, len_ok = 0, vsize_ok = 0, fvf_ok = 0, xyz_ok = 0, buf_ok = 0;
    uint32_t decl = 0x00340000u, decl_b = 0x00340400u, out_fvf = 0x00340200u, pp_buf = 0x00340210u;
    uint32_t decl_len = 0u, decl_size = 0u, rt_fvf = 0u, fvf_size = 0u, b_size = 0u;

    memset(a, 0, sizeof(a));
    a[0] = 0x152u; a[1] = decl;
    uint32_t hr = win_self_call(&c, th_decl, a, 2);
    if (!t_d3dx_esp(&c, 2u)) esp_ok = 0;
    decl_ok = (hr == 0u &&
               gr16(decl + 0u) == 0u && gr16(decl + 2u) == 0u && gr8(decl + 4u) == 2u &&
               gr8(decl + 6u) == 0u && gr8(decl + 7u) == 0u &&
               gr16(decl + 8u) == 0u && gr16(decl + 10u) == 12u && gr8(decl + 12u) == 2u &&
               gr8(decl + 14u) == 3u && gr8(decl + 15u) == 0u &&
               gr16(decl + 16u) == 0u && gr16(decl + 18u) == 24u && gr8(decl + 20u) == 4u &&
               gr8(decl + 22u) == 10u && gr8(decl + 23u) == 0u &&
               gr16(decl + 24u) == 0u && gr16(decl + 26u) == 28u && gr8(decl + 28u) == 1u &&
               gr8(decl + 30u) == 5u && gr8(decl + 31u) == 0u &&
               gr16(decl + 32u) == 0xFFu) ? 1 : 0;
    memset(a, 0, sizeof(a));
    a[0] = decl;
    decl_len = win_self_call(&c, th_len, a, 1);
    if (!t_d3dx_esp(&c, 1u)) esp_ok = 0;
    len_ok = (decl_len == 4u) ? 1 : 0;
    memset(a, 0, sizeof(a));
    a[0] = decl; a[1] = 0u;
    decl_size = win_self_call(&c, th_vsize, a, 2);
    if (!t_d3dx_esp(&c, 2u)) esp_ok = 0;
    vsize_ok = (decl_size == 36u) ? 1 : 0;
    memset(a, 0, sizeof(a));
    gw32(out_fvf, 0u);
    a[0] = decl; a[1] = out_fvf;
    hr = win_self_call(&c, th_fvf, a, 2);
    if (!t_d3dx_esp(&c, 2u)) esp_ok = 0;
    rt_fvf = gr32(out_fvf);
    fvf_ok = (hr == 0u && rt_fvf == 0x152u) ? 1 : 0;
    memset(a, 0, sizeof(a));
    a[0] = 0x152u;
    fvf_size = win_self_call(&c, th_fvfsize, a, 1);
    if (!t_d3dx_esp(&c, 1u)) esp_ok = 0;
    if (fvf_size != 36u) fvf_ok = 0;
    memset(a, 0, sizeof(a));
    a[0] = 0x142u;
    uint32_t fvf_size2 = win_self_call(&c, th_fvfsize, a, 1);
    if (!t_d3dx_esp(&c, 1u)) esp_ok = 0;
    if (fvf_size2 != 24u) fvf_ok = 0;

    /* XYZB1: position + one blend weight (16 bytes, 2 elements). */
    memset(a, 0, sizeof(a));
    a[0] = 0x006u; a[1] = decl_b;
    hr = win_self_call(&c, th_decl, a, 2);
    if (!t_d3dx_esp(&c, 2u)) esp_ok = 0;
    int b_decl = (hr == 0u && gr16(decl_b) == 0u && gr8(decl_b + 4u) == 2u &&
                  gr8(decl_b + 6u) == 0u && gr16(decl_b + 8u) == 0u &&
                  gr16(decl_b + 10u) == 12u && gr8(decl_b + 12u) == 0u &&
                  gr8(decl_b + 14u) == 1u && gr8(decl_b + 15u) == 0u &&
                  gr16(decl_b + 16u) == 0xFFu) ? 1 : 0;
    memset(a, 0, sizeof(a));
    a[0] = decl_b;
    uint32_t b_len = win_self_call(&c, th_len, a, 1);
    if (!t_d3dx_esp(&c, 1u)) esp_ok = 0;
    memset(a, 0, sizeof(a));
    a[0] = decl_b; a[1] = 0u;
    uint32_t b_vsize = win_self_call(&c, th_vsize, a, 2);
    if (!t_d3dx_esp(&c, 2u)) esp_ok = 0;
    memset(a, 0, sizeof(a));
    gw32(out_fvf, 0u);
    a[0] = decl_b; a[1] = out_fvf;
    hr = win_self_call(&c, th_fvf, a, 2);
    if (!t_d3dx_esp(&c, 2u)) esp_ok = 0;
    xyz_ok = (b_decl && b_len == 2u && b_vsize == 16u && hr == 0u && gr32(out_fvf) == 0x006u) ? 1 : 0;
    memset(a, 0, sizeof(a));
    a[0] = 0u; a[1] = decl_b;
    hr = win_self_call(&c, th_decl, a, 2);
    if (!t_d3dx_esp(&c, 2u)) esp_ok = 0;
    if (hr != 0x8876086Cu) xyz_ok = 0;

    /* D3DXCreateBuffer(32): real buffer, pointer and size, zeroed data. */
    memset(a, 0, sizeof(a));
    gw32(pp_buf, 0u);
    a[0] = 32u; a[1] = pp_buf;
    hr = win_self_call(&c, th_buf, a, 2);
    if (!t_d3dx_esp(&c, 2u)) esp_ok = 0;
    uint32_t bobj = gr32(pp_buf), bptr = 0u, bsize = 0u;
    int babi = bobj ? t_d3dx_buffer_abi(bobj, &bptr, &bsize) : 0;
    int bzero = (babi && bptr && gr8(bptr) == 0u) ? 1 : 0;
    if (bptr) { gw8(bptr, 0x5Au); if (gr8(bptr) == 0x5Au) b_size = 1u; }
    buf_ok = (hr == 0u && bobj != 0u && babi && bzero && bsize == 32u && b_size == 1u) ? 1 : 0;

    int pass = (esp_ok && decl_ok && len_ok && vsize_ok && fvf_ok && xyz_ok && buf_ok) ? 1 : 0;
    if (log && log_cap > 0u) {
        snprintf(log, log_cap,
                 "D3DX decl self-test %s: decl_ok=%d len_ok=%d vsize_ok=%d fvf_ok=%d xyzB1=%d "
                 "buf_ok=%d esp_ok=%d size=%u len=%u fvf=0x%08X",
                 pass ? "PASS" : "FAIL", decl_ok, len_ok, vsize_ok, fvf_ok, xyz_ok,
                 buf_ok, esp_ok, decl_size, decl_len, rt_fvf);
    }
    t_d3dx_guest_end(temp, saved_base, saved_size);
    return pass;
}

int tmnf_win32_d3dx_resource_self_test(char *log, size_t log_cap) {
    if (log && log_cap > 0u) log[0] = '\0';
    uint8_t *saved_base = NULL;
    uint32_t saved_size = 0u;
    uint8_t *temp = t_d3dx_guest_begin(&saved_base, &saved_size);
    if (!temp) {
        if (log && log_cap > 0u) snprintf(log, log_cap, "D3DX resource self-test FAIL: no temp guest memory");
        return 0;
    }
    (void)tmnf_d3d9_direct3d_create9(0x20u);
    uint32_t th_tex = tmnf_win32_register_import("d3dx9_30.dll", "D3DXCreateTexture");
    uint32_t th_cube = tmnf_win32_register_import("d3dx9_30.dll", "D3DXCreateCubeTexture");
    uint32_t th_vol = tmnf_win32_register_import("d3dx9_30.dll", "D3DXCreateVolumeTexture");
    uint32_t th_meshfvf = tmnf_win32_register_import("d3dx9_30.dll", "D3DXCreateMeshFVF");
    uint32_t th_mesh = tmnf_win32_register_import("d3dx9_30.dll", "D3DXCreateMesh");
    uint32_t th_pool = tmnf_win32_register_import("d3dx9_30.dll", "D3DXCreateEffectPool");
    uint32_t th_decl = tmnf_win32_register_import("d3dx9_30.dll", "D3DXDeclaratorFromFVF");
    CpuState c;
    uint32_t a[16];
    int esp_ok = 1, tex_ok = 0, cube_ok = 0, vol_ok = 0, pool_ok = 0, mesh_ok = 0, mesh_decl_ok = 0;
    uint32_t device = 0x000A1440u;
    uint32_t pp = 0x00350100u, pp_pool = 0x00350110u;
    uint32_t pp_mesh = 0x00350120u, pp_mesh2 = 0x00350124u, decl_ptr = 0x00350200u;

    memset(a, 0, sizeof(a));
    gw32(pp, 0u);
    a[0] = device; a[1] = 8u; a[2] = 8u; a[3] = 1u; a[4] = 0u; a[5] = 21u; a[6] = 0u; a[7] = pp;
    uint32_t hr = win_self_call(&c, th_tex, a, 8);
    if (!t_d3dx_esp(&c, 8u)) esp_ok = 0;
    tex_ok = (hr == 0u && gr32(pp) != 0u) ? 1 : 0;
    memset(a, 0, sizeof(a));
    gw32(pp, 0xDEADBEEFu);
    a[0] = device; a[1] = 64u; a[2] = 1u; a[3] = 0u; a[4] = 21u; a[5] = 0u; a[6] = pp;
    hr = win_self_call(&c, th_cube, a, 7);
    if (!t_d3dx_esp(&c, 7u)) esp_ok = 0;
    cube_ok = (hr == 0u && gr32(pp) != 0u) ? 1 : 0;
    memset(a, 0, sizeof(a));
    gw32(pp, 0xDEADBEEFu);
    a[0] = device; a[1] = 4u; a[2] = 4u; a[3] = 4u; a[4] = 1u; a[5] = 0u;
    a[6] = 21u; a[7] = 0u; a[8] = pp;
    hr = win_self_call(&c, th_vol, a, 9);
    if (!t_d3dx_esp(&c, 9u)) esp_ok = 0;
    vol_ok = (hr == 0x80004001u && gr32(pp) == 0u) ? 1 : 0;
    memset(a, 0, sizeof(a));
    gw32(pp_pool, 0u);
    a[0] = pp_pool;
    hr = win_self_call(&c, th_pool, a, 1);
    if (!t_d3dx_esp(&c, 1u)) esp_ok = 0;
    uint32_t pool = gr32(pp_pool);
    pool_ok = (hr == 0u && pool != 0u && gr32(pool) != 0u && gr32(gr32(pool)) != 0u) ? 1 : 0;

    /* Mesh methods are guest x86 thiscall stubs; run them on the interpreter. */
    CpuState *tc = (CpuState *)(g_tmnf_guest_base + CPU_STATE_ADDR);
    memset(tc, 0, sizeof(*tc));
    tc->eflags = 0x00000202u;
    tc->fs_base = TEB_DEFAULT_ADDR;
    tc->fpu_cw = 0x037Fu;
    tc->fpu_tw = 0xFFFFu;
    tc->mxcsr = 0x1F80u;
    tc->mem_limit = g_tmnf_guest_size;
    tc->gpr[REG_ESP] = 0x00800000u;
    x86_set_recomp(0);

    memset(a, 0, sizeof(a));
    gw32(pp_mesh, 0u);
    a[0] = 1u; a[1] = 3u; a[2] = 0u; a[3] = 0x142u; a[4] = device; a[5] = pp_mesh;
    hr = win_self_call(&c, th_meshfvf, a, 6);
    if (!t_d3dx_esp(&c, 6u)) esp_ok = 0;
    uint32_t mesh = gr32(pp_mesh);
    int m_ok = 0;
    if (hr == 0u && mesh != 0u) {
        uint32_t m_face = t_d3dx_mesh_call(mesh, 4u, NULL, 0);
        uint32_t m_vert = t_d3dx_mesh_call(mesh, 5u, NULL, 0);
        uint32_t m_fvf = t_d3dx_mesh_call(mesh, 6u, NULL, 0);
        uint32_t m_bpv = t_d3dx_mesh_call(mesh, 8u, NULL, 0);
        uint32_t m_opt = t_d3dx_mesh_call(mesh, 9u, NULL, 0);
        uint32_t outv = 0x00350300u;
        uint32_t marg[2];
        marg[0] = outv;
        uint32_t dev_hr = t_d3dx_mesh_call(mesh, 10u, marg, 1);
        uint32_t got_dev = gr32(outv);
        marg[0] = 0u; marg[1] = outv;
        gw32(outv, 0u);
        uint32_t lockv_hr = t_d3dx_mesh_call(mesh, 15u, marg, 2);
        uint32_t vdata_ok = gr32(outv) != 0u ? 1u : 0u;
        gw32(outv, 0u);
        uint32_t locki_hr = t_d3dx_mesh_call(mesh, 17u, marg, 2);
        uint32_t idata_ok = gr32(outv) != 0u ? 1u : 0u;
        marg[0] = outv; gw32(outv, 0u);
        uint32_t vb_hr = t_d3dx_mesh_call(mesh, 13u, marg, 1);
        uint32_t vb_ok = gr32(outv) != 0u ? 1u : 0u;
        uint32_t decl_out = 0x00350400u;
        marg[0] = decl_out;
        uint32_t getd_hr = t_d3dx_mesh_call(mesh, 7u, marg, 1);
        uint32_t rel = t_d3dx_mesh_call(mesh, 2u, NULL, 0);
        uint32_t decl_ok = (getd_hr == 0u && gr16(decl_out) == 0u && gr8(decl_out + 4u) == 2u &&
                            gr8(decl_out + 6u) == 0u && gr8(decl_out + 14u) == 10u &&
                            gr8(decl_out + 22u) == 5u && gr16(decl_out + 24u) == 0xFFu) ? 1u : 0u;
        m_ok = (m_face == 1u && m_vert == 3u && m_fvf == 0x142u && m_bpv == 24u && m_opt == 0u &&
                dev_hr == 0u && got_dev == device && lockv_hr == 0u && vdata_ok &&
                locki_hr == 0u && idata_ok && vb_hr == 0u && vb_ok && decl_ok && rel == 0u) ? 1 : 0;
    }
    mesh_ok = m_ok;

    /* D3DXCreateMesh with a declaration pointer (FVF 0x142 -> 24-byte decl). */
    memset(a, 0, sizeof(a));
    a[0] = 0x142u; a[1] = decl_ptr;
    hr = win_self_call(&c, th_decl, a, 2);
    if (!t_d3dx_esp(&c, 2u)) esp_ok = 0;
    if (hr == 0u) {
        memset(a, 0, sizeof(a));
        gw32(pp_mesh2, 0u);
        a[0] = 1u; a[1] = 3u; a[2] = 0u; a[3] = decl_ptr; a[4] = device; a[5] = pp_mesh2;
        hr = win_self_call(&c, th_mesh, a, 6);
        if (!t_d3dx_esp(&c, 6u)) esp_ok = 0;
        uint32_t mesh2 = gr32(pp_mesh2);
        if (hr == 0u && mesh2 != 0u) {
            uint32_t bpv2 = t_d3dx_mesh_call(mesh2, 8u, NULL, 0);
            uint32_t fvf2 = t_d3dx_mesh_call(mesh2, 6u, NULL, 0);
            uint32_t rel2 = t_d3dx_mesh_call(mesh2, 2u, NULL, 0);
            mesh_decl_ok = (bpv2 == 24u && fvf2 == 0u && rel2 == 0u) ? 1 : 0;
        }
    }

    int pass = (esp_ok && tex_ok && cube_ok && vol_ok && pool_ok && mesh_ok && mesh_decl_ok) ? 1 : 0;
    x86_set_recomp(1);
    if (log && log_cap > 0u) {
        snprintf(log, log_cap,
                 "D3DX resource self-test %s: tex_ok=%d cube_ok=%d vol_ok=%d pool_ok=%d "
                 "mesh_ok=%d mesh_decl_ok=%d esp_ok=%d",
                 pass ? "PASS" : "FAIL", tex_ok, cube_ok, vol_ok, pool_ok, mesh_ok, mesh_decl_ok, esp_ok);
    }
    (void)tmnf_d3d9_direct3d_create9(0x20u);
    t_d3dx_guest_end(temp, saved_base, saved_size);
    return pass;
}


int tmnf_win32_d3dx_ps11_self_test(char *log, size_t log_cap) {
    if (log && log_cap > 0u) log[0] = '\0';
    uint8_t *saved_base = NULL;
    uint32_t saved_size = 0u;
    uint8_t *temp = t_d3dx_guest_begin(&saved_base, &saved_size);
    if (!temp) {
        if (log && log_cap > 0u) snprintf(log, log_cap, "D3DX ps11 self-test FAIL: no temp guest memory");
        return 0;
    }
    (void)tmnf_d3d9_direct3d_create9(0x20u);
    uint32_t th_compile = tmnf_win32_register_import("d3dx9_30.dll", "D3DXCompileShader");
    uint32_t th_asm = tmnf_win32_register_import("d3dx9_30.dll", "D3DXAssembleShader");
    static const char shader1[] =
        "ps.1.1\n"
        "// v0.rgb\t= L.N\n"
        "// v0.a\t\t= 1\n"
        "// Decl(t0,\tDepth)\n"
        "// Decl(t1,\tShadowSmooth)\n"
        "// def\tc0,\t1-Li,1-Li,1-Li, -0.10f\n"
        "tex t0\n"
        "tex t1\n"
        "add_x4_sat\tr0,\tv0,\tc0.a\t\t\n"
        "add\t\tr0,\tt0,\t1-r0\t\t\n"
        "add\t\tr0,\tr0,\tt1\t\t\t\n"
        "add\t\tr0.rgb,\tr0,\t\tc0\t\n"
        "+mov\t\tr0.a,\tt1\t\t\t\n";
    static const char shader2[] =
        "ps.1.1\n"
        "// v0.rgb\t= L.N\n"
        "// v0.a\t\t= 1\n"
        "// Decl(t0,\tDepth1)\n"
        "// Decl(t1,\tShadowSmooth)\n"
        "// Decl(t2,\tDepth2)\n"
        "// Decl(t3,\tDepth3)\n"
        "// def\tc0,\t1-Li,1-Li,1-Li,\t-0.10f\n"
        "// def c1, 0.5,0.5,0.5,\t0.3333f\n"
        "// def c2, 0,0,0,\t\t\t0.3333f\n"
        "// def c3, 0,0,0,\t\t\t0.3333f\n"
        "tex t0\n"
        "tex t1\n"
        "tex t2\n"
        "tex t3\n"
        "mul\t\t\tr1, t0_bx2, c1.a\t\t\n"
        "mad\t\t\tr1, t2_bx2,\tc2.a,\tr1\t\n"
        "mad_d2\t\t\tr1, t3_bx2,\tc3.a,\tr1\t\n"
        "add_sat\t\tr1,\tr1,\t\tc1\t\t\t\n"
        "add_x4_sat\tr0,\tv0,\t\tc0.a\t\t\n"
        "add\t\t\tr0,\tr1,\t\t1-r0\t\t\n"
        "add\t\t\tr0,\tr0,\t\tt1\t\t\t\n"
        "add\t\t\tr0.rgb,\tr0,\t\tc0\t\t\t\n"
        "+mov\t\tr0.a,\tt1\t\t\t\t\t\n";
    uint32_t src1 = 0x00360000u, src2 = 0x00361000u, prof = 0x00362000u;
    uint32_t pp_sh = 0x00363000u, pp_err = 0x00363004u;
    t_d3dx_puts(src1, shader1);
    t_d3dx_puts(src2, shader2);
    t_d3dx_puts(prof, "ps_1_1");
    CpuState c;
    uint32_t a[16];
    int esp_ok = 1;
    int one_ok = 0, two_ok = 0, asm_ok = 0;
    uint32_t first_tok = 0u, data_size = 0u;

    for (int which = 0; which < 2; which++) {
        memset(a, 0, sizeof(a));
        gw32(pp_sh, 0xDEADBEEFu); gw32(pp_err, 0xDEADBEEFu);
        a[0] = which == 0 ? src1 : src2;
        a[1] = (uint32_t)strlen(which == 0 ? shader1 : shader2);
        a[5] = prof;
        a[7] = pp_sh; a[8] = pp_err;
        uint32_t hr = win_self_call(&c, th_compile, a, 10);
        if (!t_d3dx_esp(&c, 10u)) esp_ok = 0;
        uint32_t obj = gr32(pp_sh), err = gr32(pp_err);
        uint32_t data_ptr = 0u;
        if (hr == 0u && obj != 0u && err == 0u &&
            t_d3dx_buffer_abi(obj, &data_ptr, &data_size) && data_ptr != 0u) {
            first_tok = gr32(data_ptr);
            uint32_t last = gr32(data_ptr + data_size - 4u);
            int tex_ops = 0;
            uint32_t ntok = data_size / 4u;
            for (uint32_t i = 1u; i + 1u < ntok; i++) {
                if ((gr32(data_ptr + i * 4u) & 0xFFFFu) == 66u) tex_ops++;
            }
            int good = (first_tok == 0xFFFF0101u && last == 0x0000FFFFu &&
                        (which == 0 ? tex_ops >= 2 : tex_ops >= 4)) ? 1 : 0;
            if (which == 0) one_ok = good; else two_ok = good;
        }
    }
    /* D3DXAssembleShader shares the assembler: also accept shader 1 there. */
    memset(a, 0, sizeof(a));
    gw32(pp_sh, 0xDEADBEEFu); gw32(pp_err, 0xDEADBEEFu);
    a[0] = src1; a[1] = (uint32_t)strlen(shader1); a[5] = pp_sh; a[6] = pp_err;
    uint32_t hr = win_self_call(&c, th_asm, a, 7);
    if (!t_d3dx_esp(&c, 7u)) esp_ok = 0;
    uint32_t obj = gr32(pp_sh), err = gr32(pp_err);
    uint32_t data_ptr = 0u, sz = 0u;
    if (hr == 0u && obj != 0u && err == 0u && t_d3dx_buffer_abi(obj, &data_ptr, &sz) &&
        gr32(data_ptr) == 0xFFFF0101u) asm_ok = 1;
    int pass = (one_ok && two_ok && asm_ok && esp_ok) ? 1 : 0;
    if (log && log_cap > 0u) {
        snprintf(log, log_cap,
                 "D3DX ps11 self-test %s: one_ok=%d two_ok=%d asm_ok=%d esp_ok=%d version=0x%08X bytes=%u",
                 pass ? "PASS" : "FAIL", one_ok, two_ok, asm_ok, esp_ok, first_tok, data_size);
    }
    t_d3dx_guest_end(temp, saved_base, saved_size);
    return pass;
}

int tmnf_win32_d3dx_hlsl_self_test(char *log, size_t log_cap) {
    if (log && log_cap > 0u) log[0] = '\0';
    uint8_t *saved_base = NULL;
    uint32_t saved_size = 0u;
    uint8_t *temp = t_d3dx_guest_begin(&saved_base, &saved_size);
    if (!temp) {
        if (log && log_cap > 0u) snprintf(log, log_cap, "D3DX hlsl self-test FAIL: no temp guest memory");
        return 0;
    }
    (void)tmnf_d3d9_direct3d_create9(0x20u);
    static char wlog[32768];
    wlog[0] = '\0';
    tmnf_win32_set_log(wlog, sizeof(wlog));
    uint32_t th_compile = tmnf_win32_register_import("d3dx9_30.dll", "D3DXCompileShader");
    static const char hlsl_ok_src[] =
        "#define BRIGHT 0.5\n"
        "struct PS_INPUT {\n"
        "    float2 uv : TEXCOORD0;\n"
        "    float4 color : COLOR0;\n"
        "};\n"
        "sampler2D Texture0 : register(s0);\n"
        "float4 main(PS_INPUT In) : COLOR0\n"
        "{\n"
        "    float4 t = tex2D(Texture0, In.uv);\n"
        "    float3 n = normalize(float3(1.0, 2.0, 2.0));\n"
        "    float d = dot(n, n);\n"
        "    return saturate(t * In.color * BRIGHT) + d * 0.0;\n"
        "}\n";
    static const char hlsl_bad_src[] =
        "float4 main(float2 uv : TEXCOORD0) : COLOR0\n"
        "{\n"
        "    return tex2D(NoSuchSampler, uv);\n"
        "}\n";
    uint32_t src_ok = 0x00370000u, src_bad = 0x00371000u;
    uint32_t fn_main = 0x00372000u, prof = 0x00372020u;
    uint32_t pp_sh = 0x00373000u, pp_err = 0x00373004u;
    t_d3dx_puts(src_ok, hlsl_ok_src);
    t_d3dx_puts(src_bad, hlsl_bad_src);
    t_d3dx_puts(fn_main, "main");
    t_d3dx_puts(prof, "ps_2_0");
    CpuState c;
    uint32_t a[16];
    int esp_ok = 1, hlsl_ok = 0, err_ok = 0, log_ok = 0;
    uint32_t bad_hr = 0u, bad_null = 0u, first_tok = 0u, data_size = 0u;

    memset(a, 0, sizeof(a));
    gw32(pp_sh, 0xDEADBEEFu); gw32(pp_err, 0xDEADBEEFu);
    a[0] = src_ok; a[1] = (uint32_t)strlen(hlsl_ok_src); a[4] = fn_main; a[5] = prof;
    a[7] = pp_sh; a[8] = pp_err;
    uint32_t hr = win_self_call(&c, th_compile, a, 10);
    if (!t_d3dx_esp(&c, 10u)) esp_ok = 0;
    uint32_t sh_obj = gr32(pp_sh), err_obj = gr32(pp_err);
    uint32_t data_ptr = 0u;
    if (hr == 0u && sh_obj != 0u && err_obj == 0u &&
        t_d3dx_buffer_abi(sh_obj, &data_ptr, &data_size) && data_ptr != 0u) {
        first_tok = gr32(data_ptr);
        uint32_t last = gr32(data_ptr + data_size - 4u);
        uint32_t ntok = data_size / 4u;
        int seen_tex = 0, seen_dp3 = 0, seen_mul = 0, seen_dcl2d = 0, seen_def = 0;
        int seen_ctab = 0;
        for (uint32_t i = 1u; i + 1u < ntok; i++) {
            uint32_t tok = gr32(data_ptr + i * 4u);
            uint32_t op = tok & 0xFFFFu;
            if (op == 0xFFFEu) {
                uint32_t skip = (tok >> 16) & 0x7FFFu;
                if (skip >= 1u && i + 1u < ntok && gr32(data_ptr + (i + 1u) * 4u) == 0x42415443u)
                    seen_ctab = 1;
                i += skip;
                continue;
            }
            if (op == 66u) seen_tex = 1;
            if (op == 8u) seen_dp3 = 1;
            if (op == 5u) seen_mul = 1;
            if (op == 81u) seen_def = 1;
            if (op == 31u && i + 1u < ntok) {
                uint32_t decl = gr32(data_ptr + (i + 1u) * 4u);
                if (((decl >> 27) & 0x1Fu) == 2u) seen_dcl2d = 1;
            }
        }
        hlsl_ok = (first_tok == 0xFFFF0200u && last == 0x0000FFFFu && data_size > 0u &&
                   seen_tex && seen_dp3 && seen_mul && seen_dcl2d && seen_def && seen_ctab) ? 1 : 0;
    }
    memset(a, 0, sizeof(a));
    gw32(pp_sh, 0xDEADBEEFu); gw32(pp_err, 0xDEADBEEFu);
    a[0] = src_bad; a[1] = (uint32_t)strlen(hlsl_bad_src); a[4] = fn_main; a[5] = prof;
    a[7] = pp_sh; a[8] = pp_err;
    bad_hr = win_self_call(&c, th_compile, a, 10);
    if (!t_d3dx_esp(&c, 10u)) esp_ok = 0;
    bad_null = (gr32(pp_sh) == 0u) ? 1u : 0u;
    {
        uint32_t ep = 0u, es = 0u;
        int eabi = gr32(pp_err) ? t_d3dx_buffer_abi(gr32(pp_err), &ep, &es) : 0;
        err_ok = (bad_hr == 0x8876086Cu && bad_null && gr32(pp_err) != 0u && eabi) ? 1 : 0;
    }
    log_ok = (strstr(wlog, "D3DXCompileShader source") != NULL &&
              strstr(wlog, "tex2D") != NULL &&
              strstr(wlog, "-> S_OK bytes=") != NULL &&
              strstr(wlog, "version=0xFFFF0200") != NULL) ? 1 : 0;
    int pass = (esp_ok && hlsl_ok && err_ok && log_ok) ? 1 : 0;
    if (log && log_cap > 0u) {
        snprintf(log, log_cap,
                 "D3DX hlsl self-test %s: hlsl_ok=%d err_ok=%d esp_ok=%d log_ok=%d "
                 "bad_hr=0x%08X bad_null=%u bytes=%u version=0x%08X",
                 pass ? "PASS" : "FAIL", hlsl_ok, err_ok, esp_ok, log_ok,
                 bad_hr, bad_null, data_size, first_tok);
    }
    tmnf_win32_set_log(NULL, 0);
    t_d3dx_guest_end(temp, saved_base, saved_size);
    return pass;
}



/* 0.16.2: the game's five real HLSL ps_2_0 pixel shaders. Each one must
 * compile through D3DXCompileShader to ps_2_0 bytecode (0xFFFF0200 ... END)
 * and translate through TMNFShader.c to Metal. */
int tmnf_win32_d3dx_hlsl_real_self_test(char *log, size_t log_cap) {
    if (log && log_cap > 0u) log[0] = '\0';
    uint8_t *saved_base = NULL;
    uint32_t saved_size = 0u;
    uint8_t *temp = t_d3dx_guest_begin(&saved_base, &saved_size);
    if (!temp) {
        if (log && log_cap > 0u) snprintf(log, log_cap, "D3DX hlsl real self-test FAIL: no temp guest memory");
        return 0;
    }
    (void)tmnf_d3d9_direct3d_create9(0x20u);
    static char wlog[65536];
    wlog[0] = '\0';
    tmnf_win32_set_log(wlog, sizeof(wlog));
    uint32_t th_compile = tmnf_win32_register_import("d3dx9_30.dll", "D3DXCompileShader");
    uint32_t th_samplers = tmnf_win32_register_import("d3dx9_30.dll", "D3DXGetShaderSamplers");
    uint32_t th_outputsem = tmnf_win32_register_import("d3dx9_30.dll", "D3DXGetShaderOutputSemantics");
    uint32_t th_comment = tmnf_win32_register_import("d3dx9_30.dll", "D3DXFindShaderComment");
    static const char shader1[] =
        "struct PS_INPUT {\n"
        "\tfloat4 Color0\t\t\t: COLOR0;\n"
        "\tfloat4 TcShadowBuffer\t: TEXCOORD0;\n"
        "\tfloat1 TcShadowIntens\t: TEXCOORD1;\n"
        "};\n"
        "struct PS_OUTPUT {float4 Color\t: COLOR0;};\n"
        "ps_2_0 PS_OUTPUT psMain(const PS_INPUT v,\n"
        "\tuniform sampler2D\tMapShadowBuffer,\n"
        "\tuniform sampler2D\tMapGrayShade,\n"
        "\tuniform float4\t\tOneMinusLightIntens : register(c0)=float4(0,0,0,1))\n"
        "{\n"
        "\tPS_OUTPUT Output = (PS_OUTPUT)0;\n"
        "\tbool\tInLight = tex2Dproj(MapShadowBuffer, v.TcShadowBuffer).x>v.TcShadowBuffer.z;\n"
        "\tif (InLight) {\n"
        "\t\tOutput.Color = float4(1,1,1,1);\n"
        "\t}\n"
        "\telse {\n"
        "\t\tfloat\tFactor = 1-saturate(8*(v.Color0.r+OneMinusLightIntens.a));\n"
        "\t\tOutput.Color  = Factor+OneMinusLightIntens;\n"
        "\t\tOutput.Color += tex2D(MapGrayShade, v.TcShadowIntens.xx);\n"
        "\t}\n"
        "\treturn Output;\n"
        "}\n";
    static const char shader2[] =
        "#include <Common.PHlsl.txt>\n"
        "struct PS_INPUT {\n"
        "\tfloat4 Color0\t\t\t: COLOR0;\n"
        "\tfloat4 TcShadowBuffer\t: TEXCOORD0;\n"
        "\tfloat1 TcShadowIntens\t: TEXCOORD1;\n"
        "};\n"
        "struct PS_OUTPUT {float4 Color\t: COLOR0;};\n"
        "sampler2D\tMapShadowBuffer;\n"
        "sampler2D\tMapGrayShade;\n"
        "const fpart4\tOneMinusLightIntens : register(c0)=float4(0,0,0,1);\n"
        "const fpart\tDistMaxSoft : register(c1)=0.3f;\n"
        "ps_2_0 PS_OUTPUT psMain(const PS_INPUT v)\n"
        "{\n"
        "\tPS_OUTPUT Output = (PS_OUTPUT)0;\n"
        "\tfloat4 DepthMask = tex2Dproj(MapShadowBuffer, v.TcShadowBuffer);\n"
        "\tbool\tInLight = DepthMask.x>v.TcShadowBuffer.z;\n"
        "\tif (InLight) {\n"
        "\t\tOutput.Color = float4(1,1,1,1);\n"
        "\t}\n"
        "\telse {\n"
        "\t\tfpart\tFactor = 1-saturate(8*(v.Color0.r+OneMinusLightIntens.a));\n"
        "\t\tOutput.Color  = Factor+OneMinusLightIntens;\n"
        "\t\tOutput.Color += tex2D(MapGrayShade, v.TcShadowIntens.xx);\n"
        "\t\tfpart\tDelta = max(0.0001,v.TcShadowBuffer.z-DepthMask.x);\n"
        "\t\tfpart\tMask = saturate(0.5 + (DepthMask.y-0.5)*max(1,DistMaxSoft/Delta));\n"
        "\t\tOutput.Color = Output.Color + Mask*(1-Output.Color);\n"
        "\t}\n"
        "\treturn Output;\n"
        "}\n";
    static const char shader3[] =
        "struct PS_INPUT {\n"
        "\tfloat4 Color0\t\t\t: COLOR0;\n"
        "\tfloat4 TcShadowBuffer\t: TEXCOORD0;\n"
        "\tfloat1 TcShadowIntens\t: TEXCOORD1;\n"
        "\tfloat2 TcAlpha\t\t\t: TEXCOORD2;\n"
        "};\n"
        "struct PS_OUTPUT {float4 Color\t: COLOR0;};\n"
        "sampler2D\tMapShadowBuffer;\n"
        "sampler2D\tMapGrayShade;\n"
        "sampler2D\tMapAlpha;\n"
        "ps_2_0 PS_OUTPUT psMain(const PS_INPUT v,\n"
        "\tuniform float4\t\tOneMinusLightIntens : register(c0)=float4(0,0,0,1))\n"
        "{\n"
        "\tPS_OUTPUT Output = (PS_OUTPUT)0;\n"
        "\tfloat\tAlpha = tex2D(MapAlpha, v.TcAlpha).a;\n"
        "\tclip(Alpha-0.5f);\n"
        "\tfloat4\tDepthMask = tex2Dproj(MapShadowBuffer, v.TcShadowBuffer);\n"
        "\tbool\t\tInLight = DepthMask.x>v.TcShadowBuffer.z;\n"
        "\tif (InLight) {\n"
        "\t\tOutput.Color = float4(1,1,1,1);\n"
        "\t}\n"
        "\telse {\n"
        "\t\tfloat\tFactor = 1-saturate(8*(v.Color0.r+OneMinusLightIntens.a));\n"
        "\t\tOutput.Color  = Factor+OneMinusLightIntens;\n"
        "\t\tOutput.Color += tex2D(MapGrayShade, v.TcShadowIntens.xx);\n"
        "\t}\n"
        "\treturn Output;\n"
        "}\n";
    static const char shader4[] =
        "#include <Common.PHlsl.txt>\n"
        "struct PS_INPUT {\n"
        "\tfloat4 Color0\t\t\t: COLOR0;\n"
        "\tfloat4 TcShadowBuffer\t: TEXCOORD0;\n"
        "\tfloat1 TcShadowIntens\t: TEXCOORD1;\n"
        "\tfloat2 TcAlpha\t\t\t: TEXCOORD2;\n"
        "};\n"
        "struct PS_OUTPUT {float4 Color\t: COLOR0;};\n"
        "sampler2D\tMapShadowBuffer;\n"
        "sampler2D\tMapGrayShade;\n"
        "sampler2D\tMapAlpha;\n"
        "const fpart4\tOneMinusLightIntens : register(c0)=float4(0,0,0,1);\n"
        "const fpart\tDistMaxSoft : register(c1)=0.3f;\n"
        "ps_2_0 PS_OUTPUT psMain(const PS_INPUT v)\n"
        "{\n"
        "\tPS_OUTPUT Output = (PS_OUTPUT)0;\n"
        "\tfloat\tAlpha = tex2D(MapAlpha, v.TcAlpha).a;\n"
        "\tclip(Alpha-0.5f);\n"
        "\tfloat4 DepthMask = tex2Dproj(MapShadowBuffer, v.TcShadowBuffer);\n"
        "\tbool\tInLight = DepthMask.x>v.TcShadowBuffer.z;\n"
        "\tif (InLight) {\n"
        "\t\tOutput.Color = float4(1,1,1,1);\n"
        "\t}\n"
        "\telse {\n"
        "\t\tfpart\tFactor = 1-saturate(8*(v.Color0.r+OneMinusLightIntens.a));\n"
        "\t\tOutput.Color  = Factor+OneMinusLightIntens;\n"
        "\t\tOutput.Color += tex2D(MapGrayShade, v.TcShadowIntens.xx);\n"
        "\t\tfpart\tDelta = max(0.0001,v.TcShadowBuffer.z-DepthMask.x);\n"
        "\t\tfpart\tMask = saturate(0.5 + (DepthMask.y-0.5)*max(1,DistMaxSoft/Delta));\n"
        "\t\tOutput.Color = Output.Color + Mask*(1-Output.Color);\n"
        "\t}\n"
        "\treturn Output;\n"
        "}\n";
    static const char shader5[] =
        "struct PS_INPUT {\n"
        "\tfloat4 Color0\t\t\t: COLOR0;\n"
        "\tfloat4 TcShadowBuffer\t: TEXCOORD0;\n"
        "\tfloat1 TcShadowIntens\t: TEXCOORD1;\n"
        "};\n"
        "struct PS_OUTPUT {float4 Color\t: COLOR0;};\n"
        "const sampler2D MapShadowBuffer;\n"
        "const sampler2D MapGrayShade;\n"
        "const float4 OneMinusLightIntens : register(c0)=float4(0,0,0,1);\n"
        "const float4 GbxShadowSoftCorners[4] : register(c1)={float4(0,0,0,0),float4(0,0,0,0),float4(0,0,0,0),float4(0,0,0,0)};\n"
        "PS_OUTPUT Main(const PS_INPUT v)\n"
        "{\n"
        "\tPS_OUTPUT Output = (PS_OUTPUT)0;\n"
        "#ifdef DShadow_NeedCmp\n"
        "\tfloat ReceiverToOccluder = tex2Dproj(MapShadowBuffer, v.TcShadowBuffer).x-v.TcShadowBuffer.z;\n"
        "\tbool InLight = ReceiverToOccluder>0;\n"
        "#else\n"
        "\tbool InLight = tex2Dproj(MapShadowBuffer, v.TcShadowBuffer).x;\n"
        "#endif\n"
        "\tif (InLight) {\n"
        "\t\tOutput.Color = 1;\n"
        "\t}\n"
        "\telse {\n"
        "\t\t// Here ReceiverToOccluder<0\n"
        "\t\tOutput.Color = 0;\n"
        "\t\t// SoftSize scale by ReceiverToOccluder does not work well (the dist. is always the min. Z, others Z are lost...)\n"
        "\t\t// float MaxTcDelta = v.TcShadowBuffer.w*-ReceiverToOccluder;\n"
        "\t\tfloat MaxTcDelta = v.TcShadowBuffer.w;\n"
        "\t\tfloat4 TcCorners[4] = GbxShadowSoftCorners;\n"
        "\t\tfloat4 TcDeltaLens = 0.5*MaxTcDelta;\n"
        "\t\tfloat4 StepDelta = 0.5*MaxTcDelta;\n"
        "\t\tfloat4 InLights;\n"
        "\t\tconst int cDico = 3;\n"
        "\t\tfor (int i=0; i<cDico; i++) {\n"
        "\t\t\t// Faster if TcCorners & TcDeltaLens are in != RegisterSets\n"
        "\t\t\t// /ex:\n"
        "\t\t\t// TcCorners=const uniform => in cXX\n"
        "\t\t\t// TcDeltaLens depend. of ReceiverToOccluder => in rXX\n"
        "\t\t\t// => the following can use \"mad\"\n"
        "\t\t\tfloat4 TcSamples[4] = {\n"
        "\t\t\t\tv.TcShadowBuffer+TcCorners[0]*TcDeltaLens.x,\n"
        "\t\t\t\tv.TcShadowBuffer+TcCorners[1]*TcDeltaLens.y,\n"
        "\t\t\t\tv.TcShadowBuffer+TcCorners[2]*TcDeltaLens.z,\n"
        "\t\t\t\tv.TcShadowBuffer+TcCorners[3]*TcDeltaLens.w,\n"
        "\t\t\t};\n"
        "#ifdef DShadow_NeedCmp\n"
        "\t\t\tInLights.x = tex2Dproj(MapShadowBuffer, TcSamples[0]).x>v.TcShadowBuffer.z;\n"
        "\t\t\tInLights.y = tex2Dproj(MapShadowBuffer, TcSamples[1]).x>v.TcShadowBuffer.z;\n"
        "\t\t\tInLights.z = tex2Dproj(MapShadowBuffer, TcSamples[2]).x>v.TcShadowBuffer.z;\n"
        "\t\t\tInLights.w = tex2Dproj(MapShadowBuffer, TcSamples[3]).x>v.TcShadowBuffer.z;\n"
        "#else\n"
        "\t\t\tInLights.x = tex2Dproj(MapShadowBuffer, TcSamples[0]).x;\n"
        "\t\t\tInLights.y = tex2Dproj(MapShadowBuffer, TcSamples[1]).x;\n"
        "\t\t\tInLights.z = tex2Dproj(MapShadowBuffer, TcSamples[2]).x;\n"
        "\t\t\tInLights.w = tex2Dproj(MapShadowBuffer, TcSamples[3]).x;\n"
        "#endif\n"
        "\t\t\tStepDelta *= 0.5;\n"
        "\t\t\tTcDeltaLens += InLights ? -StepDelta : +StepDelta;\n"
        "\t\t}\n"
        "\t\tfloat4 DistToEdges = TcDeltaLens;\n"
        "\t\tfloat DistToEdge = min(DistToEdges.x, min(DistToEdges.y, min(DistToEdges.z, DistToEdges.w)));\n"
        "\t\t// float DistToEdge = DistToEdges.w;\n"
        "\t\tfloat DistToEdge01 = saturate(1-(DistToEdge)/(MaxTcDelta-StepDelta).x);\n"
        "\t\tfloat Factor = 1-saturate(8*(v.Color0.x+OneMinusLightIntens.a));\n"
        "\t\tfloat4 MinShadow = (Factor+OneMinusLightIntens);\n"
        "\t\tMinShadow += tex2D(MapGrayShade, v.TcShadowIntens.xx);\n"
        "\t\tOutput.Color = MinShadow + DistToEdge01*(1-MinShadow);\n"
        "\t\t// Debug\n"
        "\t\t// Output.Color = MinShadow;\n"
        "\t\t// Output.Color = DistToEdge01;\n"
        "\t\t// if ((InLights.x + InLights.y + InLights.z + InLights.w)%2)\n"
        "\t\t// Output.Color += 0.3;\n"
        "\t}\n"
        "\treturn Output;\n"
        "}\n"
        "ps_2_0 PS_OUTPUT psMain(const PS_INPUT v) {return Main(v);}\n"
        "ps_2_a PS_OUTPUT psMain(const PS_INPUT v) {return Main(v);}\n";
    const char *sources[5] = { shader1, shader2, shader3, shader4, shader5 };
    int shader_ok[5] = { 0, 0, 0, 0, 0 };
    uint32_t src_ptr = 0x00370000u;
    uint32_t fn_main = 0x00372000u, prof = 0x00372020u;
    uint32_t pp_sh = 0x00373000u, pp_err = 0x00373004u;
    uint32_t sarr = 0x00374000u, scnt = 0x00374080u;
    uint32_t osem = 0x00374100u, ocnt = 0x00374180u;
    t_d3dx_puts(fn_main, "psMain");
    t_d3dx_puts(prof, "ps_2_0");
    CpuState c;
    uint32_t a[16];
    int esp_ok = 1;
    int xlate_ok = 0;
    int samplers_ok = 0;
    int output_ok = 0;
    uint32_t first_tok = 0u, data_size = 0u;
    static char msl[65536];
    char detail[512] = "";
    for (int which = 0; which < 5; which++) {
        t_d3dx_puts(src_ptr, sources[which]);
        memset(a, 0, sizeof(a));
        gw32(pp_sh, 0xDEADBEEFu); gw32(pp_err, 0xDEADBEEFu);
        a[0] = src_ptr; a[1] = (uint32_t)strlen(sources[which]);
        a[4] = fn_main; a[5] = prof;
        a[7] = pp_sh; a[8] = pp_err;
        uint32_t hr = win_self_call(&c, th_compile, a, 10);
        if (!t_d3dx_esp(&c, 10u)) esp_ok = 0;
        uint32_t sh_obj = gr32(pp_sh), err_obj = gr32(pp_err);
        uint32_t data_ptr = 0u, size = 0u;
        int good = 0;
        if (hr == 0u && sh_obj != 0xDEADBEEFu && sh_obj != 0u && err_obj == 0u &&
            t_d3dx_buffer_abi(sh_obj, &data_ptr, &size) && data_ptr != 0u && size >= 8u) {
            first_tok = gr32(data_ptr);
            if (which == 0) data_size = size;
            uint32_t last = gr32(data_ptr + size - 4u);
            uint32_t ntok = size / 4u;
            if (ntok > 4096u) ntok = 4096u;
            static uint32_t host_tokens[4096];
            for (uint32_t i = 0u; i < ntok; i++) host_tokens[i] = gr32(data_ptr + i * 4u);
            int tex_ops = 0, proj_ops = 0, kill_ops = 0, cmp_ops = 0;
            int ctab_ok = 0;
            for (uint32_t i = 1u; i + 1u < ntok; i++) {
                uint32_t inst = host_tokens[i];
                uint32_t op = inst & 0xFFFFu;
                if (op == 0xFFFEu) {
                    uint32_t skip = (inst >> 16) & 0x7FFFu;
                    if (skip >= 1u && i + 1u < ntok && host_tokens[i + 1u] == 0x42415443u)
                        ctab_ok = 1;
                    i += skip;
                    continue;
                }
                if (op == 66u) { tex_ops++; if (inst & 0x00010000u) proj_ops++; }
                else if (op == 65u) kill_ops++;
                else if (op == 88u || op == 41u) cmp_ops++;
            }
            static char slog[512];
            slog[0] = '\0';
            msl[0] = '\0';
            int tr = tmnf_translate_dx9_shader(host_tokens, ntok, 1,
                                               msl, sizeof(msl), slog, sizeof(slog));
            int shape_ok = 1;
            if (which <= 3 && (tex_ops < 1 || proj_ops < 1)) shape_ok = 0;
            if (which == 2 || which == 3) { if (kill_ops < 1) shape_ok = 0; }
            if (which == 0 || which == 1 || which == 2 || which == 3) { if (cmp_ops < 1) shape_ok = 0; }
            if (which == 4 && (cmp_ops < 1 || proj_ops < 1)) shape_ok = 0;
            if (first_tok == 0xFFFF0200u && last == 0x0000FFFFu &&
                tr && msl[0] != '\0' && shape_ok && ctab_ok) {
                good = 1;
                xlate_ok++;
            } else if (detail[0] == '\0') {
                snprintf(detail, sizeof(detail), "shader %d: hr=0x%08X first=0x%08X last=0x%08X tr=%d tex=%d proj=%d kill=%d cmp=%d slog=%.120s",
                         which + 1, hr, first_tok, last, tr, tex_ops, proj_ops, kill_ops, cmp_ops, slog);
            }
        } else if (detail[0] == '\0') {
            char emsg[256] = "";
            if (err_obj != 0u) {
                uint32_t ep = 0u, es = 0u;
                if (t_d3dx_buffer_abi(err_obj, &ep, &es) && ep != 0u && es > 0u) {
                    uint32_t k = 0u;
                    for (; k < es && k + 1u < sizeof(emsg); k++) {
                        char ch = (char)gr8(ep + k);
                        if (ch == '\n' || ch == '\r') break;
                        emsg[k] = ch;
                    }
                    emsg[k] = '\0';
                }
            }
            snprintf(detail, sizeof(detail), "shader %d: hr=0x%08X sh=0x%08X err=0x%08X %.180s",
                     which + 1, hr, sh_obj, err_obj, emsg);
        }
        shader_ok[which] = good;
        if (good) {
            static const char *exp_names[5][3] = {
                { "MapGrayShade", "MapShadowBuffer", NULL },
                { "MapGrayShade", "MapShadowBuffer", NULL },
                { "MapAlpha", "MapGrayShade", "MapShadowBuffer" },
                { "MapAlpha", "MapGrayShade", "MapShadowBuffer" },
                { "MapGrayShade", "MapShadowBuffer", NULL }
            };
            static const uint32_t exp_counts[5] = { 2u, 2u, 3u, 3u, 2u };
            memset(a, 0, sizeof(a));
            for (uint32_t k = 0u; k < 16u; k++) gw32(sarr + k * 4u, 0xA5A5A5A5u);
            gw32(scnt, 16u);
            a[0] = data_ptr; a[1] = sarr; a[2] = scnt;
            uint32_t shr = win_self_call(&c, th_samplers, a, 3);
            if (!t_d3dx_esp(&c, 3u)) esp_ok = 0;
            int sok = (shr == 0u && gr32(scnt) == exp_counts[which]) ? 1 : 0;
            if (sok) {
                for (uint32_t k = 0u; k < exp_counts[which]; k++) {
                    uint32_t np = gr32(sarr + k * 4u);
                    char nm[48];
                    nm[0] = '\0';
                    if (np < data_ptr || np >= data_ptr + size) { sok = 0; break; }
                    guest_cstr(np, nm, sizeof(nm));
                    if (strcmp(nm, exp_names[which][k]) != 0) { sok = 0; break; }
                }
            }
            if (sok) samplers_ok++;
            /* Output semantics: pCount is out-only (pre-fill it with the
             * stale sampler count); oC0 decodes to COLOR0. */
            memset(a, 0, sizeof(a));
            gw32(osem, 0xA5A5A5A5u); gw32(osem + 4u, 0xA5A5A5A5u);
            gw32(osem + 8u, 0xA5A5A5A5u); gw32(osem + 12u, 0xA5A5A5A5u);
            gw32(ocnt, exp_counts[which]);
            a[0] = data_ptr; a[1] = osem; a[2] = ocnt;
            uint32_t ohr = win_self_call(&c, th_outputsem, a, 3);
            if (!t_d3dx_esp(&c, 3u)) esp_ok = 0;
            if (ohr == 0u && gr32(ocnt) == 1u && gr32(osem) == 10u &&
                gr32(osem + 4u) == 0u && gr32(osem + 8u) == 0xA5A5A5A5u)
                output_ok++;
        }
    }
    /* A broken HLSL source still fails with a null shader and an error buffer. */
    static const char bad_src[] =
        "struct PS_OUTPUT { float4 Color : COLOR0; };\n"
        "ps_2_0 PS_OUTPUT psMain()\n"
        "{\n"
        "    PS_OUTPUT Output = (PS_OUTPUT)0;\n"
        "    Output.Color = NoSuchVariable;\n"
        "    return Output;\n"
        "}\n";
    t_d3dx_puts(src_ptr, bad_src);
    memset(a, 0, sizeof(a));
    gw32(pp_sh, 0xDEADBEEFu); gw32(pp_err, 0xDEADBEEFu);
    a[0] = src_ptr; a[1] = (uint32_t)strlen(bad_src);
    a[4] = fn_main; a[5] = prof;
    a[7] = pp_sh; a[8] = pp_err;
    uint32_t bad_hr = win_self_call(&c, th_compile, a, 10);
    if (!t_d3dx_esp(&c, 10u)) esp_ok = 0;
    int broken_ok = 0;
    {
        uint32_t err_obj = gr32(pp_err);
        int eabi = 0;
        if (err_obj != 0u && err_obj != 0xDEADBEEFu) {
            uint32_t ep = 0u, es = 0u;
            eabi = t_d3dx_buffer_abi(err_obj, &ep, &es);
        }
        broken_ok = (bad_hr == 0x8876086Cu && gr32(pp_sh) == 0u && eabi) ? 1 : 0;
    }
    int log_ok = 0;
    {
        int s_ok = 0, s_ver = 0, s_src = 0;
        for (const char *p = wlog; (p = strstr(p, "-> S_OK bytes=")) != NULL; p++) s_ok++;
        for (const char *p = wlog; (p = strstr(p, "version=0xFFFF0200")) != NULL; p++) s_ver++;
        for (const char *p = wlog; (p = strstr(p, "D3DXCompileShader source")) != NULL; p++) s_src++;
        log_ok = (s_ok >= 5 && s_ver >= 5 && s_src >= 6) ? 1 : 0;
    }
    int pass = (shader_ok[0] && shader_ok[1] && shader_ok[2] && shader_ok[3] &&
                shader_ok[4] && xlate_ok == 5 && samplers_ok == 5 && output_ok == 5 &&
                broken_ok && esp_ok && log_ok) ? 1 : 0;
    if (log && log_cap > 0u) {
        snprintf(log, log_cap,
                 "D3DX hlsl real self-test %s: s1_ok=%d s2_ok=%d s3_ok=%d s4_ok=%d s5_ok=%d "
                 "xlate_ok=%d samplers_ok=%d output_ok=%d broken_ok=%d esp_ok=%d log_ok=%d version=0x%08X bytes=%u %.260s",
                 pass ? "PASS" : "FAIL", shader_ok[0], shader_ok[1], shader_ok[2],
                 shader_ok[3], shader_ok[4], xlate_ok, samplers_ok, output_ok, broken_ok,
                 esp_ok, log_ok, first_tok, data_size, detail);
    }
    tmnf_win32_set_log(NULL, 0);
    t_d3dx_guest_end(temp, saved_base, saved_size);
    return pass;
}



/* 0.16.3: D3DXGetShaderSamplers on compiled ps_2_0 bytecode and the real
 * CTAB-backed ID3DXConstantTable methods. The game copies the compiled shader
 * and passes its copy to D3DXGetShaderSamplers; names must come from the CTAB
 * comment, point into that shader copy, and match the dcl_2d sampler registers.
 * GetDesc/GetConstantDesc/GetConstantByName must fill the caller's buffers
 * (the 0.16.2 fault was an uninitialised constant desc after GetDesc wrote
 * into 'this'). */
static uint32_t t_d3dx_ct_call(uint32_t table, uint32_t slot, const uint32_t *args, int nargs) {
    uint32_t vt = gr32(table);
    if (!vt || vt >= g_tmnf_guest_size) return 0xFFFFFFFFu;
    uint32_t fn = gr32(vt + slot * 4u);
    if (!fn || fn >= g_tmnf_guest_size) return 0xFFFFFFFFu;
    uint32_t ca[8];
    memset(ca, 0, sizeof(ca));
    ca[0] = table;
    for (int i = 0; i < nargs && i < 7; i++) ca[i + 1] = args ? args[i] : 0u;
    return tmnf_core_call_guest(fn, ca, nargs + 1);
}
static uint32_t t_d3dx_dev_call(uint32_t device, uint32_t slot, const uint32_t *args, int nargs) {
    CpuState dc;
    memset(&dc, 0, sizeof(dc));
    uint32_t e = 0x00100000u;
    gw32(e, 0x00001000u);
    gw32(e + 4u, device);
    for (int i = 0; i < nargs && i < 8; i++) gw32(e + 8u + (uint32_t)i * 4u, args ? args[i] : 0u);
    dc.gpr[REG_ESP] = e;
    (void)tmnf_d3d9_dispatch_hle(&dc, (uint8_t)(0x80u + slot));
    return dc.gpr[REG_EAX];
}

int tmnf_win32_d3dx_samplers_self_test(char *log, size_t log_cap) {
    if (log && log_cap > 0u) log[0] = '\0';
    uint8_t *saved_base = NULL;
    uint32_t saved_size = 0u;
    uint8_t *temp = t_d3dx_guest_begin(&saved_base, &saved_size);
    if (!temp) {
        if (log && log_cap > 0u) snprintf(log, log_cap, "D3DX samplers self-test FAIL: no temp guest memory");
        return 0;
    }
    (void)tmnf_d3d9_direct3d_create9(0x20u);
    static char wlog[32768];
    wlog[0] = '\0';
    tmnf_win32_set_log(wlog, sizeof(wlog));
    uint32_t th_compile = tmnf_win32_register_import("d3dx9_30.dll", "D3DXCompileShader");
    uint32_t th_samplers = tmnf_win32_register_import("d3dx9_30.dll", "D3DXGetShaderSamplers");
    uint32_t th_comment = tmnf_win32_register_import("d3dx9_30.dll", "D3DXFindShaderComment");
    uint32_t th_ctable = tmnf_win32_register_import("d3dx9_30.dll", "D3DXGetShaderConstantTable");
    static const char src[] =
        "struct PS_INPUT {\n"
        "\tfloat4 Color0\t\t\t: COLOR0;\n"
        "\tfloat4 TcShadowBuffer\t: TEXCOORD0;\n"
        "\tfloat1 TcShadowIntens\t: TEXCOORD1;\n"
        "};\n"
        "struct PS_OUTPUT {float4 Color\t: COLOR0;};\n"
        "ps_2_0 PS_OUTPUT psMain(const PS_INPUT v,\n"
        "\tuniform sampler2D\tMapShadowBuffer,\n"
        "\tuniform sampler2D\tMapGrayShade,\n"
        "\tuniform float4\t\tOneMinusLightIntens : register(c0)=float4(0,0,0,1))\n"
        "{\n"
        "\tPS_OUTPUT Output = (PS_OUTPUT)0;\n"
        "\tbool\tInLight = tex2Dproj(MapShadowBuffer, v.TcShadowBuffer).x>v.TcShadowBuffer.z;\n"
        "\tif (InLight) {\n"
        "\t\tOutput.Color = float4(1,1,1,1);\n"
        "\t}\n"
        "\telse {\n"
        "\t\tfloat\tFactor = 1-saturate(8*(v.Color0.r+OneMinusLightIntens.a));\n"
        "\t\tOutput.Color  = Factor+OneMinusLightIntens;\n"
        "\t\tOutput.Color += tex2D(MapGrayShade, v.TcShadowIntens.xx);\n"
        "\t}\n"
        "\treturn Output;\n"
        "}\n";
    uint32_t src_ptr = 0x003A0000u, fn_ptr = 0x003A4000u, prof_ptr = 0x003A4100u;
    uint32_t pp_sh = 0x003A4200u, pp_err = 0x003A4204u, pp_ct = 0x003A4208u;
    uint32_t copy_ptr = 0x003B0000u, names = 0x003B2000u, cnt = 0x003B2100u;
    uint32_t pp_data = 0x003B2104u, pp_size = 0x003B2108u;
    uint32_t desc = 0x003B2200u, cdesc = 0x003B2240u, cnt2 = 0x003B2280u, ppv = 0x003B2284u;
    uint32_t name_buf = 0x003B2300u, pp_tbl = 0x003B2400u, floats_out = 0x003B2500u;
    uint32_t device = 0x000A1440u;
    t_d3dx_puts(src_ptr, src);
    t_d3dx_puts(fn_ptr, "psMain");
    t_d3dx_puts(prof_ptr, "ps_2_0");
    CpuState c;
    uint32_t a[16];
    int esp_ok = 1;
    int dcl_ok = 0;
    memset(a, 0, sizeof(a));
    gw32(pp_sh, 0xDEADBEEFu); gw32(pp_err, 0xDEADBEEFu); gw32(pp_ct, 0xDEADBEEFu);
    a[0] = src_ptr; a[1] = (uint32_t)strlen(src); a[4] = fn_ptr; a[5] = prof_ptr;
    a[7] = pp_sh; a[8] = pp_err; a[9] = pp_ct;
    uint32_t hr = win_self_call(&c, th_compile, a, 10);
    if (!t_d3dx_esp(&c, 10u)) esp_ok = 0;
    uint32_t sh_obj = gr32(pp_sh), err_obj = gr32(pp_err), ct_compile = gr32(pp_ct);
    uint32_t data_ptr = 0u, size = 0u;
    int compile_ok = 0, first_last_ok = 0;
    if (hr == 0u && sh_obj != 0u && err_obj == 0u && ct_compile != 0u &&
        t_d3dx_buffer_abi(sh_obj, &data_ptr, &size) && size >= 8u && size < 0x20000u) {
        compile_ok = 1;
        if (gr32(data_ptr) == 0xFFFF0200u && gr32(data_ptr + size - 4u) == 0x0000FFFFu)
            first_last_ok = 1;
        for (uint32_t i = 0u; i < size; i++) gw8(copy_ptr + i, gr8(data_ptr + i));
        uint32_t ntok = size / 4u;
        uint32_t i = 1u, dcl_mask = 0u;
        int ndcl = 0;
        while (i < ntok) {
            uint32_t tok = gr32(copy_ptr + i * 4u);
            if (tok == 0x0000FFFFu) break;
            if ((tok & 0xFFFFu) == 0xFFFEu) {
                uint32_t n = (tok >> 16) & 0x7FFFu;
                if (n == 0u) break;
                i += 1u + n;
                continue;
            }
            uint32_t op = tok & 0xFFFFu;
            uint32_t np = (tok >> 24) & 0xFu;
            if (op == 31u && np >= 2u && i + 2u < ntok) {
                uint32_t decl = gr32(copy_ptr + (i + 1u) * 4u);
                uint32_t reg = gr32(copy_ptr + (i + 2u) * 4u);
                uint32_t tt = (decl >> 27) & 0x1Fu;
                uint32_t rt = (reg >> 28) & 7u;
                if (tt != 0u || rt == 10u) {
                    if (ndcl < 8 && (reg & 0x7FFu) < 16u) {
                        dcl_mask |= 1u << (reg & 0x7FFu);
                        ndcl++;
                    }
                }
            }
            i += 1u + np;
        }
        if (ndcl == 2 && dcl_mask == 3u) dcl_ok = 1;
    }

    int sampler_count_ok = 0, sampler_names_ok = 0, canary_ok = 0, log_ok = 0;
    int nulls_ok = 0;
    if (compile_ok) {
        memset(a, 0, sizeof(a));
        for (uint32_t k = 0u; k < 16u; k++) gw32(names + k * 4u, 0xA5A5A5A5u);
        gw32(cnt, 16u);
        a[0] = copy_ptr; a[1] = names; a[2] = cnt;
        hr = win_self_call(&c, th_samplers, a, 3);
        if (!t_d3dx_esp(&c, 3u)) esp_ok = 0;
        uint32_t nread = gr32(cnt);
        if (hr == 0u && nread == 2u) sampler_count_ok = 1;
        uint32_t n0 = gr32(names + 0u), n1 = gr32(names + 4u);
        char s0[64], s1[64];
        s0[0] = '\0'; s1[0] = '\0';
        guest_cstr(n0, s0, sizeof(s0));
        guest_cstr(n1, s1, sizeof(s1));
        if (n0 >= copy_ptr && n0 < copy_ptr + size && n1 >= copy_ptr && n1 < copy_ptr + size &&
            strcmp(s0, "MapGrayShade") == 0 && strcmp(s1, "MapShadowBuffer") == 0)
            sampler_names_ok = 1;
        canary_ok = (gr32(names + 8u) == 0xA5A5A5A5u) ? 1 : 0;
        if (strstr(wlog, "D3DXGetShaderSamplers") != NULL &&
            strstr(wlog, "count_read=16") != NULL &&
            strstr(wlog, "count_write=2") != NULL &&
            strstr(wlog, "source=ctab") != NULL &&
            strstr(wlog, "MapGrayShade,MapShadowBuffer") != NULL)
            log_ok = 1;

        /* pSamplers NULL still writes the count. */
        gw32(cnt, 7u);
        memset(a, 0, sizeof(a));
        a[0] = copy_ptr; a[1] = 0u; a[2] = cnt;
        uint32_t hr_null_s = win_self_call(&c, th_samplers, a, 3);
        if (!t_d3dx_esp(&c, 3u)) esp_ok = 0;
        int null_s_ok = (hr_null_s == 0u && gr32(cnt) == 2u &&
                         strstr(wlog, "count_read=7, count_write=2") != NULL) ? 1 : 0;
        /* pCount NULL still fills pSamplers. */
        for (uint32_t k = 0u; k < 16u; k++) gw32(names + k * 4u, 0xA5A5A5A5u);
        memset(a, 0, sizeof(a));
        a[0] = copy_ptr; a[1] = names; a[2] = 0u;
        uint32_t hr_null_c = win_self_call(&c, th_samplers, a, 3);
        if (!t_d3dx_esp(&c, 3u)) esp_ok = 0;
        int null_c_ok = 0;
        if (hr_null_c == 0u) {
            char q0[64];
            q0[0] = '\0';
            guest_cstr(gr32(names), q0, sizeof(q0));
            null_c_ok = (strcmp(q0, "MapGrayShade") == 0 &&
                         gr32(names + 8u) == 0xA5A5A5A5u) ? 1 : 0;
        }
        memset(a, 0, sizeof(a));
        a[0] = copy_ptr; a[1] = 0u; a[2] = 0u;
        uint32_t hr_both = win_self_call(&c, th_samplers, a, 3);
        if (!t_d3dx_esp(&c, 3u)) esp_ok = 0;
        nulls_ok = (null_s_ok && null_c_ok && hr_both == 0u) ? 1 : 0;
    }

    int ctab_ok = 0, table_ok = 0, desc_ok = 0, query_ok = 0, lookup_ok = 0;
    int index_ok = 0, constdesc_ok = 0, defaults_ok = 0, getconst_ok = 0, elem_ok = 0;
    int setdefaults_ok = 0, release_ok = 0;
    uint32_t ctab_data = 0u, ctab_size = 0u;
    if (compile_ok) {
        gw32(pp_data, 0u); gw32(pp_size, 0u);
        memset(a, 0, sizeof(a));
        a[0] = copy_ptr; a[1] = 0x42415443u; a[2] = pp_data; a[3] = pp_size;
        hr = win_self_call(&c, th_comment, a, 4);
        if (!t_d3dx_esp(&c, 4u)) esp_ok = 0;
        ctab_data = gr32(pp_data); ctab_size = gr32(pp_size);
        if (hr == 0u && ctab_data >= copy_ptr && ctab_data < copy_ptr + size &&
            ctab_size >= 28u && gr32(ctab_data) == 28u) ctab_ok = 1;

        gw32(pp_tbl, 0u);
        memset(a, 0, sizeof(a));
        a[0] = copy_ptr; a[1] = pp_tbl;
        hr = win_self_call(&c, th_ctable, a, 2);
        if (!t_d3dx_esp(&c, 2u)) esp_ok = 0;
        uint32_t table = gr32(pp_tbl);
        table_ok = (hr == 0u && table != 0u && ct_compile != 0u) ? 1 : 0;
        if (table_ok) {
            uint32_t tv = gr32(table);
            if (!tv || tv >= g_tmnf_guest_size || !gr32(tv)) table_ok = 0;
        }

        if (table_ok) {
            CpuState *tc = (CpuState *)(g_tmnf_guest_base + CPU_STATE_ADDR);
            memset(tc, 0, sizeof(*tc));
            tc->eflags = 0x00000202u;
            tc->fs_base = TEB_DEFAULT_ADDR;
            tc->fpu_cw = 0x037Fu;
            tc->fpu_tw = 0xFFFFu;
            tc->mxcsr = 0x1F80u;
            tc->mem_limit = g_tmnf_guest_size;
            tc->gpr[REG_ESP] = 0x00800000u;
            x86_set_recomp(0);

            uint32_t vt_before = gr32(table);
            uint32_t buf_ptr = t_d3dx_ct_call(table, 3u, NULL, 0);
            uint32_t buf_size = t_d3dx_ct_call(table, 4u, NULL, 0);
            int buf_match = 0;
            if (buf_ptr && buf_size == ctab_size && buf_size <= 0x2000u && buf_ptr != ctab_data) {
                buf_match = 1;
                for (uint32_t i = 0u; i < buf_size; i++) {
                    if (gr8(buf_ptr + i) != gr8(ctab_data + i)) { buf_match = 0; break; }
                }
            }
            uint32_t ar[8];
            memset(ar, 0, sizeof(ar));
            for (uint32_t i = 0u; i < 12u; i++) gw32(desc + i * 4u, 0xDEADBEEFu);
            ar[0] = desc;
            uint32_t dhr = t_d3dx_ct_call(table, 5u, ar, 1);
            uint32_t creator = gr32(desc + 0u), ver = gr32(desc + 4u), consts = gr32(desc + 8u);
            int creator_ok = 0;
            if (creator >= buf_ptr && creator < buf_ptr + buf_size) creator_ok = 1;
            desc_ok = (dhr == 0u && gr32(table) == vt_before && ver == 0xFFFF0200u &&
                       consts == 3u && creator_ok && buf_match) ? 1 : 0;
            ar[0] = 0u;
            uint32_t null_dhr = t_d3dx_ct_call(table, 5u, ar, 1);
            if (null_dhr != 0x8876086Cu) desc_ok = 0;

            /* GetDesc on the table returned directly by D3DXCompileShader. */
            int ctdesc_ok = 0;
            if (ct_compile != 0u) {
                uint32_t vt2 = gr32(ct_compile);
                memset(ar, 0, sizeof(ar));
                for (uint32_t i = 0u; i < 3u; i++) gw32(desc + i * 4u, 0u);
                ar[0] = desc;
                uint32_t h2 = t_d3dx_ct_call(ct_compile, 5u, ar, 1);
                ctdesc_ok = (h2 == 0u && gr32(ct_compile) == vt2 &&
                             gr32(desc + 4u) == 0xFFFF0200u && gr32(desc + 8u) == 3u) ? 1 : 0;
            }
            if (!ctdesc_ok) desc_ok = 0;

            gw32(ppv, 0xDEADBEEFu);
            memset(ar, 0, sizeof(ar));
            ar[0] = 0u; ar[1] = ppv;
            hr = t_d3dx_ct_call(table, 0u, ar, 2);
            uint32_t aref = t_d3dx_ct_call(table, 1u, NULL, 0);
            uint32_t arel = t_d3dx_ct_call(table, 2u, NULL, 0);
            query_ok = (hr == 0u && gr32(ppv) == table && aref == 2u && arel == 1u &&
                        gr32(table) == vt_before) ? 1 : 0;

            uint32_t n_shadow = name_buf + 0u, n_gray = name_buf + 64u;
            uint32_t n_light = name_buf + 128u, n_none = name_buf + 192u;
            t_d3dx_puts(n_shadow, "MapShadowBuffer");
            t_d3dx_puts(n_gray, "MapGrayShade");
            t_d3dx_puts(n_light, "OneMinusLightIntens");
            t_d3dx_puts(n_none, "NoSuchConstant");
            uint32_t h_shadow = 0u, h_gray = 0u, h_light = 0u, h_none = 0u;
            memset(ar, 0, sizeof(ar));
            ar[0] = 0u; ar[1] = n_shadow; h_shadow = t_d3dx_ct_call(table, 9u, ar, 2);
            ar[1] = n_gray; h_gray = t_d3dx_ct_call(table, 9u, ar, 2);
            ar[1] = n_light; h_light = t_d3dx_ct_call(table, 9u, ar, 2);
            ar[1] = n_none; h_none = t_d3dx_ct_call(table, 9u, ar, 2);
            lookup_ok = (h_shadow != 0u && h_gray != 0u && h_light != 0u && h_none == 0u) ? 1 : 0;

            uint32_t idx_shadow = 0u, idx_gray = 0u, idx_light = 0u;
            ar[0] = h_shadow; idx_shadow = t_d3dx_ct_call(table, 7u, ar, 1);
            ar[0] = h_gray; idx_gray = t_d3dx_ct_call(table, 7u, ar, 1);
            ar[0] = h_light; idx_light = t_d3dx_ct_call(table, 7u, ar, 1);
            index_ok = (idx_shadow == 0u && idx_gray == 1u && idx_light == 0xFFFFFFFFu) ? 1 : 0;

            int sdesc_ok = 0, ldesc_ok = 0;
            memset(ar, 0, sizeof(ar));
            for (uint32_t i = 0u; i < 12u; i++) gw32(cdesc + i * 4u, 0u);
            gw32(cnt2, 0u);
            ar[0] = h_shadow; ar[1] = cdesc; ar[2] = cnt2;
            uint32_t shr = t_d3dx_ct_call(table, 6u, ar, 3);
            char dn[64];
            dn[0] = '\0';
            guest_cstr(gr32(cdesc + 0u), dn, sizeof(dn));
            if (shr == 0u && gr32(cnt2) == 1u && strcmp(dn, "MapShadowBuffer") == 0 &&
                gr32(cdesc + 4u) == 3u && gr32(cdesc + 8u) == 0u &&
                gr32(cdesc + 12u) == 1u && gr32(cdesc + 16u) == 4u &&
                gr32(cdesc + 20u) == 12u && gr32(cdesc + 24u) == 1u &&
                gr32(cdesc + 28u) == 1u && gr32(cdesc + 32u) == 1u &&
                gr32(cdesc + 36u) == 0u && gr32(cdesc + 40u) == 4u &&
                gr32(cdesc + 44u) == 0u)
                sdesc_ok = 1;
            for (uint32_t i = 0u; i < 12u; i++) gw32(cdesc + i * 4u, 0u);
            gw32(cnt2, 0u);
            ar[0] = h_light; ar[1] = cdesc; ar[2] = cnt2;
            shr = t_d3dx_ct_call(table, 6u, ar, 3);
            dn[0] = '\0';
            guest_cstr(gr32(cdesc + 0u), dn, sizeof(dn));
            uint32_t defp = gr32(cdesc + 44u);
            int def_ok = 0;
            if (defp && defp >= buf_ptr && defp < buf_ptr + buf_size) {
                float d0 = t_d3dx_rf(defp + 0u), d1 = t_d3dx_rf(defp + 4u);
                float d2 = t_d3dx_rf(defp + 8u), d3 = t_d3dx_rf(defp + 12u);
                if (d0 == 0.0f && d1 == 0.0f && d2 == 0.0f && d3 == 1.0f) def_ok = 1;
            }
            if (shr == 0u && gr32(cnt2) == 1u && strcmp(dn, "OneMinusLightIntens") == 0 &&
                gr32(cdesc + 4u) == 2u && gr32(cdesc + 8u) == 0u &&
                gr32(cdesc + 12u) == 1u && gr32(cdesc + 16u) == 1u &&
                gr32(cdesc + 20u) == 3u && gr32(cdesc + 24u) == 1u &&
                gr32(cdesc + 28u) == 4u && gr32(cdesc + 32u) == 1u &&
                gr32(cdesc + 36u) == 0u && gr32(cdesc + 40u) == 16u && def_ok)
                ldesc_ok = 1;
            constdesc_ok = (sdesc_ok && ldesc_ok) ? 1 : 0;
            /* Invalid handle -> D3DERR_INVALIDCALL. */
            ar[0] = 0u; ar[1] = cdesc; ar[2] = cnt2;
            if (t_d3dx_ct_call(table, 6u, ar, 3) != 0x8876086Cu) constdesc_ok = 0;
            defaults_ok = def_ok;

            memset(ar, 0, sizeof(ar));
            ar[0] = 0u; ar[1] = 0u;
            uint32_t h0 = t_d3dx_ct_call(table, 8u, ar, 2);
            int g_ok = 0;
            if (h0 != 0u) {
                ar[0] = h0;
                g_ok = (t_d3dx_ct_call(table, 7u, ar, 1) == 1u) ? 1 : 0;
            }
            ar[0] = 0u; ar[1] = 999u;
            uint32_t h99 = t_d3dx_ct_call(table, 8u, ar, 2);
            ar[0] = 0u; ar[1] = n_gray;
            uint32_t h_gray_name = t_d3dx_ct_call(table, 9u, ar, 2);
            ar[0] = h_gray_name; ar[1] = 0u;
            uint32_t hint = t_d3dx_ct_call(table, 10u, ar, 2);
            ar[0] = h_shadow; ar[1] = 0u;
            uint32_t helem = t_d3dx_ct_call(table, 10u, ar, 2);
            getconst_ok = (g_ok && h99 == 0u) ? 1 : 0;
            elem_ok = (hint == 0u && helem == 0u) ? 1 : 0;

            memset(ar, 0, sizeof(ar));
            for (uint32_t i = 0u; i < 4u; i++) gw32(floats_out + i * 4u, 0u);
            ar[0] = device;
            uint32_t sdh = t_d3dx_ct_call(table, 11u, ar, 1);
            uint32_t dargs[3] = { 0u, floats_out, 1u };
            uint32_t ghr = t_d3dx_dev_call(device, 110u, dargs, 3);
            float f0 = t_d3dx_rf(floats_out + 0u), f1 = t_d3dx_rf(floats_out + 4u);
            float f2 = t_d3dx_rf(floats_out + 8u), f3 = t_d3dx_rf(floats_out + 12u);
            setdefaults_ok = (sdh == 0u && ghr == 0u && f0 == 0.0f && f1 == 0.0f &&
                              f2 == 0.0f && f3 == 1.0f) ? 1 : 0;

            uint32_t rel = t_d3dx_ct_call(table, 2u, NULL, 0);
            release_ok = (rel == 0u) ? 1 : 0;
        }
    }
    int pass = (esp_ok && compile_ok && first_last_ok && dcl_ok && sampler_count_ok &&
                sampler_names_ok &&
                canary_ok && log_ok && nulls_ok && ctab_ok && table_ok && desc_ok &&
                query_ok && lookup_ok && index_ok && constdesc_ok && defaults_ok &&
                getconst_ok && elem_ok && setdefaults_ok && release_ok) ? 1 : 0;
    if (log && log_cap > 0u) {
        snprintf(log, log_cap,
                 "D3DX samplers self-test %s: compile_ok=%d tokens_ok=%d dcl_ok=%d count_ok=%d names_ok=%d "
                 "canary_ok=%d log_ok=%d nulls_ok=%d ctab_ok=%d table_ok=%d desc_ok=%d query_ok=%d "
                 "lookup_ok=%d index_ok=%d constdesc_ok=%d defaults_ok=%d getconst_ok=%d elem_ok=%d "
                 "setdefaults_ok=%d release_ok=%d esp_ok=%d bytes=%u ctab=%u",
                 pass ? "PASS" : "FAIL", compile_ok, first_last_ok, dcl_ok, sampler_count_ok,
                 sampler_names_ok, canary_ok, log_ok, nulls_ok, ctab_ok, table_ok, desc_ok,
                 query_ok, lookup_ok, index_ok, constdesc_ok, defaults_ok, getconst_ok, elem_ok,
                 setdefaults_ok, release_ok, esp_ok, size, ctab_size);
    }
    tmnf_win32_set_log(NULL, 0);
    t_d3dx_guest_end(temp, saved_base, saved_size);
    return pass;
}


/* 0.16.4: semantics/CTAB path on the third real ps_2_0 shader (4 inputs,
 * 3 samplers). D3DXGetShaderInputSemantics/OutputSemantics must write every
 * returned semantic even when *pCount still holds the previous call's value
 * (the 0x6F646168 fault), and sampler/constant names must still point into
 * the shader/table buffers with valid strings after HeapAlloc activity. */
int tmnf_win32_d3dx_semantics_self_test(char *log, size_t log_cap) {
    if (log && log_cap > 0u) log[0] = '\0';
    uint8_t *saved_base = NULL;
    uint32_t saved_size = 0u;
    uint8_t *temp = t_d3dx_guest_begin(&saved_base, &saved_size);
    if (!temp) {
        if (log && log_cap > 0u) snprintf(log, log_cap, "D3DX semantics self-test FAIL: no temp guest memory");
        return 0;
    }
    (void)tmnf_d3d9_direct3d_create9(0x20u);
    static char wlog[65536];
    wlog[0] = '\0';
    tmnf_win32_set_log(wlog, sizeof(wlog));
    uint32_t th_compile = tmnf_win32_register_import("d3dx9_30.dll", "D3DXCompileShader");
    uint32_t th_samplers = tmnf_win32_register_import("d3dx9_30.dll", "D3DXGetShaderSamplers");
    uint32_t th_inputsem = tmnf_win32_register_import("d3dx9_30.dll", "D3DXGetShaderInputSemantics");
    uint32_t th_outputsem = tmnf_win32_register_import("d3dx9_30.dll", "D3DXGetShaderOutputSemantics");
    uint32_t th_heap = tmnf_win32_register_import("KERNEL32.dll", "HeapAlloc");
    static const char src[] =
        "struct PS_INPUT {\n"
        "\tfloat4 Color0\t\t\t: COLOR0;\n"
        "\tfloat4 TcShadowBuffer\t: TEXCOORD0;\n"
        "\tfloat1 TcShadowIntens\t: TEXCOORD1;\n"
        "\tfloat2 TcAlpha\t\t\t: TEXCOORD2;\n"
        "};\n"
        "struct PS_OUTPUT {float4 Color\t: COLOR0;};\n"
        "sampler2D\tMapShadowBuffer;\n"
        "sampler2D\tMapGrayShade;\n"
        "sampler2D\tMapAlpha;\n"
        "ps_2_0 PS_OUTPUT psMain(const PS_INPUT v,\n"
        "\tuniform float4\t\tOneMinusLightIntens : register(c0)=float4(0,0,0,1))\n"
        "{\n"
        "\tPS_OUTPUT Output = (PS_OUTPUT)0;\n"
        "\tfloat\tAlpha = tex2D(MapAlpha, v.TcAlpha).a;\n"
        "\tclip(Alpha-0.5f);\n"
        "\tfloat4\tDepthMask = tex2Dproj(MapShadowBuffer, v.TcShadowBuffer);\n"
        "\tbool\t\tInLight = DepthMask.x>v.TcShadowBuffer.z;\n"
        "\tif (InLight) {\n"
        "\t\tOutput.Color = float4(1,1,1,1);\n"
        "\t}\n"
        "\telse {\n"
        "\t\tfloat\tFactor = 1-saturate(8*(v.Color0.r+OneMinusLightIntens.a));\n"
        "\t\tOutput.Color  = Factor+OneMinusLightIntens;\n"
        "\t\tOutput.Color += tex2D(MapGrayShade, v.TcShadowIntens.xx);\n"
        "\t}\n"
        "\treturn Output;\n"
        "}\n";
    uint32_t src_ptr = 0x003C0000u, fn_ptr = 0x003C4000u, prof_ptr = 0x003C4100u;
    uint32_t pp_sh = 0x003C4200u, pp_err = 0x003C4204u, pp_ct = 0x003C4208u;
    uint32_t copy_ptr = 0x003D0000u, sarr = 0x003D2000u, scnt = 0x003D2100u;
    uint32_t sem = 0x003D2200u, icnt = 0x003D2400u, icnt2 = 0x003D2404u;
    uint32_t osem = 0x003D2410u, ocnt = 0x003D2500u, heapout = 0x003D2600u;
    uint32_t desc = 0x003D2700u, cdesc = 0x003D2740u, cnt2 = 0x003D2780u;
    uint32_t name_buf = 0x003D2800u;
    t_d3dx_puts(src_ptr, src);
    t_d3dx_puts(fn_ptr, "psMain");
    t_d3dx_puts(prof_ptr, "ps_2_0");
    CpuState c;
    uint32_t a[16];
    int esp_ok = 1;
    int compile_ok = 0, tokens_ok = 0, samplers_ok = 0, semantics_ok = 0;
    int nullsem_ok = 0, outputsem_ok = 0, log_ok = 0, heap_ok = 0;
    int names_after_heap_ok = 0, table_ok = 0, ct_names_ok = 0, ct_defaults_ok = 0;
    memset(a, 0, sizeof(a));
    gw32(pp_sh, 0xDEADBEEFu); gw32(pp_err, 0xDEADBEEFu); gw32(pp_ct, 0xDEADBEEFu);
    a[0] = src_ptr; a[1] = (uint32_t)strlen(src); a[4] = fn_ptr; a[5] = prof_ptr;
    a[7] = pp_sh; a[8] = pp_err; a[9] = pp_ct;
    uint32_t hr = win_self_call(&c, th_compile, a, 10);
    if (!t_d3dx_esp(&c, 10u)) esp_ok = 0;
    uint32_t sh_obj = gr32(pp_sh), err_obj = gr32(pp_err), ct_obj = gr32(pp_ct);
    uint32_t data_ptr = 0u, size = 0u;
    if (hr == 0u && sh_obj != 0u && err_obj == 0u && ct_obj != 0u &&
        t_d3dx_buffer_abi(sh_obj, &data_ptr, &size) && size >= 8u && size < 0x20000u) {
        compile_ok = 1;
        if (gr32(data_ptr) == 0xFFFF0200u && gr32(data_ptr + size - 4u) == 0x0000FFFFu)
            tokens_ok = 1;
        for (uint32_t i = 0u; i < size; i++) gw8(copy_ptr + i, gr8(data_ptr + i));
    }
    if (compile_ok) {
        /* The game's sequence: D3DXGetShaderSamplers leaves count=3, then
         * D3DXGetShaderInputSemantics is called with that stale count. */
        for (uint32_t k = 0u; k < 16u; k++) gw32(sarr + k * 4u, 0xA5A5A5A5u);
        gw32(scnt, 3u);
        memset(a, 0, sizeof(a));
        a[0] = copy_ptr; a[1] = sarr; a[2] = scnt;
        uint32_t shr = win_self_call(&c, th_samplers, a, 3);
        if (!t_d3dx_esp(&c, 3u)) esp_ok = 0;
        static const char *want[3] = { "MapAlpha", "MapGrayShade", "MapShadowBuffer" };
        int sok = (shr == 0u && gr32(scnt) == 3u && gr32(sarr + 12u) == 0xA5A5A5A5u) ? 1 : 0;
        if (sok) {
            for (uint32_t k = 0u; k < 3u; k++) {
                uint32_t np = gr32(sarr + k * 4u);
                char nm[48];
                nm[0] = '\0';
                if (np < copy_ptr || np >= copy_ptr + size) { sok = 0; break; }
                guest_cstr(np, nm, sizeof(nm));
                if (strcmp(nm, want[k]) != 0) { sok = 0; break; }
            }
        }
        if (sok) samplers_ok = 1;

        for (uint32_t i = 0u; i < 128u; i++) gw32(sem + i * 4u, 0xA5A5A5A5u);
        gw32(icnt, 3u);
        memset(a, 0, sizeof(a));
        a[0] = copy_ptr; a[1] = sem; a[2] = icnt;
        uint32_t ihr = win_self_call(&c, th_inputsem, a, 3);
        if (!t_d3dx_esp(&c, 3u)) esp_ok = 0;
        int sem_ok = (ihr == 0u && gr32(icnt) == 4u) ? 1 : 0;
        static const uint32_t want_sem[4][2] = { {10u, 0u}, {5u, 0u}, {5u, 1u}, {5u, 2u} };
        if (sem_ok) {
            for (uint32_t k = 0u; k < 4u; k++) {
                if (gr32(sem + k * 8u) != want_sem[k][0] ||
                    gr32(sem + k * 8u + 4u) != want_sem[k][1]) { sem_ok = 0; break; }
            }
            if (gr32(sem + 32u) != 0xA5A5A5A5u || gr32(sem + 36u) != 0xA5A5A5A5u)
                sem_ok = 0;
        }
        if (sem_ok) semantics_ok = 1;

        gw32(icnt2, 0xDEADBEEFu);
        memset(a, 0, sizeof(a));
        a[0] = copy_ptr; a[1] = 0u; a[2] = icnt2;
        uint32_t nhr = win_self_call(&c, th_inputsem, a, 3);
        if (!t_d3dx_esp(&c, 3u)) esp_ok = 0;
        int nullsem_ok2 = (nhr == 0u && gr32(icnt2) == 4u) ? 1 : 0;

        for (uint32_t i = 0u; i < 16u; i++) gw32(osem + i * 4u, 0xA5A5A5A5u);
        gw32(ocnt, 3u);
        memset(a, 0, sizeof(a));
        a[0] = copy_ptr; a[1] = osem; a[2] = ocnt;
        uint32_t ohr = win_self_call(&c, th_outputsem, a, 3);
        if (!t_d3dx_esp(&c, 3u)) esp_ok = 0;
        int out_ok = (ohr == 0u && gr32(ocnt) == 1u && gr32(osem) == 10u &&
                      gr32(osem + 4u) == 0u && gr32(osem + 8u) == 0xA5A5A5A5u) ? 1 : 0;
        gw32(ocnt, 0u);
        memset(a, 0, sizeof(a));
        a[0] = copy_ptr; a[1] = 0u; a[2] = ocnt;
        uint32_t nohr2 = win_self_call(&c, th_outputsem, a, 3);
        if (!t_d3dx_esp(&c, 3u)) esp_ok = 0;
        if (nohr2 != 0u || gr32(ocnt) != 1u) out_ok = 0;
        if (out_ok) outputsem_ok = 1;
        nullsem_ok = (nullsem_ok2 && gr32(ocnt) == 1u) ? 1 : 0;

        if (strstr(wlog, "D3DXGetShaderInputSemantics") != NULL &&
            strstr(wlog, "count_read=3, count_write=4") != NULL &&
            strstr(wlog, "-> S_OK count=4 [10,0] [5,0] [5,1] [5,2]") != NULL &&
            strstr(wlog, "D3DXGetShaderOutputSemantics") != NULL &&
            strstr(wlog, "count_read=3, count_write=1") != NULL &&
            strstr(wlog, "-> S_OK count=1 [10,0]") != NULL)
            log_ok = 1;

        /* HeapAlloc activity between the name reads must not disturb the
         * shader copy, sampler name pointers or the CTAB strings. */
        int hok = 1;
        memset(a, 0, sizeof(a));
        a[0] = 0x00010001u; a[1] = 0u; a[2] = 0x22u;
        for (uint32_t k = 0u; k < 8u; k++) {
            uint32_t hp = win_self_call(&c, th_heap, a, 3);
            if (!t_d3dx_esp(&c, 3u)) esp_ok = 0;
            if (!hp) { hok = 0; break; }
            gw32(heapout + k * 4u, hp);
            if (hp >= copy_ptr && hp < copy_ptr + size) hok = 0;
        }
        int n_ok = 1;
        for (uint32_t k = 0u; k < 3u; k++) {
            uint32_t np = gr32(sarr + k * 4u);
            char nm[48];
            nm[0] = '\0';
            if (np < copy_ptr || np >= copy_ptr + size ||
                (np >= 0x20202020u && np <= 0x7E7E7E7Eu)) { n_ok = 0; break; }
            guest_cstr(np, nm, sizeof(nm));
            if (strcmp(nm, want[k]) != 0) { n_ok = 0; break; }
        }
        if (n_ok) names_after_heap_ok = 1;
        heap_ok = hok ? 1 : 0;

        /* Constant table names/defaults after the heap allocations. */
        CpuState *tc = (CpuState *)(g_tmnf_guest_base + CPU_STATE_ADDR);
        memset(tc, 0, sizeof(*tc));
        tc->eflags = 0x00000202u;
        tc->fs_base = TEB_DEFAULT_ADDR;
        tc->fpu_cw = 0x037Fu;
        tc->fpu_tw = 0xFFFFu;
        tc->mxcsr = 0x1F80u;
        tc->mem_limit = g_tmnf_guest_size;
        tc->gpr[REG_ESP] = 0x00800000u;
        x86_set_recomp(0);
        uint32_t buf_ptr = t_d3dx_ct_call(ct_obj, 3u, NULL, 0);
        uint32_t buf_size = t_d3dx_ct_call(ct_obj, 4u, NULL, 0);
        table_ok = (buf_ptr && buf_size >= 28u && buf_size <= 0x2000u &&
                    gr32(buf_ptr) == 28u && buf_ptr != copy_ptr) ? 1 : 0;
        uint32_t ar[8];
        memset(ar, 0, sizeof(ar));
        for (uint32_t i = 0u; i < 3u; i++) gw32(desc + i * 4u, 0xDEADBEEFu);
        ar[0] = desc;
        uint32_t dhr = t_d3dx_ct_call(ct_obj, 5u, ar, 1);
        uint32_t creator = gr32(desc + 0u), ver = gr32(desc + 4u), consts = gr32(desc + 8u);
        int creator_ok = (creator >= buf_ptr && creator < buf_ptr + buf_size) ? 1 : 0;
        if (dhr != 0u || ver != 0xFFFF0200u || consts != 4u || !creator_ok) table_ok = 0;

        static const char *wnames[4] = { "MapShadowBuffer", "MapGrayShade", "MapAlpha", "OneMinusLightIntens" };
        static const uint32_t wsidx[4] = { 0u, 1u, 2u, 0xFFFFFFFFu };
        int ctn = 1;
        for (uint32_t k = 0u; k < 4u; k++) {
            uint32_t nbuf = name_buf + k * 64u;
            t_d3dx_puts(nbuf, wnames[k]);
            memset(ar, 0, sizeof(ar));
            ar[0] = 0u; ar[1] = nbuf;
            uint32_t hnd = t_d3dx_ct_call(ct_obj, 9u, ar, 2);
            if (!hnd) { ctn = 0; break; }
            ar[0] = hnd;
            uint32_t si = t_d3dx_ct_call(ct_obj, 7u, ar, 1);
            if (si != wsidx[k]) { ctn = 0; break; }
            memset(ar, 0, sizeof(ar));
            for (uint32_t i = 0u; i < 12u; i++) gw32(cdesc + i * 4u, 0u);
            gw32(cnt2, 0u);
            ar[0] = hnd; ar[1] = cdesc; ar[2] = cnt2;
            uint32_t chr = t_d3dx_ct_call(ct_obj, 6u, ar, 3);
            uint32_t nptr = gr32(cdesc + 0u);
            char nm[48];
            nm[0] = '\0';
            if (chr != 0u || gr32(cnt2) != 1u ||
                nptr < buf_ptr || nptr >= buf_ptr + buf_size ||
                (nptr >= 0x20202020u && nptr <= 0x7E7E7E7Eu)) { ctn = 0; break; }
            guest_cstr(nptr, nm, sizeof(nm));
            if (strcmp(nm, wnames[k]) != 0) { ctn = 0; break; }
            if (k == 3u) {
                uint32_t defp = gr32(cdesc + 44u);
                int dok = (gr32(cdesc + 4u) == 2u && gr32(cdesc + 8u) == 0u &&
                           gr32(cdesc + 16u) == 1u && gr32(cdesc + 20u) == 3u &&
                           gr32(cdesc + 28u) == 4u && gr32(cdesc + 40u) == 16u &&
                           defp >= buf_ptr && defp < buf_ptr + buf_size) ? 1 : 0;
                if (dok) {
                    float f0 = t_d3dx_rf(defp + 0u), f1 = t_d3dx_rf(defp + 4u);
                    float f2 = t_d3dx_rf(defp + 8u), f3 = t_d3dx_rf(defp + 12u);
                    if (!(f0 == 0.0f && f1 == 0.0f && f2 == 0.0f && f3 == 1.0f)) dok = 0;
                }
                if (!dok) ctn = 0;
                ct_defaults_ok = dok;
            }
            if (!ctn) break;
        }
        ct_names_ok = ctn;
    }
    int pass = (esp_ok && compile_ok && tokens_ok && samplers_ok && semantics_ok &&
                nullsem_ok && outputsem_ok && log_ok && heap_ok && names_after_heap_ok &&
                table_ok && ct_names_ok && ct_defaults_ok) ? 1 : 0;
    if (log && log_cap > 0u) {
        snprintf(log, log_cap,
                 "D3DX semantics self-test %s: compile_ok=%d tokens_ok=%d samplers_ok=%d "
                 "semantics_ok=%d nullsem_ok=%d outputsem_ok=%d log_ok=%d heap_ok=%d "
                 "names_after_heap_ok=%d table_ok=%d ct_names_ok=%d ct_defaults_ok=%d "
                 "esp_ok=%d bytes=%u",
                 pass ? "PASS" : "FAIL", compile_ok, tokens_ok, samplers_ok, semantics_ok,
                 nullsem_ok, outputsem_ok, log_ok, heap_ok, names_after_heap_ok, table_ok,
                 ct_names_ok, ct_defaults_ok, esp_ok, size);
    }
    tmnf_win32_set_log(NULL, 0);
    t_d3dx_guest_end(temp, saved_base, saved_size);
    return pass;
}


/* Local HTTP server used by the WININET self-test (loopback only). */
static volatile int g_wi_test_srv_stop = 0;
static int g_wi_test_srv_fd = -1;
static int win_text_contains_ci(const char *hay, const char *needle) {
    if (!hay || !needle || !needle[0]) return 0;
    size_t nlen = strlen(needle);
    for (const char *p = hay; *p; p++) {
        if (strncasecmp(p, needle, nlen) == 0) return 1;
    }
    return 0;
}
static void wi_test_srv_send(int fd, const char *s) {
    size_t len = strlen(s);
    size_t off = 0u;
    while (off < len) {
        ssize_t n = send(fd, s + off, len - off, 0);
        if (n <= 0) break;
        off += (size_t)n;
    }
}
static void *wi_test_server_main(void *arg) {
    (void)arg;
    while (!g_wi_test_srv_stop) {
        struct pollfd pfd;
        pfd.fd = g_wi_test_srv_fd;
        pfd.events = POLLIN;
        pfd.revents = 0;
        int pr = poll(&pfd, 1, 100);
        if (pr <= 0) continue;
        int cfd = accept(g_wi_test_srv_fd, NULL, NULL);
        if (cfd < 0) continue;
        struct timeval tv;
        tv.tv_sec = 2;
        tv.tv_usec = 0;
        setsockopt(cfd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        char buf[4096];
        size_t len = 0u;
        while (len + 1u < sizeof(buf)) {
            ssize_t n = recv(cfd, buf + len, sizeof(buf) - 1u - len, 0);
            if (n <= 0) break;
            len += (size_t)n;
            buf[len] = '\0';
            if (strstr(buf, "\r\n\r\n")) break;
        }
        char *hdr_end = strstr(buf, "\r\n\r\n");
        size_t hlen = hdr_end ? (size_t)(hdr_end - buf) + 4u : len;
        size_t want = 0u;
        /* Locate the Content-Length header value case-insensitively. */
        char *scan = buf;
        while ((scan = strchr(scan, '\n')) != NULL) {
            scan++;
            if (strncasecmp(scan, "Content-Length:", 15u) == 0) {
                char *clp = scan + 15;
                while (*clp == ' ' || *clp == '\t') clp++;
                want = (size_t)atoi(clp);
                break;
            }
        }
        while (len < hlen + want && len + 1u < sizeof(buf)) {
            ssize_t n = recv(cfd, buf + len, sizeof(buf) - 1u - len, 0);
            if (n <= 0) break;
            len += (size_t)n;
            buf[len] = '\0';
        }
        const char *body = (hdr_end && len >= hlen) ? buf + hlen : "";
        if (strncmp(buf, "POST /echo", 10u) == 0) {
            if (strcmp(body, "alpha=1") == 0) {
                wi_test_srv_send(cfd, "HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\nX-Reply: echo\r\nContent-Length: 7\r\nConnection: close\r\n\r\npost-ok");
            } else {
                wi_test_srv_send(cfd, "HTTP/1.1 400 Bad Request\r\nContent-Length: 7\r\nConnection: close\r\n\r\nbadbody");
            }
        } else if (strncmp(buf, "GET /hello", 10u) == 0) {
            wi_test_srv_send(cfd, "HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\nX-Reply: yes\r\nContent-Length: 12\r\nConnection: close\r\n\r\nhello native");
        } else if (strncmp(buf, "GET /long", 9u) == 0) {
            wi_test_srv_send(cfd, "HTTP/1.1 200 Reason Phrase Long Enough To Exceed The Old Raw Header Budget With Ease\r\nContent-Type: text/plain\r\nX-Long: abcdefghij\r\nContent-Length: 8\r\nConnection: close\r\n\r\nlongbody");
        } else {
            wi_test_srv_send(cfd, "HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
        }
        close(cfd);
    }
    return NULL;
}
static uint32_t wi_test_call(uint32_t thunk, const uint32_t *args, int nargs, CpuState *c) {
    uint32_t esp = 0x00100000u;
    gw32(esp, 0x00001000u);
    for (int i = 0; i < nargs; i++) gw32(esp + 4u + (uint32_t)i * 4u, args ? args[i] : 0u);
    gw32(esp + 4u + (uint32_t)nargs * 4u, 0xCAFEBABEu);
    memset(c, 0, sizeof(*c));
    c->gpr[REG_ESP] = esp;
    (void)tmnf_win32_thunk(NULL, c, (thunk - THUNK_BASE_ADDR) / THUNK_STRIDE);
    return c->gpr[REG_EAX];
}
static int wi_test_stack_ok(const CpuState *c, int nargs) {
    return (c->gpr[REG_ESP] == 0x00100000u + 4u + (uint32_t)nargs * 4u &&
            gr32(0x00100000u + 4u + (uint32_t)nargs * 4u) == 0xCAFEBABEu) ? 1 : 0;
}

/* 0.16.64: WININET imports use exact stdcall arg counts and run real HTTP
 * against a loopback test server: async callback flow (HANDLE_CREATED and
 * REQUEST_COMPLETE), headers/body queries, chunked-like reads and a
 * synchronous POST. */
int tmnf_win32_wininet_self_test(char *log, size_t log_cap) {
    if (log && log_cap > 0u) log[0] = '\0';
    uint8_t *saved_base = NULL;
    uint32_t saved_size = 0u;
    uint8_t *temp = t_d3dx_guest_begin(&saved_base, &saved_size);
    if (!temp) {
        if (log && log_cap > 0u) snprintf(log, log_cap, "WININET self-test FAIL: no temp guest memory");
        return 0;
    }
    static char wlog[32768];
    wlog[0] = '\0';
    tmnf_win32_set_log(wlog, sizeof(wlog));

    int listen_fd = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in sin;
    memset(&sin, 0, sizeof(sin));
    sin.sin_family = AF_INET;
    sin.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    sin.sin_port = 0;
    int server_ok = 0;
    int port = 0;
    pthread_t srv_thread;
    if (listen_fd >= 0) {
        int one = 1;
        setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
        if (bind(listen_fd, (struct sockaddr *)&sin, sizeof(sin)) == 0 && listen(listen_fd, 8) == 0) {
            socklen_t slen = sizeof(sin);
            if (getsockname(listen_fd, (struct sockaddr *)&sin, &slen) == 0) port = ntohs(sin.sin_port);
            g_wi_test_srv_fd = listen_fd;
            g_wi_test_srv_stop = 0;
            if (port > 0 && pthread_create(&srv_thread, NULL, wi_test_server_main, NULL) == 0) server_ok = 1;
        }
        if (!server_ok) close(listen_fd);
    }

    uint32_t th_check = tmnf_win32_register_import("WININET.dll", "InternetCheckConnectionA");
    uint32_t th_state = tmnf_win32_register_import("WININET.dll", "InternetGetConnectedState");
    uint32_t th_open = tmnf_win32_register_import("WININET.dll", "InternetOpenA");
    uint32_t th_close = tmnf_win32_register_import("WININET.dll", "InternetCloseHandle");
    uint32_t th_read = tmnf_win32_register_import("WININET.dll", "InternetReadFile");
    uint32_t th_read_ex = tmnf_win32_register_import("WININET.dll", "InternetReadFileExA");
    uint32_t th_attempt = tmnf_win32_register_import("WININET.dll", "InternetAttemptConnect");
    uint32_t th_connect = tmnf_win32_register_import("WININET.dll", "InternetConnectA");
    uint32_t th_http_open = tmnf_win32_register_import("WININET.dll", "HttpOpenRequestA");
    uint32_t th_http_send = tmnf_win32_register_import("WININET.dll", "HttpSendRequestA");
    uint32_t th_query_info = tmnf_win32_register_import("WININET.dll", "HttpQueryInfoA");
    uint32_t th_query = tmnf_win32_register_import("WININET.dll", "InternetQueryDataAvailable");
    uint32_t th_set_cb = tmnf_win32_register_import("WININET.dll", "InternetSetStatusCallback");
    const uint32_t host_ptr = 0x00350000u, agent_ptr = 0x00350100u;
    const uint32_t url_ptr = 0x00350200u, flags_ptr = 0x00350300u;
    const uint32_t read_ptr = 0x00350304u, buf_ptr = 0x00350400u;
    const uint32_t hdr_ptr = 0x00351000u, body_ptr = 0x00351100u;
    const uint32_t num_ptr = 0x00351200u;
    guest_write_cstr(host_ptr, "127.0.0.1", 64u);
    guest_write_cstr(agent_ptr, "tmnf-test", 64u);
    char url_hello[128], url_echo[128];
    snprintf(url_hello, sizeof(url_hello), "http://127.0.0.1:%d/hello", port);
    snprintf(url_echo, sizeof(url_echo), "http://127.0.0.1:%d/echo", port);
    guest_write_cstr(url_ptr, url_hello, 128u);
    guest_write_cstr(hdr_ptr, "Accept: */*", 128u);
    guest_write_cstr(body_ptr, "alpha=1", 64u);
    const uint32_t fake_cb = 0x00359000u;
    CpuState c;
    uint32_t args[8];
    uint32_t stack_all_ok = 1;
    int check_ok = 0, state_ok = 0, attempt_ok = 0, open_ok = 0;
    int handle_created_ok = 0, send_async_ok = 0, complete_ok = 0, query_ok = 0;
    int read_ok = 0, close_ok = 0, sync_ok = 0, post_ok = 0;
    int long_ok = 0, read_ex_ok = 0;

    memset(args, 0, sizeof(args));
    args[0] = url_ptr;
    uint32_t r = wi_test_call(th_check, args, 3, &c);
    check_ok = (r == 1u && wi_test_stack_ok(&c, 3) &&
                gr32(TEB_DEFAULT_ADDR + 0x34u) == 0u) ? 1 : 0;
    stack_all_ok &= wi_test_stack_ok(&c, 3);
    gw32(flags_ptr, 0xDEADBEEFu);
    args[0] = flags_ptr; args[1] = 0u;
    r = wi_test_call(th_state, args, 2, &c);
    state_ok = (r == 1u && wi_test_stack_ok(&c, 2) && gr32(flags_ptr) != 0u) ? 1 : 0;
    stack_all_ok &= wi_test_stack_ok(&c, 2);
    args[0] = 0u;
    r = wi_test_call(th_attempt, args, 1, &c);
    attempt_ok = (r == 0u && wi_test_stack_ok(&c, 1) &&
                  gr32(TEB_DEFAULT_ADDR + 0x34u) == 0u) ? 1 : 0;
    stack_all_ok &= wi_test_stack_ok(&c, 1);

    memset(args, 0, sizeof(args));
    args[0] = agent_ptr; args[1] = 0u; args[4] = 0x10000000u; /* INTERNET_FLAG_ASYNC */
    uint32_t session = wi_test_call(th_open, args, 5, &c);
    open_ok = (session != 0u && wi_test_stack_ok(&c, 5)) ? 1 : 0;
    stack_all_ok &= wi_test_stack_ok(&c, 5);
    args[0] = session; args[1] = fake_cb;
    r = wi_test_call(th_set_cb, args, 2, &c);
    int setcb_ok = (r == 0u && wi_test_stack_ok(&c, 2)) ? 1 : 0;
    stack_all_ok &= wi_test_stack_ok(&c, 2);

    memset(args, 0, sizeof(args));
    args[0] = session; args[1] = host_ptr; args[2] = (uint32_t)port; args[5] = 3u;
    uint32_t conn = wi_test_call(th_connect, args, 8, &c);
    int connect_ok = (conn != 0u && wi_test_stack_ok(&c, 8)) ? 1 : 0;
    stack_all_ok &= wi_test_stack_ok(&c, 8);

    memset(args, 0, sizeof(args));
    args[0] = conn; args[1] = url_ptr; /* "GET" placeholder overwritten below */
    guest_write_cstr(0x00352000u, "GET", 16u);
    guest_write_cstr(0x00352040u, "/hello", 64u);
    args[1] = 0x00352000u; args[2] = 0x00352040u; args[7] = 0x1234u;
    uint32_t req = wi_test_call(th_http_open, args, 8, &c);
    int http_open_ok = (req != 0u && wi_test_stack_ok(&c, 8)) ? 1 : 0;
    stack_all_ok &= wi_test_stack_ok(&c, 8);

    g_wininet_test_capture = 1;
    g_wininet_captured_count = 0;
    wininet_pump();
    if (g_wininet_captured_count >= 1 && g_wininet_captured[0].status == WININET_STATUS_HANDLE_CREATED &&
        g_wininet_captured[0].inet == req && g_wininet_captured[0].context == 0x1234u &&
        g_wininet_captured[0].result == req && g_wininet_captured[0].callback == fake_cb) {
        handle_created_ok = 1;
    }

    memset(args, 0, sizeof(args));
    args[0] = req;
    r = wi_test_call(th_http_send, args, 5, &c);
    send_async_ok = (r == 0u && wi_test_stack_ok(&c, 5) &&
                     gr32(TEB_DEFAULT_ADDR + 0x34u) == 997u) ? 1 : 0;
    stack_all_ok &= wi_test_stack_ok(&c, 5);
    for (int i = 0; i < 500; i++) {
        wininet_pump();
        if (g_wininet_captured_count >= 2 &&
            g_wininet_captured[1].status == WININET_STATUS_REQUEST_COMPLETE) break;
        usleep(10000);
    }
    if (g_wininet_captured_count >= 2 &&
        g_wininet_captured[1].status == WININET_STATUS_REQUEST_COMPLETE &&
        g_wininet_captured[1].inet == req && g_wininet_captured[1].context == 0x1234u &&
        g_wininet_captured[1].result == 1u && g_wininet_captured[1].error == 0u &&
        g_wininet_async_res_ptr && gr32(g_wininet_async_res_ptr) == 1u &&
        gr32(g_wininet_async_res_ptr + 4u) == 0u) {
        complete_ok = 1;
    }

    gw32(num_ptr, 4u);
    args[0] = req; args[1] = 19u | 0x20000000u; args[2] = flags_ptr; args[3] = num_ptr; args[4] = 0u;
    r = wi_test_call(th_query_info, args, 5, &c);
    int status_ok = (r == 1u && wi_test_stack_ok(&c, 5) && gr32(flags_ptr) == 200u) ? 1 : 0;
    stack_all_ok &= wi_test_stack_ok(&c, 5);
    gw32(num_ptr, 64u);
    args[0] = req; args[1] = 1u; args[2] = buf_ptr; args[3] = num_ptr; args[4] = 0u;
    r = wi_test_call(th_query_info, args, 5, &c);
    char ctype[64];
    ctype[0] = '\0';
    guest_cstr(buf_ptr, ctype, sizeof(ctype));
    int ctype_ok = (r == 1u && wi_test_stack_ok(&c, 5) && strcmp(ctype, "text/plain") == 0) ? 1 : 0;
    stack_all_ok &= wi_test_stack_ok(&c, 5);
    gw32(num_ptr, 256u);
    args[0] = req; args[1] = 22u; args[2] = buf_ptr; args[3] = num_ptr; args[4] = 0u;
    r = wi_test_call(th_query_info, args, 5, &c);
    char rawhdr[260];
    rawhdr[0] = '\0';
    guest_cstr(buf_ptr, rawhdr, sizeof(rawhdr));
    int raw_ok = (r == 1u && wi_test_stack_ok(&c, 5) &&
                  win_text_contains_ci(rawhdr, "x-reply: yes")) ? 1 : 0;
    stack_all_ok &= wi_test_stack_ok(&c, 5);
    args[0] = req; args[1] = flags_ptr; args[2] = 0u; args[3] = 0u;
    r = wi_test_call(th_query, args, 4, &c);
    int avail_ok = (r == 1u && wi_test_stack_ok(&c, 4) && gr32(flags_ptr) == 12u) ? 1 : 0;
    stack_all_ok &= wi_test_stack_ok(&c, 4);
    query_ok = status_ok && ctype_ok && raw_ok && avail_ok;

    gzero(buf_ptr, 64u);
    gw32(read_ptr, 0xDEADBEEFu);
    args[0] = req; args[1] = buf_ptr; args[2] = 5u; args[3] = read_ptr;
    r = wi_test_call(th_read, args, 4, &c);
    int read1 = (r == 1u && wi_test_stack_ok(&c, 4) && gr32(read_ptr) == 5u &&
                 memcmp(temp + buf_ptr, "hello", 5u) == 0) ? 1 : 0;
    gzero(buf_ptr, 64u);
    gw32(read_ptr, 0xDEADBEEFu);
    args[0] = req; args[1] = buf_ptr; args[2] = 16u; args[3] = read_ptr;
    r = wi_test_call(th_read, args, 4, &c);
    int read2 = (r == 1u && wi_test_stack_ok(&c, 4) && gr32(read_ptr) == 7u &&
                 memcmp(temp + buf_ptr, " native", 7u) == 0) ? 1 : 0;
    gw32(read_ptr, 0xDEADBEEFu);
    args[0] = req; args[1] = buf_ptr; args[2] = 16u; args[3] = read_ptr;
    r = wi_test_call(th_read, args, 4, &c);
    int read3 = (r == 1u && wi_test_stack_ok(&c, 4) && gr32(read_ptr) == 0u) ? 1 : 0;
    read_ok = read1 && read2 && read3;
    stack_all_ok &= wi_test_stack_ok(&c, 4);

    args[0] = req;
    r = wi_test_call(th_close, args, 1, &c);
    close_ok = (r == 1u && wi_test_stack_ok(&c, 1)) ? 1 : 0;
    stack_all_ok &= wi_test_stack_ok(&c, 1);
    wininet_pump();
    int closing_ok = 0;
    for (int i = 0; i < g_wininet_captured_count; i++) {
        if (g_wininet_captured[i].status == WININET_STATUS_HANDLE_CLOSING &&
            g_wininet_captured[i].inet == req && g_wininet_captured[i].context == 0x1234u) {
            closing_ok = 1;
        }
    }
    g_wininet_test_capture = 0;
    args[0] = conn;
    (void)wi_test_call(th_close, args, 1, &c);
    args[0] = session;
    (void)wi_test_call(th_close, args, 1, &c);

    /* Synchronous session: HttpSendRequestA blocks for the response and a
     * POST body reaches the server. */
    memset(args, 0, sizeof(args));
    args[0] = agent_ptr;
    uint32_t sync_session = wi_test_call(th_open, args, 5, &c);
    int sync_open = (sync_session != 0u && wi_test_stack_ok(&c, 5)) ? 1 : 0;
    memset(args, 0, sizeof(args));
    args[0] = sync_session; args[1] = host_ptr; args[2] = (uint32_t)port; args[5] = 3u;
    uint32_t sync_conn = wi_test_call(th_connect, args, 8, &c);
    int sync_connect = (sync_conn != 0u && wi_test_stack_ok(&c, 8)) ? 1 : 0;
    memset(args, 0, sizeof(args));
    args[0] = sync_conn; args[1] = 0x00352000u; args[2] = 0x00352040u;
    uint32_t sync_req = wi_test_call(th_http_open, args, 8, &c);
    int sync_http = (sync_req != 0u && wi_test_stack_ok(&c, 8)) ? 1 : 0;
    memset(args, 0, sizeof(args));
    args[0] = sync_req; args[1] = hdr_ptr; args[2] = 0xFFFFFFFFu;
    r = wi_test_call(th_http_send, args, 5, &c);
    int sync_send = (r == 1u && wi_test_stack_ok(&c, 5)) ? 1 : 0;
    gw32(num_ptr, 4u);
    args[0] = sync_req; args[1] = 19u | 0x20000000u; args[2] = flags_ptr;
    args[3] = num_ptr; args[4] = 0u;
    r = wi_test_call(th_query_info, args, 5, &c);
    int sync_status = (r == 1u && wi_test_stack_ok(&c, 5) && gr32(flags_ptr) == 200u) ? 1 : 0;
    gzero(buf_ptr, 64u);
    gw32(read_ptr, 0xDEADBEEFu);
    args[0] = sync_req; args[1] = buf_ptr; args[2] = 32u; args[3] = read_ptr;
    r = wi_test_call(th_read, args, 4, &c);
    int sync_read = (r == 1u && wi_test_stack_ok(&c, 4) && gr32(read_ptr) == 12u &&
                     memcmp(temp + buf_ptr, "hello native", 12u) == 0) ? 1 : 0;
    sync_ok = sync_open && sync_connect && sync_http && sync_send && sync_status && sync_read;
    args[0] = sync_req;
    (void)wi_test_call(th_close, args, 1, &c);

    memset(args, 0, sizeof(args));
    guest_write_cstr(0x00352000u, "POST", 16u);
    guest_write_cstr(0x00352040u, "/echo", 64u);
    args[0] = sync_conn; args[1] = 0x00352000u; args[2] = 0x00352040u;
    uint32_t post_req = wi_test_call(th_http_open, args, 8, &c);
    guest_write_cstr(0x00352100u, "Content-Type: text/plain", 128u);
    memset(args, 0, sizeof(args));
    args[0] = post_req; args[1] = 0x00352100u; args[2] = 0xFFFFFFFFu;
    args[3] = body_ptr; args[4] = 7u;
    r = wi_test_call(th_http_send, args, 5, &c);
    int post_send_ok = (r == 1u && wi_test_stack_ok(&c, 5)) ? 1 : 0;
    stack_all_ok &= wi_test_stack_ok(&c, 5);
    gzero(buf_ptr, 64u);
    gw32(read_ptr, 0xDEADBEEFu);
    args[0] = post_req; args[1] = buf_ptr; args[2] = 32u; args[3] = read_ptr;
    uint32_t rr = wi_test_call(th_read, args, 4, &c);
    post_ok = (post_send_ok && rr == 1u && wi_test_stack_ok(&c, 4) &&
               gr32(read_ptr) == 7u &&
               memcmp(temp + buf_ptr, "post-ok", 7u) == 0) ? 1 : 0;
    stack_all_ok &= wi_test_stack_ok(&c, 4);
    args[0] = post_req;
    (void)wi_test_call(th_close, args, 1, &c);

    /* The launcher's long status line and headers must fit the raw header
     * query, and InternetReadFileExA uses the 32-bit INTERNET_BUFFERS layout
     * (lpvBuffer at +20, dwBufferLength at +24, 40 bytes). */
    memset(args, 0, sizeof(args));
    guest_write_cstr(0x00352000u, "GET", 16u);
    guest_write_cstr(0x00352040u, "/long", 64u);
    args[0] = sync_conn; args[1] = 0x00352000u; args[2] = 0x00352040u;
    uint32_t long_req = wi_test_call(th_http_open, args, 8, &c);
    int long_open = (long_req != 0u && wi_test_stack_ok(&c, 8)) ? 1 : 0;
    stack_all_ok &= wi_test_stack_ok(&c, 8);
    memset(args, 0, sizeof(args));
    args[0] = long_req; args[1] = 0u; args[2] = 0u;
    r = wi_test_call(th_http_send, args, 5, &c);
    int long_send = (r == 1u && wi_test_stack_ok(&c, 5)) ? 1 : 0;
    stack_all_ok &= wi_test_stack_ok(&c, 5);
    gw32(num_ptr, 512u);
    args[0] = long_req; args[1] = 22u; args[2] = buf_ptr; args[3] = num_ptr; args[4] = 0u;
    r = wi_test_call(th_query_info, args, 5, &c);
    char longhdr[520];
    longhdr[0] = '\0';
    guest_cstr(buf_ptr, longhdr, sizeof(longhdr));
    size_t longhdr_len = strlen(longhdr);
    int long_raw = (r == 1u && wi_test_stack_ok(&c, 5) &&
                    win_text_contains_ci(longhdr, "Reason Phrase Long Enough") &&
                    win_text_contains_ci(longhdr, "x-long: abcdefghij") &&
                    win_text_contains_ci(longhdr, "content-length: 8") &&
                    longhdr_len >= 4u &&
                    memcmp(longhdr + longhdr_len - 4u, "\r\n\r\n", 4u) == 0) ? 1 : 0;
    stack_all_ok &= wi_test_stack_ok(&c, 5);
    uint32_t ib = 0x00353000u;
    gzero(ib, 40u);
    gw32(ib + 0u, 40u);
    gw32(ib + 20u, buf_ptr);
    gw32(ib + 24u, 8u);
    gw32(ib + 28u, 0u);
    gzero(buf_ptr, 32u);
    args[0] = long_req; args[1] = ib; args[2] = 0u; args[3] = 0u;
    r = wi_test_call(th_read_ex, args, 4, &c);
    int read_ex = (r == 1u && wi_test_stack_ok(&c, 4) &&
                   gr32(ib + 24u) == 8u && gr32(ib + 28u) == 0u &&
                   memcmp(temp + buf_ptr, "longbody", 8u) == 0) ? 1 : 0;
    stack_all_ok &= wi_test_stack_ok(&c, 4);
    gw32(ib + 24u, 8u);
    args[0] = long_req; args[1] = ib; args[2] = 0u; args[3] = 0u;
    r = wi_test_call(th_read_ex, args, 4, &c);
    read_ex = (read_ex && r == 1u && wi_test_stack_ok(&c, 4) && gr32(ib + 24u) == 0u) ? 1 : 0;
    stack_all_ok &= wi_test_stack_ok(&c, 4);
    long_ok = (long_open && long_send && long_raw) ? 1 : 0;
    read_ex_ok = read_ex;
    args[0] = long_req;
    (void)wi_test_call(th_close, args, 1, &c);

    args[0] = sync_conn;
    (void)wi_test_call(th_close, args, 1, &c);
    args[0] = sync_session;
    (void)wi_test_call(th_close, args, 1, &c);

    int log_ok = (strstr(wlog, "WININET InternetCheckConnectionA") != NULL &&
                  strstr(wlog, "nargs=3") != NULL &&
                  strstr(wlog, "WININET HttpSendRequestA") != NULL &&
                  strstr(wlog, "ERROR_IO_PENDING 997") != NULL &&
                  strstr(wlog, "-> 200") != NULL) ? 1 : 0;
    int pass = (server_ok && check_ok && state_ok && attempt_ok && open_ok && setcb_ok &&
                connect_ok && http_open_ok && handle_created_ok && send_async_ok &&
                complete_ok && query_ok && read_ok && close_ok && closing_ok &&
                sync_ok && post_ok && long_ok && read_ex_ok && stack_all_ok && log_ok) ? 1 : 0;
    if (log && log_cap > 0u) {
        snprintf(log, log_cap,
                 "WININET self-test %s: check3_ok=%d state_ok=%d attempt_ok=%d open_ok=%d "
                 "setcb_ok=%d connect_ok=%d httpopen_ok=%d handle_created_ok=%d "
                 "send_async_ok=%d complete_ok=%d query_ok=%d read_ok=%d close_ok=%d "
                 "closing_ok=%d sync_ok=%d post_ok=%d long_ok=%d read_ex_ok=%d "
                 "stack_ok=%u log_ok=%d",
                 pass ? "PASS" : "FAIL", check_ok, state_ok, attempt_ok, open_ok,
                 setcb_ok, connect_ok, http_open_ok, handle_created_ok,
                 send_async_ok, complete_ok, query_ok, read_ok, close_ok,
                 closing_ok, sync_ok, post_ok, long_ok, read_ex_ok, stack_all_ok, log_ok);
    }
    if (server_ok) {
        g_wi_test_srv_stop = 1;
        pthread_join(srv_thread, NULL);
        if (g_wi_test_srv_fd >= 0) close(g_wi_test_srv_fd);
        g_wi_test_srv_fd = -1;
    }
    tmnf_win32_set_log(NULL, 0);
    t_d3dx_guest_end(temp, saved_base, saved_size);
    return pass;
}

/* 0.16.29: the local profile picks the country flag avatar from the Windows
 * locale (Skins\Avatars\Flags\<ISO 3166-1 alpha-3>.dds). GetLocaleInfoW must
 * return "USA" for LOCALE_SABBREVCTRYNAME, "US" for LOCALE_SISO3166CTRYNAME
 * and "en" for LOCALE_SISO639LANGNAME, and SHGetFolderPath must return the
 * Documents folder for CSIDL_PERSONAL so the profile and avatar folders are
 * found. */
int tmnf_win32_locale_self_test(char *log, size_t log_cap) {
    if (log && log_cap > 0u) log[0] = '\0';
    uint8_t *saved_base = NULL;
    uint32_t saved_size = 0u;
    uint8_t *temp = t_d3dx_guest_begin(&saved_base, &saved_size);
    if (!temp) {
        if (log && log_cap > 0u) snprintf(log, log_cap, "Locale self-test FAIL: no temp guest memory");
        return 0;
    }
    uint32_t th_w = tmnf_win32_register_import("kernel32.dll", "GetLocaleInfoW");
    uint32_t th_a = tmnf_win32_register_import("kernel32.dll", "GetLocaleInfoA");
    uint32_t th_folder_w = tmnf_win32_register_import("shell32.dll", "SHGetFolderPathW");
    uint32_t th_folder_a = tmnf_win32_register_import("shell32.dll", "SHGetFolderPathA");
    const uint32_t buf_ptr = 0x00350000u, folder_ptr = 0x00350200u;
    const uint32_t base_esp = 0x00100000u;
    CpuState c;
    uint32_t a[8];
    char got[128];

    /* GetLocaleInfoW(0x0400, LOCALE_SABBREVCTRYNAME, buf, 32) -> "USA", pops 4. */
    memset(a, 0, sizeof(a));
    a[0] = 0x0400u; a[1] = 0x07u; a[2] = buf_ptr; a[3] = 32u;
    gw32(base_esp + 0u, 0x00001000u);
    for (int i = 0; i < 4; i++) gw32(base_esp + 4u + (uint32_t)i * 4u, a[i]);
    gw32(base_esp + 4u + 4u * 4u, 0xCAFEBABEu);
    memset(&c, 0, sizeof(c));
    c.gpr[REG_ESP] = base_esp;
    (void)tmnf_win32_thunk(NULL, &c, (th_w - THUNK_BASE_ADDR) / THUNK_STRIDE);
    got[0] = '\0';
    guest_wstr(buf_ptr, got, sizeof(got));
    int country3_ok = (c.gpr[REG_EAX] == 4u && c.gpr[REG_ESP] == base_esp + 20u &&
                       gr32(base_esp + 20u) == 0xCAFEBABEu && strcmp(got, "USA") == 0) ? 1 : 0;

    /* GetLocaleInfoW(..., LOCALE_SISO3166CTRYNAME, buf, 32) -> "US". */
    memset(a, 0, sizeof(a));
    a[0] = 0x0400u; a[1] = 0x5Au; a[2] = buf_ptr; a[3] = 32u;
    gw32(base_esp + 0u, 0x00001000u);
    for (int i = 0; i < 4; i++) gw32(base_esp + 4u + (uint32_t)i * 4u, a[i]);
    gw32(base_esp + 4u + 4u * 4u, 0xCAFEBABEu);
    memset(&c, 0, sizeof(c));
    c.gpr[REG_ESP] = base_esp;
    (void)tmnf_win32_thunk(NULL, &c, (th_w - THUNK_BASE_ADDR) / THUNK_STRIDE);
    got[0] = '\0';
    guest_wstr(buf_ptr, got, sizeof(got));
    int country2_ok = (c.gpr[REG_EAX] == 3u && c.gpr[REG_ESP] == base_esp + 20u &&
                       gr32(base_esp + 20u) == 0xCAFEBABEu && strcmp(got, "US") == 0) ? 1 : 0;

    /* GetLocaleInfoW(..., LOCALE_SISO639LANGNAME, buf, 32) -> "en". */
    a[1] = 0x59u;
    gw32(base_esp + 0u, 0x00001000u);
    for (int i = 0; i < 4; i++) gw32(base_esp + 4u + (uint32_t)i * 4u, a[i]);
    gw32(base_esp + 4u + 4u * 4u, 0xCAFEBABEu);
    memset(&c, 0, sizeof(c));
    c.gpr[REG_ESP] = base_esp;
    (void)tmnf_win32_thunk(NULL, &c, (th_w - THUNK_BASE_ADDR) / THUNK_STRIDE);
    got[0] = '\0';
    guest_wstr(buf_ptr, got, sizeof(got));
    int lang_ok = (c.gpr[REG_EAX] == 3u && c.gpr[REG_ESP] == base_esp + 20u &&
                   gr32(base_esp + 20u) == 0xCAFEBABEu && strcmp(got, "en") == 0) ? 1 : 0;

    /* GetLocaleInfoA(..., LOCALE_SABBREVCTRYNAME, buf, 32) -> "USA". */
    a[1] = 0x07u;
    gw32(base_esp + 0u, 0x00001000u);
    for (int i = 0; i < 4; i++) gw32(base_esp + 4u + (uint32_t)i * 4u, a[i]);
    gw32(base_esp + 4u + 4u * 4u, 0xCAFEBABEu);
    memset(&c, 0, sizeof(c));
    c.gpr[REG_ESP] = base_esp;
    (void)tmnf_win32_thunk(NULL, &c, (th_a - THUNK_BASE_ADDR) / THUNK_STRIDE);
    got[0] = '\0';
    guest_cstr(buf_ptr, got, sizeof(got));
    int country3_a_ok = (c.gpr[REG_EAX] == 4u && c.gpr[REG_ESP] == base_esp + 20u &&
                         gr32(base_esp + 20u) == 0xCAFEBABEu && strcmp(got, "USA") == 0) ? 1 : 0;

    /* SHGetFolderPathW(0, CSIDL_PERSONAL=5, 0, 0, buf) -> Documents, pops 5. */
    memset(a, 0, sizeof(a));
    a[1] = 5u; a[4] = folder_ptr;
    gw32(base_esp + 0u, 0x00001000u);
    for (int i = 0; i < 5; i++) gw32(base_esp + 4u + (uint32_t)i * 4u, a[i]);
    gw32(base_esp + 4u + 5u * 4u, 0xCAFEBABEu);
    memset(&c, 0, sizeof(c));
    c.gpr[REG_ESP] = base_esp;
    (void)tmnf_win32_thunk(NULL, &c, (th_folder_w - THUNK_BASE_ADDR) / THUNK_STRIDE);
    got[0] = '\0';
    guest_wstr(folder_ptr, got, sizeof(got));
    int docs_ok = (c.gpr[REG_EAX] == 0u && c.gpr[REG_ESP] == base_esp + 24u &&
                   gr32(base_esp + 24u) == 0xCAFEBABEu &&
                   strcmp(got, "C:\\Users\\Player\\Documents") == 0) ? 1 : 0;

    /* SHGetFolderPathW(0, CSIDL_APPDATA=0x1A, 0, 0, buf) -> AppData\Roaming. */
    a[1] = 0x1Au;
    gw32(base_esp + 0u, 0x00001000u);
    for (int i = 0; i < 5; i++) gw32(base_esp + 4u + (uint32_t)i * 4u, a[i]);
    gw32(base_esp + 4u + 5u * 4u, 0xCAFEBABEu);
    memset(&c, 0, sizeof(c));
    c.gpr[REG_ESP] = base_esp;
    (void)tmnf_win32_thunk(NULL, &c, (th_folder_w - THUNK_BASE_ADDR) / THUNK_STRIDE);
    got[0] = '\0';
    guest_wstr(folder_ptr, got, sizeof(got));
    int appdata_ok = (c.gpr[REG_EAX] == 0u && c.gpr[REG_ESP] == base_esp + 24u &&
                      gr32(base_esp + 24u) == 0xCAFEBABEu &&
                      strcmp(got, "C:\\Users\\Player\\AppData\\Roaming") == 0) ? 1 : 0;

    /* SHGetFolderPathA(0, CSIDL_PERSONAL=5, 0, 0, buf) -> Documents. */
    a[1] = 5u;
    gw32(base_esp + 0u, 0x00001000u);
    for (int i = 0; i < 5; i++) gw32(base_esp + 4u + (uint32_t)i * 4u, a[i]);
    gw32(base_esp + 4u + 5u * 4u, 0xCAFEBABEu);
    memset(&c, 0, sizeof(c));
    c.gpr[REG_ESP] = base_esp;
    (void)tmnf_win32_thunk(NULL, &c, (th_folder_a - THUNK_BASE_ADDR) / THUNK_STRIDE);
    got[0] = '\0';
    guest_cstr(folder_ptr, got, sizeof(got));
    int docs_a_ok = (c.gpr[REG_EAX] == 0u && c.gpr[REG_ESP] == base_esp + 24u &&
                     gr32(base_esp + 24u) == 0xCAFEBABEu &&
                     strcmp(got, "C:\\Users\\Player\\Documents") == 0) ? 1 : 0;

    int pass = (country3_ok && country2_ok && lang_ok && country3_a_ok &&
                docs_ok && appdata_ok && docs_a_ok) ? 1 : 0;
    if (log && log_cap > 0u) {
        snprintf(log, log_cap,
                 "Locale self-test %s: country3_ok=%d country2_ok=%d lang_ok=%d "
                 "country3_a_ok=%d docs_ok=%d appdata_ok=%d docs_a_ok=%d",
                 pass ? "PASS" : "FAIL", country3_ok, country2_ok, lang_ok,
                 country3_a_ok, docs_ok, appdata_ok, docs_a_ok);
    }
    tmnf_win32_set_log(NULL, 0);
    t_d3dx_guest_end(temp, saved_base, saved_size);
    return pass;
}

/* 0.16.6: the menu vs_2_0 vertex shader (VS_INPUT Position.xy, GbxSampler
 * texcoord math, vs_1_1 and vs_2_0 versions of vsMain) compiles through
 * D3DXCompileShader to vs_2_0 bytecode that translates to Metal. */
int tmnf_win32_d3dx_hlsl_vs_self_test(char *log, size_t log_cap) {
    if (log && log_cap > 0u) log[0] = '\0';
    uint8_t *saved_base = NULL;
    uint32_t saved_size = 0u;
    uint8_t *temp = t_d3dx_guest_begin(&saved_base, &saved_size);
    if (!temp) {
        if (log && log_cap > 0u) snprintf(log, log_cap, "D3DX hlsl vs self-test FAIL: no temp guest memory");
        return 0;
    }
    (void)tmnf_d3d9_direct3d_create9(0x20u);
    static char wlog[32768];
    wlog[0] = '\0';
    tmnf_win32_set_log(wlog, sizeof(wlog));
    uint32_t th_compile = tmnf_win32_register_import("d3dx9_30.dll", "D3DXCompileShader");
    static const char vs_src[] =
        "sampler2D GbxSampler : register(s0);\n"
        "struct VS_INPUT {\n"
        "    float2 Position : POSITION;\n"
        "    float2 TexCoord : TEXCOORD0;\n"
        "};\n"
        "struct VS_OUTPUT {\n"
        "    float4 Position : POSITION;\n"
        "    float2 TexCoord : TEXCOORD0;\n"
        "};\n"
        "vs_1_1 VS_OUTPUT vsMain(VS_INPUT Input) {\n"
        "    VS_OUTPUT Out = (VS_OUTPUT)0;\n"
        "    Out.Position = float4(Input.Position.xy, 0, 1);\n"
        "    Out.TexCoord = Input.TexCoord.xy;\n"
        "    return Out;\n"
        "}\n"
        "vs_2_0 VS_OUTPUT vsMain(VS_INPUT Input) {\n"
        "    VS_OUTPUT Out = (VS_OUTPUT)0;\n"
        "    float2 uv = tex2D(GbxSampler, Input.TexCoord.xy).xy;\n"
        "    Out.Position = float4(Input.Position.xy, 0, 1);\n"
        "    Out.TexCoord = uv + 0.5;\n"
        "    return Out;\n"
        "}\n";
    uint32_t src_ptr = 0x00370000u;
    uint32_t fn_main = 0x00372000u, prof = 0x00372020u;
    uint32_t pp_sh = 0x00373000u, pp_err = 0x00373004u;
    t_d3dx_puts(src_ptr, vs_src);
    t_d3dx_puts(fn_main, "vsMain");
    t_d3dx_puts(prof, "vs_2_0");
    CpuState c;
    uint32_t a[16];
    memset(a, 0, sizeof(a));
    gw32(pp_sh, 0xDEADBEEFu); gw32(pp_err, 0xDEADBEEFu);
    a[0] = src_ptr; a[1] = (uint32_t)strlen(vs_src);
    a[4] = fn_main; a[5] = prof; a[7] = pp_sh; a[8] = pp_err;
    uint32_t hr = win_self_call(&c, th_compile, a, 10);
    int esp_ok = t_d3dx_esp(&c, 10u);
    uint32_t sh_obj = gr32(pp_sh), err_obj = gr32(pp_err);
    uint32_t data_ptr = 0u, data_size = 0u;
    int compile_ok = 0, xlate_ok = 0, dcl_ok = 0, output_ok = 0, ctab_ok = 0;
    uint32_t first_tok = 0u;
    if (hr == 0u && sh_obj != 0u && sh_obj != 0xDEADBEEFu && err_obj == 0u &&
        t_d3dx_buffer_abi(sh_obj, &data_ptr, &data_size) && data_ptr != 0u && data_size >= 8u) {
        first_tok = gr32(data_ptr);
        uint32_t last = gr32(data_ptr + data_size - 4u);
        uint32_t ntok = data_size / 4u;
        if (ntok > 4096u) ntok = 4096u;
        static uint32_t host_tokens[4096];
        for (uint32_t i = 0u; i < ntok; i++) host_tokens[i] = gr32(data_ptr + i * 4u);
        int seen_pos_dcl = 0, seen_tex_dcl = 0, seen_texld = 0;
        int seen_opos = 0, seen_ot0 = 0;
        for (uint32_t i = 1u; i + 1u < ntok; i++) {
            uint32_t inst = host_tokens[i];
            uint32_t op = inst & 0xFFFFu;
            if (op == 0xFFFEu) {
                uint32_t skip = (inst >> 16) & 0x7FFFu;
                if (skip >= 1u && i + 1u < ntok && host_tokens[i + 1u] == 0x42415443u)
                    ctab_ok = 1;
                i += skip;
                continue;
            }
            if (op == 31u && i + 2u < ntok) {
                uint32_t decl = host_tokens[i + 1u];
                uint32_t reg = host_tokens[i + 2u];
                uint32_t rt = ((reg >> 28) & 7u) | ((reg >> 8) & 0x18u);
                if (rt == 1u) {
                    if ((decl & 0x1Fu) == 0u) seen_pos_dcl = 1;
                    if ((decl & 0x1Fu) == 5u) seen_tex_dcl = 1;
                }
                i += 2u;
                continue;
            }
            if (op == 66u) seen_texld = 1;
            if (op == 1u && i + 1u < ntok) {
                uint32_t dst = host_tokens[i + 1u];
                uint32_t rt = ((dst >> 28) & 7u) | ((dst >> 8) & 0x18u);
                uint32_t rn = dst & 0x7FFu;
                if (rt == 4u && rn == 0u) seen_opos = 1;
                if (rt == 6u && rn == 0u) seen_ot0 = 1;
            }
        }
        dcl_ok = (seen_pos_dcl && seen_tex_dcl && seen_texld) ? 1 : 0;
        output_ok = (seen_opos && seen_ot0) ? 1 : 0;
        compile_ok = (first_tok == 0xFFFE0200u && last == 0x0000FFFFu &&
                      ctab_ok && dcl_ok && output_ok) ? 1 : 0;
        static char msl[65536];
        char slog[512];
        slog[0] = '\0';
        msl[0] = '\0';
        int tr = tmnf_translate_dx9_shader(host_tokens, ntok, 0,
                                           msl, sizeof(msl), slog, sizeof(slog));
        xlate_ok = (tr && msl[0] != '\0' && strstr(msl, "tmnf_vertex") != NULL &&
                    strstr(msl, "u_samp0") != NULL) ? 1 : 0;
    }
    int log_ok = (strstr(wlog, "D3DXCompileShader source") != NULL &&
                  strstr(wlog, "profile=\"vs_2_0\"") != NULL &&
                  strstr(wlog, "-> S_OK bytes=") != NULL &&
                  strstr(wlog, "version=0xFFFE0200") != NULL) ? 1 : 0;
    int pass = (esp_ok && compile_ok && xlate_ok && log_ok) ? 1 : 0;
    if (log && log_cap > 0u) {
        snprintf(log, log_cap,
                 "D3DX hlsl vs self-test %s: compile_ok=%d xlate_ok=%d dcl_ok=%d output_ok=%d "
                 "ctab_ok=%d esp_ok=%d log_ok=%d hr=0x%08X version=0x%08X bytes=%u",
                 pass ? "PASS" : "FAIL", compile_ok, xlate_ok, dcl_ok, output_ok,
                 ctab_ok, esp_ok, log_ok, hr, first_tok, data_size);
    }
    tmnf_win32_set_log(NULL, 0);
    t_d3dx_guest_end(temp, saved_base, saved_size);
    return pass;
}

/* 0.16.14: HLSL vs_1_1 support and the reflect / GetFogInvIntens helpers used
 * by the game's generated menu/track shaders compile through D3DXCompileShader
 * and translate to Metal. */
int tmnf_win32_d3dx_hlsl_extra_self_test(char *log, size_t log_cap) {
    if (log && log_cap > 0u) log[0] = '\0';
    uint8_t *saved_base = NULL;
    uint32_t saved_size = 0u;
    uint8_t *temp = t_d3dx_guest_begin(&saved_base, &saved_size);
    if (!temp) {
        if (log && log_cap > 0u) snprintf(log, log_cap, "D3DX hlsl extra self-test FAIL: no temp guest memory");
        return 0;
    }
    (void)tmnf_d3d9_direct3d_create9(0x20u);
    static char wlog[65536];
    wlog[0] = '\0';
    tmnf_win32_set_log(wlog, sizeof(wlog));
    uint32_t th_compile = tmnf_win32_register_import("d3dx9_30.dll", "D3DXCompileShader");
    static const char vs_src[] =
        "struct VS_INPUT {\n"
        "    float2 Position : POSITION;\n"
        "};\n"
        "struct VS_OUTPUT {\n"
        "    float4 Position : POSITION;\n"
        "    float2 TexCoord : TEXCOORD0;\n"
        "};\n"
        "vs_1_1 VS_OUTPUT vsMain(VS_INPUT Input) {\n"
        "    VS_OUTPUT Out = (VS_OUTPUT)0;\n"
        "    Out.Position = float4(Input.Position.xy, 0, 1);\n"
        "    Out.TexCoord = Input.Position.xy * 0.5 + 0.5;\n"
        "    return Out;\n"
        "}\n";
    static const char ps_src[] =
        "struct PS_INPUT {\n"
        "    float4 Color0 : COLOR0;\n"
        "    float4 Tc : TEXCOORD0;\n"
        "};\n"
        "struct PS_OUTPUT { float4 Color : COLOR0; };\n"
        "ps_2_0 PS_OUTPUT psMain(const PS_INPUT v) {\n"
        "    PS_OUTPUT o = (PS_OUTPUT)0;\n"
        "    float3 r = reflect(v.Tc.xyz, float3(0, 0, 1));\n"
        "    float f = GetFogInvIntens(v.Color0.a);\n"
        "    o.Color = float4(r * f, 1);\n"
        "    return o;\n"
        "}\n";
    uint32_t src_ptr = 0x00370000u;
    uint32_t fn_main = 0x00372000u, prof = 0x00372020u;
    uint32_t pp_sh = 0x00373000u, pp_err = 0x00373004u;
    CpuState c;
    uint32_t a[16];
    int vs_ok = 0, ps_ok = 0, esp_ok = 1, xlate_ok = 1;
    uint32_t vs_ver = 0u, ps_ver = 0u;
    static char msl[65536];
    char slog[512];
    for (int which = 0; which < 2; which++) {
        const char *src = which == 0 ? vs_src : ps_src;
        const char *pf = which == 0 ? "vs_1_1" : "ps_2_0";
        const char *fn = which == 0 ? "vsMain" : "psMain";
        t_d3dx_puts(src_ptr, src);
        t_d3dx_puts(fn_main, fn);
        t_d3dx_puts(prof, pf);
        memset(a, 0, sizeof(a));
        gw32(pp_sh, 0xDEADBEEFu); gw32(pp_err, 0xDEADBEEFu);
        a[0] = src_ptr; a[1] = (uint32_t)strlen(src);
        a[4] = fn_main; a[5] = prof; a[7] = pp_sh; a[8] = pp_err;
        uint32_t hr = win_self_call(&c, th_compile, a, 10);
        if (!t_d3dx_esp(&c, 10u)) esp_ok = 0;
        uint32_t sh_obj = gr32(pp_sh), err_obj = gr32(pp_err);
        uint32_t data_ptr = 0u, data_size = 0u;
        int ok = 0;
        if (hr == 0u && sh_obj != 0u && sh_obj != 0xDEADBEEFu && err_obj == 0u &&
            t_d3dx_buffer_abi(sh_obj, &data_ptr, &data_size) && data_ptr != 0u && data_size >= 8u) {
            uint32_t first = gr32(data_ptr);
            uint32_t ntok = data_size / 4u;
            if (ntok > 4096u) ntok = 4096u;
            static uint32_t host_tokens[4096];
            for (uint32_t i = 0u; i < ntok; i++) host_tokens[i] = gr32(data_ptr + i * 4u);
            msl[0] = '\0';
            slog[0] = '\0';
            int tr = tmnf_translate_dx9_shader(host_tokens, ntok, which == 1,
                                               msl, sizeof(msl), slog, sizeof(slog));
            if (!tr) xlate_ok = 0;
            if (which == 0) {
                vs_ver = first;
                ok = (first == 0xFFFE0101u && tr && strstr(msl, "tmnf_vertex") != NULL) ? 1 : 0;
            } else {
                ps_ver = first;
                ok = (first == 0xFFFF0200u && tr && strstr(msl, "tmnf_fragment") != NULL) ? 1 : 0;
            }
        } else {
            xlate_ok = 0;
        }
        if (err_obj != 0u) xlate_ok = 0;
        if (which == 0) vs_ok = ok;
        else ps_ok = ok;
    }
    int log_ok = (strstr(wlog, "profile=\"vs_1_1\"") != NULL &&
                  strstr(wlog, "profile=\"ps_2_0\"") != NULL &&
                  strstr(wlog, "version=0xFFFE0101") != NULL &&
                  strstr(wlog, "unsupported HLSL function") == NULL) ? 1 : 0;
    int pass = (vs_ok && ps_ok && esp_ok && xlate_ok && log_ok) ? 1 : 0;
    if (log && log_cap > 0u) {
        snprintf(log, log_cap,
                 "D3DX hlsl extra self-test %s: vs_ok=%d ps_ok=%d esp_ok=%d xlate_ok=%d log_ok=%d "
                 "vs_version=0x%08X ps_version=0x%08X",
                 pass ? "PASS" : "FAIL", vs_ok, ps_ok, esp_ok, xlate_ok, log_ok,
                 vs_ver, ps_ver);
    }
    tmnf_win32_set_log(NULL, 0);
    t_d3dx_guest_end(temp, saved_base, saved_size);
    return pass;
}

/* 0.16.15: HLSL matrix uniforms occupy one constant register per row/column
 * (4 registers for float4x4), following constants start after them, the CTAB
 * reports matrix class/rows/cols/register count, and mul(matrix, vector)
 * reads every matrix register. */
int tmnf_win32_d3dx_hlsl_matrix_self_test(char *log, size_t log_cap) {
    if (log && log_cap > 0u) log[0] = '\0';
    uint8_t *saved_base = NULL;
    uint32_t saved_size = 0u;
    uint8_t *temp = t_d3dx_guest_begin(&saved_base, &saved_size);
    if (!temp) {
        if (log && log_cap > 0u) snprintf(log, log_cap, "D3DX hlsl matrix self-test FAIL: no temp guest memory");
        return 0;
    }
    (void)tmnf_d3d9_direct3d_create9(0x20u);
    static char wlog[65536];
    wlog[0] = '\0';
    tmnf_win32_set_log(wlog, sizeof(wlog));
    uint32_t th_compile = tmnf_win32_register_import("d3dx9_30.dll", "D3DXCompileShader");
    static const char vs_src[] =
        "float4x4 GbxCam;\n"
        "float4 GbxInfo;\n"
        "float4 GbxDay;\n"
        "struct VS_INPUT {\n"
        "    float4 Position : POSITION;\n"
        "};\n"
        "struct VS_OUTPUT {\n"
        "    float4 Position : POSITION;\n"
        "    float2 TexCoord : TEXCOORD0;\n"
        "};\n"
        "vs_2_0 VS_OUTPUT vsMain(VS_INPUT v) {\n"
        "    VS_OUTPUT o = (VS_OUTPUT)0;\n"
        "    o.Position = mul(GbxCam, float4(v.Position.xyz, 1));\n"
        "    o.TexCoord = float2(0.5 + 0.5 * (GbxInfo.x * v.Position.x), GbxDay.y);\n"
        "    return o;\n"
        "}\n";
    uint32_t src_ptr = 0x00370000u;
    uint32_t fn_main = 0x00372000u, prof = 0x00372020u;
    uint32_t pp_sh = 0x00373000u, pp_err = 0x00373004u;
    t_d3dx_puts(src_ptr, vs_src);
    t_d3dx_puts(fn_main, "vsMain");
    t_d3dx_puts(prof, "vs_2_0");
    CpuState c;
    uint32_t a[16];
    memset(a, 0, sizeof(a));
    gw32(pp_sh, 0xDEADBEEFu); gw32(pp_err, 0xDEADBEEFu);
    a[0] = src_ptr; a[1] = (uint32_t)strlen(vs_src);
    a[4] = fn_main; a[5] = prof; a[7] = pp_sh; a[8] = pp_err;
    uint32_t hr = win_self_call(&c, th_compile, a, 10);
    int esp_ok = t_d3dx_esp(&c, 10u);
    uint32_t sh_obj = gr32(pp_sh), err_obj = gr32(pp_err);
    uint32_t data_ptr = 0u, data_size = 0u;
    int compile_ok = 0, regs_ok = 0, matrix_ok = 0, xlate_ok = 0, log_ok = 0;
    uint32_t first_tok = 0u;
    if (hr == 0u && sh_obj != 0u && sh_obj != 0xDEADBEEFu && err_obj == 0u &&
        t_d3dx_buffer_abi(sh_obj, &data_ptr, &data_size) && data_ptr != 0u && data_size >= 8u) {
        first_tok = gr32(data_ptr);
        compile_ok = (first_tok == 0xFFFE0200u) ? 1 : 0;
        uint32_t ntok = data_size / 4u;
        if (ntok > 4096u) ntok = 4096u;
        static uint32_t host_tokens[4096];
        for (uint32_t i = 0u; i < ntok; i++) host_tokens[i] = gr32(data_ptr + i * 4u);
        static char msl[65536];
        char slog[512];
        slog[0] = '\0';
        msl[0] = '\0';
        int tr = tmnf_translate_dx9_shader(host_tokens, ntok, 0,
                                           msl, sizeof(msl), slog, sizeof(slog));
        matrix_ok = (tr && strstr(msl, "tmnf_vertex") != NULL &&
                     strstr(msl, "vc[1]") != NULL && strstr(msl, "vc[2]") != NULL &&
                     strstr(msl, "vc[3]") != NULL && strstr(msl, "vc[4]") != NULL) ? 1 : 0;
        xlate_ok = (tr && msl[0] != '\0') ? 1 : 0;
    }
    regs_ok = (strstr(wlog, "GbxCam=c0[4x4cm]") != NULL &&
               strstr(wlog, "GbxInfo=c4") != NULL &&
               strstr(wlog, "GbxDay=c5") != NULL) ? 1 : 0;
    log_ok = (strstr(wlog, "profile=\"vs_2_0\"") != NULL &&
              strstr(wlog, "-> S_OK bytes=") != NULL) ? 1 : 0;
    int pass = (compile_ok && regs_ok && matrix_ok && xlate_ok && log_ok && esp_ok) ? 1 : 0;
    if (log && log_cap > 0u) {
        snprintf(log, log_cap,
                 "D3DX hlsl matrix self-test %s: compile_ok=%d regs_ok=%d matrix_ok=%d xlate_ok=%d "
                 "log_ok=%d esp_ok=%d version=0x%08X",
                 pass ? "PASS" : "FAIL", compile_ok, regs_ok, matrix_ok, xlate_ok,
                 log_ok, esp_ok, first_tok);
    }
    tmnf_win32_set_log(NULL, 0);
    t_d3dx_guest_end(temp, saved_base, saved_size);
    return pass;
}



/* 0.16.17: the guest heap reuses freed blocks (HeapFree/LocalFree/GlobalFree/
 * VirtualFree MEM_RELEASE/UnmapViewOfFile and D3D9 texture retirement)
 * instead of only bumping a cursor. Checks reuse, that every allocation comes
 * back zeroed (so a recycled block behaves like the old fresh bump memory),
 * double-free safety, block size reporting, availability after frees, and that
 * VirtualFree MEM_DECOMMIT keeps the block reserved until MEM_RELEASE. */
int tmnf_win32_heap_self_test(char *log, size_t log_cap) {
    if (log && log_cap > 0u) log[0] = '\0';
    uint8_t *saved_base = g_tmnf_guest_base;
    uint32_t saved_size = g_tmnf_guest_size;
    uint32_t saved_heap = tmnf_win32_heap_mark();
    const uint32_t mem_size = 128u * 1024u * 1024u;
    uint8_t *mem = (uint8_t *)calloc(1u, mem_size);
    if (!mem) {
        if (log && log_cap > 0u) snprintf(log, log_cap, "Win32 heap self-test FAIL: no temp guest memory");
        return 0;
    }
    g_tmnf_guest_base = mem;
    g_tmnf_guest_size = mem_size;
    tmnf_win32_reset(NULL);
    tmnf_win32_heap_rewind(0u);
    int reuse_ok = 0, zero_ok = 0, double_free_ok = 0, size_ok = 0, avail_ok = 0;
    int decommit_ok = 0, release_ok = 0, coalesce_ok = 0, nocap_ok = 0, window_ok = 0;
    uint32_t a = tmnf_win32_heap_alloc(64u, 1);
    uint32_t b = tmnf_win32_heap_alloc(256u, 1);
    if (a && b && a != b) {
        gw32(a, 0xA5A5A5A5u);
        uint32_t before = tmnf_win32_heap_available();
        tmnf_win32_heap_free(a);
        tmnf_win32_heap_free(a); /* double free must be ignored */
        uint32_t c = tmnf_win32_heap_alloc(64u, 0);
        reuse_ok = (c == a) ? 1 : 0;
        zero_ok = (c == a && gr32(c) == 0u) ? 1 : 0;
        double_free_ok = (c == a) ? 1 : 0;
        size_ok = (c == a && heap_size_of(c) == 64u) ? 1 : 0;
        tmnf_win32_heap_free(b);
        uint32_t after = tmnf_win32_heap_available();
        uint32_t d = tmnf_win32_heap_alloc(256u, 1);
        avail_ok = (d == b && after > before) ? 1 : 0;
        if (d) tmnf_win32_heap_free(d);
        tmnf_win32_heap_free(c);
        tmnf_win32_heap_free(0x00001234u); /* foreign pointer must be ignored */
    }
    {
        uint32_t th_va = tmnf_win32_register_import("KERNEL32.dll", "VirtualAlloc");
        uint32_t th_vf = tmnf_win32_register_import("KERNEL32.dll", "VirtualFree");
        CpuState cpu;
        uint32_t args[4];
        args[0] = 0u; args[1] = 4096u; args[2] = 0x3000u; args[3] = 4u;
        uint32_t p = win_self_call(&cpu, th_va, args, 4);
        if (p) {
            gw32(p, 0x12345678u);
            args[0] = p; args[1] = 4096u; args[2] = 0x4000u; /* MEM_DECOMMIT */
            (void)win_self_call(&cpu, th_vf, args, 3);
            int cleared = (gr32(p) == 0u) ? 1 : 0;
            uint32_t q = tmnf_win32_heap_alloc(4096u, 1);
            decommit_ok = (cleared && q && q != p) ? 1 : 0;
            gw32(p, 0x87654321u); /* game reuses its still-reserved pages */
            args[0] = p; args[1] = 0u; args[2] = 0x8000u; /* MEM_RELEASE */
            (void)win_self_call(&cpu, th_vf, args, 3);
            uint32_t r = tmnf_win32_heap_alloc(4096u, 1);
            release_ok = (r == p && gr32(p) == 0u) ? 1 : 0;
            if (q) tmnf_win32_heap_free(q);
            if (r) tmnf_win32_heap_free(r);
        }
    }
    {
        /* 0.16.31: free neighbors merge and a larger request reuses the merged
         * block instead of bumping past it. */
        tmnf_win32_heap_rewind(0u);
        uint32_t x = tmnf_win32_heap_alloc(64u, 1);
        uint32_t y = tmnf_win32_heap_alloc(64u, 1);
        uint32_t z = tmnf_win32_heap_alloc(64u, 1);
        uint32_t guard = tmnf_win32_heap_alloc(64u, 1);
        if (x && y && z && guard) {
            tmnf_win32_heap_free(x);
            tmnf_win32_heap_free(y);
            tmnf_win32_heap_free(z);
            uint32_t big = tmnf_win32_heap_alloc(160u, 1);
            coalesce_ok = (big == x) ? 1 : 0;
            if (big) tmnf_win32_heap_free(big);
            tmnf_win32_heap_free(guard);
        }
    }
    {
        /* 0.16.31: more than 4096 disjoint free blocks must all stay tracked
         * (the old fixed free list dropped frees past 4096), and freeing the
         * rest must coalesce back into one top block. */
        enum { NOCAP_BLOCKS = 8200 };
        static uint32_t blocks[NOCAP_BLOCKS];
        tmnf_win32_heap_rewind(0u);
        uint32_t base_avail = tmnf_win32_heap_available();
        uint32_t guard = tmnf_win32_heap_alloc(64u, 1);
        int all = guard ? 1 : 0;
        for (int i = 0; i < NOCAP_BLOCKS; i++) {
            blocks[i] = 0u;
            if (!all) continue;
            blocks[i] = tmnf_win32_heap_alloc(64u, 1);
            if (!blocks[i]) all = 0;
        }
        if (all) {
            for (int i = 0; i < NOCAP_BLOCKS; i += 2) tmnf_win32_heap_free(blocks[i]);
            uint32_t after_evens = tmnf_win32_heap_available();
            uint64_t live_after_evens = (uint64_t)(NOCAP_BLOCKS / 2) * 80ULL + 80ULL;
            int evens_ok = ((uint64_t)base_avail - live_after_evens == after_evens) ? 1 : 0;
            for (int i = 1; i < NOCAP_BLOCKS; i += 2) tmnf_win32_heap_free(blocks[i]);
            uint32_t after_all = tmnf_win32_heap_available();
            int all_ok = (after_all == base_avail - 80u) ? 1 : 0;
            nocap_ok = (evens_ok && all_ok) ? 1 : 0;
            tmnf_win32_heap_free(guard);
        }
    }
    {
        /* 0.16.32: the 128 MB self-test guest must have a 95 MB heap window
         * (0x02000000..0x07F00000), not the old 16 MB, so one 32 MB request
         * fits and freeing it restores the whole window. */
        tmnf_win32_heap_rewind(0u);
        uint32_t base_avail = tmnf_win32_heap_available();
        uint32_t big = tmnf_win32_heap_alloc(32u * 1024u * 1024u, 1);
        if (big) {
            uint32_t after_alloc = tmnf_win32_heap_available();
            tmnf_win32_heap_free(big);
            uint32_t after_free = tmnf_win32_heap_available();
            window_ok = (base_avail >= 32u * 1024u * 1024u &&
                         after_alloc <= base_avail - 32u * 1024u * 1024u &&
                         after_free == base_avail) ? 1 : 0;
        }
    }
    int realloc_ok = 0;
    {
        /* 0.16.69: the launcher's MFC code builds its maps with LocalReAlloc;
         * the old stub returned null and threw a memory exception during
         * startup. Growing and shrinking must keep the old bytes. */
        uint32_t th_lra = tmnf_win32_register_import("KERNEL32.dll", "LocalReAlloc");
        uint32_t th_gra = tmnf_win32_register_import("KERNEL32.dll", "GlobalReAlloc");
        CpuState cpu;
        uint32_t args[4];
        tmnf_win32_heap_rewind(0u);
        args[0] = 0u; args[1] = 8u; args[2] = 0x0002u;
        uint32_t p = win_self_call(&cpu, th_lra, args, 3);
        if (p) {
            gw32(p, 0x11223344u);
            gw32(p + 4u, 0x55667788u);
            args[0] = p; args[1] = 64u; args[2] = 0x0002u;
            uint32_t grown = win_self_call(&cpu, th_lra, args, 3);
            int grow_ok = (grown && gr32(grown) == 0x11223344u && gr32(grown + 4u) == 0x55667788u &&
                           heap_size_of(grown) == 64u) ? 1 : 0;
            uint32_t shrunk = 0;
            if (grown) {
                args[0] = grown; args[1] = 16u; args[2] = 0x0002u;
                shrunk = win_self_call(&cpu, th_gra, args, 3);
            }
            int shrink_ok = (shrunk && gr32(shrunk) == 0x11223344u &&
                             gr32(shrunk + 4u) == 0x55667788u && heap_size_of(shrunk) == 16u) ? 1 : 0;
            if (shrunk) {
                args[0] = shrunk; args[1] = 0u; args[2] = 0x0040u;
                uint32_t freed = win_self_call(&cpu, th_gra, args, 3);
                args[0] = 0u; args[1] = 8u; args[2] = 0x0040u;
                uint32_t fresh = win_self_call(&cpu, th_gra, args, 3);
                realloc_ok = (grow_ok && shrink_ok && freed == 0u && fresh != 0u) ? 1 : 0;
                if (fresh) tmnf_win32_heap_free(fresh);
            }
        }
        tmnf_win32_heap_rewind(0u);
    }
    int pass = (reuse_ok && zero_ok && double_free_ok && size_ok && avail_ok &&
                decommit_ok && release_ok && coalesce_ok && nocap_ok && window_ok &&
                realloc_ok) ? 1 : 0;
    if (log && log_cap > 0u) {
        snprintf(log, log_cap,
                 "Win32 heap self-test %s: reuse_ok=%d zero_ok=%d double_free_ok=%d "
                 "size_ok=%d avail_ok=%d decommit_ok=%d release_ok=%d "
                 "coalesce_ok=%d nocap_ok=%d window_ok=%d realloc_ok=%d",
                 pass ? "PASS" : "FAIL", reuse_ok, zero_ok, double_free_ok, size_ok,
                 avail_ok, decommit_ok, release_ok, coalesce_ok, nocap_ok, window_ok,
                 realloc_ok);
    }
    tmnf_win32_reset(NULL);
    g_tmnf_guest_base = saved_base;
    g_tmnf_guest_size = saved_size;
    tmnf_win32_heap_rewind(saved_heap);
    free(mem);
    return pass;
}


/* 0.16.58: HLSL wrapper functions whose parameter name differs from the
 * called function's, struct fields with array dimensions (float2 TcSamples[4]
 * : TEXCOORD0 becoming four consecutive TEXCOORD outputs), constant locals
 * initialized from a global vector component, and ps_1_4 texld's two
 * operands. These were the shader failures logged while starting a map. */
static int t_d3dx_sem_has(const TmnfD3dxSemantic *sem, uint32_t n,
                          uint32_t usage, uint32_t index) {
    for (uint32_t i = 0u; i < n; i++) {
        if (sem[i].usage == usage && sem[i].usage_index == index) return 1;
    }
    return 0;
}

int tmnf_win32_d3dx_hlsl_wrapper_self_test(char *log, size_t log_cap) {
    if (log && log_cap > 0u) log[0] = '\0';
    static uint32_t tokens[4096];
    uint32_t count = 0u;
    char elog[256];
    int wrapper_ok = 0, vsarray_ok = 0, vsoutputs_ok = 0, ps14_ok = 0, light_ok = 0;

    static const char ps_src[] =
        "struct PS_INPUT { float2 TcCopy : TEXCOORD0; };\n"
        "struct PS_OUTPUT { float4 Color : COLOR0; };\n"
        "sampler2D MapCopy;\n"
        "float4 HdrExp = float4(1, 0.5, 0.5, 1);\n"
        "PS_OUTPUT Main(const PS_INPUT v) {\n"
        "    PS_OUTPUT Output = (PS_OUTPUT)0;\n"
        "    const float Radius = HdrExp.x;\n"
        "    const float2 Offset01 = HdrExp.yz;\n"
        "    float2 tc = v.TcCopy - Offset01;\n"
        "    Output.Color = tex2D(MapCopy, tc) * Radius;\n"
        "    return Output;\n"
        "}\n"
        "ps_2_0 PS_OUTPUT psMain(const PS_INPUT p) {return Main(p);}\n";
    elog[0] = '\0';
    int ok = tmnf_d3dx_compile_hlsl_to_tokens(ps_src, (uint32_t)strlen(ps_src),
                                              "psMain", "ps_2_0", tokens, 4096u,
                                              &count, elog, sizeof(elog));
    if (ok && count > 1u && tokens[0] == 0xFFFF0200u) {
        TmnfD3dxSemantic sem[16];
        uint32_t n = 16u;
        if (tmnf_d3dx_shader_output_semantics(tokens, count, sem, &n) && n >= 1u)
            wrapper_ok = t_d3dx_sem_has(sem, n, 10u, 0u) ? 1 : 0;
    }

    static const char vs_src[] =
        "struct VS_INPUT {\n"
        "    float4 Position : POSITION0;\n"
        "    float4 TexCoord0 : TEXCOORD0;\n"
        "};\n"
        "struct VS_OUTPUT {\n"
        "    float4 Position : POSITION0;\n"
        "    float2 TcSamples[4] : TEXCOORD0;\n"
        "};\n"
        "const float4x4 GbxVisualPrCamera;\n"
        "const float4x2 GbxVTexCoordToTexCoord0;\n"
        "const float4x2 GbxVTexCoordToTexCoord1;\n"
        "const float4x2 GbxVTexCoordToTexCoord2;\n"
        "const float4x2 GbxVTexCoordToTexCoord3;\n"
        "VS_OUTPUT Main(const VS_INPUT v) {\n"
        "    VS_OUTPUT Output = (VS_OUTPUT)0;\n"
        "    Output.Position = mul(v.Position, GbxVisualPrCamera);\n"
        "    Output.TcSamples[0] = mul(v.TexCoord0, GbxVTexCoordToTexCoord0);\n"
        "    Output.TcSamples[1] = mul(v.TexCoord0, GbxVTexCoordToTexCoord1);\n"
        "    Output.TcSamples[2] = mul(v.TexCoord0, GbxVTexCoordToTexCoord2);\n"
        "    Output.TcSamples[3] = mul(v.TexCoord0, GbxVTexCoordToTexCoord3);\n"
        "    return Output;\n"
        "}\n"
        "vs_1_1 VS_OUTPUT vsMain(const VS_INPUT v) {return Main(v);}\n";
    count = 0u;
    elog[0] = '\0';
    ok = tmnf_d3dx_compile_hlsl_to_tokens(vs_src, (uint32_t)strlen(vs_src),
                                          "vsMain", "vs_1_1", tokens, 4096u,
                                          &count, elog, sizeof(elog));
    if (ok && count > 1u && tokens[0] == 0xFFFE0101u) {
        vsarray_ok = 1;
        TmnfD3dxSemantic sem[16];
        uint32_t n = 16u;
        if (tmnf_d3dx_shader_output_semantics(tokens, count, sem, &n) &&
            n == 5u && t_d3dx_sem_has(sem, n, 0u, 0u) &&
            t_d3dx_sem_has(sem, n, 5u, 0u) && t_d3dx_sem_has(sem, n, 5u, 1u) &&
            t_d3dx_sem_has(sem, n, 5u, 2u) && t_d3dx_sem_has(sem, n, 5u, 3u)) {
            vsoutputs_ok = 1;
        }
    }

    static const char ps14_src[] =
        "ps_1_4\n"
        "texld r0, t0\n"
        "texcrd r1.xyzw, t1\n"
        "phase\n"
        "texld r1, r1_dz\n"
        "/* block comment\n"
        "add_x2 r0, c0, c0\n"
        "*/\n"
        "mov r0.rgb, r0\n";
    count = 0u;
    elog[0] = '\0';
    ok = tmnf_d3dx_assemble_shader(ps14_src, (uint32_t)strlen(ps14_src),
                                   tokens, 4096u, &count, elog, sizeof(elog));
    ps14_ok = (ok && count > 1u && tokens[0] == 0xFFFF0104u) ? 1 : 0;

    static const char light_src[] =
        "#define TEST_DEFINE\n"
        "const float4 GbxLightAmbient;\n"
        "const float4 GbxLightDirRgb0;\n"
        "const float4 GbxLightDirDir0;\n"
        "const float4 GbxVisualToFogTnL;\n"
        "const float4 TestConst : register(c0) = float4(1,1,1,1);\n"
        "struct VS_INPUT { float4 Position : POSITION; float3 Normal : NORMAL; };\n"
        "struct VS_OUTPUT { float4 Position : POSITION; float4 Color0 : COLOR0; float Fog : FOG; };\n"
        "#ifdef TEST_DEFINE\n"
        "#define PRELIGHT Output.Color0.rgb = LightAD_Dir1(v.Normal);\n"
        "#endif\n"
        "vs_1_1 VS_OUTPUT vsMain(const VS_INPUT v) {\n"
        "    VS_OUTPUT Output = (VS_OUTPUT)0;\n"
        "    PRELIGHT\n"
        "    Output.Position = v.Position;\n"
        "    Output.Fog = mul(v.Position, GbxVisualToFogTnL);\n"
        "    return Output;\n"
        "}\n";
    count = 0u;
    elog[0] = '\0';
    ok = tmnf_d3dx_compile_hlsl_to_tokens(light_src, (uint32_t)strlen(light_src),
                                          "vsMain", "vs_1_1", tokens, 4096u,
                                          &count, elog, sizeof(elog));
    light_ok = (ok && count > 1u && tokens[0] == 0xFFFE0101u) ? 1 : 0;

    int pass = (wrapper_ok && vsarray_ok && vsoutputs_ok && ps14_ok && light_ok) ? 1 : 0;
    if (log && log_cap > 0u) {
        snprintf(log, log_cap,
                 "D3DX hlsl wrapper self-test %s: wrapper_ok=%d vsarray_ok=%d "
                 "vsoutputs_ok=%d ps14_ok=%d light_ok=%d",
                 pass ? "PASS" : "FAIL", wrapper_ok, vsarray_ok, vsoutputs_ok, ps14_ok,
                 light_ok);
    }
    return pass;
}