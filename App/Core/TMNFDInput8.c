#include "TMNFDInput8.h"
#include "TMNFWin32.h"
#include "TMNFCore.h"
#include "tmnf_guest.h"
#include "x86_core.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <time.h>

#define DINPUT_MAGIC       0x44494E38u
#define DINPUT_STUB_BASE   0x000A2000u
#define DINPUT_STUB_DEV    0x000A2200u
#define DINPUT_VTABLE      0x000A2100u
#define DINPUT_DEV_VTABLE  0x000A2300u
#define DINPUT_OBJ         0x000A2400u
#define DINPUT_OBJ_MOUSE   0x000A2440u
#define DINPUT_OBJ_KEYBOARD 0x000A2480u
#define DINPUT_STUB_STRIDE 8u
/* 0.16.24: guest scratch for one DIDEVICEOBJECTINSTANCEW (576 bytes) passed to
 * the game's EnumObjects callback (right after the DirectInput objects). */
#define DINPUT_DDOI_SCRATCH 0x000A2600u

/* 0.16.24: buffered DirectInput events (GetDeviceData). The bridge appends
 * events on state changes; the game reads them back in order. */
#define DINPUT_QUEUE_MAX 256
typedef struct {
    uint32_t ofs;
    uint32_t data;
    uint32_t ts;
    uint32_t seq;
} DiEvent;

static int g_di_created = 0;
static int g_di_devices = 0;
static uint8_t g_di_keys[256];
static uint8_t g_di_buttons[8];
static int32_t g_di_dx = 0;
static int32_t g_di_dy = 0;
static float g_di_pointer_x = 0.5f;
static float g_di_pointer_y = 0.5f;
static DiEvent g_kb_queue[DINPUT_QUEUE_MAX];
static int g_kb_head = 0;
static int g_kb_count = 0;
static DiEvent g_mouse_queue[DINPUT_QUEUE_MAX];
static int g_mouse_head = 0;
static int g_mouse_count = 0;
static uint32_t g_event_seq = 1u;
static int g_di_state_logs = 0;
static int g_di_data_logs = 0;
static int g_di_enum_logs = 0;
/* 0.16.59: the input overlay writes this state on the main thread while the
 * game's frame loop polls it on its own queue; every access is serialized. */
static pthread_mutex_t g_di_lock = PTHREAD_MUTEX_INITIALIZER;

/* Standard DirectInput keyboard scan codes and names. */
static const struct { uint8_t dik; const char *name; } k_dik_names[] = {
    { 0x01, "Escape" }, { 0x02, "1" }, { 0x03, "2" }, { 0x04, "3" },
    { 0x05, "4" }, { 0x06, "5" }, { 0x07, "6" }, { 0x08, "7" },
    { 0x09, "8" }, { 0x0A, "9" }, { 0x0B, "0" }, { 0x0C, "-" },
    { 0x0D, "=" }, { 0x0E, "Backspace" }, { 0x0F, "Tab" },
    { 0x10, "Q" }, { 0x11, "W" }, { 0x12, "E" }, { 0x13, "R" },
    { 0x14, "T" }, { 0x15, "Y" }, { 0x16, "U" }, { 0x17, "I" },
    { 0x18, "O" }, { 0x19, "P" }, { 0x1A, "[" }, { 0x1B, "]" },
    { 0x1C, "Enter" }, { 0x1D, "LControl" },
    { 0x1E, "A" }, { 0x1F, "S" }, { 0x20, "D" }, { 0x21, "F" },
    { 0x22, "G" }, { 0x23, "H" }, { 0x24, "J" }, { 0x25, "K" },
    { 0x26, "L" }, { 0x27, ";" }, { 0x28, "'" }, { 0x29, "`" },
    { 0x2A, "LShift" }, { 0x2B, "\\" },
    { 0x2C, "Z" }, { 0x2D, "X" }, { 0x2E, "C" }, { 0x2F, "V" },
    { 0x30, "B" }, { 0x31, "N" }, { 0x32, "M" }, { 0x33, "," },
    { 0x34, "." }, { 0x35, "/" }, { 0x36, "RShift" }, { 0x37, "Num *" },
    { 0x38, "LAlt" }, { 0x39, "Space" }, { 0x3A, "CapsLock" },
    { 0x3B, "F1" }, { 0x3C, "F2" }, { 0x3D, "F3" }, { 0x3E, "F4" },
    { 0x3F, "F5" }, { 0x40, "F6" }, { 0x41, "F7" }, { 0x42, "F8" },
    { 0x43, "F9" }, { 0x44, "F10" },
    { 0x47, "Num 7" }, { 0x48, "Num 8" }, { 0x49, "Num 9" }, { 0x4A, "Num -" },
    { 0x4B, "Num 4" }, { 0x4C, "Num 5" }, { 0x4D, "Num 6" }, { 0x4E, "Num +" },
    { 0x4F, "Num 1" }, { 0x50, "Num 2" }, { 0x51, "Num 3" }, { 0x52, "Num 0" },
    { 0x53, "Num ." }, { 0x57, "F11" }, { 0x58, "F12" },
    { 0x9C, "Num Enter" }, { 0x9D, "RControl" }, { 0xB8, "RAlt" },
    { 0xC7, "Home" }, { 0xC8, "Up" }, { 0xC9, "PageUp" },
    { 0xCB, "Left" }, { 0xCD, "Right" }, { 0xCF, "End" }, { 0xD0, "Down" },
    { 0xD1, "PageDown" }, { 0xD2, "Insert" }, { 0xD3, "Delete" }
};

static const char *dik_name(uint8_t dik) {
    for (size_t i = 0u; i < sizeof(k_dik_names) / sizeof(k_dik_names[0]); i++) {
        if (k_dik_names[i].dik == dik) return k_dik_names[i].name;
    }
    return NULL;
}

static uint32_t di_now_ms(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0u;
    return (uint32_t)((uint64_t)ts.tv_sec * 1000ULL + (uint64_t)ts.tv_nsec / 1000000ULL);
}

static void di_queue_push(DiEvent *queue, int *head, int *count,
                          uint32_t ofs, uint32_t data) {
    if (*count >= DINPUT_QUEUE_MAX) {
        *head = (*head + 1) % DINPUT_QUEUE_MAX;
        (*count)--;
    }
    int idx = (*head + *count) % DINPUT_QUEUE_MAX;
    queue[idx].ofs = ofs;
    queue[idx].data = data;
    queue[idx].ts = di_now_ms();
    queue[idx].seq = g_event_seq++;
    (*count)++;
}

void tmnf_dinput8_reset(void) {
    pthread_mutex_lock(&g_di_lock);
    memset(g_di_keys, 0, sizeof(g_di_keys));
    memset(g_di_buttons, 0, sizeof(g_di_buttons));
    g_di_dx = 0;
    g_di_dy = 0;
    g_di_pointer_x = 0.5f;
    g_di_pointer_y = 0.5f;
    g_kb_head = 0;
    g_kb_count = 0;
    g_mouse_head = 0;
    g_mouse_count = 0;
    g_event_seq = 1u;
    g_di_state_logs = 0;
    g_di_data_logs = 0;
    g_di_enum_logs = 0;
    g_di_created = 0;
    g_di_devices = 0;
    pthread_mutex_unlock(&g_di_lock);
}

void tmnf_dinput8_set_key(uint8_t dik, int down) {
    uint8_t val = down ? 1u : 0u;
    pthread_mutex_lock(&g_di_lock);
    if (g_di_keys[dik] != val) {
        g_di_keys[dik] = val;
        di_queue_push(g_kb_queue, &g_kb_head, &g_kb_count, (uint32_t)dik, val ? 0x80u : 0u);
    }
    pthread_mutex_unlock(&g_di_lock);
}

void tmnf_dinput8_release_all(void) {
    pthread_mutex_lock(&g_di_lock);
    for (uint32_t i = 0u; i < 256u; i++) {
        if (!g_di_keys[i]) continue;
        g_di_keys[i] = 0u;
        di_queue_push(g_kb_queue, &g_kb_head, &g_kb_count, i, 0u);
    }
    for (uint32_t b = 0u; b < 8u; b++) {
        if (!g_di_buttons[b]) continue;
        g_di_buttons[b] = 0u;
        di_queue_push(g_mouse_queue, &g_mouse_head, &g_mouse_count, 12u + b, 0u);
    }
    g_di_dx = 0;
    g_di_dy = 0;
    pthread_mutex_unlock(&g_di_lock);
}

void tmnf_dinput8_set_mouse_button(int button, int down) {
    if (button < 0 || button >= 8) return;
    uint8_t val = down ? 1u : 0u;
    pthread_mutex_lock(&g_di_lock);
    if (g_di_buttons[button] != val) {
        g_di_buttons[button] = val;
        di_queue_push(g_mouse_queue, &g_mouse_head, &g_mouse_count,
                      (uint32_t)(12 + button), val ? 0x80u : 0u);
    }
    pthread_mutex_unlock(&g_di_lock);
}

void tmnf_dinput8_set_pointer(float nx, float ny) {
    if (!(nx > 0.0f)) nx = 0.0f;
    if (nx > 1.0f) nx = 1.0f;
    if (!(ny > 0.0f)) ny = 0.0f;
    if (ny > 1.0f) ny = 1.0f;
    pthread_mutex_lock(&g_di_lock);
    g_di_pointer_x = nx;
    g_di_pointer_y = ny;
    pthread_mutex_unlock(&g_di_lock);
}

void tmnf_dinput8_move_mouse(int32_t dx, int32_t dy) {
    pthread_mutex_lock(&g_di_lock);
    g_di_dx += dx;
    g_di_dy += dy;
    if (dx != 0) di_queue_push(g_mouse_queue, &g_mouse_head, &g_mouse_count, 0u, (uint32_t)dx);
    if (dy != 0) di_queue_push(g_mouse_queue, &g_mouse_head, &g_mouse_count, 4u, (uint32_t)dy);
    pthread_mutex_unlock(&g_di_lock);
}

static uint8_t *guest_base(void) { return g_tmnf_guest_base; }
static int guest_ok(uint32_t addr, uint32_t len) {
    return g_tmnf_guest_base && addr < g_tmnf_guest_size &&
           len <= g_tmnf_guest_size - addr;
}
static uint8_t gr8(uint32_t a) {
    if (!guest_ok(a, 1u)) return 0u;
    return guest_base()[a];
}
static uint32_t gr32(uint32_t a) {
    if (!guest_ok(a, 4u)) return 0u;
    uint8_t *p = guest_base() + a;
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static uint16_t gr16(uint32_t a) {
    if (!guest_ok(a, 2u)) return 0u;
    uint8_t *p = guest_base() + a;
    return (uint16_t)(p[0] | ((uint16_t)p[1] << 8));
}
static void gw8(uint32_t a, uint8_t v) { if (guest_ok(a, 1u)) guest_base()[a] = v; }
static void gw16(uint32_t a, uint16_t v) { gw8(a, (uint8_t)v); gw8(a + 1u, (uint8_t)(v >> 8)); }
static void gw32(uint32_t a, uint32_t v) {
    gw8(a, (uint8_t)v); gw8(a + 1u, (uint8_t)(v >> 8));
    gw8(a + 2u, (uint8_t)(v >> 16)); gw8(a + 3u, (uint8_t)(v >> 24));
}
static void gzero(uint32_t a, uint32_t n) {
    if (guest_ok(a, n)) memset(guest_base() + a, 0, n);
}
static void write_wstr(uint32_t addr, const char *s, uint32_t cap) {
    if (!s || cap == 0u) return;
    uint32_t i = 0u;
    for (; i < cap - 1u && s[i]; i++) gw16(addr + i * 2u, (uint16_t)(uint8_t)s[i]);
    gw16(addr + i * 2u, 0u);
}

static void log_line(const char *fmt, ...) {
    char buf[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    tmnf_win32_log_line(buf);
}

static uint32_t com_arg(CpuState *c, int i) {
    return gr32(c->gpr[REG_ESP] + 8u + (uint32_t)i * 4u);
}
static void com_ret(CpuState *c, uint32_t nargs, uint32_t eax) {
    uint32_t esp = c->gpr[REG_ESP];
    uint32_t ret = gr32(esp);
    c->gpr[REG_EAX] = eax;
    c->gpr[REG_ESP] = esp + (nargs + 2u) * 4u;
    c->eip = ret;
}

static void build_stub(uint32_t addr, uint8_t id) {
    gw8(addr + 0u, 0x0Fu);
    gw8(addr + 1u, 0x3Fu);
    gw8(addr + 2u, id);
    gw8(addr + 3u, 0xC3u);
    gw8(addr + 4u, 0u);
    gw8(addr + 5u, 0u);
    gw8(addr + 6u, 0u);
    gw8(addr + 7u, 0u);
}

static void write_guid(uint32_t p, uint32_t d1, uint16_t d2, uint16_t d3,
                       const uint8_t d4[8]) {
    gw32(p + 0u, d1);
    gw16(p + 4u, d2);
    gw16(p + 6u, d3);
    for (int i = 0; i < 8; i++) gw8(p + 8u + (uint32_t)i, d4[i]);
}

static void dinput_init_if_needed(void) {
    if (g_di_created) return;
    g_di_created = 1;
    for (uint32_t slot = 0u; slot < 11u; slot++) {
        build_stub(DINPUT_STUB_BASE + slot * DINPUT_STUB_STRIDE, (uint8_t)(0x80u + slot));
        gw32(DINPUT_VTABLE + slot * 4u, DINPUT_STUB_BASE + slot * DINPUT_STUB_STRIDE);
    }
    for (uint32_t slot = 0u; slot < 32u; slot++) {
        build_stub(DINPUT_STUB_DEV + slot * DINPUT_STUB_STRIDE, (uint8_t)(0x80u + slot));
        gw32(DINPUT_DEV_VTABLE + slot * 4u, DINPUT_STUB_DEV + slot * DINPUT_STUB_STRIDE);
    }
    gw32(DINPUT_OBJ + 0u, DINPUT_VTABLE);
    gw32(DINPUT_OBJ + 4u, DINPUT_MAGIC);
    gw32(DINPUT_OBJ + 8u, 0u);
    gw32(DINPUT_OBJ + 12u, 0u);
    gw32(DINPUT_OBJ_MOUSE + 0u, DINPUT_DEV_VTABLE);
    gw32(DINPUT_OBJ_MOUSE + 4u, DINPUT_MAGIC);
    gw32(DINPUT_OBJ_MOUSE + 8u, 1u);
    gw32(DINPUT_OBJ_MOUSE + 12u, 0u);
    gw32(DINPUT_OBJ_MOUSE + 16u, 1u);
    gw32(DINPUT_OBJ_MOUSE + 20u, 0u);
    gw32(DINPUT_OBJ_KEYBOARD + 0u, DINPUT_DEV_VTABLE);
    gw32(DINPUT_OBJ_KEYBOARD + 4u, DINPUT_MAGIC);
    gw32(DINPUT_OBJ_KEYBOARD + 8u, 1u);
    gw32(DINPUT_OBJ_KEYBOARD + 12u, 0u);
    gw32(DINPUT_OBJ_KEYBOARD + 16u, 0u);
    gw32(DINPUT_OBJ_KEYBOARD + 20u, 1u);
}

uint32_t tmnf_dinput8_direct_input8_create(uint32_t hinst, uint32_t version,
                                          uint32_t riid_ptr, uint32_t out_ptr,
                                          uint32_t outer) {
    (void)hinst; (void)version; (void)riid_ptr; (void)outer;
    dinput_init_if_needed();
    if (out_ptr) gw32(out_ptr, DINPUT_OBJ);
    log_line("DInput8 DirectInput8Create -> IDirectInput8W 0x%08X\n", DINPUT_OBJ);
    return DINPUT_OBJ;
}

static void fill_ddoi(uint32_t p, uint32_t ofs, uint32_t dwType, const char *name, uint32_t guid_d1) {
    if (!guest_ok(p, 576u)) return;
    gzero(p, 576u);
    gw32(p + 0u, 576u);
    static const uint8_t d4[8] = { 0xBF, 0xC7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00 };
    write_guid(p + 4u, guid_d1, 0xC9F3u, 0x11CFu, d4);
    gw32(p + 20u, ofs);
    gw32(p + 24u, dwType);
    gw32(p + 28u, 0u);
    write_wstr(p + 32u, name, 260u);
}

/* 0.16.24: EnumObjects calls the game's callback with each keyboard key or
 * mouse axis/button so the game can bind them. The callback returns FALSE to
 * stop the enumeration. */
static uint32_t di_enum_keyboard(uint32_t cb, uint32_t ref) {
    uint32_t count = 0u;
    for (size_t i = 0u; i < sizeof(k_dik_names) / sizeof(k_dik_names[0]); i++) {
        uint8_t dik = k_dik_names[i].dik;
        fill_ddoi(DINPUT_DDOI_SCRATCH, dik, 0x04u | ((uint32_t)dik << 8),
                  k_dik_names[i].name, 0x55728220u);
        uint32_t args[2] = { DINPUT_DDOI_SCRATCH, ref };
        uint32_t r = tmnf_core_call_guest(cb, args, 2);
        count++;
        if (!r) break;
    }
    return count;
}

static uint32_t di_enum_one(uint32_t cb, uint32_t ref, uint32_t ofs, uint32_t dwType,
                            const char *name, uint32_t guid_d1) {
    fill_ddoi(DINPUT_DDOI_SCRATCH, ofs, dwType, name, guid_d1);
    uint32_t args[2] = { DINPUT_DDOI_SCRATCH, ref };
    return tmnf_core_call_guest(cb, args, 2);
}

static uint32_t di_enum_mouse(uint32_t cb, uint32_t ref, uint32_t flags) {
    uint32_t count = 0u;
    if (flags == 0u || (flags & 0x03u) != 0u) {
        if (!di_enum_one(cb, ref, 0u, 0x01u, "X-axis", 0xA36D02E0u)) return count + 1u;
        count++;
        if (!di_enum_one(cb, ref, 4u, 0x01u | (1u << 8), "Y-axis", 0xA36D02E1u)) return count + 1u;
        count++;
        if (!di_enum_one(cb, ref, 8u, 0x01u | (2u << 8), "Wheel", 0xA36D02E2u)) return count + 1u;
        count++;
    }
    if (flags == 0u || (flags & 0x0Cu) != 0u) {
        for (uint32_t b = 0u; b < 4u; b++) {
            char name[24];
            snprintf(name, sizeof(name), "Button %u", (unsigned)b);
            if (!di_enum_one(cb, ref, 12u + b, 0x04u | (b << 8), name, 0xA36D02F0u)) return count + 1u;
            count++;
        }
    }
    return count;
}

static void dinput_dev_method(CpuState *c, uint32_t this_ptr, uint32_t slot) {
    uint32_t is_mouse = gr32(this_ptr + 16u);
    switch (slot) {
        case 0u: { uint32_t ppv = com_arg(c, 1); if (ppv) gw32(ppv, this_ptr); com_ret(c, 2u, 0u); return; }
        case 1u: com_ret(c, 0u, 1u); return;
        case 2u: com_ret(c, 0u, 1u); return;
        case 3u: {
            uint32_t p = com_arg(c, 0);
            if (p) {
                gzero(p, 44u);
                gw32(p + 0u, 44u);
                gw32(p + 4u, 1u); /* DIDC_ATTACHED */
                gw32(p + 8u, is_mouse ? 0x12u : 0x13u);
            }
            com_ret(c, 1u, 0u);
            return;
        }
        case 4u: {
            uint32_t cb = com_arg(c, 0), ref = com_arg(c, 1), flags = com_arg(c, 2);
            uint32_t count = 0u;
            if (cb) {
                count = is_mouse ? di_enum_mouse(cb, ref, flags) : di_enum_keyboard(cb, ref);
            }
            if (g_di_enum_logs < 4) {
                g_di_enum_logs++;
                log_line("DInput8 EnumObjects(%s, cb=0x%08X, flags=0x%X) -> %u objects\n",
                         is_mouse ? "mouse" : "keyboard", cb, flags, (unsigned)count);
            }
            com_ret(c, 3u, 0u);
            return;
        }
        case 5u: com_ret(c, 2u, 0u); return;
        case 6u: com_ret(c, 2u, 0u); return;
        case 7u: com_ret(c, 0u, 0u); return;
        case 8u: com_ret(c, 0u, 0u); return;
        case 9u: {
            uint32_t cb = com_arg(c, 0), ptr = com_arg(c, 1);
            if (ptr && cb > 0u) {
                uint32_t n = cb > 256u ? 256u : cb;
                gzero(ptr, n);
                pthread_mutex_lock(&g_di_lock);
                if (is_mouse) {
                    int32_t dx = g_di_dx, dy = g_di_dy;
                    uint8_t buttons[8];
                    memcpy(buttons, g_di_buttons, sizeof(buttons));
                    uint32_t bmask = 0u;
                    for (uint32_t b = 0u; b < 8u; b++) if (buttons[b]) bmask |= 1u << b;
                    g_di_dx = 0;
                    g_di_dy = 0;
                    pthread_mutex_unlock(&g_di_lock);
                    if (cb >= 12u) {
                        gw32(ptr + 0u, (uint32_t)dx);
                        gw32(ptr + 4u, (uint32_t)dy);
                        gw32(ptr + 8u, 0u);
                    }
                    uint32_t btn_n = cb >= 20u ? 8u : (cb >= 16u ? 4u : 0u);
                    for (uint32_t b = 0u; b < btn_n; b++) {
                        gw8(ptr + 12u + b, buttons[b] ? 0x80u : 0u);
                    }
                    if ((dx != 0 || dy != 0 || bmask != 0u) && g_di_state_logs < 16) {
                        g_di_state_logs++;
                        log_line("DInput8 GetDeviceState(mouse) -> dx=%d dy=%d buttons=0x%02X\n",
                                 (int)dx, (int)dy, (unsigned)bmask);
                    }
                } else {
                    uint8_t keys[256];
                    memcpy(keys, g_di_keys, sizeof(keys));
                    pthread_mutex_unlock(&g_di_lock);
                    int first = -1;
                    for (uint32_t i = 0u; i < n; i++) {
                        if (keys[i] && first < 0) first = (int)i;
                        gw8(ptr + i, keys[i] ? 0x80u : 0u);
                    }
                    if (first >= 0 && g_di_state_logs < 16) {
                        g_di_state_logs++;
                        log_line("DInput8 GetDeviceState(keyboard) -> key down dik=0x%02X\n",
                                 (unsigned)first);
                    }
                }
            }
            com_ret(c, 2u, 0u);
            return;
        }
        case 10u: {
            uint32_t cbObj = com_arg(c, 0), outPtr = com_arg(c, 1);
            uint32_t cntPtr = com_arg(c, 2), flags = com_arg(c, 3);
            if (cbObj < 16u) cbObj = 16u;
            uint32_t req = cntPtr ? gr32(cntPtr) : 0u;
            pthread_mutex_lock(&g_di_lock);
            DiEvent *queue = is_mouse ? g_mouse_queue : g_kb_queue;
            int *head = is_mouse ? &g_mouse_head : &g_kb_head;
            int *count = is_mouse ? &g_mouse_count : &g_kb_count;
            uint32_t avail = (uint32_t)*count;
            uint32_t n = req < avail ? req : avail;
            uint32_t first_ofs = 0u, first_data = 0u;
            for (uint32_t i = 0u; i < n; i++) {
                int idx = (*head + (int)i) % DINPUT_QUEUE_MAX;
                DiEvent *e = &queue[idx];
                if (i == 0u) { first_ofs = e->ofs; first_data = e->data; }
                if (outPtr && guest_ok(outPtr + i * cbObj, 16u)) {
                    uint32_t b = outPtr + i * cbObj;
                    gw32(b + 0u, e->ofs);
                    gw32(b + 4u, e->data);
                    gw32(b + 8u, e->ts);
                    gw32(b + 12u, e->seq);
                    if (cbObj >= 20u) gw32(b + 16u, 0u);
                }
            }
            if (!(flags & 1u) && n > 0u) {
                *head = (*head + (int)n) % DINPUT_QUEUE_MAX;
                *count -= (int)n;
            }
            pthread_mutex_unlock(&g_di_lock);
            if (cntPtr) gw32(cntPtr, n);
            if (n > 0u && g_di_data_logs < 24) {
                g_di_data_logs++;
                log_line("DInput8 GetDeviceData(%s, cb=%u, flags=%u) -> %u events first ofs=0x%X data=0x%X\n",
                         is_mouse ? "mouse" : "keyboard", (unsigned)cbObj, (unsigned)flags,
                         (unsigned)n, (unsigned)first_ofs, (unsigned)first_data);
            }
            com_ret(c, 4u, 0u);
            return;
        }
        case 11u: com_ret(c, 1u, 0u); return;
        case 12u: com_ret(c, 1u, 0u); return;
        case 13u: com_ret(c, 2u, 0u); return;
        case 14u: {
            uint32_t pdidoi = com_arg(c, 0), dwObj = com_arg(c, 1), dwHow = com_arg(c, 2);
            uint32_t hr = 0x80070057u;
            if (pdidoi && guest_ok(pdidoi, 576u)) {
                if (is_mouse) {
                    if (dwObj == 0u) { fill_ddoi(pdidoi, 0u, 0x01u, "X-axis", 0xA36D02E0u); hr = 0u; }
                    else if (dwObj == 4u) { fill_ddoi(pdidoi, 4u, 0x01u | (1u << 8), "Y-axis", 0xA36D02E1u); hr = 0u; }
                    else if (dwObj == 8u) { fill_ddoi(pdidoi, 8u, 0x01u | (2u << 8), "Wheel", 0xA36D02E2u); hr = 0u; }
                    else if (dwObj >= 12u && dwObj < 20u) {
                        char name[24];
                        snprintf(name, sizeof(name), "Button %u", (unsigned)(dwObj - 12u));
                        fill_ddoi(pdidoi, dwObj, 0x04u | ((dwObj - 12u) << 8), name, 0xA36D02F0u);
                        hr = 0u;
                    } else {
                        hr = 0x80070002u;
                    }
                } else {
                    uint32_t dik = (dwHow == 2u) ? ((dwObj >> 8) & 0xFFu) : (dwObj & 0xFFu);
                    const char *name = dik_name((uint8_t)dik);
                    if (name) {
                        fill_ddoi(pdidoi, dik, 0x04u | (dik << 8), name, 0x55728220u);
                        hr = 0u;
                    } else {
                        hr = 0x80070002u;
                    }
                }
            }
            com_ret(c, 3u, hr);
            return;
        }
        case 15u: {
            uint32_t p = com_arg(c, 0);
            if (p) {
                uint32_t sz = gr32(p); if (sz < 1080u) sz = 1080u;
                gzero(p, sz > 2048u ? 1080u : sz);
                gw32(p + 0u, sz);
                static const uint8_t d4[8] = { 0xBF, 0xC7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00 };
                write_guid(p + 4u, is_mouse ? 0x6F1D2B60u : 0x6F1D2B61u, 0xD5A0u, 0x11CFu, d4);
                write_guid(p + 20u, is_mouse ? 0x6F1D2B60u : 0x6F1D2B61u, 0xD5A0u, 0x11CFu, d4);
                gw32(p + 36u, is_mouse ? 0x0212u : 0x0413u);
                write_wstr(p + 40u, is_mouse ? "Mouse" : "Keyboard", 260u);
                write_wstr(p + 560u, is_mouse ? "Mouse" : "Keyboard", 260u);
            }
            com_ret(c, 1u, 0u);
            return;
        }
        case 16u: com_ret(c, 2u, 0u); return;
        case 17u: com_ret(c, 3u, 0u); return;
        case 18u: com_ret(c, 4u, 0x80004001u); return;
        case 19u: com_ret(c, 3u, 0u); return;
        case 20u: com_ret(c, 2u, 0x80004001u); return;
        case 21u: com_ret(c, 1u, 0u); return;
        case 22u: com_ret(c, 1u, 0u); return;
        case 23u: com_ret(c, 3u, 0u); return;
        case 24u: com_ret(c, 1u, 0x80004001u); return;
        case 25u: com_ret(c, 0u, 0u); return;
        case 26u: com_ret(c, 4u, 0u); return;
        case 27u: com_ret(c, 4u, 0u); return;
        case 28u: com_ret(c, 4u, 0u); return;
        case 29u: com_ret(c, 3u, 0u); return;
        case 30u: com_ret(c, 3u, 0u); return;
        case 31u: com_ret(c, 1u, 0x80004001u); return;
        default: com_ret(c, 0u, 0u); return;
    }
}

int tmnf_dinput8_dispatch_hle(void *cpu, uint8_t id) {
    if (!guest_base() || !cpu) return 0;
    CpuState *c = (CpuState *)cpu;
    uint32_t esp = c->gpr[REG_ESP];
    uint32_t this_ptr = gr32(esp + 4u);
    uint32_t slot = (uint32_t)id - 0x80u;
    if (this_ptr == DINPUT_OBJ) {
        if (gr32(this_ptr + 4u) != DINPUT_MAGIC) return 0;
        if (slot == 0u) { uint32_t ppv = com_arg(c, 1); if (ppv) gw32(ppv, DINPUT_OBJ); com_ret(c, 2u, 0u); return 1; }
        if (slot == 1u) { com_ret(c, 0u, 1u); return 1; }
        if (slot == 2u) { com_ret(c, 0u, 1u); return 1; }
        if (slot == 3u) {
            uint32_t rguid = com_arg(c, 0), outp = com_arg(c, 1);
            uint32_t d1 = gr32(rguid);
            int is_keyboard = (d1 == 0x6F1D2B61u);
            uint32_t dev = is_keyboard ? DINPUT_OBJ_KEYBOARD : DINPUT_OBJ_MOUSE;
            if (outp) gw32(outp, dev);
            g_di_devices++;
            log_line("DInput8 CreateDevice(guid=0x%08X, keyboard=%d, mouse=%d) -> 0x%08X\n",
                     d1, is_keyboard, !is_keyboard, dev);
            com_ret(c, 3u, 0u);
            return 1;
        }
        if (slot <= 10u) {
            uint32_t nargs = slot == 4u ? 4u : (slot == 5u ? 1u : (slot == 6u ? 2u : (slot == 7u ? 2u : (slot == 8u ? 3u : (slot == 9u ? 5u : 4u)))));
            uint32_t ret = slot == 8u ? 0x80070057u : 0u;
            com_ret(c, nargs, ret);
            return 1;
        }
        return 0;
    }
    if (this_ptr == DINPUT_OBJ_MOUSE || this_ptr == DINPUT_OBJ_KEYBOARD) {
        if (gr32(this_ptr + 4u) != DINPUT_MAGIC) return 0;
        if (slot >= 32u) return 0;
        dinput_dev_method(c, this_ptr, slot);
        return 1;
    }
    return 0;
}

void tmnf_dinput8_get_info(TmnfDInputInfo *out) {
    if (!out) return;
    pthread_mutex_lock(&g_di_lock);
    out->created = g_di_created;
    out->devices = g_di_devices;
    pthread_mutex_unlock(&g_di_lock);
}

static uint32_t di_self_call(uint8_t id, uint32_t this_ptr, const uint32_t *args, int nargs) {
    CpuState c;
    memset(&c, 0, sizeof(c));
    uint32_t esp = 0x00100000u;
    gw32(esp, 0x00001000u);
    gw32(esp + 4u, this_ptr);
    for (int i = 0; i < nargs; i++) {
        gw32(esp + 8u + (uint32_t)i * 4u, args ? args[i] : 0u);
    }
    c.gpr[REG_ESP] = esp;
    (void)tmnf_dinput8_dispatch_hle(&c, id);
    return c.gpr[REG_EAX];
}

int tmnf_dinput8_self_test(char *log, size_t log_cap) {
    if (log && log_cap > 0u) log[0] = '\0';
    uint8_t *saved_base = g_tmnf_guest_base;
    uint32_t saved_size = g_tmnf_guest_size;
    uint8_t *temp = (uint8_t *)calloc(1u, 2u * 1024u * 1024u);
    if (!temp) {
        if (log && log_cap > 0u) snprintf(log, log_cap, "DInput8 self-test FAIL: no temp guest memory");
        return 0;
    }
    g_tmnf_guest_base = temp;
    g_tmnf_guest_size = 2u * 1024u * 1024u;
    tmnf_dinput8_reset();

    uint32_t out_ptr = 0x00090000u;
    (void)tmnf_dinput8_direct_input8_create(0u, 0x0800u, 0u, out_ptr, 0u);
    uint32_t dinput = gr32(out_ptr);
    uint32_t guid_addr = 0x00090100u;
    uint32_t dev_out = 0x00090110u;
    uint32_t args[3];

    gw32(guid_addr, 0x6F1D2B61u); /* GUID_SysKeyboard */
    args[0] = guid_addr; args[1] = dev_out; args[2] = 0u;
    (void)di_self_call(0x80u + 3u, dinput, args, 3);
    uint32_t kbd = gr32(dev_out);

    gw32(guid_addr, 0x6F1D2B60u); /* GUID_SysMouse */
    args[0] = guid_addr; args[1] = dev_out; args[2] = 0u;
    (void)di_self_call(0x80u + 3u, dinput, args, 3);
    uint32_t mouse = gr32(dev_out);

    int vtable_ok = (gr32(dinput + 0u) == DINPUT_VTABLE &&
                     gr32(DINPUT_VTABLE + 0u) == DINPUT_STUB_BASE &&
                     gr32(kbd + 0u) == DINPUT_DEV_VTABLE &&
                     gr32(mouse + 0u) == DINPUT_DEV_VTABLE &&
                     gr32(DINPUT_DEV_VTABLE + 0u) == DINPUT_STUB_DEV &&
                     guest_ok(DINPUT_STUB_BASE, 4u) &&
                     guest_base()[DINPUT_STUB_BASE + 0u] == 0x0Fu &&
                     guest_base()[DINPUT_STUB_BASE + 1u] == 0x3Fu &&
                     guest_base()[DINPUT_STUB_BASE + 2u] == 0x80u &&
                     guest_base()[DINPUT_STUB_BASE + 3u] == 0xC3u) ? 1 : 0;

    uint32_t kbuf = 0x00091000u;
    tmnf_dinput8_set_key(0x1Eu, 1); /* DIK_A */
    tmnf_dinput8_set_key(0x11u, 1); /* DIK_W */
    tmnf_dinput8_set_key(0x01u, 1); /* DIK_ESCAPE */
    uint32_t kargs[2];
    kargs[0] = 256u; kargs[1] = kbuf;
    (void)di_self_call(0x80u + 9u, kbd, kargs, 2);
    uint8_t dik_a = gr8(kbuf + 0x1Eu);
    uint8_t dik_w = gr8(kbuf + 0x11u);
    uint8_t dik_esc = gr8(kbuf + 0x01u);
    uint8_t dik_none = gr8(kbuf + 0x1Fu);

    uint32_t mbuf = 0x00092000u;
    tmnf_dinput8_set_mouse_button(0, 1);
    tmnf_dinput8_set_mouse_button(2, 1);
    tmnf_dinput8_move_mouse(12, -5);
    tmnf_dinput8_set_pointer(0.25f, 0.75f);
    uint32_t margs[2];
    margs[0] = 20u; margs[1] = mbuf;
    (void)di_self_call(0x80u + 9u, mouse, margs, 2);
    int32_t lx1 = (int32_t)gr32(mbuf + 0u);
    int32_t ly1 = (int32_t)gr32(mbuf + 4u);
    int32_t lz1 = (int32_t)gr32(mbuf + 8u);
    uint8_t mb0 = gr8(mbuf + 12u);
    uint8_t mb1 = gr8(mbuf + 13u);
    uint8_t mb2 = gr8(mbuf + 14u);
    uint8_t mb3 = gr8(mbuf + 15u);
    (void)di_self_call(0x80u + 9u, mouse, margs, 2);
    int32_t lx2 = (int32_t)gr32(mbuf + 0u);
    int32_t ly2 = (int32_t)gr32(mbuf + 4u);
    uint8_t mb0b = gr8(mbuf + 12u);

    tmnf_dinput8_release_all();
    kargs[0] = 256u; kargs[1] = kbuf;
    (void)di_self_call(0x80u + 9u, kbd, kargs, 2);
    margs[0] = 20u; margs[1] = mbuf;
    (void)di_self_call(0x80u + 9u, mouse, margs, 2);
    uint8_t rel_a = gr8(kbuf + 0x1Eu);
    uint8_t rel_btn = gr8(mbuf + 12u);
    int32_t lx3 = (int32_t)gr32(mbuf + 0u);

    /* 0.16.24: buffered GetDeviceData returns the key and mouse events in
     * order and a PEEK read leaves them queued. */
    float saved_pointer_x = g_di_pointer_x;
    float saved_pointer_y = g_di_pointer_y;
    tmnf_dinput8_reset();
    tmnf_dinput8_set_key(0x1Eu, 1);
    tmnf_dinput8_set_key(0x1Eu, 0);
    uint32_t dbuf = 0x00093000u, cnt = 0x00093100u;
    uint32_t dargs[4];
    gw32(cnt, 4u);
    dargs[0] = 16u; dargs[1] = dbuf; dargs[2] = cnt; dargs[3] = 0u;
    (void)di_self_call(0x80u + 10u, kbd, dargs, 4);
    uint32_t kcount1 = gr32(cnt);
    uint32_t kev0_ofs = gr32(dbuf + 0u), kev0_data = gr32(dbuf + 4u);
    uint32_t kev1_ofs = gr32(dbuf + 16u), kev1_data = gr32(dbuf + 20u);
    uint32_t kev0_seq = gr32(dbuf + 12u);
    gw32(cnt, 4u);
    (void)di_self_call(0x80u + 10u, kbd, dargs, 4);
    uint32_t kcount2 = gr32(cnt);
    int kb_data_ok = (kcount1 == 2u && kev0_ofs == 0x1Eu && kev0_data == 0x80u &&
                      kev1_ofs == 0x1Eu && kev1_data == 0u && kev0_seq >= 1u &&
                      kcount2 == 0u) ? 1 : 0;

    tmnf_dinput8_set_mouse_button(0, 1);
    tmnf_dinput8_move_mouse(12, -5);
    uint32_t mdbuf = 0x00093200u, mcnt = 0x00093300u;
    gw32(mcnt, 8u);
    dargs[0] = 20u; dargs[1] = mdbuf; dargs[2] = mcnt; dargs[3] = 1u; /* DIGDD_PEEK */
    (void)di_self_call(0x80u + 10u, mouse, dargs, 4);
    uint32_t mpeek = gr32(mcnt), mpeek0_ofs = gr32(mdbuf + 0u), mpeek0_data = gr32(mdbuf + 4u);
    gw32(mcnt, 8u);
    dargs[0] = 20u; dargs[1] = mdbuf; dargs[2] = mcnt; dargs[3] = 0u;
    (void)di_self_call(0x80u + 10u, mouse, dargs, 4);
    uint32_t mcount = gr32(mcnt);
    uint32_t mev0_ofs = gr32(mdbuf + 0u), mev0_data = gr32(mdbuf + 4u);
    uint32_t mev1_ofs = gr32(mdbuf + 20u), mev1_data = gr32(mdbuf + 24u);
    uint32_t mev2_ofs = gr32(mdbuf + 40u), mev2_data = gr32(mdbuf + 44u);
    int mouse_data_ok = (mpeek == 3u && mpeek0_ofs == 12u && mpeek0_data == 0x80u &&
                         mcount == 3u &&
                         mev0_ofs == 12u && mev0_data == 0x80u &&
                         mev1_ofs == 0u && (int32_t)mev1_data == 12 &&
                         mev2_ofs == 4u && (int32_t)mev2_data == -5) ? 1 : 0;
    int data_ok = (kb_data_ok && mouse_data_ok) ? 1 : 0;

    /* EnumObjects calls the game callback for each object; a callback that
     * returns 0 stops it. The callback here counts five calls and returns 1
     * for the first four; the scratch DIDEVICEOBJECTINSTANCEW then holds the
     * fifth key (DIK 0x05 "4"). */
    uint32_t cb_code = 0x00180000u, cb_cnt = 0x00190000u;
    static const uint8_t cb_stub[] = {
        0xA1, 0, 0, 0, 0,        /* mov eax, [cb_cnt] */
        0x40,                    /* inc eax */
        0xA3, 0, 0, 0, 0,        /* mov [cb_cnt], eax */
        0x83, 0xF8, 0x05,        /* cmp eax, 5 */
        0x72, 0x05,              /* jb +5 -> mov eax, 1 */
        0x31, 0xC0,              /* xor eax, eax */
        0xC2, 0x08, 0x00,        /* ret 8 */
        0xB8, 0x01, 0, 0, 0,     /* mov eax, 1 */
        0xC2, 0x08, 0x00         /* ret 8 */
    };
    for (size_t i = 0u; i < sizeof(cb_stub); i++) gw8(cb_code + (uint32_t)i, cb_stub[i]);
    gw32(cb_code + 1u, cb_cnt);
    gw32(cb_code + 7u, cb_cnt);
    CpuState *g_cpu = (CpuState *)(temp + CPU_STATE_ADDR);
    g_cpu->eflags = 0x00000202u;
    g_cpu->mem_limit = 2u * 1024u * 1024u;
    g_cpu->gpr[REG_ESP] = 0x001F0000u;
    g_cpu->gpr[REG_EBP] = 0x001F0000u;
    gw32(cb_cnt, 0u);
    uint32_t eargs[3] = { cb_code, 0u, 0u };
    (void)di_self_call(0x80u + 4u, kbd, eargs, 3);
    uint32_t cb_calls = gr32(cb_cnt);
    uint32_t ddoi_size = gr32(DINPUT_DDOI_SCRATCH + 0u);
    uint32_t ddoi_ofs = gr32(DINPUT_DDOI_SCRATCH + 20u);
    uint32_t ddoi_type = gr32(DINPUT_DDOI_SCRATCH + 24u);
    uint16_t ddoi_name0 = gr16(DINPUT_DDOI_SCRATCH + 32u);
    int enum_ok = (cb_calls == 5u && ddoi_size == 576u && ddoi_ofs == 0x05u &&
                   ddoi_type == (0x04u | (0x05u << 8)) && ddoi_name0 == '4') ? 1 : 0;

    uint32_t objbuf = 0x00094000u;
    uint32_t oargs[3] = { objbuf, 0x1Eu, 1u };
    uint32_t ohr = di_self_call(0x80u + 14u, kbd, oargs, 3);
    uint16_t obj_name0 = gr16(objbuf + 32u);
    uint32_t obj_ofs = gr32(objbuf + 20u);
    uint32_t obj_type = gr32(objbuf + 24u);
    uint32_t oargs_bad[3] = { objbuf, 0x77u, 1u };
    uint32_t ohr_bad = di_self_call(0x80u + 14u, kbd, oargs_bad, 3);
    int objinfo_ok = (ohr == 0u && obj_ofs == 0x1Eu && obj_type == (0x04u | (0x1Eu << 8)) &&
                      obj_name0 == 'A' && ohr_bad == 0x80070002u) ? 1 : 0;

    int pass = (dinput != 0u && kbd != 0u && mouse != 0u &&
                dik_a == 0x80u && dik_w == 0x80u && dik_esc == 0x80u && dik_none == 0x00u &&
                mb0 == 0x80u && mb1 == 0x00u && mb2 == 0x80u && mb3 == 0x00u &&
                lx1 == 12 && ly1 == -5 && lz1 == 0 &&
                lx2 == 0 && ly2 == 0 && mb0b == 0x80u &&
                saved_pointer_x > 0.2499f && saved_pointer_x < 0.2501f &&
                saved_pointer_y > 0.7499f && saved_pointer_y < 0.7501f &&
                rel_a == 0x00u && rel_btn == 0x00u && lx3 == 0 && vtable_ok &&
                data_ok && enum_ok && objinfo_ok) ? 1 : 0;

    if (log && log_cap > 0u) {
        snprintf(log, log_cap,
                 "DInput8 self-test %s: keyboard=0x%08X mouse=0x%08X "
                 "DIK_A=0x%02X DIK_W=0x%02X DIK_ESCAPE=0x%02X DIK_NONE=0x%02X "
                 "mouse_buttons=0x%02X,0x%02X,0x%02X lX=%d lY=%d "
                 "second_lX=%d second_lY=%d pointer=%.2f,%.2f "
                 "released_A=0x%02X released_button0=0x%02X vtable=%s "
                 "data_ok=%d enum_ok=%d objinfo_ok=%d",
                 pass ? "PASS" : "FAIL", kbd, mouse,
                 (unsigned)dik_a, (unsigned)dik_w, (unsigned)dik_esc, (unsigned)dik_none,
                 (unsigned)mb0, (unsigned)mb1, (unsigned)mb2,
                 (int)lx1, (int)ly1, (int)lx2, (int)ly2,
                 (double)saved_pointer_x, (double)saved_pointer_y,
                 (unsigned)rel_a, (unsigned)rel_btn,
                 vtable_ok ? "ok" : "bad", data_ok, enum_ok, objinfo_ok);
    }

    tmnf_dinput8_reset();
    g_tmnf_guest_base = saved_base;
    g_tmnf_guest_size = saved_size;
    free(temp);
    return pass;
}
