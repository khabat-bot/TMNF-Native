#include "TMNFD3D9.h"
#include "TMNFCore.h"
#include "TMNFMetalRenderer.h"
#include "TMNFWin32.h"
#include "tmnf_guest.h"
#include "x86_core.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

static int g_d3d9_present_count = 0;

#define D3D9_MAGIC       0x44334439u
#define D3D9_OBJ         0x000A1400u
#define D3D9_DEV_OBJ     0x000A1440u
#define D3D9_VTABLE      0x000A1000u
#define D3D9_DEV_VTABLE  0x000A1100u
#define D3D9_STUB_BASE   0x000A0000u
#define D3D9_DEV_STUB    0x000A0100u
#define D3D9_STUB_STRIDE 8u

static uint8_t *guest_base(void) { return g_tmnf_guest_base; }
static int guest_ok(uint32_t addr, uint32_t len) {
    return g_tmnf_guest_base && addr < g_tmnf_guest_size &&
           len <= g_tmnf_guest_size - addr;
}
static uint32_t gr32(uint32_t a) {
    if (!guest_ok(a, 4u)) return 0u;
    uint8_t *p = guest_base() + a;
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static void gw8(uint32_t a, uint8_t v) { if (guest_ok(a, 1u)) guest_base()[a] = v; }
static void gw32(uint32_t a, uint32_t v) {
    gw8(a, (uint8_t)v); gw8(a + 1u, (uint8_t)(v >> 8));
    gw8(a + 2u, (uint8_t)(v >> 16)); gw8(a + 3u, (uint8_t)(v >> 24));
}
static void gzero(uint32_t a, uint32_t n) {
    if (!guest_ok(a, n)) return;
    memset(guest_base() + a, 0, n);
}

static void log_line(const char *fmt, ...) {
    char line[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    tmnf_win32_log_line(line);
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
static void com_stop(CpuState *c) { c->stop_reason = STOP_UNIMPL; }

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

static void d3d9_init_if_needed(void) {
    if (!guest_base()) return;
    for (uint32_t slot = 0u; slot < 17u; slot++) {
        build_stub(D3D9_STUB_BASE + slot * D3D9_STUB_STRIDE, (uint8_t)(0x80u + slot));
        gw32(D3D9_VTABLE + slot * 4u, D3D9_STUB_BASE + slot * D3D9_STUB_STRIDE);
    }
    for (uint32_t slot = 0u; slot < 119u; slot++) {
        build_stub(D3D9_DEV_STUB + slot * D3D9_STUB_STRIDE, (uint8_t)(0x80u + slot));
        gw32(D3D9_DEV_VTABLE + slot * 4u, D3D9_DEV_STUB + slot * D3D9_STUB_STRIDE);
    }
    gw32(D3D9_OBJ + 0u, D3D9_MAGIC);
    gw32(D3D9_OBJ + 4u, 0u);
    gw32(D3D9_OBJ + 8u, D3D9_VTABLE);
    gw32(D3D9_DEV_OBJ + 0u, D3D9_MAGIC);
    gw32(D3D9_DEV_OBJ + 4u, 1u);
    gw32(D3D9_DEV_OBJ + 8u, D3D9_DEV_VTABLE);
    gw32(D3D9_DEV_OBJ + 12u, D3D9_OBJ);
    gzero(D3D9_OBJ + 16u, 16u);
}

uint32_t tmnf_d3d9_direct3d_create9(uint32_t sdk_ver) {
    (void)sdk_ver;
    d3d9_init_if_needed();
    return D3D9_OBJ;
}

static void d3d9_create_device(CpuState *c) {
    uint32_t pp = com_arg(c, 4);
    uint32_t out = com_arg(c, 5);
    if (out) gw32(out, D3D9_DEV_OBJ);
    log_line("D3D9 CreateDevice(pp=0x%08X) -> IDirect3DDevice9 0x%08X\n", pp, D3D9_DEV_OBJ);
    com_ret(c, 6u, 0u);
}

static void d3d9_fill_caps(uint32_t p) {
    if (!guest_ok(p, 304u)) return;
    gzero(p, 304u);
    gw32(p + 0u, 1u);          // DeviceType = HAL
    gw32(p + 8u, 0x00020000u); // Caps
    gw32(p + 28u, 0x001BBEF0u);
    gw32(p + 32u, 0x000FCCF2u);
    gw32(p + 36u, 0x07732191u);
    gw32(p + 88u, 4096u);
    gw32(p + 92u, 4096u);
    gw32(p + 108u, 16u);
    gw32(p + 196u, 0xFFFE0200u); // VS 2.0
    gw32(p + 200u, 256u);
    gw32(p + 204u, 0xFFFF0200u); // PS 2.0
    gw32(p + 228u, 1u);          // NumSimultaneousRTs
}

int tmnf_d3d9_dispatch_hle(void *cpu, uint8_t id) {
    if (!guest_base() || !cpu) return 0;
    CpuState *c = (CpuState *)cpu;
    uint32_t esp = c->gpr[REG_ESP];
    uint32_t this_ptr = gr32(esp + 4u);
    if (this_ptr != D3D9_OBJ && this_ptr != D3D9_DEV_OBJ) return 0;
    if (gr32(this_ptr + 0u) != D3D9_MAGIC) return 0;
    uint32_t type = gr32(this_ptr + 4u);
    uint32_t slot = (uint32_t)id - 0x80u;
    if (type == 0u) {
        if (slot >= 17u) return 0;
        switch (slot) {
            case 0u: { uint32_t ppv = com_arg(c, 1); if (ppv) gw32(ppv, D3D9_OBJ); com_ret(c, 2u, 0u); return 1; }
            case 1u: case 2u: com_ret(c, 0u, 1u); return 1;
            case 3u: com_ret(c, 1u, 0u); return 1;
            case 4u: com_ret(c, 0u, 1u); return 1;
            case 5u: { uint32_t p = com_arg(c, 2); if (p) { gzero(p, 1100u); } com_ret(c, 3u, 0u); return 1; }
            case 6u: com_ret(c, 2u, 1u); return 1;
            case 7u: { uint32_t p = com_arg(c, 3); if (p) { gw32(p, 800u); gw32(p + 4u, 600u); gw32(p + 8u, 60u); gw32(p + 12u, 22u); } com_ret(c, 4u, 0u); return 1; }
            case 8u: { uint32_t p = com_arg(c, 1); if (p) { gw32(p, 800u); gw32(p + 4u, 600u); gw32(p + 8u, 60u); gw32(p + 12u, 22u); } com_ret(c, 2u, 0u); return 1; }
            case 9u: com_ret(c, 5u, 0u); return 1;
            case 10u: com_ret(c, 6u, 0u); return 1;
            case 11u: { uint32_t q = com_arg(c, 5); if (q) gw32(q, 1u); com_ret(c, 6u, 0u); return 1; }
            case 12u: com_ret(c, 5u, 0u); return 1;
            case 13u: com_ret(c, 4u, 0u); return 1;
            case 14u: d3d9_fill_caps(com_arg(c, 2)); com_ret(c, 3u, 0u); return 1;
            case 15u: com_ret(c, 1u, 0x00010001u); return 1;
            case 16u: d3d9_create_device(c); return 1;
            default: break;
        }
        log_line("D3D9 unsupported IDirect3D9 method slot %u\n", slot);
        com_stop(c);
        return 1;
    }
    if (type == 1u) {
        if (slot >= 119u) return 0;
        switch (slot) {
            case 0u: { uint32_t ppv = com_arg(c, 1); if (ppv) gw32(ppv, D3D9_DEV_OBJ); com_ret(c, 2u, 0u); return 1; }
            case 1u: case 2u: com_ret(c, 0u, 1u); return 1;
            case 3u: com_ret(c, 0u, 0u); return 1;
            case 4u: com_ret(c, 0u, 512u * 1024u * 1024u); return 1;
            case 6u: { uint32_t out = com_arg(c, 0); if (out) gw32(out, D3D9_OBJ); com_ret(c, 1u, 0u); return 1; }
            case 7u: d3d9_fill_caps(com_arg(c, 0)); com_ret(c, 1u, 0u); return 1;
            case 8u: { uint32_t p = com_arg(c, 1); if (p) { gw32(p, 800u); gw32(p + 4u, 600u); gw32(p + 8u, 60u); gw32(p + 12u, 22u); } com_ret(c, 2u, 0u); return 1; }
            case 9u: { uint32_t p = com_arg(c, 0); if (p) { gzero(p, 32u); gw32(p + 0u, 0u); gw32(p + 4u, 1u); } com_ret(c, 1u, 0u); return 1; }
            case 17u: {
                g_d3d9_present_count++;
                log_line("D3D9 Present #%d\n", g_d3d9_present_count);
                int metal_ok = tmnf_metal_present_frame();
                log_line("D3D9 Present -> %s: %s\n",
                         metal_ok ? "Metal present" : "Metal present FAILED",
                         tmnf_metal_present_log());
                if (metal_ok) tmnf_core_request_frame_stop();
                com_ret(c, 4u, 0u);
                return 1;
            }
            case 41u: com_ret(c, 0u, 0u); return 1;
            case 42u: com_ret(c, 0u, 0u); return 1;
            case 43u: com_ret(c, 6u, 0u); return 1;
            case 44u: com_ret(c, 2u, 0u); return 1;
            case 45u: { uint32_t p = com_arg(c, 1); if (p) gzero(p, 64u); com_ret(c, 2u, 0u); return 1; }
            case 47u: com_ret(c, 1u, 0u); return 1;
            case 48u: { uint32_t p = com_arg(c, 0); if (p) { gzero(p, 24u); gw32(p + 8u, 800u); gw32(p + 12u, 600u); gw32(p + 20u, 0x3F800000u); } com_ret(c, 1u, 0u); return 1; }
            case 57u: com_ret(c, 2u, 0u); return 1;
            case 58u: { uint32_t p = com_arg(c, 1); if (p) gw32(p, 0u); com_ret(c, 2u, 0u); return 1; }
            case 64u: { uint32_t p = com_arg(c, 1); if (p) gw32(p, 0u); com_ret(c, 2u, 0u); return 1; }
            case 65u: com_ret(c, 2u, 0u); return 1;
            case 68u: { uint32_t p = com_arg(c, 2); if (p) gw32(p, 0u); com_ret(c, 3u, 0u); return 1; }
            case 69u: com_ret(c, 3u, 0u); return 1;
            case 81u: log_line("D3D9 DrawPrimitive (Metal draw path pending) args=(%u,%u,%u)\n", com_arg(c, 0), com_arg(c, 1), com_arg(c, 2)); com_stop(c); return 1;
            case 82u: log_line("D3D9 DrawIndexedPrimitive (Metal draw path pending)\n"); com_stop(c); return 1;
            case 83u: log_line("D3D9 DrawPrimitiveUP (Metal draw path pending)\n"); com_stop(c); return 1;
            case 84u: log_line("D3D9 DrawIndexedPrimitiveUP (Metal draw path pending)\n"); com_stop(c); return 1;
            default:
                log_line("D3D9 unsupported IDirect3DDevice9 method slot %u args=(0x%08X,0x%08X,0x%08X,0x%08X)\n",
                         slot, com_arg(c, 0), com_arg(c, 1), com_arg(c, 2), com_arg(c, 3));
                com_stop(c);
                return 1;
        }
    }
    return 0;
}
