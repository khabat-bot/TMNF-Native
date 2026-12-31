#include "TMNFD3D9.h"
#include "TMNFCore.h"
#include "TMNFMetalRenderer.h"
#include "TMNFShader.h"
#include "TMNFD3DX.h"
#include "TMNFWin32.h"
#include "tmnf_guest.h"
#include "x86_core.h"

#include <math.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#if defined(__APPLE__)
#include <mach/mach_time.h>
#endif

#if defined(__ARM_NEON) || defined(__ARM_NEON__)
#include <arm_neon.h>
#define TMNF_D3D9_HAVE_NEON 1
#endif

static int g_d3d9_present_count = 0;
static uint64_t g_d3d9_present_us_total = 0u;
static uint64_t g_d3d9_pace_us_total = 0u;
static uint64_t g_d3d9_hle_us_total = 0u;
static uint64_t g_d3d9_draw_us_total = 0u;
static uint32_t g_d3d9_last_draws = 0u;
static uint32_t g_d3d9_last_triangles = 0u;
static int g_d3d9_last_present_ok = 0;
/* Present pacing: the saved FPS cap (0 = uncapped). The Swift side sets it
 * from tmnf.display.fpsCap at launch and when the user changes the setting. */
static uint32_t g_d3d9_fps_cap = 0u;
static uint64_t g_d3d9_present_next_us = 0u;

static uint64_t d3d9_now_us(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0u;
    return (uint64_t)ts.tv_sec * 1000000ULL + (uint64_t)ts.tv_nsec / 1000ULL;
}

static void d3d9_sleep_us(uint64_t wait_us) {
#if defined(__APPLE__)
    /* mach_wait_until takes an absolute deadline in mach ticks and has much
     * lower wake-up overshoot than a relative nanosleep on iOS. */
    static mach_timebase_info_data_t tb;
    if (tb.denom == 0u) (void)mach_timebase_info(&tb);
    if (tb.denom != 0u) {
        uint64_t ns = wait_us * 1000ULL;
        uint64_t ticks = (ns / (uint64_t)tb.numer) * (uint64_t)tb.denom;
        uint64_t rem = ns % (uint64_t)tb.numer;
        ticks += (rem * (uint64_t)tb.denom) / (uint64_t)tb.numer;
        if (ticks > 0u) {
            (void)mach_wait_until(mach_absolute_time() + ticks);
            return;
        }
    }
#endif
    struct timespec req;
    req.tv_sec = (time_t)(wait_us / 1000000ULL);
    req.tv_nsec = (long)((wait_us % 1000000ULL) * 1000ULL);
    nanosleep(&req, NULL);
}

/* Sleeps until the next Present slot for the cap. The first Present after a
 * cap change only sets the baseline. 0 (uncapped) never sleeps. */
static void d3d9_pace_present(void) {
    if (g_d3d9_fps_cap == 0u) { g_d3d9_present_next_us = 0u; return; }
    uint64_t now = d3d9_now_us();
    if (now == 0u) return;
    uint64_t step = 1000000ULL / g_d3d9_fps_cap;
    if (step == 0u) step = 1u;
    if (g_d3d9_present_next_us == 0u) {
        g_d3d9_present_next_us = now + step;
        return;
    }
    if (now < g_d3d9_present_next_us) {
        uint64_t wait_us = g_d3d9_present_next_us - now;
        d3d9_sleep_us(wait_us);
        now = d3d9_now_us();
    }
    uint64_t next = g_d3d9_present_next_us + step;
    g_d3d9_present_next_us = next > now + step ? next : now + step;
}

static void log_line(const char *fmt, ...);

void tmnf_d3d9_set_fps_cap(uint32_t fps) {
    if (fps > 240u) fps = 240u;
    g_d3d9_fps_cap = fps;
    g_d3d9_present_next_us = 0u;
    if (fps) log_line("D3D9 Present pacing: FPS cap=%u\n", fps);
    else log_line("D3D9 Present pacing: FPS cap=0 (uncapped)\n");
}

void tmnf_d3d9_get_frame_stats(TmnfD3D9FrameStats *out) {
    if (!out) return;
    out->present_count = g_d3d9_present_count > 0 ? (uint32_t)g_d3d9_present_count : 0u;
    out->frame_draws = g_d3d9_last_draws;
    out->frame_triangles = g_d3d9_last_triangles;
    out->last_present_ok = g_d3d9_last_present_ok;
}

/* 0.16.45: total time spent inside D3D9 Present (draw conversion, scene
 * packing and the Metal command buffer wait), for the frame-rate log.
 * 0.16.47: excludes the FPS cap pacing sleep, which is logged separately. */
uint64_t tmnf_d3d9_present_us_total(void) {
    return g_d3d9_present_us_total;
}

uint64_t tmnf_d3d9_pace_us_total(void) {
    return g_d3d9_pace_us_total;
}

/* 0.16.47: cumulative time in all D3D9 HLE calls (includes Present) and in
 * draw primitive conversion/vertex fetching, for the frame-rate log. */
uint64_t tmnf_d3d9_hle_us_total(void) {
    return g_d3d9_hle_us_total;
}

uint64_t tmnf_d3d9_draw_us_total(void) {
    return g_d3d9_draw_us_total;
}

#define D3D9_MAGIC       0x44334439u
#define D3D9_OBJ         0x000A1400u
#define D3D9_DEV_OBJ     0x000A1440u
#define D3D9_VTABLE      0x000A1000u
#define D3D9_DEV_VTABLE  0x000A1100u
#define D3D9_STUB_BASE   0x000A0000u
#define D3D9_DEV_STUB    0x000A0100u
#define D3D9_STUB_STRIDE 8u
/* ID3DXBuffer vtable + five stubs (QueryInterface, AddRef, Release,
 * GetBufferPointer, GetBufferSize) used by D3DXAssembleShader (0.15.6). */
#define D3DX9_BUFFER_VTABLE 0x000A0C00u
#define D3DX9_BUFFER_STUB   0x000A0D00u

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
    char line[512];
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
    for (uint32_t slot = 0u; slot < 5u; slot++) {
        build_stub(D3DX9_BUFFER_STUB + slot * D3D9_STUB_STRIDE, (uint8_t)(0x80u + slot));
        gw32(D3DX9_BUFFER_VTABLE + slot * 4u, D3DX9_BUFFER_STUB + slot * D3D9_STUB_STRIDE);
    }
    gw32(D3D9_OBJ + 0u, D3D9_VTABLE);
    gw32(D3D9_OBJ + 4u, D3D9_MAGIC);
    gw32(D3D9_OBJ + 8u, 0u);
    gw32(D3D9_OBJ + 12u, 0u);
    gw32(D3D9_DEV_OBJ + 0u, D3D9_DEV_VTABLE);
    gw32(D3D9_DEV_OBJ + 4u, D3D9_MAGIC);
    gw32(D3D9_DEV_OBJ + 8u, 1u);
    gw32(D3D9_DEV_OBJ + 12u, D3D9_OBJ);
    gzero(D3D9_OBJ + 16u, 16u);
}

static void d3d9_reset_state(void);
static void d3d9_create_device_impl(CpuState *c);
static void vcache_clear_all(void);
static void vcache_free_trash(void);

uint32_t tmnf_d3d9_direct3d_create9(uint32_t sdk_ver) {
    (void)sdk_ver;
    d3d9_init_if_needed();
    d3d9_reset_state();
    return D3D9_OBJ;
}

static void d3d9_create_device(CpuState *c) {
    d3d9_create_device_impl(c);
}

static uint32_t g_d3d9_display_w = 800u;
static uint32_t g_d3d9_display_h = 600u;

void tmnf_d3d9_set_display_mode(uint32_t width, uint32_t height) {
    if (width < 320u || width > 4096u || height < 200u || height > 4096u) return;
    /* Direct3D 9 / TmForever.exe requires even dimensions (odd sizes fall
     * back to the previous mode). */
    width &= ~1u;
    height &= ~1u;
    if (width < 320u) width = 320u;
    if (height < 200u) height = 200u;
    g_d3d9_display_w = width;
    g_d3d9_display_h = height;
}

uint32_t tmnf_d3d9_display_width(void) { return g_d3d9_display_w; }
uint32_t tmnf_d3d9_display_height(void) { return g_d3d9_display_h; }

static void gwf32(uint32_t a, float v);

static void d3d9_fill_caps(uint32_t p) {
    if (!guest_ok(p, 304u)) return;
    gzero(p, 304u);
    gw32(p + 0u, 1u);          // DeviceType = HAL
    gw32(p + 4u, 0u);          // AdapterOrdinal
    gw32(p + 8u, 0x00020000u); // Caps = READ_SCANLINE
    gw32(p + 12u, 0x60020000u);// Caps2 = DYNAMICTEXTURES | CANAUTOGENMIPMAP | FULLSCREENGAMMA
    gw32(p + 16u, 0x000003A0u);// Caps3
    gw32(p + 20u, 0x80000001u);// PresentationIntervals = IMMEDIATE | ONE
    gw32(p + 24u, 1u);         // CursorCaps = COLOR
    gw32(p + 28u, 0x001BBEF0u);// DevCaps
    gw32(p + 32u, 0x000FCCF2u);// PrimitiveMiscCaps
    gw32(p + 36u, 0x07732191u);// RasterCaps (anisotropy, depth bias, scissor, ztest)
    gw32(p + 40u, 0x000000FFu);// ZCmpCaps
    gw32(p + 44u, 0x00003FFFu);// SrcBlendCaps
    gw32(p + 48u, 0x00003FFFu);// DestBlendCaps
    gw32(p + 52u, 0x000000FFu);// AlphaCmpCaps
    gw32(p + 56u, 0x00084208u);// ShadeCaps
    /* PERSPECTIVE | ALPHA | TEXREPEATNOTSCALEDBYSIZE | PROJECTED | CUBEMAP |
     * MIPMAP | MIPCUBEMAP (no VOLUMEMAP). The game's device classifier only
     * accepts a PC2/high adapter when cubemaps and 8 blend stages are
     * advertised; without CUBEMAP it dropped the whole device to PC0 and
     * loaded the smallest textures. */
    gw32(p + 60u, 0x00014CC5u);// TextureCaps
    gw32(p + 64u, 0x03030700u);// TextureFilterCaps (point/linear/anisotropic)
    gw32(p + 68u, 0x03030700u);// CubeTextureFilterCaps
    gw32(p + 72u, 0x03030700u);// VolumeTextureFilterCaps
    gw32(p + 76u, 0x0000003Fu);// TextureAddressCaps (wrap/mirror/clamp/border/mirroronce)
    gw32(p + 80u, 0x0000003Fu);// VolumeTextureAddressCaps
    gw32(p + 84u, 0x0000001Fu);// LineCaps
    gw32(p + 88u, 4096u);      // MaxTextureWidth
    gw32(p + 92u, 4096u);      // MaxTextureHeight
    gw32(p + 96u, 512u);       // MaxVolumeExtent
    gw32(p + 100u, 8192u);     // MaxTextureRepeat
    gw32(p + 104u, 4096u);     // MaxTextureAspectRatio
    gw32(p + 108u, 16u);       // MaxAnisotropy
    gwf32(p + 112u, 1e10f);    // MaxVertexW
    gwf32(p + 116u, -8192.0f); // GuardBandLeft
    gwf32(p + 120u, -8192.0f); // GuardBandTop
    gwf32(p + 124u, 8192.0f);  // GuardBandRight
    gwf32(p + 128u, 8192.0f);  // GuardBandBottom
    gwf32(p + 132u, 0.0f);     // ExtentsAdjust
    gw32(p + 136u, 0x000000FFu);// StencilCaps (all ops, single sided)
    gw32(p + 140u, 0x00180008u);// FVFCaps (8 texcoords)
    gw32(p + 144u, 0x0000BFFFu);// TextureOpCaps: D3DTOP 1..14 and BLENDCURRENTALPHA (16)
    gw32(p + 148u, 8u);        // MaxTextureBlendStages (PC2 tier requires >= 8)
    gw32(p + 152u, 8u);        // MaxSimultaneousTextures
    gw32(p + 156u, 0x0000013Fu);// VertexProcessingCaps
    gw32(p + 160u, 8u);        // MaxActiveLights
    gw32(p + 164u, 6u);        // MaxUserClipPlanes
    gw32(p + 168u, 4u);        // MaxVertexBlendMatrices
    gw32(p + 172u, 256u);      // MaxVertexBlendMatrixIndex
    gwf32(p + 176u, 64.0f);    // MaxPointSize
    gw32(p + 180u, 1048576u);  // MaxPrimitiveCount
    gw32(p + 184u, 1048576u);  // MaxVertexIndex
    gw32(p + 188u, 16u);       // MaxStreams
    gw32(p + 192u, 256u);      // MaxStreamStride
    gw32(p + 196u, 0xFFFE0200u);// VertexShaderVersion (vs_2_0)
    gw32(p + 200u, 256u);      // MaxVertexShaderConst
    gw32(p + 204u, 0xFFFF0200u);// PixelShaderVersion (ps_2_0)
    gwf32(p + 208u, 65535.0f); // PixelShader1xMaxValue
    gw32(p + 212u, 0x00000051u);// DevCaps2
    gwf32(p + 216u, 1.0f);     // MaxNpatchTessellationLevel
    gw32(p + 220u, 0u);        // Reserved5
    gw32(p + 224u, 0u);        // MasterAdapterOrdinal
    gw32(p + 228u, 0u);        // AdapterOrdinalInGroup
    gw32(p + 232u, 1u);        // NumberOfAdaptersInGroup
    gw32(p + 236u, 0u);        // DeclTypes (FVF path)
    gw32(p + 240u, 1u);        // NumSimultaneousRTs
    gw32(p + 244u, 0x03000300u);// StretchRectFilterCaps
    gw32(p + 248u, 1u);        // VS20Caps.Caps (predication)
    gw32(p + 252u, 24u);       // VS20Caps.DynamicFlowControlDepth
    gw32(p + 256u, 32u);       // VS20Caps.NumTemps
    gw32(p + 260u, 4u);        // VS20Caps.StaticFlowControlDepth
    gw32(p + 264u, 0x1Fu);     // PS20Caps.Caps
    gw32(p + 268u, 24u);       // PS20Caps.DynamicFlowControlDepth
    gw32(p + 272u, 32u);       // PS20Caps.NumTemps
    gw32(p + 276u, 0u);        // PS20Caps.StaticFlowControlDepth
    gw32(p + 280u, 512u);      // PS20Caps.NumInstructionSlots
    gw32(p + 284u, 0x03000300u);// VertexTextureFilterCaps
    gw32(p + 288u, 512u);      // MaxVShaderInstructionsExecuted
    gw32(p + 292u, 512u);      // MaxPShaderInstructionsExecuted
    gw32(p + 296u, 512u);      // MaxVertexShader30InstructionSlots
    gw32(p + 300u, 512u);      // MaxPixelShader30InstructionSlots
}

/* Standard display modes the guest can pick from, below the current device
 * resolution (the current mode is always index 0). */
static const uint16_t kD3d9StdModes[][2] = {
    { 640, 480 }, { 800, 600 }, { 1024, 768 },
    { 1280, 720 }, { 1280, 800 }, { 1280, 960 }, { 1280, 1024 },
    { 1366, 768 }, { 1440, 900 }, { 1512, 946 },
    { 1600, 900 }, { 1600, 1200 }, { 1680, 1050 }, { 1728, 1080 },
    { 1920, 1080 }, { 1920, 1200 },
    { 2560, 1080 }, { 2560, 1440 }, { 2560, 1600 },
    { 2880, 1800 }, { 3024, 1890 }, { 3440, 1440 }, { 3456, 2160 }, { 3840, 2160 },
};

static uint32_t d3d9_mode_list(uint32_t out_w[32], uint32_t out_h[32]) {
    uint32_t n = 0u;
    if (n < 32u) { out_w[n] = g_d3d9_display_w; out_h[n] = g_d3d9_display_h; n++; }
    for (size_t i = 0u; i < sizeof(kD3d9StdModes) / sizeof(kD3d9StdModes[0]) && n < 32u; i++) {
        uint32_t w = kD3d9StdModes[i][0], h = kD3d9StdModes[i][1];
        if (w > g_d3d9_display_w || h > g_d3d9_display_h) continue;
        if (w == g_d3d9_display_w && h == g_d3d9_display_h) continue;
        out_w[n] = w; out_h[n] = h; n++;
    }
    return n;
}

static int d3d9_dispatch_impl(CpuState *c, uint32_t this_ptr, uint32_t slot);

int tmnf_d3d9_dispatch_hle(void *cpu, uint8_t id) {
    if (!guest_base() || !cpu) return 0;
    CpuState *c = (CpuState *)cpu;
    uint32_t esp = c->gpr[REG_ESP];
    uint32_t this_ptr = gr32(esp + 4u);
    if (gr32(this_ptr + 4u) != D3D9_MAGIC) return 0;
    uint32_t slot = (uint32_t)id - 0x80u;
    uint64_t started_us = d3d9_now_us();
    int handled = d3d9_dispatch_impl(c, this_ptr, slot);
    uint64_t ended_us = d3d9_now_us();
    if (ended_us >= started_us) g_d3d9_hle_us_total += ended_us - started_us;
    return handled;
}



/* ------------------------------------------------------------------------
 * Step 8: Direct3D 9 fixed-function draw path to Metal.
 * Device state, vertex/index buffers, textures, transforms, draw collection.
 * ------------------------------------------------------------------------ */

#define D3D9_MAX_TEX     512
#define D3D9_MAX_LEVELS  16
/* 0.16.41: the game keeps one vertex buffer per static geometry record and
 * builds the next menu screen before releasing the previous one. 128 slots
 * ran out while opening the White campaign menu; CreateVertexBuffer returned
 * E_OUTOFMEMORY and CDx9VisualKeeper::LoadStaticGeometry dereferenced the
 * NULL vertex buffer (0x00978368, [esi + 0x14] == NULL).
 * 0.16.42: loading challenge A01 kept 512 live vertex buffers (512/512 used,
 * 0 retired, 512 refs>0) and asked for a 513th 40-byte buffer, so the pool
 * went to 2048 slots inside the low D3D9 object region.
 * 0.16.43: A01 then filled the 256-slot index buffer pool (256/256 used, 0
 * retired, 256 refs>0): the 257th CreateIndexBuffer returned E_OUTOFMEMORY
 * and the stream keeper faulted at 0x0097E40F reading [eax] == NULL. Both
 * buffer pools are now 8192 slots. They no longer fit between the OpenAL
 * strings (0x000CE000) and the thread stack fallback (0x000D0000), so the
 * whole pool table moved up to 0x00160000, above that fallback (eight 64 KB
 * stacks end at 0x00150000) and below the master stack (top 0x003FF000).
 * The D3D9 COM objects (0x000A1400 / 0x000A1440) stay where the built-in
 * game modules address them. With the pools at 8192 slots the table ends at
 * 0x001F1A00. */
#define D3D9_MAX_VB      8192
#define D3D9_MAX_IB      8192
#define D3D9_MAX_SURF    512
#define D3D9_MAX_VDECL   64
#define D3D9_MAX_VS      64
#define D3D9_MAX_PS      64
#define D3D9_RES_STRIDE  0x20u
#define D3D9_TEX_BASE    0x00160000u
#define D3D9_VB_BASE     (D3D9_TEX_BASE + D3D9_MAX_TEX * D3D9_RES_STRIDE)
#define D3D9_IB_BASE     (D3D9_VB_BASE + D3D9_MAX_VB * D3D9_RES_STRIDE)
#define D3D9_SURF_BASE   (D3D9_IB_BASE + D3D9_MAX_IB * D3D9_RES_STRIDE)
#define D3D9_VDECL_BASE  (D3D9_SURF_BASE + D3D9_MAX_SURF * D3D9_RES_STRIDE)
#define D3D9_VS_BASE     (D3D9_VDECL_BASE + D3D9_MAX_VDECL * D3D9_RES_STRIDE)
#define D3D9_PS_BASE     (D3D9_VS_BASE + D3D9_MAX_VS * D3D9_RES_STRIDE)

#define D3D9_TYPE_TEX    2u
#define D3D9_TYPE_VB     3u
#define D3D9_TYPE_IB     4u
#define D3D9_TYPE_SURF   5u
#define D3D9_TYPE_VDECL  6u
#define D3D9_TYPE_VS     7u
#define D3D9_TYPE_PS     8u
#define D3D9_TYPE_CUBE   12u

#define D3D9_MAX_MISSING_NAMES 128

/* 0.16.58: cube maps. Each of the 6 faces has its own mip buffers in guest
 * memory, like the 2D mip levels; the Metal renderer samples a single RGBA8
 * cube built from the faces' level-0 pixels. */
typedef struct {
    uint32_t data[6][D3D9_MAX_LEVELS];
    uint32_t surface_objs[6][D3D9_MAX_LEVELS];
    uint32_t pitch[D3D9_MAX_LEVELS];
    uint32_t size[D3D9_MAX_LEVELS];
    uint8_t *rgba;              /* 6 faces, face-major edge*edge*4 */
    uint8_t face_override[6];   /* face loaded as RGBA by D3DX */
    uint8_t face_dirty[6];      /* face guest pixels changed, needs decode */
} D3D9Cube;

typedef struct {
    int used;
    int refs;
    int retired;    /* 0.16.9: Released; freed after the next Present */
    uint32_t obj;
    uint32_t width, height, format;
    uint32_t levels, usage, pool;
    uint32_t data_ptr;
    uint32_t pitch, byte_size;
    /* 0.16.14: each mip level has its own guest buffer, pitch and size, as in
     * D3D9. LockRect(level) used to hand back the level-0 pointer for every
     * level, so the game's DDS loader overwrote the top of every mipmapped
     * menu texture with its smaller mip levels. */
    uint32_t level_data[D3D9_MAX_LEVELS];
    uint32_t level_pitch[D3D9_MAX_LEVELS];
    uint32_t level_size[D3D9_MAX_LEVELS];
    int dirty;
    uint32_t surface_objs[D3D9_MAX_LEVELS];
    uint8_t *rgba;
    uint32_t rgba_w, rgba_h;
    /* 0.16.10: bumped on every decode so the Metal texture cache refreshes. */
    uint32_t rgba_revision;
    /* 0.16.11: D3DX loaded this texture into an RGBA override; texture_ensure_rgba
     * returns that buffer instead of decoding the raw (possibly compressed) data. */
    int rgba_override;
    int is_cube;
    D3D9Cube *cube;
    /* 0.16.59: set once the texture has been bound as a render target, so
     * sampling it uses the Metal render-target texture rather than stale CPU
     * pixels. */
    int rt_used;
    char name[64];
} D3D9Texture;

typedef struct {
    int used;
    int refs;
    int retired;
    uint32_t obj;
    uint32_t type; /* D3D9_TYPE_VB or D3D9_TYPE_IB */
    uint32_t length, usage, fvf_or_format, pool;
    uint32_t data_ptr;
    int dirty;
    /* 0.16.59: bumped whenever the guest writes the buffer (Lock/Unlock or
     * creation), and lock_count>0 marks it as changing so the converted
     * shader-vertex cache does not keep stale data. */
    uint32_t revision;
    int lock_count;
} D3D9Buffer;

typedef struct {
    int used;
    int refs;
    uint32_t obj;
    uint32_t container_obj;
    uint32_t level;
    uint32_t face;
    uint32_t width, height, format, usage, pool;
    uint32_t data_ptr;
    uint32_t pitch, byte_size;
    int dirty;
    int is_backbuffer;
    int is_depth;
    /* 0.16.11: RGBA override stored by D3DXLoadSurface* (also copied to the
     * owning texture), plus the name of the file last loaded into it. */
    uint8_t *rgba;
    uint32_t rgba_w, rgba_h;
    int rgba_override;
    char name[64];
} D3D9Surface;

typedef struct {
    uint8_t stream;
    uint16_t offset;
    uint8_t type;
    uint8_t method;
    uint8_t usage;
    uint8_t usage_index;
} D3D9VDeclElem;

typedef struct {
    int used;
    int refs;
    uint32_t obj;
    D3D9VDeclElem elems[16];
    int count;
} D3D9VDecl;

typedef struct {
    int used;
    int refs;
    uint32_t obj;
    uint32_t token_count;
    uint32_t tokens_ptr;
    /* 0.16.7: cached analysis + translated Metal source for shader draws. */
    int analyzed;
    TmnfShaderInfo info;
    int xlate_state; /* 0 untried, 1 ok, -1 failed */
    char *msl;
    uint64_t msl_hash;
    /* 0.16.60: depth-sampler shader variants (shadow maps), keyed by the
     * sampler mask bound to D3D9 depth textures.
     * 0.16.64: also cube-sampler variants for SM1 pixel shaders whose
     * texture stage is bound to a cube map; the key packs depth in the low
     * 16 bits and cube in the high 16 bits. */
    uint32_t msl_variant_key[8];
    char *msl_variant[8];
    uint64_t msl_variant_hash[8];
    int msl_variant_count;
} D3D9Shader;

typedef struct {
    uint32_t first_vertex;
    uint32_t vertex_count;
    uint32_t tex_obj;
    uint32_t sampler_state;
    float texture_factor[4];
    uint32_t blend_state;
    float viewport[4];
    /* 0.16.7: shader-pipeline draw fields. */
    uint32_t use_shader;
    /* 0.16.66: 1 = fixed-function vertex data (TmnfMetalVertex) with a
     * translated pixel shader (D3DVS_NULL + pixel shader draws). */
    uint32_t shader_fixed_vs;
    const char *shader_vs_msl;
    const char *shader_ps_msl;
    uint32_t shader_input_regs[16];
    uint32_t shader_input_count;
    uint32_t shader_first_float;
    uint32_t shader_vertex_count;
    int shader_has_vs_consts;
    int shader_has_ps_consts;
    uint32_t shader_vs_const_offset;
    uint32_t shader_vs_const_count;
    uint32_t shader_ps_const_offset;
    uint32_t shader_ps_const_count;
    uint32_t shader_vs_sampler_mask;
    uint32_t shader_ps_sampler_mask;
    uint32_t shader_vs_cube_mask;
    uint32_t shader_ps_cube_mask;
    uint32_t vs_tex_obj[4];
    uint32_t vs_sampler_state[4];
    uint32_t stage_tex_obj[16];
    uint32_t stage_sampler_state[16];
    TmnfMetalFixedPixel fixed_pixel;
    /* 0.16.10: render state parity for the Metal pass. */
    float fog_color[4];
    uint32_t blend_op_rgb;
    uint32_t blend_op_alpha;
    uint32_t blend_factor;
    uint32_t depth_test;
    uint32_t depth_write;
    uint32_t depth_func;
    uint32_t cull_mode;
    uint32_t scissor_enable;
    float scissor[4];
    uint32_t color_write_mask;
    /* 0.16.16: shader ids for the steady-frame draw table, and mid-frame
     * D3D9 Clear markers (a clear after draws were already collected). */
    uint32_t vs_obj, ps_obj;
    uint32_t is_clear;
    uint32_t clear_flags;
    uint32_t clear_color;
    float clear_z;
    uint32_t clear_stencil;
    /* 0.16.59: render target this draw/clear applies to: 0 = backbuffer,
     * otherwise the container texture or standalone render-target surface
     * object. rt_w/rt_h are its dimensions. rt_face is 0xFFFFFFFF for a 2D
     * target and 0..5 for a cube-map face. ds_* describe the depth-stencil
     * target (0 = the color target's own depth buffer). */
    uint32_t rt_obj;
    uint32_t rt_w;
    uint32_t rt_h;
    uint32_t rt_face;
    uint32_t ds_obj;
    uint32_t ds_w;
    uint32_t ds_h;
    /* 0.16.59: content hashes of the translated shader sources for the Metal
     * pipeline cache. */
    uint64_t shader_vs_hash;
    uint64_t shader_ps_hash;
    /* 0.16.59: converted shader vertex data from the persistent cache, so
     * the frame buffer copy is skipped entirely on a cache hit. */
    const float *shader_vertices_direct;
    /* 0.16.57: 1-based occlusion query slot (0 = none), depth bias and
     * stencil state for the Metal pass. */
    uint32_t occlusion_query;
    float depth_bias;
    float slope_depth_bias;
    uint32_t stencil_enable;
    uint32_t stencil_func;
    uint32_t stencil_ref;
    uint32_t stencil_mask;
    uint32_t stencil_write_mask;
    uint32_t stencil_fail;
    uint32_t stencil_zfail;
    uint32_t stencil_pass;
    /* 0.16.21: per-draw screen/uv bounds kept for the steady-frame diagnostic. */
    int has_bounds;
    float pos_min[2], pos_max[2];
    float uv_min[2], uv_max[2];
} D3D9FrameDraw;

typedef struct {
    int active;
    uint32_t d3d_ptr, dev_ptr, hwnd;
    uint32_t width, height;
    uint32_t backbuffer_obj, depth_obj, render_target_obj;
    uint32_t render_state[512];
    uint32_t sampler_state[16][16];
    uint32_t vs_sampler_state[5][16]; /* D3D9 stages 256..260 (vertex s0..s3) */
    uint32_t tex_stage_state[8][32];
    uint32_t textures[16];
    uint32_t vs_textures[5];          /* D3D9 stages 256..260 */
    uint32_t stream_vb[16];
    uint32_t stream_offset[16];
    uint32_t stream_stride[16];
    uint32_t ib_obj;
    uint32_t vdecl_obj;
    uint32_t fvf;
    uint32_t vs_obj, ps_obj;
    uint32_t viewport[4];
    float viewport_minz, viewport_maxz;
    int32_t scissor[4];
    int scissor_set;
    float world[16], view[16], proj[16];
    /* 0.16.15: D3DTS_TEXTURE0..7 texture coordinate transformation matrices. */
    float tex_matrix[8][16];
    uint32_t clear_color;
    int in_scene;
    float vs_const_f[256 * 4];
    float ps_const_f[224 * 4];
    int32_t vs_const_i[16 * 4];
    int32_t vs_const_b[16];
    int32_t ps_const_i[16 * 4];
    int32_t ps_const_b[16];
    uint32_t vs_const_serial;
    uint32_t ps_const_serial;
    float material[17];
    int material_set;
    /* 0.16.57: occlusion query currently between Issue(BEGIN) and Issue(END)
     * and its 1-based slot in the current frame's query list. */
    uint32_t active_query_obj;
    uint32_t active_query_serial;
    uint32_t active_query_slot;
    /* 0.16.60: implicit backbuffer depth surface created with the device. */
    uint32_t default_depth_obj;
} D3D9DeviceState;

static D3D9Texture g_d3d9_tex[D3D9_MAX_TEX];
static D3D9Buffer g_d3d9_vb[D3D9_MAX_VB];
static D3D9Buffer g_d3d9_ib[D3D9_MAX_IB];
static D3D9Surface g_d3d9_surf[D3D9_MAX_SURF];
static D3D9VDecl g_d3d9_vdecl[D3D9_MAX_VDECL];
static D3D9Shader g_d3d9_vs[D3D9_MAX_VS];
static D3D9Shader g_d3d9_ps[D3D9_MAX_PS];
static D3D9DeviceState g_d3d9_dev;

uint32_t tmnf_d3d9_client_width(void) {
    D3D9DeviceState *d = &g_d3d9_dev;
    return (d->backbuffer_obj != 0u && d->width > 0u) ? d->width : g_d3d9_display_w;
}
uint32_t tmnf_d3d9_client_height(void) {
    D3D9DeviceState *d = &g_d3d9_dev;
    return (d->backbuffer_obj != 0u && d->height > 0u) ? d->height : g_d3d9_display_h;
}

static TmnfMetalVertex *g_d3d9_frame_verts = NULL;
static uint32_t g_d3d9_frame_vert_count = 0;
static uint32_t g_d3d9_frame_vert_cap = 0;
static float *g_d3d9_frame_shader_verts = NULL;
static uint32_t g_d3d9_frame_shader_float_count = 0;
static uint32_t g_d3d9_frame_shader_float_cap = 0;
static float *g_d3d9_frame_consts = NULL;
static uint32_t g_d3d9_frame_const_float_count = 0;
static uint32_t g_d3d9_frame_const_float_cap = 0;
static int g_d3d9_snap_vs_valid = 0, g_d3d9_snap_ps_valid = 0;
static uint32_t g_d3d9_snap_vs_serial = 0u, g_d3d9_snap_ps_serial = 0u;
static uint32_t g_d3d9_snap_vs_offset = 0u, g_d3d9_snap_ps_offset = 0u;
static uint32_t g_d3d9_snap_vs_count = 0u, g_d3d9_snap_ps_count = 0u;
static D3D9FrameDraw *g_d3d9_frame_draws = NULL;
static uint32_t g_d3d9_frame_draw_count = 0;
static uint32_t g_d3d9_frame_draw_cap = 0;
/* 0.16.57: occlusion queries submitted in the frame being collected. */
#define D3D9_MAX_FRAME_QUERIES 4096u
static uint32_t g_d3d9_frame_query_objs[D3D9_MAX_FRAME_QUERIES];
static uint32_t g_d3d9_frame_query_serials[D3D9_MAX_FRAME_QUERIES];
static uint32_t g_d3d9_frame_query_count = 0u;
/* 0.16.59: unique revision sequence for vertex/index buffer contents and the
 * frame serial used to pin cache entries still referenced by the current
 * frame's draw list. */
static uint32_t g_d3d9_buffer_seq = 0u;
static uint32_t g_d3d9_frame_serial = 1u;
static uint32_t g_d3d9_query_serial_seq = 0u;
static TmnfMetalDrawCall *g_d3d9_metal_draws = NULL;
static uint32_t g_d3d9_metal_draw_cap = 0;
static TmnfMetalShaderPipeline *g_d3d9_metal_shaders = NULL;
static uint32_t g_d3d9_metal_shader_cap = 0;
static uint8_t *g_d3d9_capture = NULL;
static uint32_t g_d3d9_capture_w = 0, g_d3d9_capture_h = 0;
static int g_d3d9_capture_next = 0;
static uint32_t g_d3d9_draw_calls_total = 0;
static uint32_t g_d3d9_vertices_total = 0;
static uint32_t g_d3d9_shader_draw_calls_total = 0;
static uint32_t g_d3d9_shader_draw_vertices_total = 0;
static uint32_t g_d3d9_textures_created = 0;
static uint32_t g_d3d9_rgba_revision_seq = 0;
static int g_d3d9_material_logged = 0;
static uint32_t g_d3d9_probe_logs[3];
static int g_d3d9_shader_draw_logs = 0;
static int g_d3d9_shader_draw_warned = 0;
static int g_d3d9_draw_state_logs = 0;
static uint32_t g_d3d9_vs_const_logged_obj = 0u;
static int g_d3d9_vs_const_logs = 0;
static int g_d3d9_tex_set_logs = 0;
static uint32_t g_d3d9_gettex_calls = 0u;
static uint32_t g_d3d9_gettss_calls = 0u;
static int g_d3d9_gettex_logs = 0;
static int g_d3d9_gettss_logs = 0;
static int g_d3d9_surface_load_logs = 0;
static int g_d3d9_tss_logs = 0;
static int g_d3d9_shader_set_logs = 0;
static uint8_t g_d3d9_draw_index_logged[64];
static int g_d3d9_menu_table_logged = 0;
static int g_d3d9_steady_table_logged = 0;
static uint32_t g_d3d9_sb_capture_count = 0u;
static uint32_t g_d3d9_sb_apply_count = 0u;
static uint32_t g_d3d9_sb_created_count = 0u;
static uint32_t g_d3d9_sb_recorded_count = 0u;
static int g_d3d9_clear_logs = 0;
static int g_d3d9_retire_logs = 0;
static int g_d3d9_tex_diag_logs = 0;
static int g_d3d9_bound_release_logs = 0;
static int g_d3d9_texture_pool_logged = 0;
static int g_d3d9_last_ds_valid = 0;
static uint32_t g_d3d9_last_ds_vs = 0u, g_d3d9_last_ds_ps = 0u;
static uint32_t g_d3d9_last_ds_tex = 0u, g_d3d9_last_ds_fmt = 0u;
static uint32_t g_d3d9_last_ds_stages = 0u, g_d3d9_last_ds_cop = 0u;
static uint32_t g_d3d9_last_ds_rev = 0u;

static char g_d3d9_missing_names[D3D9_MAX_MISSING_NAMES][64];
static uint32_t g_d3d9_missing_counts[D3D9_MAX_MISSING_NAMES];
static int g_d3d9_missing_distinct = 0;
static uint32_t g_d3d9_missing_total = 0;
static uint8_t g_d3d9_missing_logged[512];
static uint8_t g_d3d9_missing_res_logged[16][32];

static float grf32(uint32_t a) {
    if (!guest_ok(a, 4u)) return 0.0f;
    float v;
    memcpy(&v, guest_base() + a, 4u);
    return v;
}

static void gwf32(uint32_t a, float v) {
    if (!guest_ok(a, 4u)) return;
    memcpy(guest_base() + a, &v, 4u);
}

static void mat_identity(float m[16]) {
    memset(m, 0, 16u * sizeof(float));
    m[0] = m[5] = m[10] = m[15] = 1.0f;
}

static void mat_mul(float out[16], const float a[16], const float b[16]) {
    float tmp[16];
    for (int i = 0; i < 4; i++) {
        for (int j = 0; j < 4; j++) {
            float sum = 0.0f;
            for (int k = 0; k < 4; k++) sum += a[i * 4 + k] * b[k * 4 + j];
            tmp[i * 4 + j] = sum;
        }
    }
    memcpy(out, tmp, sizeof(tmp));
}

static void read_matrix(uint32_t ptr, float out[16]) {
    for (int i = 0; i < 16; i++) out[i] = grf32(ptr + (uint32_t)i * 4u);
}

static int d3d9_format_is_depth(uint32_t fmt) {
    return (fmt >= 70u && fmt <= 80u) ? 1 : 0;
}

static uint32_t bytes_per_pixel_fmt(uint32_t fmt) {
    switch (fmt) {
        case 20u: return 3u;
        case 21u: case 22u: case 31u: case 32u: case 33u: case 34u: case 35u: case 36u:
        case 62u: case 63u: case 64u: case 75u: case 77u: case 80u: return 4u;
        case 23u: case 24u: case 25u: case 26u: case 51u: case 60u: case 61u: case 70u:
        case 81u: case 117u: return 2u;
        case 28u: case 50u: return 1u;
        case 111u: return 2u;
        case 112u: case 114u: return 4u;
        case 113u: case 115u: return 8u;
        case 116u: return 16u;
        default: return 4u;
    }
}

static uint32_t d3d9_surface_byte_size(uint32_t w, uint32_t h, uint32_t fmt) {
    if (w == 0u) w = 1u;
    if (h == 0u) h = 1u;
    if (fmt == 0x31545844u) return ((w + 3u) >> 2) * ((h + 3u) >> 2) * 8u;
    if (fmt == 0x33545844u || fmt == 0x35545844u || fmt == 0x32495441u ||
        fmt == 0x32545844u || fmt == 0x34545844u) {
        return ((w + 3u) >> 2) * ((h + 3u) >> 2) * 16u;
    }
    uint64_t sz = (uint64_t)w * (uint64_t)h * bytes_per_pixel_fmt(fmt);
    if (sz > 96ULL * 1024ULL * 1024ULL) sz = 96ULL * 1024ULL * 1024ULL;
    if (sz < 16ULL) sz = 16ULL;
    return (uint32_t)sz;
}

static uint32_t d3d9_surface_row_pitch(uint32_t w, uint32_t fmt) {
    if (w == 0u) w = 1u;
    if (fmt == 0x31545844u) return ((w + 3u) >> 2) * 8u;
    if (fmt == 0x33545844u || fmt == 0x35545844u || fmt == 0x32495441u ||
        fmt == 0x32545844u || fmt == 0x34545844u) {
        return ((w + 3u) >> 2) * 16u;
    }
    return w * bytes_per_pixel_fmt(fmt);
}

static void d3d9_init_res_obj(uint32_t obj, uint32_t type, uint32_t index) {
    gzero(obj, D3D9_RES_STRIDE);
    gw32(obj + 0u, D3D9_DEV_VTABLE);
    gw32(obj + 4u, D3D9_MAGIC);
    gw32(obj + 8u, type);
    gw32(obj + 12u, index);
}

static int d3d9_obj_in_range(uint32_t obj, uint32_t base, uint32_t count, uint32_t index) {
    if (obj < base) return 0;
    uint32_t off = obj - base;
    if (off % D3D9_RES_STRIDE != 0u) return 0;
    uint32_t i = off / D3D9_RES_STRIDE;
    return i == index && i < count;
}

static D3D9Texture *d3d9_tex_from_obj(uint32_t obj) {
    if (obj < D3D9_TEX_BASE) return NULL;
    uint32_t off = obj - D3D9_TEX_BASE;
    if (off % D3D9_RES_STRIDE != 0u) return NULL;
    uint32_t i = off / D3D9_RES_STRIDE;
    if (i >= D3D9_MAX_TEX) return NULL;
    D3D9Texture *t = &g_d3d9_tex[i];
    return (t->used && t->obj == obj) ? t : NULL;
}

static D3D9Buffer *d3d9_vb_from_obj(uint32_t obj) {
    if (obj < D3D9_VB_BASE) return NULL;
    uint32_t off = obj - D3D9_VB_BASE;
    if (off % D3D9_RES_STRIDE != 0u) return NULL;
    uint32_t i = off / D3D9_RES_STRIDE;
    if (i >= D3D9_MAX_VB) return NULL;
    D3D9Buffer *b = &g_d3d9_vb[i];
    return (b->used && b->obj == obj) ? b : NULL;
}

static D3D9Buffer *d3d9_ib_from_obj(uint32_t obj) {
    if (obj < D3D9_IB_BASE) return NULL;
    uint32_t off = obj - D3D9_IB_BASE;
    if (off % D3D9_RES_STRIDE != 0u) return NULL;
    uint32_t i = off / D3D9_RES_STRIDE;
    if (i >= D3D9_MAX_IB) return NULL;
    D3D9Buffer *b = &g_d3d9_ib[i];
    return (b->used && b->obj == obj) ? b : NULL;
}

static D3D9Surface *d3d9_surf_from_obj(uint32_t obj) {
    if (obj < D3D9_SURF_BASE) return NULL;
    uint32_t off = obj - D3D9_SURF_BASE;
    if (off % D3D9_RES_STRIDE != 0u) return NULL;
    uint32_t i = off / D3D9_RES_STRIDE;
    if (i >= D3D9_MAX_SURF) return NULL;
    D3D9Surface *s = &g_d3d9_surf[i];
    return (s->used && s->obj == obj) ? s : NULL;
}

/* 0.16.59: identifies the render target currently bound to the device. The
 * Metal renderer keys its GPU render targets on the id: 0 is the swap-chain
 * backbuffer, a texture's container object is that texture, and a standalone
 * render target uses its surface object.
 * 0.16.60: also reports the cube face (0xFFFFFFFF for 2D) and the bound
 * depth-stencil target (0 = the color target's own depth buffer, otherwise a
 * depth texture's container object or a standalone depth surface). */
static void d3d9_current_render_target(const D3D9DeviceState *d, uint32_t *out_obj,
                                       uint32_t *out_w, uint32_t *out_h,
                                       uint32_t *out_face, uint32_t *out_ds_obj,
                                       uint32_t *out_ds_w, uint32_t *out_ds_h) {
    *out_obj = 0u;
    *out_w = d ? d->width : g_d3d9_display_w;
    *out_h = d ? d->height : g_d3d9_display_h;
    if (out_face) *out_face = 0xFFFFFFFFu;
    if (out_ds_obj) *out_ds_obj = 0u;
    if (out_ds_w) *out_ds_w = d ? d->width : g_d3d9_display_w;
    if (out_ds_h) *out_ds_h = d ? d->height : g_d3d9_display_h;
    if (!d) return;
    D3D9Surface *s = d3d9_surf_from_obj(d->render_target_obj);
    if (s) {
        if (s->container_obj) {
            D3D9Texture *t = d3d9_tex_from_obj(s->container_obj);
            *out_obj = s->container_obj;
            if (t) {
                t->rt_used = 1;
                if (t->width > 0u && t->height > 0u) {
                    *out_w = t->width;
                    *out_h = t->height;
                } else {
                    *out_w = s->width;
                    *out_h = s->height;
                }
                if (out_face && t->is_cube) *out_face = s->face & 7u;
            } else {
                *out_w = s->width;
                *out_h = s->height;
            }
        } else if (!s->is_backbuffer) {
            *out_obj = s->obj;
            *out_w = s->width;
            *out_h = s->height;
        }
    }
    if (d->depth_obj != 0u && d->depth_obj != d->default_depth_obj) {
        D3D9Surface *ds = d3d9_surf_from_obj(d->depth_obj);
        if (ds) {
            if (ds->container_obj) {
                D3D9Texture *dt = d3d9_tex_from_obj(ds->container_obj);
                if (out_ds_obj) *out_ds_obj = ds->container_obj;
                if (dt) {
                    dt->rt_used = 1;
                    if (out_ds_w) *out_ds_w = dt->width ? dt->width : ds->width;
                    if (out_ds_h) *out_ds_h = dt->height ? dt->height : ds->height;
                } else {
                    if (out_ds_w) *out_ds_w = ds->width;
                    if (out_ds_h) *out_ds_h = ds->height;
                }
            } else {
                if (out_ds_obj) *out_ds_obj = ds->obj;
                if (out_ds_w) *out_ds_w = ds->width;
                if (out_ds_h) *out_ds_h = ds->height;
            }
        }
    }
}

static D3D9VDecl *d3d9_vdecl_from_obj(uint32_t obj) {
    if (obj < D3D9_VDECL_BASE) return NULL;
    uint32_t off = obj - D3D9_VDECL_BASE;
    if (off % D3D9_RES_STRIDE != 0u) return NULL;
    uint32_t i = off / D3D9_RES_STRIDE;
    if (i >= D3D9_MAX_VDECL) return NULL;
    D3D9VDecl *v = &g_d3d9_vdecl[i];
    return (v->used && v->obj == obj) ? v : NULL;
}

static D3D9Shader *d3d9_vs_from_obj(uint32_t obj) {
    if (obj < D3D9_VS_BASE) return NULL;
    uint32_t off = obj - D3D9_VS_BASE;
    if (off % D3D9_RES_STRIDE != 0u) return NULL;
    uint32_t i = off / D3D9_RES_STRIDE;
    if (i >= D3D9_MAX_VS) return NULL;
    D3D9Shader *s = &g_d3d9_vs[i];
    return (s->used && s->obj == obj) ? s : NULL;
}

static D3D9Shader *d3d9_ps_from_obj(uint32_t obj) {
    if (obj < D3D9_PS_BASE) return NULL;
    uint32_t off = obj - D3D9_PS_BASE;
    if (off % D3D9_RES_STRIDE != 0u) return NULL;
    uint32_t i = off / D3D9_RES_STRIDE;
    if (i >= D3D9_MAX_PS) return NULL;
    D3D9Shader *s = &g_d3d9_ps[i];
    return (s->used && s->obj == obj) ? s : NULL;
}

/* 0.16.7: analyses and translates a compiled D3D9 shader to Metal source on
 * first use. The result is cached in the shader object. */
static int d3d9_shader_ensure_msl(D3D9Shader *s, int is_pixel);

static uint64_t d3d9_msl_hash(const char *buf) {
    uint64_t h = 1469598103934665603ULL;
    for (const unsigned char *p = (const unsigned char *)buf; *p; p++)
        h = (h ^ *p) * 1099511628211ULL;
    return h ? h : 1ULL;
}

/* 0.16.60: translates a pixel-shader variant whose masked samplers are D3D9
 * depth textures (Metal depth2d sample_compare). 0.16.64 also emits a variant
 * for cube-sampler stages (SM1 shaders have no dcl_cube token). Returns the
 * cached MSL and its hash. */
static int d3d9_shader_ensure_msl_mask(D3D9Shader *s, int is_pixel, uint32_t depth_mask,
                                       uint32_t cube_mask, const char **out_msl,
                                       uint64_t *out_hash) {
    if (!d3d9_shader_ensure_msl(s, is_pixel)) return 0;
    if (!is_pixel) {
        depth_mask &= 0xFu;
        cube_mask &= 0xFu;
    }
    cube_mask &= ~s->info.cube_sampler_mask;
    if (depth_mask == 0u && cube_mask == 0u) {
        if (out_msl) *out_msl = s->msl;
        if (out_hash) *out_hash = s->msl_hash;
        return s->msl ? 1 : 0;
    }
    uint32_t key = (depth_mask & 0xFFFFu) | ((cube_mask & 0xFFFFu) << 16);
    for (int i = 0; i < s->msl_variant_count && i < 8; i++) {
        if (s->msl_variant_key[i] == key && s->msl_variant[i]) {
            if (out_msl) *out_msl = s->msl_variant[i];
            if (out_hash) *out_hash = s->msl_variant_hash[i];
            return 1;
        }
    }
    const uint32_t *tokens = (const uint32_t *)(guest_base() + s->tokens_ptr);
    char *buf = (char *)malloc(65536u);
    if (!buf) return 0;
    char slog[256];
    slog[0] = '\0';
    int ok = tmnf_translate_dx9_shader_masks(tokens, s->token_count, is_pixel, depth_mask,
                                             cube_mask, buf, 65536u, slog, sizeof(slog));
    if (!ok) {
        free(buf);
        static int variant_fail_logs = 0;
        if (variant_fail_logs < 4) {
            variant_fail_logs++;
            log_line("D3D9 %s shader 0x%08X sampler variant failed: %s\n",
                     is_pixel ? "pixel" : "vertex", s->obj,
                     slog[0] ? slog : "unsupported bytecode");
        }
        return 0;
    }
    int slot = s->msl_variant_count < 8 ? s->msl_variant_count : 0;
    if (s->msl_variant_count < 8) s->msl_variant_count++;
    if (s->msl_variant[slot]) free(s->msl_variant[slot]);
    s->msl_variant[slot] = buf;
    s->msl_variant_key[slot] = key;
    s->msl_variant_hash[slot] = d3d9_msl_hash(buf);
    if (out_msl) *out_msl = buf;
    if (out_hash) *out_hash = s->msl_variant_hash[slot];
    return 1;
}

static int d3d9_shader_ensure_msl(D3D9Shader *s, int is_pixel) {
    if (!s || !s->used) return 0;
    if (!s->tokens_ptr || s->token_count == 0u ||
        !guest_ok(s->tokens_ptr, s->token_count * 4u)) return 0;
    const uint32_t *tokens = (const uint32_t *)(guest_base() + s->tokens_ptr);
    if (!s->analyzed) {
        s->analyzed = 1;
        if (!tmnf_shader_analyze(tokens, s->token_count, is_pixel, &s->info)) {
            s->xlate_state = -1;
            log_line("D3D9 %s shader 0x%08X analysis failed\n",
                     is_pixel ? "pixel" : "vertex", s->obj);
            return 0;
        }
    }
    if (s->xlate_state != 0) return s->xlate_state > 0 ? 1 : 0;
    char *buf = (char *)malloc(65536u);
    if (!buf) { s->xlate_state = -1; return 0; }
    char slog[256];
    slog[0] = '\0';
    int ok = tmnf_translate_dx9_shader_depth(tokens, s->token_count, is_pixel, 0u,
                                             buf, 65536u, slog, sizeof(slog));
    if (!ok) {
        free(buf);
        s->xlate_state = -1;
        log_line("D3D9 %s shader 0x%08X translation failed: %s\n",
                 is_pixel ? "pixel" : "vertex", s->obj, slog[0] ? slog : "unsupported bytecode");
        return 0;
    }
    s->msl = buf;
    s->xlate_state = 1;
    s->msl_hash = d3d9_msl_hash(buf);
    /* 0.16.18: log the translated Metal source once per shader kind so the
     * phone log shows how the game's vertex shader constants and texture
     * coordinate outputs were translated. */
    {
        static int vs_msl_logs = 0, ps_msl_logs = 0;
        int *cnt = is_pixel ? &ps_msl_logs : &vs_msl_logs;
        if (*cnt < 2) {
            (*cnt)++;
            size_t full = strlen(buf);
            size_t limit = full > 6000u ? 6000u : full;
            log_line("D3D9 %s shader 0x%08X MSL (%u bytes):\n",
                     is_pixel ? "pixel" : "vertex", s->obj, (unsigned)full);
            size_t off = 0u;
            while (off < limit) {
                size_t chunk = limit - off;
                if (chunk > 420u) chunk = 420u;
                char mline[460];
                memcpy(mline, buf + off, chunk);
                mline[chunk] = '\0';
                log_line("%s\n", mline);
                off += chunk;
            }
        }
    }
    return 1;
}

/* 0.16.59: HLSL shaders carry their uniform defaults as def instructions. The
 * translated Metal shader reads the runtime constant file instead of folding
 * those defaults (so the game's Set*ShaderConstant calls take effect), so seed
 * each still-zero constant register with the def value when the shader is
 * created; otherwise a uniform the game never sets would read as zero. */
static int d3d9_sm1_param_count(int op, int major, int minor) {
    switch (op) {
        case 0: return 0;
        case 31: return 2;
        case 81: case 48: return 5;
        case 47: return 2;
        case 1: case 6: case 7: case 14: case 15: case 16: case 19: case 35:
        case 36: case 46: case 78: case 79:
            return 2;
        case 2: case 3: case 5: case 8: case 9: case 10: case 11: case 12:
        case 13: case 17: case 20: case 21: case 22: case 23: case 24:
        case 32: case 33:
            return 3;
        case 4: case 18: case 80: case 88: case 90: return 4;
        case 65: return 1;
        case 66: return major >= 2 ? 3 : (minor >= 4 ? 2 : 1);
        case 63: return 2;
        case 41: case 45: return 2;
        case 40: case 27: case 38: return 1;
        case 44: case 42: case 43: case 29: case 39: return 0;
        default: return 0;
    }
}

static void d3d9_apply_shader_def_defaults(const uint32_t *tokens, uint32_t count,
                                           float *consts, uint32_t max_regs,
                                           uint32_t *serial) {
    if (!tokens || count < 2u || !consts) return;
    uint32_t ver = tokens[0];
    int major = (int)((ver >> 8) & 0xFFu);
    int minor = (int)(ver & 0xFFu);
    uint32_t p = 1u;
    while (p < count) {
        uint32_t inst = tokens[p++];
        if (inst == 0x0000FFFFu) break;
        if ((inst & 0xFFFFu) == 0xFFFEu) {
            p += (inst >> 16) & 0x7FFFu;
            continue;
        }
        int op = (int)(inst & 0xFFFFu);
        int pc = (int)((inst >> 24) & 0xFu);
        if (major < 2 && pc == 0) pc = d3d9_sm1_param_count(op, major, minor);
        if (p + (uint32_t)pc > count) break;
        if (op == 81 && pc >= 5) {
            int rn = (int)(tokens[p] & 0x7FFu);
            if (rn >= 0 && (uint32_t)rn < max_regs) {
                int all_zero = 1;
                for (int k = 0; k < 4; k++) {
                    if (consts[rn * 4 + k] != 0.0f) { all_zero = 0; break; }
                }
                if (all_zero) {
                    for (int k = 0; k < 4; k++) {
                        float f = 0.0f;
                        memcpy(&f, &tokens[p + 1u + (uint32_t)k], 4u);
                        consts[rn * 4 + k] = f;
                    }
                    if (serial) (*serial)++;
                }
            }
        }
        p += (uint32_t)pc;
    }
}

static uint32_t d3d9_guest_alloc(uint32_t size) {
    uint32_t ptr = tmnf_win32_heap_alloc(size, 1);
    if (ptr && guest_ok(ptr, size)) return ptr;
    return 0u;
}

static void d3d9_free_d3dx_buffers(void);
static void d3d9_free_extra_objects(void);
static void d3d9_cube_free_storage(D3D9Texture *t, int free_guest);

static void d3d9_free_resources(void) {
    for (int i = 0; i < D3D9_MAX_TEX; i++) {
        if (g_d3d9_tex[i].is_cube) d3d9_cube_free_storage(&g_d3d9_tex[i], 0);
        if (g_d3d9_tex[i].rgba) { free(g_d3d9_tex[i].rgba); g_d3d9_tex[i].rgba = NULL; }
    }
    for (int i = 0; i < D3D9_MAX_SURF; i++) {
        if (g_d3d9_surf[i].rgba) { free(g_d3d9_surf[i].rgba); g_d3d9_surf[i].rgba = NULL; }
    }
    for (int i = 0; i < D3D9_MAX_VS; i++) {
        if (g_d3d9_vs[i].msl) { free(g_d3d9_vs[i].msl); g_d3d9_vs[i].msl = NULL; }
        for (int k = 0; k < 8; k++)
            if (g_d3d9_vs[i].msl_variant[k]) { free(g_d3d9_vs[i].msl_variant[k]); g_d3d9_vs[i].msl_variant[k] = NULL; }
    }
    for (int i = 0; i < D3D9_MAX_PS; i++) {
        if (g_d3d9_ps[i].msl) { free(g_d3d9_ps[i].msl); g_d3d9_ps[i].msl = NULL; }
        for (int k = 0; k < 8; k++)
            if (g_d3d9_ps[i].msl_variant[k]) { free(g_d3d9_ps[i].msl_variant[k]); g_d3d9_ps[i].msl_variant[k] = NULL; }
    }
    memset(g_d3d9_tex, 0, sizeof(g_d3d9_tex));
    memset(g_d3d9_vb, 0, sizeof(g_d3d9_vb));
    memset(g_d3d9_ib, 0, sizeof(g_d3d9_ib));
    memset(g_d3d9_surf, 0, sizeof(g_d3d9_surf));
    memset(g_d3d9_vdecl, 0, sizeof(g_d3d9_vdecl));
    memset(g_d3d9_vs, 0, sizeof(g_d3d9_vs));
    memset(g_d3d9_ps, 0, sizeof(g_d3d9_ps));
    d3d9_free_d3dx_buffers();
    d3d9_free_extra_objects();
    g_d3d9_frame_vert_count = 0;
    g_d3d9_frame_draw_count = 0;
    g_d3d9_frame_shader_float_count = 0;
    g_d3d9_frame_const_float_count = 0;
    g_d3d9_frame_query_count = 0u;
    g_d3d9_snap_vs_valid = 0;
    g_d3d9_snap_ps_valid = 0;
    g_d3d9_textures_created = 0;
    g_d3d9_draw_calls_total = 0;
    g_d3d9_vertices_total = 0;
    g_d3d9_shader_draw_calls_total = 0;
    g_d3d9_shader_draw_vertices_total = 0;
    g_d3d9_shader_draw_logs = 0;
    g_d3d9_shader_draw_warned = 0;
    g_d3d9_material_logged = 0;
    memset(g_d3d9_probe_logs, 0, sizeof(g_d3d9_probe_logs));
    g_d3d9_draw_state_logs = 0;
    g_d3d9_vs_const_logged_obj = 0u;
    g_d3d9_vs_const_logs = 0;
    g_d3d9_tex_set_logs = 0;
    g_d3d9_gettex_calls = 0u;
    g_d3d9_gettss_calls = 0u;
    g_d3d9_gettex_logs = 0;
    g_d3d9_gettss_logs = 0;
    g_d3d9_surface_load_logs = 0;
    g_d3d9_tss_logs = 0;
    g_d3d9_shader_set_logs = 0;
    g_d3d9_menu_table_logged = 0;
    g_d3d9_steady_table_logged = 0;
    g_d3d9_clear_logs = 0;
    g_d3d9_retire_logs = 0;
    g_d3d9_tex_diag_logs = 0;
    g_d3d9_bound_release_logs = 0;
    g_d3d9_texture_pool_logged = 0;
    memset(g_d3d9_draw_index_logged, 0, sizeof(g_d3d9_draw_index_logged));
    g_d3d9_last_ds_valid = 0;
    g_d3d9_last_ds_vs = 0u;
    g_d3d9_last_ds_ps = 0u;
    g_d3d9_last_ds_tex = 0u;
    g_d3d9_last_ds_fmt = 0u;
    g_d3d9_last_ds_stages = 0u;
    g_d3d9_last_ds_cop = 0u;
    g_d3d9_last_ds_rev = 0u;
    vcache_clear_all();
}

static void d3d9_reset_state(void) {
    d3d9_free_resources();
    g_d3d9_present_count = 0;
    g_d3d9_last_draws = 0u;
    g_d3d9_last_triangles = 0u;
    g_d3d9_last_present_ok = 0;
    memset(&g_d3d9_dev, 0, sizeof(g_d3d9_dev));
    g_d3d9_dev.width = g_d3d9_display_w;
    g_d3d9_dev.height = g_d3d9_display_h;
    g_d3d9_dev.scissor[2] = (int32_t)g_d3d9_display_w;
    g_d3d9_dev.scissor[3] = (int32_t)g_d3d9_display_h;
    g_d3d9_dev.scissor_set = 1;
    g_d3d9_dev.dev_ptr = D3D9_DEV_OBJ;
    g_d3d9_dev.d3d_ptr = D3D9_OBJ;
    mat_identity(g_d3d9_dev.world);
    mat_identity(g_d3d9_dev.view);
    mat_identity(g_d3d9_dev.proj);
    for (int s = 0; s < 8; s++) mat_identity(g_d3d9_dev.tex_matrix[s]);
    g_d3d9_dev.render_state[7] = 1u;   /* ZENABLE */
    g_d3d9_dev.render_state[8] = 3u;   /* FILLMODE SOLID */
    g_d3d9_dev.render_state[14] = 1u;  /* ZWRITEENABLE */
    g_d3d9_dev.render_state[19] = 2u;  /* SRCBLEND ONE */
    g_d3d9_dev.render_state[20] = 1u;  /* DESTBLEND ZERO */
    g_d3d9_dev.render_state[22] = 3u;  /* CULLMODE CCW */
    g_d3d9_dev.render_state[23] = 4u;  /* ZFUNC LESSEQUAL */
    g_d3d9_dev.render_state[25] = 8u;  /* ALPHAFUNC ALWAYS */
    g_d3d9_dev.render_state[27] = 0u;  /* ALPHABLENDENABLE FALSE */
    g_d3d9_dev.render_state[53] = 1u;  /* STENCILFAIL KEEP */
    g_d3d9_dev.render_state[54] = 1u;  /* STENCILZFAIL KEEP */
    g_d3d9_dev.render_state[55] = 1u;  /* STENCILPASS KEEP */
    g_d3d9_dev.render_state[56] = 8u;  /* STENCILFUNC ALWAYS */
    g_d3d9_dev.render_state[58] = 0xFFFFFFFFu; /* STENCILMASK */
    g_d3d9_dev.render_state[59] = 0xFFFFFFFFu; /* STENCILWRITEMASK */
    g_d3d9_dev.render_state[60] = 0xFFFFFFFFu; /* TEXTUREFACTOR */
    g_d3d9_dev.render_state[168] = 0xFu; /* COLORWRITEENABLE */
    g_d3d9_dev.render_state[171] = 1u; /* BLENDOP ADD */
    g_d3d9_dev.render_state[193] = 0xFFFFFFFFu; /* BLENDFACTOR */
    g_d3d9_dev.render_state[207] = 2u; /* SRCBLENDALPHA ONE */
    g_d3d9_dev.render_state[208] = 1u; /* DESTBLENDALPHA ZERO */
    g_d3d9_dev.render_state[209] = 1u; /* BLENDOPALPHA ADD */
    for (int s = 0; s < 16; s++) {
        g_d3d9_dev.sampler_state[s][1] = 1u; /* ADDRESSU WRAP */
        g_d3d9_dev.sampler_state[s][2] = 1u; /* ADDRESSV WRAP */
        g_d3d9_dev.sampler_state[s][3] = 1u; /* ADDRESSW WRAP */
        g_d3d9_dev.sampler_state[s][5] = 2u; /* MAGFILTER LINEAR */
        g_d3d9_dev.sampler_state[s][6] = 2u; /* MINFILTER LINEAR */
        g_d3d9_dev.sampler_state[s][7] = 0u; /* MIPFILTER NONE (treated as linear) */
        g_d3d9_dev.sampler_state[s][10] = 1u; /* MAXANISOTROPY */
    }
    for (int s = 0; s < 5; s++) {
        g_d3d9_dev.vs_sampler_state[s][1] = 1u;
        g_d3d9_dev.vs_sampler_state[s][2] = 1u;
        g_d3d9_dev.vs_sampler_state[s][3] = 1u;
        g_d3d9_dev.vs_sampler_state[s][5] = 2u;
        g_d3d9_dev.vs_sampler_state[s][6] = 2u;
        g_d3d9_dev.vs_sampler_state[s][7] = 0u;
        g_d3d9_dev.vs_sampler_state[s][10] = 1u;
    }
    for (int s = 0; s < 8; s++) {
        for (int t = 0; t < 32; t++) g_d3d9_dev.tex_stage_state[s][t] = 0xFFFFFFFFu;
    }
    g_d3d9_dev.clear_color = 0xFF000000u;
    g_d3d9_dev.active = 1;
    g_d3d9_missing_distinct = 0;
    g_d3d9_missing_total = 0;
    memset(g_d3d9_missing_names, 0, sizeof(g_d3d9_missing_names));
    memset(g_d3d9_missing_counts, 0, sizeof(g_d3d9_missing_counts));
    memset(g_d3d9_missing_logged, 0, sizeof(g_d3d9_missing_logged));
    memset(g_d3d9_missing_res_logged, 0, sizeof(g_d3d9_missing_res_logged));
}



static void d3d9_missing(const char *iface, uint32_t slot, CpuState *c) {
    char name[64];
    snprintf(name, sizeof(name), "%s::slot_%u", iface, slot);
    g_d3d9_missing_total++;
    for (int i = 0; i < g_d3d9_missing_distinct; i++) {
        if (strcmp(g_d3d9_missing_names[i], name) == 0) {
            g_d3d9_missing_counts[i]++;
            return;
        }
    }
    if (g_d3d9_missing_distinct < D3D9_MAX_MISSING_NAMES) {
        snprintf(g_d3d9_missing_names[g_d3d9_missing_distinct],
                 sizeof(g_d3d9_missing_names[0]), "%s", name);
        g_d3d9_missing_counts[g_d3d9_missing_distinct] = 1u;
        g_d3d9_missing_distinct++;
    }
    if (c) {
        log_line("missing D3D9 method: %s args=(0x%08X,0x%08X,0x%08X,0x%08X) -> safe default\n",
                 name, com_arg(c, 0), com_arg(c, 1), com_arg(c, 2), com_arg(c, 3));
    } else {
        log_line("missing D3D9 method: %s -> safe default\n", name);
    }
}

void tmnf_d3d9_log_missing_summary(void) {
    if (g_d3d9_missing_distinct == 0) {
        log_line("missing D3D9 method summary: none\n");
        return;
    }
    log_line("missing D3D9 method summary (%u calls, %d distinct, safe defaults returned):\n",
             g_d3d9_missing_total, g_d3d9_missing_distinct);
    for (int i = 0; i < g_d3d9_missing_distinct; i++) {
        log_line("  %s x%u\n", g_d3d9_missing_names[i], g_d3d9_missing_counts[i]);
    }
}

static void d3d9_texture_level_dims(const D3D9Texture *t, uint32_t level,
                                    uint32_t *w, uint32_t *h) {
    uint32_t lw = t->width, lh = t->height;
    for (uint32_t i = 0u; i < level; i++) {
        lw = lw > 1u ? (lw >> 1) : 1u;
        lh = lh > 1u ? (lh >> 1) : 1u;
    }
    if (w) *w = lw ? lw : 1u;
    if (h) *h = lh ? lh : 1u;
}

/* 0.16.14: returns the guest buffer of a texture mip level, allocating that
 * level's own storage on first use. Each level has its own pitch and size. */
static uint32_t d3d9_texture_ensure_level(D3D9Texture *t, uint32_t level) {
    if (!t || !t->used || level >= t->levels || level >= D3D9_MAX_LEVELS) return 0u;
    if (t->level_data[level]) return t->level_data[level];
    uint32_t lw = 1u, lh = 1u;
    d3d9_texture_level_dims(t, level, &lw, &lh);
    uint32_t pitch = d3d9_surface_row_pitch(lw, t->format);
    uint32_t size = d3d9_surface_byte_size(lw, lh, t->format);
    if (size < 16u) size = 16u;
    uint32_t ptr = (level == 0u && t->data_ptr) ? t->data_ptr : d3d9_guest_alloc(size);
    if (!ptr) return 0u;
    t->level_data[level] = ptr;
    t->level_pitch[level] = pitch;
    t->level_size[level] = size;
    if (level == 0u) {
        t->data_ptr = ptr;
        t->pitch = pitch;
        t->byte_size = size;
    }
    return ptr;
}

static void d3d9_cube_free_storage(D3D9Texture *t, int free_guest) {
    if (!t || !t->is_cube || !t->cube) return;
    D3D9Cube *cb = t->cube;
    if (free_guest) {
        for (int f = 0; f < 6; f++) {
            for (uint32_t l = 0u; l < t->levels && l < D3D9_MAX_LEVELS; l++) {
                if (cb->data[f][l]) {
                    tmnf_win32_heap_free(cb->data[f][l]);
                    cb->data[f][l] = 0u;
                }
            }
        }
    }
    if (cb->rgba) { free(cb->rgba); cb->rgba = NULL; }
    free(cb);
    t->cube = NULL;
}

static uint32_t d3d9_cube_ensure_face_level(D3D9Texture *t, uint32_t face, uint32_t level) {
    if (!t || !t->is_cube || !t->cube || face >= 6u ||
        level >= t->levels || level >= D3D9_MAX_LEVELS) return 0u;
    D3D9Cube *cb = t->cube;
    if (cb->data[face][level]) return cb->data[face][level];
    uint32_t lw = 1u, lh = 1u;
    d3d9_texture_level_dims(t, level, &lw, &lh);
    uint32_t pitch = d3d9_surface_row_pitch(lw, t->format);
    uint32_t size = d3d9_surface_byte_size(lw, lh, t->format);
    if (size < 16u) size = 16u;
    uint32_t ptr = d3d9_guest_alloc(size);
    if (!ptr) return 0u;
    cb->data[face][level] = ptr;
    cb->pitch[level] = pitch;
    cb->size[level] = size;
    return ptr;
}

static uint32_t d3d9_create_cube_texture_resource(uint32_t edge, uint32_t req_levels,
                                                  uint32_t usage, uint32_t fmt, uint32_t pool) {
    int slot = -1;
    for (int i = 0; i < D3D9_MAX_TEX; i++) {
        if (!g_d3d9_tex[i].used) { slot = i; break; }
    }
    if (slot < 0) return 0u;
    if (edge == 0u) edge = 1u;
    if (edge > 4096u) edge = 4096u;
    uint32_t max_levels = 1u;
    for (uint32_t m = edge; m > 1u && max_levels < 16u; m >>= 1) max_levels++;
    uint32_t levels = req_levels;
    if (levels == 0u || levels > max_levels) levels = max_levels;
    if (levels > 16u) levels = 16u;
    D3D9Texture *t = &g_d3d9_tex[slot];
    memset(t, 0, sizeof(*t));
    t->used = 1;
    t->refs = 1;
    t->width = edge;
    t->height = edge;
    t->format = fmt;
    t->levels = levels;
    t->usage = usage;
    t->pool = pool;
    t->is_cube = 1;
    t->pitch = d3d9_surface_row_pitch(edge, fmt);
    t->byte_size = d3d9_surface_byte_size(edge, edge, fmt);
    t->cube = (D3D9Cube *)calloc(1u, sizeof(D3D9Cube));
    if (!t->cube) {
        memset(t, 0, sizeof(*t));
        return 0u;
    }
    t->dirty = 1;
    t->obj = D3D9_TEX_BASE + (uint32_t)slot * D3D9_RES_STRIDE;
    d3d9_init_res_obj(t->obj, D3D9_TYPE_CUBE, (uint32_t)slot);
    g_d3d9_textures_created++;
    return t->obj;
}

static uint32_t d3d9_create_texture_resource(uint32_t w, uint32_t h, uint32_t req_levels,
                                             uint32_t usage, uint32_t fmt, uint32_t pool) {
    int slot = -1;
    for (int i = 0; i < D3D9_MAX_TEX; i++) {
        if (!g_d3d9_tex[i].used) { slot = i; break; }
    }
    if (slot < 0) return 0u;
    if (w == 0u) w = 1u;
    if (h == 0u) h = 1u;
    uint32_t levels = req_levels;
    if (levels == 0u) {
        levels = 1u;
        uint32_t mw = w, mh = h;
        while ((mw > 1u || mh > 1u) && levels < 16u) {
            mw = mw > 1u ? (mw >> 1) : 1u;
            mh = mh > 1u ? (mh >> 1) : 1u;
            levels++;
        }
    }
    if (levels > 16u) levels = 16u;
    D3D9Texture *t = &g_d3d9_tex[slot];
    memset(t, 0, sizeof(*t));
    t->used = 1;
    t->refs = 1;
    t->width = w;
    t->height = h;
    t->format = fmt;
    t->levels = levels;
    t->usage = usage;
    t->pool = pool;
    t->pitch = d3d9_surface_row_pitch(w, fmt);
    t->byte_size = d3d9_surface_byte_size(w, h, fmt);
    t->data_ptr = d3d9_guest_alloc(t->byte_size);
    t->level_data[0] = t->data_ptr;
    t->level_pitch[0] = t->pitch;
    t->level_size[0] = t->byte_size;
    t->dirty = 1;
    t->obj = D3D9_TEX_BASE + (uint32_t)slot * D3D9_RES_STRIDE;
    d3d9_init_res_obj(t->obj, D3D9_TYPE_TEX, (uint32_t)slot);
    g_d3d9_textures_created++;
    return t->obj;
}

static uint32_t d3d9_create_surface_resource(uint32_t w, uint32_t h, uint32_t fmt,
                                              uint32_t usage, uint32_t pool,
                                              uint32_t container_obj, uint32_t level,
                                              uint32_t shared_data,
                                              int is_depth, int is_backbuffer) {
    int slot = -1;
    for (int i = 0; i < D3D9_MAX_SURF; i++) {
        if (!g_d3d9_surf[i].used) { slot = i; break; }
    }
    if (slot < 0) {
        static int surf_fail_logs = 0;
        if (++surf_fail_logs <= 4) {
            log_line("D3D9 surface pool full (%u slots) for %ux%u fmt=%u\n",
                     (unsigned)D3D9_MAX_SURF, w, h, fmt);
        }
        return 0u;
    }
    if (w == 0u) w = 1u;
    if (h == 0u) h = 1u;
    D3D9Surface *s = &g_d3d9_surf[slot];
    memset(s, 0, sizeof(*s));
    s->used = 1;
    s->refs = 1;
    s->container_obj = container_obj;
    s->level = level;
    s->width = w;
    s->height = h;
    s->format = fmt;
    s->usage = usage;
    s->pool = pool;
    s->is_depth = is_depth;
    s->is_backbuffer = is_backbuffer;
    s->pitch = d3d9_surface_row_pitch(w, fmt);
    s->byte_size = is_depth ? (w * h * 4u) : d3d9_surface_byte_size(w, h, fmt);
    if (shared_data) {
        s->data_ptr = shared_data;
    } else {
        s->data_ptr = d3d9_guest_alloc(s->byte_size);
    }
    s->dirty = 1;
    s->obj = D3D9_SURF_BASE + (uint32_t)slot * D3D9_RES_STRIDE;
    d3d9_init_res_obj(s->obj, D3D9_TYPE_SURF, (uint32_t)slot);
    return s->obj;
}

static void d3d9_mark_texture_dirty(uint32_t tex_obj) {
    D3D9Texture *t = d3d9_tex_from_obj(tex_obj);
    if (t) t->dirty = 1;
}

/* 0.16.9: Released textures and buffers stay alive while the device still has
 * them bound (D3D9 keeps its own reference), then the slot is reclaimed after
 * the frame is presented. The old pools never freed a slot (64 textures was
 * the whole game session), so later menu texture loads failed. */
static int d3d9_texture_is_bound(uint32_t obj) {
    if (!obj) return 0;
    for (int i = 0; i < 16; i++) if (g_d3d9_dev.textures[i] == obj) return 1;
    for (int i = 0; i < 5; i++) if (g_d3d9_dev.vs_textures[i] == obj) return 1;
    return 0;
}

static void d3d9_sweep_retired_objects(void) {
    for (int i = 0; i < D3D9_MAX_TEX; i++) {
        D3D9Texture *t = &g_d3d9_tex[i];
        if (!t->used || !t->retired || t->refs > 0) continue;
        if (d3d9_texture_is_bound(t->obj)) continue;
        for (int k = 0; k < D3D9_MAX_SURF; k++) {
            D3D9Surface *s = &g_d3d9_surf[k];
            if (s->used && s->container_obj == t->obj) {
                if (s->rgba) free(s->rgba);
                memset(s, 0, sizeof(*s));
            }
        }
        /* 0.16.16: return the texture's guest memory (all mip levels) to the
         * guest heap so later menu textures can be allocated. */
        if (g_d3d9_retire_logs < 64) {
            g_d3d9_retire_logs++;
            log_line("D3D9 retire texture 0x%08X \"%s\" %ux%u fmt=%u levels=%u p=%d heap_free=0x%08X\n",
                     t->obj, t->name[0] ? t->name : "-", t->width, t->height, t->format,
                     t->levels, g_d3d9_present_count, tmnf_win32_heap_available());
        }
        for (uint32_t l = 0u; l < t->levels && l < D3D9_MAX_LEVELS; l++) {
            if (t->level_data[l]) {
                tmnf_win32_heap_free(t->level_data[l]);
                t->level_data[l] = 0u;
            }
        }
        if (t->is_cube) d3d9_cube_free_storage(t, 1);
        if (t->rgba) free(t->rgba);
        memset(t, 0, sizeof(*t));
    }
    for (int i = 0; i < D3D9_MAX_VB; i++) {
        D3D9Buffer *b = &g_d3d9_vb[i];
        if (!b->used || !b->retired || b->refs > 0) continue;
        int bound = 0;
        for (int s = 0; s < 16; s++) if (g_d3d9_dev.stream_vb[s] == b->obj) { bound = 1; break; }
        if (!bound) {
            if (g_d3d9_retire_logs < 32 && b->data_ptr) {
                g_d3d9_retire_logs++;
                log_line("D3D9 retire vertex buffer 0x%08X %u bytes heap_free=0x%08X\n",
                         b->obj, b->length, tmnf_win32_heap_available());
            }
            if (b->data_ptr) tmnf_win32_heap_free(b->data_ptr);
            memset(b, 0, sizeof(*b));
        }
    }
    for (int i = 0; i < D3D9_MAX_IB; i++) {
        D3D9Buffer *b = &g_d3d9_ib[i];
        if (!b->used || !b->retired || b->refs > 0) continue;
        if (g_d3d9_dev.ib_obj != b->obj) {
            if (g_d3d9_retire_logs < 32 && b->data_ptr) {
                g_d3d9_retire_logs++;
                log_line("D3D9 retire index buffer 0x%08X %u bytes heap_free=0x%08X\n",
                         b->obj, b->length, tmnf_win32_heap_available());
            }
            if (b->data_ptr) tmnf_win32_heap_free(b->data_ptr);
            memset(b, 0, sizeof(*b));
        }
    }
}

/* 0.16.41: the game's CDx9VisualKeeper::LoadStaticGeometry retries
 * CreateVertexBuffer right after freeing geometry (inside the same frame), so
 * the defer-to-Present sweep was too late and the retry got E_OUTOFMEMORY
 * with a NULL out pointer. Vertex and index data is copied into the frame
 * draw list when the draw is recorded, so a retired, unbound buffer can be
 * reused at once. Textures stay on the Present sweep: the recorded draws
 * keep their RGBA pointer until the scene is rendered. */
static int d3d9_reclaim_retired_vbs(void) {
    int freed = 0;
    for (int i = 0; i < D3D9_MAX_VB; i++) {
        D3D9Buffer *b = &g_d3d9_vb[i];
        if (!b->used || !b->retired || b->refs > 0) continue;
        int bound = 0;
        for (int s = 0; s < 16; s++) if (g_d3d9_dev.stream_vb[s] == b->obj) { bound = 1; break; }
        if (bound) continue;
        if (b->data_ptr) tmnf_win32_heap_free(b->data_ptr);
        memset(b, 0, sizeof(*b));
        freed++;
    }
    return freed;
}

static int d3d9_reclaim_retired_ibs(void) {
    int freed = 0;
    for (int i = 0; i < D3D9_MAX_IB; i++) {
        D3D9Buffer *b = &g_d3d9_ib[i];
        if (!b->used || !b->retired || b->refs > 0) continue;
        if (g_d3d9_dev.ib_obj == b->obj) continue;
        if (b->data_ptr) tmnf_win32_heap_free(b->data_ptr);
        memset(b, 0, sizeof(*b));
        freed++;
    }
    return freed;
}

/* ---- Texture decode (BGRA/BGR/16-bit/DXT1/3/5) to RGBA8 for Metal ---- */
static uint16_t rd16g(uint32_t a) {
    if (!guest_ok(a, 2u)) return 0u;
    const uint8_t *p = guest_base() + a;
    return (uint16_t)(p[0] | ((uint16_t)p[1] << 8));
}

static void rgb565_to_rgb(uint16_t c, uint8_t *r, uint8_t *g, uint8_t *b) {
    uint32_t rr = (c >> 11) & 0x1Fu;
    uint32_t gg = (c >> 5) & 0x3Fu;
    uint32_t bb = c & 0x1Fu;
    *r = (uint8_t)((rr * 255u) / 31u);
    *g = (uint8_t)((gg * 255u) / 63u);
    *b = (uint8_t)((bb * 255u) / 31u);
}

static void decode_color_block(const uint8_t *blk, int dxt1, uint8_t out[4][4][4]) {
    uint16_t c0 = (uint16_t)(blk[0] | ((uint16_t)blk[1] << 8));
    uint16_t c1 = (uint16_t)(blk[2] | ((uint16_t)blk[3] << 8));
    uint8_t r0, g0, b0, r1, g1, b1;
    rgb565_to_rgb(c0, &r0, &g0, &b0);
    rgb565_to_rgb(c1, &r1, &g1, &b1);
    uint8_t pal[4][4];
    pal[0][0] = r0; pal[0][1] = g0; pal[0][2] = b0; pal[0][3] = 255;
    pal[1][0] = r1; pal[1][1] = g1; pal[1][2] = b1; pal[1][3] = 255;
    if (!dxt1 || c0 > c1) {
        pal[2][0] = (uint8_t)((2u * r0 + r1) / 3u);
        pal[2][1] = (uint8_t)((2u * g0 + g1) / 3u);
        pal[2][2] = (uint8_t)((2u * b0 + b1) / 3u);
        pal[2][3] = 255;
        pal[3][0] = (uint8_t)((r0 + 2u * r1) / 3u);
        pal[3][1] = (uint8_t)((g0 + 2u * g1) / 3u);
        pal[3][2] = (uint8_t)((b0 + 2u * b1) / 3u);
        pal[3][3] = 255;
    } else {
        pal[2][0] = (uint8_t)((r0 + r1) / 2u);
        pal[2][1] = (uint8_t)((g0 + g1) / 2u);
        pal[2][2] = (uint8_t)((b0 + b1) / 2u);
        pal[2][3] = 255;
        pal[3][0] = 0; pal[3][1] = 0; pal[3][2] = 0; pal[3][3] = 0;
    }
    uint32_t bits = (uint32_t)blk[4] | ((uint32_t)blk[5] << 8) |
                    ((uint32_t)blk[6] << 16) | ((uint32_t)blk[7] << 24);
    for (int i = 0; i < 16; i++) {
        int idx = (int)((bits >> (i * 2)) & 3u);
        for (int k = 0; k < 4; k++) out[i / 4][i % 4][k] = pal[idx][k];
    }
}

static void decode_alpha_dxt3(const uint8_t *blk, uint8_t out[4][4][4]) {
    uint64_t bits = 0;
    for (int i = 0; i < 8; i++) bits |= ((uint64_t)blk[i]) << (i * 8);
    for (int i = 0; i < 16; i++) {
        uint8_t a = (uint8_t)(((bits >> (i * 4)) & 0xFu) * 17u);
        out[i / 4][i % 4][3] = a;
    }
}

static void decode_alpha_dxt5(const uint8_t *blk, uint8_t out[4][4][4]) {
    uint8_t a0 = blk[0], a1 = blk[1];
    uint8_t pal[8];
    pal[0] = a0;
    pal[1] = a1;
    if (a0 > a1) {
        for (int i = 1; i <= 6; i++) pal[i + 1] = (uint8_t)(((7 - i) * a0 + i * a1) / 7);
    } else {
        for (int i = 1; i <= 4; i++) pal[i + 1] = (uint8_t)(((5 - i) * a0 + i * a1) / 5);
        pal[6] = 0;
        pal[7] = 255;
    }
    uint64_t bits = 0;
    for (int i = 0; i < 6; i++) bits |= ((uint64_t)blk[2 + i]) << (i * 8);
    for (int i = 0; i < 16; i++) {
        int idx = (int)((bits >> (i * 3)) & 7u);
        out[i / 4][i % 4][3] = pal[idx];
    }
}

static void decode_dxt(const uint8_t *src, uint32_t pitch, uint32_t w, uint32_t h,
                       int mode, uint8_t *dst) {
    uint32_t bw = (w + 3u) >> 2;
    uint32_t bh = (h + 3u) >> 2;
    int block_bytes = (mode == 1) ? 8 : 16;
    for (uint32_t by = 0; by < bh; by++) {
        const uint8_t *row = src + (size_t)by * pitch;
        for (uint32_t bx = 0; bx < bw; bx++) {
            const uint8_t *blk = row + (size_t)bx * (size_t)block_bytes;
            uint8_t rgba[4][4][4];
            if (mode == 1) {
                decode_color_block(blk, 1, rgba);
            } else if (mode == 2) {
                decode_color_block(blk + 8, 0, rgba);
                decode_alpha_dxt3(blk, rgba);
            } else {
                decode_color_block(blk + 8, 0, rgba);
                decode_alpha_dxt5(blk, rgba);
            }
            for (uint32_t py = 0; py < 4u; py++) {
                uint32_t y = by * 4u + py;
                if (y >= h) break;
                for (uint32_t px = 0; px < 4u; px++) {
                    uint32_t x = bx * 4u + px;
                    if (x >= w) break;
                    uint8_t *d = dst + ((size_t)y * w + x) * 4u;
                    memcpy(d, rgba[py][px], 4u);
                }
            }
        }
    }
}

static void decode_ati2_block_channel(const uint8_t *blk, uint8_t pal[8],
                                      uint32_t bits[16]) {
    uint8_t a0 = blk[0], a1 = blk[1];
    pal[0] = a0; pal[1] = a1;
    if (a0 > a1) {
        for (int i = 1; i <= 6; i++) pal[i + 1] = (uint8_t)(((7 - i) * a0 + i * a1) / 7);
    } else {
        for (int i = 1; i <= 4; i++) pal[i + 1] = (uint8_t)(((5 - i) * a0 + i * a1) / 5);
        pal[6] = 0; pal[7] = 255;
    }
    uint32_t lo = (uint32_t)blk[2] | ((uint32_t)blk[3] << 8) | ((uint32_t)blk[4] << 16);
    uint32_t hi = (uint32_t)blk[5] | ((uint32_t)blk[6] << 8) | ((uint32_t)blk[7] << 16);
    for (int i = 0; i < 16; i++) {
        bits[i] = (i < 8) ? ((lo >> (i * 3)) & 7u) : ((hi >> ((i - 8) * 3)) & 7u);
    }
}

static void decode_ati2(const uint8_t *src, uint32_t pitch, uint32_t w, uint32_t h,
                        uint8_t *dst) {
    uint32_t bw = (w + 3u) >> 2;
    uint32_t bh = (h + 3u) >> 2;
    for (uint32_t by = 0; by < bh; by++) {
        const uint8_t *row = src + (size_t)by * pitch;
        for (uint32_t bx = 0; bx < bw; bx++) {
            const uint8_t *blk = row + (size_t)bx * 16u;
            uint8_t px[8], py[8];
            uint32_t ix[16], iy[16];
            decode_ati2_block_channel(blk, px, ix);
            decode_ati2_block_channel(blk + 8u, py, iy);
            for (uint32_t pyi = 0; pyi < 4u; pyi++) {
                uint32_t y = by * 4u + pyi;
                if (y >= h) break;
                for (uint32_t pxi = 0; pxi < 4u; pxi++) {
                    uint32_t x = bx * 4u + pxi;
                    if (x >= w) break;
                    int k = (int)(pyi * 4u + pxi);
                    uint8_t u = px[ix[k]], v = py[iy[k]];
                    float nx = (float)u / 127.5f - 1.0f;
                    float ny = (float)v / 127.5f - 1.0f;
                    float nz2 = 1.0f - nx * nx - ny * ny;
                    float nz = nz2 > 0.0f ? sqrtf(nz2) : 0.0f;
                    uint8_t *d = dst + ((size_t)y * w + x) * 4u;
                    d[0] = u; d[1] = v;
                    d[2] = (uint8_t)((nz * 0.5f + 0.5f) * 255.0f + 0.5f);
                    d[3] = 255u;
                }
            }
        }
    }
}

static uint8_t *texture_ensure_rgba(D3D9Texture *t) {
    if (!t || !t->used || t->width == 0u || t->height == 0u) return NULL;
    size_t need = (size_t)t->width * (size_t)t->height * 4u;
    if (need > 96ULL * 1024ULL * 1024ULL) return NULL;
    if (!t->rgba || t->rgba_w != t->width || t->rgba_h != t->height) {
        uint8_t *np = (uint8_t *)realloc(t->rgba, need);
        if (!np) return NULL;
        t->rgba = np;
        t->rgba_w = t->width;
        t->rgba_h = t->height;
        t->dirty = 1;
    }
    if (!t->dirty) return t->rgba;
    if (t->rgba_override) {
        t->dirty = 0;
        if (t->rgba_revision == 0u) t->rgba_revision = ++g_d3d9_rgba_revision_seq;
        return t->rgba;
    }
    if (!t->data_ptr || !guest_ok(t->data_ptr, t->byte_size)) {
        memset(t->rgba, 255, need);
        t->dirty = 0;
        t->rgba_revision = ++g_d3d9_rgba_revision_seq;
        return t->rgba;
    }
    const uint8_t *src = guest_base() + t->data_ptr;
    uint32_t fmt = t->format;
    uint32_t w = t->width, h = t->height;
    uint8_t *rgba = t->rgba;
    if (fmt == 0x31545844u || fmt == 0x33545844u || fmt == 0x35545844u ||
        fmt == 0x32545844u || fmt == 0x34545844u) {
        int mode = (fmt == 0x31545844u) ? 1 :
                   ((fmt == 0x33545844u || fmt == 0x32545844u) ? 2 : 3);
        decode_dxt(src, t->pitch, w, h, mode, rgba);
    } else if (fmt == 0x32495441u) {
        decode_ati2(src, t->pitch, w, h, rgba);
    } else if (fmt == 21u || fmt == 22u) {
        for (uint32_t y = 0; y < h; y++) {
            const uint8_t *row = src + (size_t)y * t->pitch;
            uint8_t *drow = rgba + (size_t)y * w * 4u;
            for (uint32_t x = 0; x < w; x++) {
                drow[x * 4u + 0u] = row[x * 4u + 2u];
                drow[x * 4u + 1u] = row[x * 4u + 1u];
                drow[x * 4u + 2u] = row[x * 4u + 0u];
                drow[x * 4u + 3u] = (fmt == 22u) ? 255u : row[x * 4u + 3u];
            }
        }
    } else if (fmt == 32u || fmt == 33u) {
        for (uint32_t y = 0; y < h; y++) {
            const uint8_t *row = src + (size_t)y * t->pitch;
            uint8_t *drow = rgba + (size_t)y * w * 4u;
            for (uint32_t x = 0; x < w; x++) {
                drow[x * 4u + 0u] = row[x * 4u + 0u];
                drow[x * 4u + 1u] = row[x * 4u + 1u];
                drow[x * 4u + 2u] = row[x * 4u + 2u];
                drow[x * 4u + 3u] = (fmt == 33u) ? 255u : row[x * 4u + 3u];
            }
        }
    } else if (fmt == 31u || fmt == 35u) {
        for (uint32_t y = 0; y < h; y++) {
            const uint8_t *row = src + (size_t)y * t->pitch;
            uint8_t *drow = rgba + (size_t)y * w * 4u;
            for (uint32_t x = 0; x < w; x++) {
                uint32_t v = (uint32_t)row[x * 4u] | ((uint32_t)row[x * 4u + 1u] << 8) |
                             ((uint32_t)row[x * 4u + 2u] << 16) | ((uint32_t)row[x * 4u + 3u] << 24);
                uint8_t c0 = (uint8_t)(((v & 0x3FFu) * 255u) / 1023u);
                uint8_t c1 = (uint8_t)((((v >> 10) & 0x3FFu) * 255u) / 1023u);
                uint8_t c2 = (uint8_t)((((v >> 20) & 0x3FFu) * 255u) / 1023u);
                uint8_t a = (uint8_t)(((v >> 30) & 3u) * 85u);
                if (fmt == 31u) {
                    drow[x * 4u + 0u] = c0; drow[x * 4u + 1u] = c1;
                    drow[x * 4u + 2u] = c2; drow[x * 4u + 3u] = a;
                } else {
                    drow[x * 4u + 0u] = c2; drow[x * 4u + 1u] = c1;
                    drow[x * 4u + 2u] = c0; drow[x * 4u + 3u] = a;
                }
            }
        }
    } else if (fmt == 20u) {
        for (uint32_t y = 0; y < h; y++) {
            const uint8_t *row = src + (size_t)y * t->pitch;
            uint8_t *drow = rgba + (size_t)y * w * 4u;
            for (uint32_t x = 0; x < w; x++) {
                drow[x * 4u + 0u] = row[x * 3u + 2u];
                drow[x * 4u + 1u] = row[x * 3u + 1u];
                drow[x * 4u + 2u] = row[x * 3u + 0u];
                drow[x * 4u + 3u] = 255u;
            }
        }
    } else if (fmt == 23u || fmt == 24u || fmt == 25u || fmt == 26u) {
        for (uint32_t y = 0; y < h; y++) {
            const uint8_t *row = src + (size_t)y * t->pitch;
            uint8_t *drow = rgba + (size_t)y * w * 4u;
            for (uint32_t x = 0; x < w; x++) {
                uint16_t v = (uint16_t)(row[x * 2u] | ((uint16_t)row[x * 2u + 1u] << 8));
                uint8_t r, g, b, a = 255u;
                if (fmt == 23u) {
                    rgb565_to_rgb(v, &r, &g, &b);
                } else if (fmt == 26u) {
                    a = (uint8_t)(((v >> 12) & 0xFu) * 17u);
                    r = (uint8_t)(((v >> 8) & 0xFu) * 17u);
                    g = (uint8_t)(((v >> 4) & 0xFu) * 17u);
                    b = (uint8_t)((v & 0xFu) * 17u);
                } else {
                    uint32_t rr = (v >> 10) & 0x1Fu;
                    uint32_t gg = (v >> 5) & 0x1Fu;
                    uint32_t bb = v & 0x1Fu;
                    r = (uint8_t)((rr * 255u) / 31u);
                    g = (uint8_t)((gg * 255u) / 31u);
                    b = (uint8_t)((bb * 255u) / 31u);
                    if (fmt == 25u) a = ((v >> 15) & 1u) ? 255u : 0u;
                }
                drow[x * 4u + 0u] = r;
                drow[x * 4u + 1u] = g;
                drow[x * 4u + 2u] = b;
                drow[x * 4u + 3u] = a;
            }
        }
    } else if (fmt == 28u) {
        for (uint32_t y = 0; y < h; y++) {
            const uint8_t *row = src + (size_t)y * t->pitch;
            uint8_t *drow = rgba + (size_t)y * w * 4u;
            for (uint32_t x = 0; x < w; x++) {
                drow[x * 4u + 0u] = 255u;
                drow[x * 4u + 1u] = 255u;
                drow[x * 4u + 2u] = 255u;
                drow[x * 4u + 3u] = row[x];
            }
        }
    } else if (fmt == 50u || fmt == 81u) {
        uint32_t stride = (fmt == 81u) ? 2u : 1u;
        for (uint32_t y = 0; y < h; y++) {
            const uint8_t *row = src + (size_t)y * t->pitch;
            uint8_t *drow = rgba + (size_t)y * w * 4u;
            for (uint32_t x = 0; x < w; x++) {
                uint8_t l = (fmt == 81u) ? row[x * stride + 1u] : row[x * stride];
                drow[x * 4u + 0u] = l;
                drow[x * 4u + 1u] = l;
                drow[x * 4u + 2u] = l;
                drow[x * 4u + 3u] = 255u;
            }
        }
    } else if (fmt == 51u) {
        for (uint32_t y = 0; y < h; y++) {
            const uint8_t *row = src + (size_t)y * t->pitch;
            uint8_t *drow = rgba + (size_t)y * w * 4u;
            for (uint32_t x = 0; x < w; x++) {
                uint8_t l = row[x * 2u];
                drow[x * 4u + 0u] = l;
                drow[x * 4u + 1u] = l;
                drow[x * 4u + 2u] = l;
                drow[x * 4u + 3u] = row[x * 2u + 1u];
            }
        }
    } else if (fmt == 34u) {
        for (uint32_t y = 0; y < h; y++) {
            const uint8_t *row = src + (size_t)y * t->pitch;
            uint8_t *drow = rgba + (size_t)y * w * 4u;
            for (uint32_t x = 0; x < w; x++) {
                drow[x * 4u + 0u] = row[x * 4u + 1u];
                drow[x * 4u + 1u] = row[x * 4u + 3u];
                drow[x * 4u + 2u] = 0u;
                drow[x * 4u + 3u] = 255u;
            }
        }
    } else if (fmt == 60u || fmt == 117u) {
        for (uint32_t y = 0; y < h; y++) {
            const uint8_t *row = src + (size_t)y * t->pitch;
            uint8_t *drow = rgba + (size_t)y * w * 4u;
            for (uint32_t x = 0; x < w; x++) {
                int u = (int)(int8_t)row[x * 2u] + 128;
                int v = (int)(int8_t)row[x * 2u + 1u] + 128;
                drow[x * 4u + 0u] = (uint8_t)(u < 0 ? 0 : (u > 255 ? 255 : u));
                drow[x * 4u + 1u] = (uint8_t)(v < 0 ? 0 : (v > 255 ? 255 : v));
                drow[x * 4u + 2u] = 255u;
                drow[x * 4u + 3u] = 255u;
            }
        }
    } else if (fmt == 62u) {
        for (uint32_t y = 0; y < h; y++) {
            const uint8_t *row = src + (size_t)y * t->pitch;
            uint8_t *drow = rgba + (size_t)y * w * 4u;
            for (uint32_t x = 0; x < w; x++) {
                int u = (int)(int8_t)row[x * 4u + 0u] + 128;
                int v = (int)(int8_t)row[x * 4u + 1u] + 128;
                drow[x * 4u + 0u] = (uint8_t)(u < 0 ? 0 : (u > 255 ? 255 : u));
                drow[x * 4u + 1u] = (uint8_t)(v < 0 ? 0 : (v > 255 ? 255 : v));
                drow[x * 4u + 2u] = row[x * 4u + 2u];
                drow[x * 4u + 3u] = 255u;
            }
        }
    } else if (fmt == 63u) {
        for (uint32_t y = 0; y < h; y++) {
            const uint8_t *row = src + (size_t)y * t->pitch;
            uint8_t *drow = rgba + (size_t)y * w * 4u;
            for (uint32_t x = 0; x < w; x++) {
                for (int k = 0; k < 4; k++) {
                    int v = (int)(int8_t)row[x * 4u + (uint32_t)k] + 128;
                    drow[x * 4u + (uint32_t)k] = (uint8_t)(v < 0 ? 0 : (v > 255 ? 255 : v));
                }
            }
        }
    } else if (fmt == 64u) {
        for (uint32_t y = 0; y < h; y++) {
            const uint8_t *row = src + (size_t)y * t->pitch;
            uint8_t *drow = rgba + (size_t)y * w * 4u;
            for (uint32_t x = 0; x < w; x++) {
                int16_t u = (int16_t)(row[x * 4u] | ((uint16_t)row[x * 4u + 1u] << 8));
                int16_t v = (int16_t)(row[x * 4u + 2u] | ((uint16_t)row[x * 4u + 3u] << 8));
                int ru = (int)(u / 256) + 128;
                int rv = (int)(v / 256) + 128;
                drow[x * 4u + 0u] = (uint8_t)(ru < 0 ? 0 : (ru > 255 ? 255 : ru));
                drow[x * 4u + 1u] = (uint8_t)(rv < 0 ? 0 : (rv > 255 ? 255 : rv));
                drow[x * 4u + 2u] = 255u;
                drow[x * 4u + 3u] = 255u;
            }
        }
    } else if (fmt == 75u || fmt == 77u) {
        for (uint32_t y = 0; y < h; y++) {
            const uint8_t *row = src + (size_t)y * t->pitch;
            uint8_t *drow = rgba + (size_t)y * w * 4u;
            for (uint32_t x = 0; x < w; x++) {
                uint8_t d = row[x * 4u + 2u];
                drow[x * 4u + 0u] = d;
                drow[x * 4u + 1u] = d;
                drow[x * 4u + 2u] = d;
                drow[x * 4u + 3u] = 255u;
            }
        }
    } else if (fmt == 80u) {
        for (uint32_t y = 0; y < h; y++) {
            const uint8_t *row = src + (size_t)y * t->pitch;
            uint8_t *drow = rgba + (size_t)y * w * 4u;
            for (uint32_t x = 0; x < w; x++) {
                uint8_t d = row[x * 2u + 1u];
                drow[x * 4u + 0u] = d;
                drow[x * 4u + 1u] = d;
                drow[x * 4u + 2u] = d;
                drow[x * 4u + 3u] = 255u;
            }
        }
    } else {
        for (uint32_t y = 0; y < h; y++) {
            const uint8_t *row = src + (size_t)y * t->pitch;
            uint8_t *drow = rgba + (size_t)y * w * 4u;
            for (uint32_t x = 0; x < w; x++) {
                drow[x * 4u + 0u] = row[x * 4u + 2u];
                drow[x * 4u + 1u] = row[x * 4u + 1u];
                drow[x * 4u + 2u] = row[x * 4u + 0u];
                drow[x * 4u + 3u] = row[x * 4u + 3u];
            }
        }
    }
    t->dirty = 0;
    t->rgba_revision = ++g_d3d9_rgba_revision_seq;
    return t->rgba;
}

/* Builds/refreshes the 6-face RGBA8 buffer a cube texture samples from in
 * Metal. Faces loaded through D3DX are stored directly by set_surface_rgba;
 * faces written through LockRect/UnlockRect are decoded from guest pixels when
 * marked dirty. */
static uint8_t *d3d9_cube_rgba_ensure(D3D9Texture *t) {
    if (!t || !t->used || !t->is_cube || !t->cube) return NULL;
    uint32_t edge = t->width;
    if (edge == 0u || t->height != edge) return NULL;
    size_t face_bytes = (size_t)edge * edge * 4u;
    size_t total = face_bytes * 6u;
    if (total > 96ULL * 1024ULL * 1024ULL) return NULL;
    D3D9Cube *cb = t->cube;
    if (!cb->rgba) {
        cb->rgba = (uint8_t *)malloc(total);
        if (!cb->rgba) return NULL;
        memset(cb->rgba, 255, total);
        if (t->rgba_revision == 0u) t->rgba_revision = ++g_d3d9_rgba_revision_seq;
    }
    int changed = 0;
    for (int f = 0; f < 6; f++) {
        if (!cb->face_dirty[f]) continue;
        cb->face_dirty[f] = 0u;
        changed = 1;
        uint8_t *slice = cb->rgba + (size_t)f * face_bytes;
        uint32_t data = cb->data[f][0];
        uint32_t size = cb->size[0] ? cb->size[0] : d3d9_surface_byte_size(edge, edge, t->format);
        if (data && guest_ok(data, size)) {
            D3D9Texture tmp = *t;
            tmp.is_cube = 0;
            tmp.cube = NULL;
            tmp.width = edge;
            tmp.height = edge;
            tmp.data_ptr = data;
            tmp.byte_size = size;
            tmp.pitch = cb->pitch[0] ? cb->pitch[0] : d3d9_surface_row_pitch(edge, t->format);
            tmp.rgba = slice;
            tmp.rgba_w = edge;
            tmp.rgba_h = edge;
            tmp.rgba_override = 0;
            tmp.dirty = 1;
            if (!texture_ensure_rgba(&tmp)) memset(slice, 255, face_bytes);
        } else {
            memset(slice, 255, face_bytes);
        }
    }
    if (changed) t->rgba_revision = ++g_d3d9_rgba_revision_seq;
    if (t->rgba_revision == 0u) t->rgba_revision = ++g_d3d9_rgba_revision_seq;
    return cb->rgba;
}

/* ---- 0.16.11: D3DX RGBA overrides and texture names ---------------------- */

static void d3d9_copy_name(char *dst, size_t cap, const char *src) {
    if (!dst || cap == 0u) return;
    dst[0] = '\0';
    if (!src) return;
    size_t n = strlen(src);
    if (n >= cap) n = cap - 1u;
    memcpy(dst, src, n);
    dst[n] = '\0';
}

void tmnf_d3d9_set_texture_name(uint32_t tex_obj, const char *name) {
    D3D9Texture *t = d3d9_tex_from_obj(tex_obj);
    if (t) d3d9_copy_name(t->name, sizeof(t->name), name);
}

void tmnf_d3d9_set_surface_name(uint32_t surf_obj, const char *name) {
    D3D9Surface *s = d3d9_surf_from_obj(surf_obj);
    if (!s) return;
    d3d9_copy_name(s->name, sizeof(s->name), name);
    if (s->container_obj) {
        D3D9Texture *t = d3d9_tex_from_obj(s->container_obj);
        if (t) d3d9_copy_name(t->name, sizeof(t->name), name);
    }
}

static void d3d9_scale_rgba_copy(const uint8_t *src, uint32_t sw, uint32_t sh,
                                 uint8_t *dst, uint32_t dw, uint32_t dh) {
    for (uint32_t y = 0u; y < dh; y++) {
        uint32_t sy = (uint32_t)(((uint64_t)y * sh) / dh);
        if (sy >= sh) sy = sh - 1u;
        for (uint32_t x = 0u; x < dw; x++) {
            uint32_t sx = (uint32_t)(((uint64_t)x * sw) / dw);
            if (sx >= sw) sx = sw - 1u;
            memcpy(dst + ((size_t)y * dw + x) * 4u,
                   src + ((size_t)sy * sw + sx) * 4u, 4u);
        }
    }
}

/* Copies RGBA pixels into the guest surface data for the uncompressed 4-byte
 * (and a few common) formats the game also reads through LockRect. Compressed
 * formats keep only the override: writing bytes there corrupted the texture. */
static void d3d9_surface_write_raw(D3D9Surface *s, const uint8_t *rgba,
                                   uint32_t w, uint32_t h) {
    if (!s || !rgba || !s->data_ptr || !guest_ok(s->data_ptr, s->byte_size)) return;
    uint32_t fmt = s->format;
    uint32_t bpp = 0u;
    if (fmt == 20u) bpp = 3u;
    else if (fmt == 21u || fmt == 22u || fmt == 32u || fmt == 33u) bpp = 4u;
    else if (fmt == 23u || fmt == 51u) bpp = 2u;
    else if (fmt == 28u || fmt == 50u) bpp = 1u;
    else return;
    if (w != s->width || h != s->height) return;
    uint32_t pitch = s->pitch;
    for (uint32_t y = 0u; y < h; y++) {
        for (uint32_t x = 0u; x < w; x++) {
            size_t off = (size_t)y * pitch + (size_t)x * bpp;
            if (off + bpp > s->byte_size) break;
            uint8_t *p = guest_base() + s->data_ptr + off;
            const uint8_t *sp = rgba + ((size_t)y * w + x) * 4u;
            uint8_t r = sp[0], g = sp[1], b = sp[2], a = sp[3];
            if (fmt == 20u) {
                p[0] = b; p[1] = g; p[2] = r;
            } else if (fmt == 21u) {
                p[0] = b; p[1] = g; p[2] = r; p[3] = a;
            } else if (fmt == 22u) {
                p[0] = b; p[1] = g; p[2] = r; p[3] = 255u;
            } else if (fmt == 32u) {
                p[0] = r; p[1] = g; p[2] = b; p[3] = a;
            } else if (fmt == 33u) {
                p[0] = r; p[1] = g; p[2] = b; p[3] = 255u;
            } else if (fmt == 23u) {
                uint16_t v = (uint16_t)((((uint16_t)r >> 3) << 11) |
                                        (((uint16_t)g >> 2) << 5) | ((uint16_t)b >> 3));
                p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8);
            } else if (fmt == 51u) {
                p[0] = (uint8_t)((r * 77u + g * 150u + b * 29u) >> 8);
                p[1] = a;
            } else if (fmt == 28u) {
                p[0] = a;
            } else if (fmt == 50u) {
                p[0] = (uint8_t)((r * 77u + g * 150u + b * 29u) >> 8);
            }
        }
    }
}

int tmnf_d3d9_set_surface_rgba(uint32_t surf_obj, const uint8_t *rgba,
                               uint32_t width, uint32_t height) {
    if (!guest_base() || !rgba || width == 0u || height == 0u) return 0;
    if ((uint64_t)width * height > 64ULL * 1024ULL * 1024ULL) return 0;
    D3D9Surface *s = d3d9_surf_from_obj(surf_obj);
    if (!s) return 0;
    size_t bytes = (size_t)width * height * 4u;
    uint8_t *copy = (uint8_t *)realloc(s->rgba, bytes);
    if (!copy) return 0;
    s->rgba = copy;
    memcpy(s->rgba, rgba, bytes);
    s->rgba_w = width;
    s->rgba_h = height;
    s->rgba_override = 1;
    s->dirty = 0;
    if (s->container_obj) {
        D3D9Texture *t = d3d9_tex_from_obj(s->container_obj);
        if (t && t->used && t->is_cube && t->cube && s->level == 0u) {
            uint32_t edge = t->width;
            uint8_t *cube_rgba = d3d9_cube_rgba_ensure(t);
            uint32_t face = s->face & 7u;
            if (face > 5u) face = 0u;
            if (cube_rgba && edge > 0u && t->height == edge) {
                uint8_t *slice = cube_rgba + (size_t)face * (size_t)edge * edge * 4u;
                if (width == edge && height == edge) {
                    memcpy(slice, rgba, (size_t)edge * edge * 4u);
                } else {
                    d3d9_scale_rgba_copy(rgba, width, height, slice, edge, edge);
                }
                t->cube->face_override[face] = 1u;
                t->cube->face_dirty[face] = 0u;
                t->dirty = 0;
                t->rgba_revision = ++g_d3d9_rgba_revision_seq;
            }
        } else if (t && t->used && t->width > 0u && t->height > 0u && s->level == 0u) {
            size_t tbytes = (size_t)t->width * t->height * 4u;
            uint8_t *tbuf = (uint8_t *)realloc(t->rgba, tbytes);
            if (tbuf) {
                t->rgba = tbuf;
                t->rgba_w = t->width;
                t->rgba_h = t->height;
                if (width == t->width && height == t->height) {
                    memcpy(t->rgba, rgba, tbytes);
                } else {
                    d3d9_scale_rgba_copy(rgba, width, height, t->rgba, t->width, t->height);
                }
                t->dirty = 0;
                t->rgba_override = 1;
                t->rgba_revision = ++g_d3d9_rgba_revision_seq;
            }
        }
    }
    d3d9_surface_write_raw(s, rgba, width, height);
    if (g_d3d9_surface_load_logs < 32) {
        g_d3d9_surface_load_logs++;
        D3D9Texture *t = s->container_obj ? d3d9_tex_from_obj(s->container_obj) : NULL;
        log_line("D3D9 surface RGBA set: surf=0x%08X tex=0x%08X \"%s\" %ux%u fmt=%u\n",
                 surf_obj, s->container_obj,
                 t && t->name[0] ? t->name : (s->name[0] ? s->name : "-"),
                 width, height, s->format);
    }
    return 1;
}

int tmnf_d3d9_get_surface_cube_info(uint32_t surf_obj, uint32_t *face, uint32_t *level) {
    D3D9Surface *s = d3d9_surf_from_obj(surf_obj);
    if (!s) return 0;
    if (level) *level = s->level;
    if (!s->container_obj) return 0;
    D3D9Texture *t = d3d9_tex_from_obj(s->container_obj);
    if (!t || !t->is_cube || !t->cube) return 0;
    if (face) *face = s->face;
    return 1;
}

int tmnf_d3d9_surface_rgba_override(uint32_t surf_obj, const uint8_t **rgba,
                                    uint32_t *width, uint32_t *height) {
    if (!rgba || !width || !height) return 0;
    D3D9Surface *s = d3d9_surf_from_obj(surf_obj);
    if (!s) return 0;
    if (s->rgba_override && s->rgba) {
        *rgba = s->rgba;
        *width = s->rgba_w;
        *height = s->rgba_h;
        return 1;
    }
    if (s->container_obj && s->level == 0u) {
        D3D9Texture *t = d3d9_tex_from_obj(s->container_obj);
        if (t && t->is_cube && t->cube && t->cube->rgba && t->width > 0u) {
            uint32_t face = s->face & 7u;
            if (face > 5u) face = 0u;
            if (t->cube->face_override[face]) {
                uint32_t edge = t->width;
                *rgba = t->cube->rgba + (size_t)face * (size_t)edge * edge * 4u;
                *width = edge;
                *height = edge;
                return 1;
            }
        } else if (t && t->rgba_override && t->rgba) {
            *rgba = t->rgba;
            *width = t->rgba_w;
            *height = t->rgba_h;
            return 1;
        }
    }
    return 0;
}



static uint8_t gr8g(uint32_t a) {
    if (!guest_ok(a, 1u)) return 0u;
    return guest_base()[a];
}

static void gw16g(uint32_t a, uint16_t v) {
    gw8(a, (uint8_t)v);
    gw8(a + 1u, (uint8_t)(v >> 8));
}

static int d3d9_base_resource_slot(CpuState *c, uint32_t this_ptr, uint32_t slot,
                                   int *refs_out, uint32_t res_type) {
    (void)this_ptr;
    if (slot == 0u) {
        uint32_t ppv = com_arg(c, 1);
        if (ppv) gw32(ppv, gr32(c->gpr[REG_ESP] + 4u));
        com_ret(c, 2u, 0u);
        return 1;
    }
    if (slot == 1u) {
        if (refs_out) (*refs_out)++;
        com_ret(c, 0u, refs_out ? (uint32_t)(*refs_out) : 1u);
        return 1;
    }
    if (slot == 2u) {
        if (refs_out && *refs_out > 0) (*refs_out)--;
        com_ret(c, 0u, refs_out ? (uint32_t)(*refs_out) : 0u);
        return 1;
    }
    if (slot == 3u) {
        uint32_t out = com_arg(c, 0);
        if (out) gw32(out, D3D9_DEV_OBJ);
        com_ret(c, 1u, 0u);
        return 1;
    }
    if (slot == 4u) { com_ret(c, 4u, 0u); return 1; }
    if (slot == 5u) { com_ret(c, 3u, 0x8876086Cu); return 1; }
    if (slot == 6u) { com_ret(c, 1u, 0u); return 1; }
    if (slot == 7u) { com_ret(c, 1u, 0u); return 1; }
    if (slot == 8u) { com_ret(c, 0u, 0u); return 1; }
    if (slot == 9u) { com_ret(c, 0u, 0u); return 1; }
    if (slot == 10u) { com_ret(c, 0u, res_type); return 1; }
    return 0;
}

static int d3d9_resource_dispatch(CpuState *c, uint32_t this_ptr, uint32_t slot) {
    uint32_t type = gr32(this_ptr + 8u);
    if (type == D3D9_TYPE_TEX || type == D3D9_TYPE_CUBE) {
        D3D9Texture *t = d3d9_tex_from_obj(this_ptr);
        if (!t) return 0;
        if (slot == 2u) {
            if (t->refs > 0) t->refs--;
            if (t->refs == 0) t->retired = 1;
            /* 0.16.22: a Released texture stays alive while the device has it
             * bound, so log when the game releases a texture that is still on
             * a stage (the slot must not be reused while the stage holds it). */
            if (t->retired && g_d3d9_bound_release_logs < 64) {
                int bound_at = -1;
                for (int s = 0; s < 16; s++)
                    if (g_d3d9_dev.textures[s] == t->obj) { bound_at = s; break; }
                if (bound_at < 0) {
                    for (int s = 0; s < 5; s++)
                        if (g_d3d9_dev.vs_textures[s] == t->obj) { bound_at = 256 + s; break; }
                }
                if (bound_at >= 0) {
                    g_d3d9_bound_release_logs++;
                    log_line("D3D9 Release bound texture 0x%08X \"%s\" %ux%u at stage %d refs->%d p=%d d=%u\n",
                             t->obj, t->name[0] ? t->name : "-", t->width, t->height,
                             bound_at, t->refs, g_d3d9_present_count, g_d3d9_frame_draw_count);
                }
            }
            com_ret(c, 0u, (uint32_t)t->refs);
            return 1;
        }
        if (d3d9_base_resource_slot(c, this_ptr, slot, &t->refs, t->is_cube ? 5u : 3u)) return 1;
        switch (slot) {
            case 11u: com_ret(c, 1u, 0u); return 1;
            case 12u: com_ret(c, 0u, 0u); return 1;
            case 13u: com_ret(c, 0u, t->levels); return 1;
            case 14u: com_ret(c, 1u, 0u); return 1;
            case 15u: com_ret(c, 0u, 2u); return 1;
            case 16u: com_ret(c, 0u, 0u); return 1;
            case 17u: {
                uint32_t level = com_arg(c, 0);
                uint32_t p = com_arg(c, 1);
                if (level >= t->levels || level >= D3D9_MAX_LEVELS) {
                    com_ret(c, 2u, 0x8876086Cu);
                    return 1;
                }
                uint32_t lw = 1u, lh = 1u;
                d3d9_texture_level_dims(t, level, &lw, &lh);
                if (p && guest_ok(p, 32u)) {
                    gzero(p, 32u);
                    gw32(p + 0u, t->format);
                    gw32(p + 4u, t->is_cube ? 5u : 3u);
                    gw32(p + 8u, t->usage);
                    gw32(p + 12u, t->pool);
                    gw32(p + 24u, lw);
                    gw32(p + 28u, lh);
                }
                com_ret(c, 2u, 0u);
                return 1;
            }
            case 18u: {
                if (t->is_cube && t->cube) {
                    uint32_t face = com_arg(c, 0);
                    uint32_t level = com_arg(c, 1);
                    uint32_t out = com_arg(c, 2);
                    if (face >= 6u || level >= t->levels || level >= D3D9_MAX_LEVELS) {
                        if (out) gw32(out, 0u);
                        com_ret(c, 3u, 0x8876086Cu);
                        return 1;
                    }
                    if (!t->cube->surface_objs[face][level]) {
                        uint32_t data = d3d9_cube_ensure_face_level(t, face, level);
                        uint32_t lw = 1u, lh = 1u;
                        d3d9_texture_level_dims(t, level, &lw, &lh);
                        uint32_t so = data
                            ? d3d9_create_surface_resource(lw, lh, t->format, t->usage, t->pool,
                                                           t->obj, level, data, 0, 0)
                            : 0u;
                        if (so) {
                            D3D9Surface *ss = d3d9_surf_from_obj(so);
                            if (ss) ss->face = face;
                        }
                        t->cube->surface_objs[face][level] = so;
                    }
                    uint32_t so = t->cube->surface_objs[face][level];
                    if (out) gw32(out, so);
                    com_ret(c, 3u, so ? 0u : 0x8007000Eu);
                    return 1;
                }
                uint32_t level = com_arg(c, 0);
                uint32_t out = com_arg(c, 1);
                if (level >= t->levels || level >= D3D9_MAX_LEVELS) {
                    if (out) gw32(out, 0u);
                    com_ret(c, 2u, 0x8876086Cu);
                    return 1;
                }
                if (!t->surface_objs[level]) {
                    uint32_t data = d3d9_texture_ensure_level(t, level);
                    uint32_t lw = 1u, lh = 1u;
                    d3d9_texture_level_dims(t, level, &lw, &lh);
                    t->surface_objs[level] = data
                        ? d3d9_create_surface_resource(lw, lh, t->format, t->usage, t->pool,
                                                       t->obj, level, data, 0, 0)
                        : 0u;
                }
                if (out) gw32(out, t->surface_objs[level]);
                com_ret(c, 2u, t->surface_objs[level] ? 0u : 0x8007000Eu);
                return 1;
            }
            case 19u: {
                if (t->is_cube && t->cube) {
                    uint32_t face = com_arg(c, 0);
                    uint32_t level = com_arg(c, 1);
                    uint32_t locked = com_arg(c, 2);
                    if (face >= 6u || level >= t->levels || level >= D3D9_MAX_LEVELS) {
                        com_ret(c, 5u, 0x8876086Cu);
                        return 1;
                    }
                    uint32_t data = d3d9_cube_ensure_face_level(t, face, level);
                    uint32_t pitch = t->cube->pitch[level];
                    if (level == 0u) {
                        t->cube->face_override[face] = 0u;
                        D3D9Surface *ss = d3d9_surf_from_obj(t->cube->surface_objs[face][level]);
                        if (ss) ss->rgba_override = 0;
                    }
                    if (locked && guest_ok(locked, 8u)) {
                        gw32(locked + 0u, pitch);
                        gw32(locked + 4u, data);
                    }
                    com_ret(c, 5u, data ? 0u : 0x8007000Eu);
                    return 1;
                }
                uint32_t level = com_arg(c, 0);
                uint32_t locked = com_arg(c, 1);
                if (level >= t->levels || level >= D3D9_MAX_LEVELS) {
                    com_ret(c, 4u, 0x8876086Cu);
                    return 1;
                }
                uint32_t data = d3d9_texture_ensure_level(t, level);
                uint32_t pitch = t->level_pitch[level];
                if (level == 0u) {
                    t->rgba_override = 0;
                    for (uint32_t l = 0u; l < t->levels && l < D3D9_MAX_LEVELS; l++) {
                        if (!t->surface_objs[l]) continue;
                        D3D9Surface *ss = d3d9_surf_from_obj(t->surface_objs[l]);
                        if (ss) ss->rgba_override = 0;
                    }
                }
                if (locked && guest_ok(locked, 8u)) {
                    gw32(locked + 0u, pitch);
                    gw32(locked + 4u, data);
                }
                com_ret(c, 4u, data ? 0u : 0x8007000Eu);
                return 1;
            }
            case 20u: {
                if (t->is_cube && t->cube) {
                    uint32_t face = com_arg(c, 0);
                    uint32_t level = com_arg(c, 1);
                    if (face >= 6u || level >= t->levels) {
                        com_ret(c, 2u, 0x8876086Cu);
                        return 1;
                    }
                    t->dirty = 1;
                    if (level == 0u) {
                        t->cube->face_override[face] = 0u;
                        t->cube->face_dirty[face] = 1u;
                        D3D9Surface *ss = d3d9_surf_from_obj(t->cube->surface_objs[face][level]);
                        if (ss) ss->rgba_override = 0;
                    }
                    com_ret(c, 2u, 0u);
                    return 1;
                }
                uint32_t level = com_arg(c, 0);
                t->dirty = 1;
                if (level == 0u) {
                    t->rgba_override = 0;
                    for (uint32_t l = 0u; l < t->levels && l < D3D9_MAX_LEVELS; l++) {
                        if (!t->surface_objs[l]) continue;
                        D3D9Surface *ss = d3d9_surf_from_obj(t->surface_objs[l]);
                        if (ss) ss->rgba_override = 0;
                    }
                }
                com_ret(c, 1u, 0u);
                return 1;
            }
            case 21u: com_ret(c, t->is_cube ? 2u : 1u, 0u); return 1;
            default: break;
        }
        d3d9_missing(t->is_cube ? "IDirect3DCubeTexture9" : "IDirect3DTexture9", slot, c);
        com_ret(c, 0u, 0u);
        return 1;
    }
    if (type == D3D9_TYPE_VB || type == D3D9_TYPE_IB) {
        D3D9Buffer *b = (type == D3D9_TYPE_VB) ? d3d9_vb_from_obj(this_ptr) : d3d9_ib_from_obj(this_ptr);
        if (!b) return 0;
        const char *iface = (type == D3D9_TYPE_VB) ? "IDirect3DVertexBuffer9" : "IDirect3DIndexBuffer9";
        if (slot == 2u) {
            if (b->refs > 0) b->refs--;
            if (b->refs == 0) b->retired = 1;
            com_ret(c, 0u, (uint32_t)b->refs);
            return 1;
        }
        if (d3d9_base_resource_slot(c, this_ptr, slot, &b->refs,
                                     type == D3D9_TYPE_VB ? 6u : 7u)) return 1;
        switch (slot) {
            case 11u: {
                uint32_t off = com_arg(c, 0), out = com_arg(c, 2);
                uint32_t ptr = b->data_ptr + off;
                if (off > b->length) ptr = b->data_ptr;
                b->lock_count++;
                b->revision = ++g_d3d9_buffer_seq;
                if (out) gw32(out, ptr);
                com_ret(c, 4u, 0u);
                return 1;
            }
            case 12u:
                b->dirty = 1;
                if (b->lock_count > 0) b->lock_count--;
                b->revision = ++g_d3d9_buffer_seq;
                com_ret(c, 0u, 0u);
                return 1;
            case 13u: {
                uint32_t p = com_arg(c, 0);
                if (p && guest_ok(p, 24u)) {
                    gzero(p, 24u);
                    if (type == D3D9_TYPE_VB) {
                        gw32(p + 0u, 100u);
                        gw32(p + 4u, 6u);
                        gw32(p + 8u, b->usage);
                        gw32(p + 12u, b->pool);
                        gw32(p + 16u, b->length);
                        gw32(p + 20u, b->fvf_or_format);
                    } else {
                        gw32(p + 0u, b->fvf_or_format);
                        gw32(p + 4u, 7u);
                        gw32(p + 8u, b->usage);
                        gw32(p + 12u, b->pool);
                        gw32(p + 16u, b->length);
                    }
                }
                com_ret(c, 1u, 0u);
                return 1;
            }
            default: break;
        }
        d3d9_missing(iface, slot, c);
        com_ret(c, 0u, 0u);
        return 1;
    }
    if (type == D3D9_TYPE_SURF) {
        D3D9Surface *s = d3d9_surf_from_obj(this_ptr);
        if (!s) return 0;
        if (slot == 2u) {
            if (s->refs > 0) s->refs--;
            uint32_t refs = (uint32_t)s->refs;
            if (refs == 0u && !s->container_obj && !s->is_backbuffer && !s->is_depth &&
                s->obj != g_d3d9_dev.backbuffer_obj && s->obj != g_d3d9_dev.depth_obj &&
                s->obj != g_d3d9_dev.render_target_obj) {
                if (s->data_ptr) tmnf_win32_heap_free(s->data_ptr);
                if (s->rgba) free(s->rgba);
                memset(s, 0, sizeof(*s));
            }
            com_ret(c, 0u, refs);
            return 1;
        }
        if (d3d9_base_resource_slot(c, this_ptr, slot, &s->refs, 1u)) return 1;
        switch (slot) {
            case 11u: {
                uint32_t out = com_arg(c, 1);
                if (out) gw32(out, s->container_obj);
                com_ret(c, 2u, s->container_obj ? 0u : 0x80004005u);
                return 1;
            }
            case 12u: {
                uint32_t p = com_arg(c, 0);
                if (p && guest_ok(p, 32u)) {
                    gzero(p, 32u);
                    gw32(p + 0u, s->format);
                    gw32(p + 4u, 1u);
                    gw32(p + 8u, s->usage);
                    gw32(p + 12u, s->pool);
                    gw32(p + 24u, s->width);
                    gw32(p + 28u, s->height);
                }
                com_ret(c, 1u, 0u);
                return 1;
            }
            case 13u: {
                uint32_t locked = com_arg(c, 0);
                s->rgba_override = 0;
                if (s->container_obj) {
                    D3D9Texture *t = d3d9_tex_from_obj(s->container_obj);
                    if (t && t->is_cube && t->cube) {
                        uint32_t face = s->face & 7u;
                        if (face > 5u) face = 0u;
                        uint32_t data = d3d9_cube_ensure_face_level(t, face, s->level);
                        if (data) {
                            s->data_ptr = data;
                            s->pitch = t->cube->pitch[s->level];
                            s->byte_size = t->cube->size[s->level];
                        }
                        if (s->level == 0u) t->cube->face_override[face] = 0u;
                    } else if (t) {
                        uint32_t data = d3d9_texture_ensure_level(t, s->level);
                        if (data) {
                            s->data_ptr = data;
                            s->pitch = t->level_pitch[s->level];
                            s->byte_size = t->level_size[s->level];
                        }
                        if (s->level == 0u) t->rgba_override = 0;
                    }
                }
                if (!s->data_ptr) s->data_ptr = d3d9_guest_alloc(s->byte_size);
                if (locked && guest_ok(locked, 8u)) {
                    gw32(locked + 0u, s->pitch);
                    gw32(locked + 4u, s->data_ptr);
                }
                com_ret(c, 3u, s->data_ptr ? 0u : 0x8007000Eu);
                return 1;
            }
            case 14u:
                s->dirty = 1;
                s->rgba_override = 0;
                if (s->container_obj) {
                    d3d9_mark_texture_dirty(s->container_obj);
                    D3D9Texture *t = d3d9_tex_from_obj(s->container_obj);
                    if (t && t->is_cube && t->cube) {
                        if (s->level == 0u) {
                            uint32_t face = s->face & 7u;
                            if (face > 5u) face = 0u;
                            t->cube->face_override[face] = 0u;
                            t->cube->face_dirty[face] = 1u;
                        }
                    } else if (t && s->level == 0u) {
                        t->rgba_override = 0;
                    }
                }
                com_ret(c, 0u, 0u);
                return 1;
            case 15u: {
                uint32_t out = com_arg(c, 0);
                if (out) gw32(out, 0x00200001u);
                com_ret(c, 1u, 0u);
                return 1;
            }
            case 16u: com_ret(c, 1u, 0u); return 1;
            default: break;
        }
        d3d9_missing("IDirect3DSurface9", slot, c);
        com_ret(c, 0u, 0u);
        return 1;
    }
    if (type == D3D9_TYPE_VDECL) {
        D3D9VDecl *v = d3d9_vdecl_from_obj(this_ptr);
        if (!v) return 0;
        if (slot == 0u) { uint32_t ppv = com_arg(c, 1); if (ppv) gw32(ppv, this_ptr); com_ret(c, 2u, 0u); return 1; }
        if (slot == 1u) { v->refs++; com_ret(c, 0u, (uint32_t)v->refs); return 1; }
        if (slot == 2u) { if (v->refs > 0) v->refs--; com_ret(c, 0u, (uint32_t)v->refs); return 1; }
        if (slot == 3u) { uint32_t out = com_arg(c, 0); if (out) gw32(out, D3D9_DEV_OBJ); com_ret(c, 1u, 0u); return 1; }
        if (slot == 4u) {
            uint32_t out = com_arg(c, 0), cntp = com_arg(c, 1);
            if (cntp) gw32(cntp, (uint32_t)v->count + 1u);
            if (out) {
                for (int i = 0; i < v->count; i++) {
                    uint32_t b = out + (uint32_t)i * 8u;
                    gw16g(b + 0u, v->elems[i].stream);
                    gw16g(b + 2u, v->elems[i].offset);
                    gw8(b + 4u, v->elems[i].type);
                    gw8(b + 5u, v->elems[i].method);
                    gw8(b + 6u, v->elems[i].usage);
                    gw8(b + 7u, v->elems[i].usage_index);
                }
                uint32_t b = out + (uint32_t)v->count * 8u;
                gw16g(b + 0u, 0xFFu);
                gw16g(b + 2u, 0u);
                gw8(b + 4u, 17u);
                gw8(b + 5u, 0u);
                gw8(b + 6u, 0u);
                gw8(b + 7u, 0u);
            }
            com_ret(c, 2u, 0u);
            return 1;
        }
        com_ret(c, 0u, 0u);
        return 1;
    }
    if (type == D3D9_TYPE_VS || type == D3D9_TYPE_PS) {
        D3D9Shader *s = (type == D3D9_TYPE_VS) ? d3d9_vs_from_obj(this_ptr) : d3d9_ps_from_obj(this_ptr);
        if (!s) return 0;
        if (slot == 0u) { uint32_t ppv = com_arg(c, 1); if (ppv) gw32(ppv, this_ptr); com_ret(c, 2u, 0u); return 1; }
        if (slot == 1u) { s->refs++; com_ret(c, 0u, (uint32_t)s->refs); return 1; }
        if (slot == 2u) { if (s->refs > 0) s->refs--; com_ret(c, 0u, (uint32_t)s->refs); return 1; }
        if (slot == 3u) { uint32_t out = com_arg(c, 0); if (out) gw32(out, D3D9_DEV_OBJ); com_ret(c, 1u, 0u); return 1; }
        if (slot == 4u) {
            uint32_t out = com_arg(c, 0), szp = com_arg(c, 1);
            uint32_t bytes = s->token_count * 4u;
            if (szp) gw32(szp, bytes);
            if (out && guest_ok(out, bytes) && guest_ok(s->tokens_ptr, bytes)) {
                memcpy(guest_base() + out, guest_base() + s->tokens_ptr, bytes);
            }
            com_ret(c, 2u, 0u);
            return 1;
        }
        com_ret(c, 0u, 0u);
        return 1;
    }
    return 0;
}



static void d3d9_create_device_impl(CpuState *c) {
    uint32_t pp = com_arg(c, 4);
    uint32_t out = com_arg(c, 5);
    uint32_t w = 0u, h = 0u;
    if (pp && guest_ok(pp, 8u)) {
        w = gr32(pp + 0u);
        h = gr32(pp + 4u);
    }
    if (w == 0u || w > 4096u) w = g_d3d9_display_w;
    if (h == 0u || h > 4096u) h = g_d3d9_display_h;
    d3d9_reset_state();
    D3D9DeviceState *d = &g_d3d9_dev;
    d->active = 1;
    d->d3d_ptr = D3D9_OBJ;
    d->dev_ptr = D3D9_DEV_OBJ;
    d->hwnd = com_arg(c, 2);
    d->width = w;
    d->height = h;
    d->viewport[0] = 0u;
    d->viewport[1] = 0u;
    d->viewport[2] = w;
    d->viewport[3] = h;
    d->viewport_minz = 0.0f;
    d->viewport_maxz = 1.0f;
    d->scissor[0] = 0; d->scissor[1] = 0;
    d->scissor[2] = (int32_t)w; d->scissor[3] = (int32_t)h;
    d->scissor_set = 1;
    d->backbuffer_obj = d3d9_create_surface_resource(w, h, 21u, 1u, 0u, 0u, 0u, 0u, 0, 1);
    d->depth_obj = d3d9_create_surface_resource(w, h, 75u, 2u, 0u, 0u, 0u, 0u, 1, 0);
    d->default_depth_obj = d->depth_obj;
    d->render_target_obj = d->backbuffer_obj;
    if (out) gw32(out, D3D9_DEV_OBJ);
    log_line("D3D9 CreateDevice(%ux%u) -> IDirect3DDevice9 0x%08X\n", w, h, D3D9_DEV_OBJ);
    com_ret(c, 6u, 0u);
}

static int d3d9_decode_decl_elem(uint32_t addr, uint8_t type, float out[4]);
static int d3d9_decode_decl_elem_host(const uint8_t *p, uint8_t type, float out[4]);

/* 0.16.15: one vertex declaration element (or FVF-derived element) including
 * the stream it lives in, so fixed-function draws can read attributes from any
 * stream, not just stream 0. */
typedef struct {
    int valid;
    int stream;
    int offset;
    uint8_t type;
} D3D9VAttr;

typedef struct {
    int valid;
    int is_transformed;
    D3D9VAttr pos;
    D3D9VAttr normal;
    D3D9VAttr color;
    D3D9VAttr color1;
    D3D9VAttr tex[8];
    int stride_hint;
} D3D9VertexLayout;

static int d3d9_decl_type_size(uint8_t t) {
    switch (t) {
        case 0u: return 4;   /* FLOAT1 */
        case 1u: return 8;   /* FLOAT2 */
        case 2u: return 12;  /* FLOAT3 */
        case 3u: return 16;  /* FLOAT4 */
        case 4u: return 4;   /* D3DCOLOR */
        case 5u: return 4;   /* UBYTE4 */
        case 6u: return 4;   /* SHORT2 */
        case 7u: return 8;   /* SHORT4 */
        case 8u: return 4;   /* UBYTE4N */
        case 9u: return 4;   /* SHORT2N */
        case 10u: return 8;  /* SHORT4N */
        case 11u: return 4;  /* USHORT2N */
        case 12u: return 8;  /* USHORT4N */
        case 13u: return 4;  /* UDEC3 */
        case 14u: return 4;  /* DEC3N */
        case 15u: return 4;  /* FLOAT16_2 */
        case 16u: return 8;  /* FLOAT16_4 */
        default: return 0;
    }
}

static void d3d9_attr_set(D3D9VAttr *a, int stream, int offset, uint8_t type) {
    a->valid = 1;
    a->stream = stream & 15;
    a->offset = offset;
    a->type = type;
}

static int d3d9_vertex_layout(const D3D9DeviceState *d, D3D9VertexLayout *o, uint32_t stream_stride) {
    memset(o, 0, sizeof(*o));
    o->stride_hint = (int)stream_stride;
    if (d->vdecl_obj) {
        D3D9VDecl *v = d3d9_vdecl_from_obj(d->vdecl_obj);
        if (v) {
            int max_stride = 0;
            for (int i = 0; i < v->count; i++) {
                D3D9VDeclElem *e = &v->elems[i];
                int esz = d3d9_decl_type_size(e->type);
                if ((int)e->offset + esz > max_stride) max_stride = (int)e->offset + esz;
                if ((e->usage == 0u || e->usage == 9u) && !o->pos.valid) {
                    d3d9_attr_set(&o->pos, e->stream, (int)e->offset, e->type);
                    o->is_transformed = (e->usage == 9u);
                } else if (e->usage == 3u && e->usage_index == 0u && !o->normal.valid) {
                    d3d9_attr_set(&o->normal, e->stream, (int)e->offset, e->type);
                } else if (e->usage == 10u && e->usage_index == 0u && !o->color.valid) {
                    d3d9_attr_set(&o->color, e->stream, (int)e->offset, e->type);
                } else if (e->usage == 10u && e->usage_index == 1u && !o->color1.valid) {
                    d3d9_attr_set(&o->color1, e->stream, (int)e->offset, e->type);
                } else if (e->usage == 5u && e->usage_index < 8u && !o->tex[e->usage_index].valid) {
                    d3d9_attr_set(&o->tex[e->usage_index], e->stream, (int)e->offset, e->type);
                }
            }
            if (stream_stride == 0u) o->stride_hint = max_stride;
            o->valid = 1;
            return 1;
        }
    }
    uint32_t fvf = d->fvf;
    uint32_t pmask = fvf & 0x00Eu;
    o->is_transformed = (pmask == 0x004u);
    int cursor = 0;
    if (o->is_transformed) {
        d3d9_attr_set(&o->pos, 0, 0, 3u); /* FLOAT4 XYZRHW */
        cursor += 16;
    } else {
        d3d9_attr_set(&o->pos, 0, 0, 2u); /* FLOAT3 XYZ */
        cursor += 12;
        if (pmask >= 0x006u && pmask <= 0x00Eu) {
            cursor += (int)(((pmask - 0x004u) / 2u)) * 4;
        }
    }
    if (fvf & 0x010u) {
        d3d9_attr_set(&o->normal, 0, cursor, 2u);
        cursor += 12; /* NORMAL */
    }
    if (fvf & 0x020u) cursor += 4;  /* PSIZE */
    if (fvf & 0x040u) {
        d3d9_attr_set(&o->color, 0, cursor, 4u); /* D3DCOLOR */
        cursor += 4;
    }
    if (fvf & 0x080u) {
        d3d9_attr_set(&o->color1, 0, cursor, 4u); /* D3DCOLOR */
        cursor += 4;  /* SPECULAR */
    }
    uint32_t texcount = (fvf >> 8) & 0xFu;
    if (texcount > 8u) texcount = 8u;
    for (uint32_t t = 0u; t < texcount; t++) {
        uint32_t tfmt = (fvf >> (16u + 2u * t)) & 3u;
        int tf = (tfmt == 3u) ? 1 : (int)(tfmt + 2u);
        d3d9_attr_set(&o->tex[t], 0, cursor, (uint8_t)(tf - 1));
        cursor += tf * 4;
    }
    if (stream_stride == 0u) o->stride_hint = cursor;
    o->valid = 1;
    return 1;
}

typedef struct {
    uint32_t reg;
    uint8_t stream;
    uint8_t type;
    uint16_t offset;
    int found;
    uint8_t is_position;
} D3D9ShaderInput;

/* 0.16.77: precomputed fixed-function vertex fetch plan. When every attribute
 * a draw reads lives in one stream, with no texture-coordinate generation or
 * texture matrix, the per-vertex work is one bounds check and direct host
 * pointer reads instead of a guest_ok() and attribute decode lookup for every
 * component. */
typedef struct {
    int ok;
    uint32_t base;
    uint32_t stride;
    uint8_t nstages;
    uint8_t pos_valid, pos_type;
    uint8_t color_valid, color_type;
    uint8_t color1_valid, color1_type;
    uint32_t pos_off, color_off, color1_off;
    uint8_t tex_valid[TMNF_FIXED_MAX_STAGES];
    uint8_t tex_type[TMNF_FIXED_MAX_STAGES];
    uint32_t tex_off[TMNF_FIXED_MAX_STAGES];
} D3D9FastVertexPlan;

typedef struct {
    D3D9VertexLayout lay;
    int stride;
    int use_up;
    uint32_t vb_obj;
    uint32_t vb_base;
    uint32_t up_base;
    uint32_t up_stride;
    float wvp[16];
    /* 0.16.15: fixed-function texture coordinate generation state: world*view
     * for camera-space coordinates, per-stage TCI/TTF and texture matrices. */
    float world_view[16];
    uint32_t stage_tci_raw[TMNF_FIXED_MAX_STAGES];
    uint32_t stage_ttf_raw[TMNF_FIXED_MAX_STAGES];
    float tex_matrix[TMNF_FIXED_MAX_STAGES][16];
    uint32_t tex_obj;
    uint32_t sampler_state;
    float tex_factor[4];
    uint32_t blend_state;
    float viewport[4];
    /* 0.16.7: compiled vertex shader pipeline state (shadowed per draw). */
    int use_shader;
    /* 0.16.66: fixed-function vertex transform paired with a translated
     * pixel shader (D3D9 D3DVS_NULL + pixel shader draws, e.g. the car's
     * SM1 materials); vertex data stays in TmnfMetalVertex form. */
    int fixed_vs;
    D3D9Shader *vs_shader;
    D3D9Shader *ps_shader;
    const char *vs_msl;
    const char *ps_msl;
    uint64_t ps_msl_hash;
    uint32_t shader_input_count;
    D3D9ShaderInput shader_inputs[16];
    uint32_t stream_base[16];
    int stream_stride[16];
    uint32_t vs_tex_obj[4];
    uint32_t vs_sampler_state[4];
    uint32_t stage_tex_obj[16];
    uint32_t stage_sampler_state[16];
    uint32_t vs_sampler_mask;
    uint32_t ps_sampler_mask;
    uint32_t vs_cube_mask;
    uint32_t ps_cube_mask;
    uint32_t vs_obj, ps_obj;
    TmnfMetalFixedPixel fixed_pixel;
    /* 0.16.10: render state parity for the Metal pass. */
    float fog_color[4];
    uint32_t blend_op_rgb;
    uint32_t blend_op_alpha;
    uint32_t blend_factor;
    uint32_t depth_test;
    uint32_t depth_write;
    uint32_t depth_func;
    uint32_t cull_mode;
    uint32_t scissor_enable;
    float scissor[4];
    uint32_t color_write_mask;
    /* 0.16.15: first-frame draw diagnostics (screen and uv bounds). */
    int has_bounds;
    float pos_min[2], pos_max[2];
    float uv_min[2], uv_max[2];
    /* 0.16.57: 1-based occlusion query slot, depth bias and stencil state. */
    uint32_t occlusion_query;
    float depth_bias;
    float slope_depth_bias;
    uint32_t stencil_enable;
    uint32_t stencil_func;
    uint32_t stencil_ref;
    uint32_t stencil_mask;
    uint32_t stencil_write_mask;
    uint32_t stencil_fail;
    uint32_t stencil_zfail;
    uint32_t stencil_pass;
    D3D9FastVertexPlan fast;
} D3D9DrawCtx;

static uint32_t d3d9_pack_sampler_state(const uint32_t row[16]) {
    uint32_t addr_u = row[1] & 0xFu;
    uint32_t addr_v = row[2] & 0xFu;
    uint32_t mag = row[5] & 0xFu;
    uint32_t minf = row[6] & 0xFu;
    uint32_t mip = row[7] & 0xFu;
    uint32_t aniso = row[10] & 0x1Fu;
    if (aniso > 16u) aniso = 16u;
    if (addr_u == 0u) addr_u = 1u;
    if (addr_v == 0u) addr_v = 1u;
    if (mag == 0u) mag = 2u;
    if (minf == 0u) minf = 2u;
    if (mip == 0u) mip = 2u;
    return TMNF_SAMPLER_PACK_MIP_ANISO(addr_u, addr_v, mag, minf, mip, aniso);
}

/* Maps a vertex shader input register to the vertex declaration element with
 * the same usage/usage-index (as declared by the shader's DCL token). */
static int d3d9_shader_find_input(const D3D9DeviceState *d, const D3D9DrawCtx *ctx,
                                  int reg, const TmnfShaderInfo *info, D3D9ShaderInput *out) {
    memset(out, 0, sizeof(*out));
    out->reg = (uint32_t)reg;
    D3D9VDecl *v = d->vdecl_obj ? d3d9_vdecl_from_obj(d->vdecl_obj) : NULL;
    if (v) {
        uint32_t want_usage = 0u, want_idx = 0u;
        int have_dcl = (reg >= 0 && reg < 16 && info->dcl_valid[reg]) ? 1 : 0;
        if (have_dcl) {
            want_usage = info->dcl_usage[reg];
            want_idx = info->dcl_usage_index[reg];
        } else if (reg == 0) {
            want_usage = 0u;
        } else if (reg == 1) {
            want_usage = 5u;
        } else if (reg == 2) {
            want_usage = 10u;
        } else {
            return 0;
        }
        for (int i = 0; i < v->count; i++) {
            D3D9VDeclElem *e = &v->elems[i];
            if (e->usage == want_usage && e->usage_index == want_idx) {
                out->stream = e->stream;
                out->offset = e->offset;
                out->type = e->type;
                out->found = 1;
                out->is_position = (want_usage == 0u) ? 1u : 0u;
                return 1;
            }
        }
        if (!have_dcl && reg >= 0 && reg < v->count) {
            D3D9VDeclElem *e = &v->elems[reg];
            out->stream = e->stream;
            out->offset = e->offset;
            out->type = e->type;
            out->found = 1;
            out->is_position = (e->usage == 0u) ? 1u : 0u;
            return 1;
        }
        return 0;
    }
    if (reg == 0 && ctx->lay.pos.valid) {
        out->stream = (uint8_t)ctx->lay.pos.stream;
        out->offset = (uint16_t)ctx->lay.pos.offset;
        out->type = ctx->lay.pos.type;
        out->found = 1;
        out->is_position = 1u;
        return 1;
    }
    if (reg == 1 && ctx->lay.tex[0].valid) {
        out->stream = (uint8_t)ctx->lay.tex[0].stream;
        out->offset = (uint16_t)ctx->lay.tex[0].offset;
        out->type = ctx->lay.tex[0].type;
        out->found = 1;
        return 1;
    }
    if (reg == 2 && ctx->lay.color.valid) {
        out->stream = (uint8_t)ctx->lay.color.stream;
        out->offset = (uint16_t)ctx->lay.color.offset;
        out->type = ctx->lay.color.type;
        out->found = 1;
        return 1;
    }
    return 0;
}

static uint32_t d3d9_pack_blend(const D3D9DeviceState *d) {
    if (d->render_state[27] == 0u) return 0u;
    uint32_t src = d->render_state[19] & 0xFu;
    uint32_t dst = d->render_state[20] & 0xFu;
    if (src == 0u) src = 2u;
    if (dst == 0u) dst = 1u;
    if (src == 12u) { src = 5u; dst = 6u; }       /* BOTHSRCALPHA */
    else if (src == 13u) { src = 6u; dst = 5u; }  /* BOTHINVSRCALPHA */
    uint32_t srca = src;
    uint32_t dsta = dst;
    if (d->render_state[206] != 0u) { /* SEPARATEALPHABLENDENABLE */
        srca = d->render_state[207] & 0xFu;
        dsta = d->render_state[208] & 0xFu;
        if (srca == 0u) srca = 2u;
        if (dsta == 0u) dsta = 1u;
    }
    return TMNF_BLEND_ENABLE | (src << TMNF_BLEND_SRC_SHIFT) | (dst << TMNF_BLEND_DST_SHIFT) |
           (srca << TMNF_BLEND_SRCALPHA_SHIFT) | (dsta << TMNF_BLEND_DSTALPHA_SHIFT);
}

static uint32_t d3d9_tss_get(const D3D9DeviceState *d, uint32_t stage, uint32_t type) {
    if (stage < 8u && type < 32u) return d->tex_stage_state[stage][type];
    return 0xFFFFFFFFu;
}

/* 0.16.8: turns D3D9 texture stage state + alpha test enabled state into the
 * uniform block evaluated by the Metal fixed-function pixel stage. */
static void d3d9_build_fixed_pixel(const D3D9DeviceState *d,
                                   const uint32_t stage_tex[TMNF_FIXED_MAX_STAGES],
                                   TmnfMetalFixedPixel *out) {
    memset(out, 0, sizeof(*out));
    uint32_t tf = d->render_state[60];
    out->texture_factor[0] = (float)((tf >> 16) & 0xFFu) / 255.0f;
    out->texture_factor[1] = (float)((tf >> 8) & 0xFFu) / 255.0f;
    out->texture_factor[2] = (float)(tf & 0xFFu) / 255.0f;
    out->texture_factor[3] = (float)((tf >> 24) & 0xFFu) / 255.0f;
    uint32_t fc = d->render_state[34];
    out->fog_color[0] = (float)((fc >> 16) & 0xFFu) / 255.0f;
    out->fog_color[1] = (float)((fc >> 8) & 0xFFu) / 255.0f;
    out->fog_color[2] = (float)(fc & 0xFFu) / 255.0f;
    out->fog_color[3] = d->render_state[28] != 0u ? 1.0f : 0.0f;
    uint32_t af = d->render_state[25];
    out->alpha_func = af;
    out->alpha_ref = (float)(d->render_state[24] & 0xFFu) / 255.0f;
    out->alpha_test = (d->render_state[15] != 0u && af >= 1u && af <= 7u) ? 1u : 0u;
    uint32_t count = 0u;
    for (uint32_t i = 0u; i < TMNF_FIXED_MAX_STAGES; i++) {
        int has_tex = (stage_tex && stage_tex[i] != 0u) ? 1 : 0;
        uint32_t raw_cop = d3d9_tss_get(d, i, 1u);
        if (raw_cop == 1u) break; /* explicit D3DTOP_DISABLE */
        int unset_cop = (raw_cop == 0xFFFFFFFFu) ? 1 : 0;
        if (unset_cop && i > 0u && !has_tex) {
            int later_tex = 0;
            for (uint32_t j = i + 1u; j < TMNF_FIXED_MAX_STAGES; j++) {
                if (stage_tex && stage_tex[j] != 0u) { later_tex = 1; break; }
            }
            if (!later_tex) break;
        }
        uint32_t cop;
        if (!unset_cop) cop = raw_cop;
        else if (i == 0u) cop = has_tex ? 4u : 2u;
        else if (has_tex) cop = 4u;
        else cop = 2u;
        uint32_t raw_ca1 = d3d9_tss_get(d, i, 2u);
        uint32_t raw_ca2 = d3d9_tss_get(d, i, 3u);
        uint32_t raw_aop = d3d9_tss_get(d, i, 4u);
        uint32_t raw_aa1 = d3d9_tss_get(d, i, 5u);
        uint32_t raw_aa2 = d3d9_tss_get(d, i, 6u);
        uint32_t raw_tci = d3d9_tss_get(d, i, 11u);
        TmnfMetalFixedStage *st = &out->stages[i];
        st->has_texture = (uint32_t)has_tex;
        st->color_op = cop;
        if (unset_cop && i > 0u && !has_tex) {
            st->color_arg1 = 1u; /* CURRENT: pass-through */
            st->color_arg2 = 1u;
            st->alpha_op = 1u;
            st->alpha_arg1 = 1u;
            st->alpha_arg2 = 1u;
        } else {
            st->color_arg1 = (raw_ca1 != 0xFFFFFFFFu) ? raw_ca1 : (has_tex ? 2u : 0u);
            st->color_arg2 = (raw_ca2 != 0xFFFFFFFFu) ? raw_ca2 : 1u;
            st->alpha_op = (raw_aop != 0xFFFFFFFFu) ? raw_aop : (i == 0u ? (has_tex ? 2u : 3u) : 1u);
            st->alpha_arg1 = (raw_aa1 != 0xFFFFFFFFu) ? raw_aa1 : (has_tex ? 2u : 0u);
            st->alpha_arg2 = (raw_aa2 != 0xFFFFFFFFu) ? raw_aa2 : 1u;
        }
        st->tci = (raw_tci != 0xFFFFFFFFu) ? (raw_tci & 7u) : i;
        {
            uint32_t raw_ttf = d3d9_tss_get(d, i, 24u);
            st->projected = (raw_ttf != 0xFFFFFFFFu && (raw_ttf & 0x100u) != 0u) ? 1u : 0u;
        }
        if (has_tex) {
            D3D9Texture *stt = d3d9_tex_from_obj(stage_tex[i]);
            st->is_cube = (stt && stt->is_cube) ? 1u : 0u;
        }
        count = i + 1u;
    }
    out->stage_count = count;
}

static void d3d9_build_fast_vertex_plan(D3D9DrawCtx *ctx) {
    D3D9FastVertexPlan *P = &ctx->fast;
    memset(P, 0, sizeof(*P));
    if (!ctx->lay.valid || !ctx->lay.pos.valid) return;
    if (ctx->use_shader && !ctx->fixed_vs) return;
    uint32_t nstages = ctx->fixed_pixel.stage_count;
    if (nstages > TMNF_FIXED_MAX_STAGES) nstages = TMNF_FIXED_MAX_STAGES;
    int stream = ctx->lay.pos.stream & 15;
    uint32_t base = ctx->use_up ? ctx->up_base : ctx->stream_base[stream];
    uint32_t stride = ctx->use_up ? ctx->up_stride : (uint32_t)ctx->stream_stride[stream];
    if (!base || stride == 0u) return;
    int psz = d3d9_decl_type_size(ctx->lay.pos.type);
    if (psz <= 0 || ctx->lay.pos.offset < 0 ||
        (uint32_t)ctx->lay.pos.offset + (uint32_t)psz > stride) return;
    P->pos_valid = 1;
    P->pos_type = ctx->lay.pos.type;
    P->pos_off = (uint32_t)ctx->lay.pos.offset;
    if (ctx->lay.color.valid) {
        int csz = d3d9_decl_type_size(ctx->lay.color.type);
        if (csz <= 0 || ctx->lay.color.offset < 0 ||
            (uint32_t)ctx->lay.color.offset + (uint32_t)csz > stride ||
            (ctx->lay.color.stream & 15) != stream) return;
        P->color_valid = 1;
        P->color_type = ctx->lay.color.type;
        P->color_off = (uint32_t)ctx->lay.color.offset;
    }
    if (ctx->lay.color1.valid) {
        int c1sz = d3d9_decl_type_size(ctx->lay.color1.type);
        if (c1sz <= 0 || ctx->lay.color1.offset < 0 ||
            (uint32_t)ctx->lay.color1.offset + (uint32_t)c1sz > stride ||
            (ctx->lay.color1.stream & 15) != stream) return;
        P->color1_valid = 1;
        P->color1_type = ctx->lay.color1.type;
        P->color1_off = (uint32_t)ctx->lay.color1.offset;
    }
    for (uint32_t i = 0u; i < nstages; i++) {
        uint32_t raw = ctx->stage_tci_raw[i];
        uint32_t gen = (raw == 0xFFFFFFFFu) ? 0u : (raw & 0xFFFF0000u);
        if (gen != 0u) return; /* texture coordinate generation: slow path */
        uint32_t ttf = ctx->stage_ttf_raw[i];
        uint32_t cnt = (ttf == 0xFFFFFFFFu) ? 0u : (ttf & 0xFFu);
        if (cnt >= 1u && cnt <= 4u) return; /* texture matrix transform */
        int idx = (raw == 0xFFFFFFFFu) ? (int)i : (int)(raw & 0xFFFFu);
        if (idx < 0 || idx >= 8) continue;
        const D3D9VAttr *a = &ctx->lay.tex[idx];
        if (!a->valid) continue;
        int tsz = d3d9_decl_type_size(a->type);
        if (tsz <= 0 || a->offset < 0 ||
            (uint32_t)a->offset + (uint32_t)tsz > stride ||
            (a->stream & 15) != stream) return;
        P->tex_valid[i] = 1;
        P->tex_type[i] = a->type;
        P->tex_off[i] = (uint32_t)a->offset;
    }
    P->base = base;
    P->stride = stride;
    P->nstages = (uint8_t)nstages;
    P->ok = 1;
}

static void d3d9_prepare_draw(const D3D9DeviceState *d, D3D9DrawCtx *ctx,
                              int use_up, uint32_t up_data, uint32_t up_stride) {
    memset(ctx, 0, sizeof(*ctx));
    ctx->vs_obj = d->vs_obj;
    ctx->ps_obj = d->ps_obj;
    D3D9Buffer *vb = d3d9_vb_from_obj(d->stream_vb[0]);
    uint32_t stride = use_up ? up_stride : d->stream_stride[0];
    if (stride == 0u && !vb && !use_up) stride = 0u;
    d3d9_vertex_layout(d, &ctx->lay, stride);
    ctx->stride = (int)(stride ? stride : (uint32_t)ctx->lay.stride_hint);
    if (ctx->stride <= 0) ctx->stride = ctx->lay.stride_hint > 0 ? ctx->lay.stride_hint : 16;
    ctx->use_up = use_up;
    ctx->vb_obj = d->stream_vb[0];
    ctx->vb_base = vb ? (vb->data_ptr + d->stream_offset[0]) : 0u;
    ctx->up_base = up_data;
    ctx->up_stride = up_stride;
    for (int s = 0; s < 16; s++) {
        D3D9Buffer *svb = d3d9_vb_from_obj(d->stream_vb[s]);
        ctx->stream_base[s] = svb ? (svb->data_ptr + d->stream_offset[s]) : 0u;
        int ss = (int)d->stream_stride[s];
        if (ss == 0) ss = (s == 0) ? ctx->stride : ctx->lay.stride_hint;
        ctx->stream_stride[s] = ss > 0 ? ss : 16;
    }
    float wv[16];
    mat_mul(wv, d->world, d->view);
    mat_mul(ctx->wvp, wv, d->proj);
    memcpy(ctx->world_view, wv, sizeof(wv));
    for (uint32_t st = 0u; st < TMNF_FIXED_MAX_STAGES; st++) {
        ctx->stage_tci_raw[st] = d3d9_tss_get(d, st, 11u);
        ctx->stage_ttf_raw[st] = d3d9_tss_get(d, st, 24u);
        memcpy(ctx->tex_matrix[st], d->tex_matrix[st], sizeof(ctx->tex_matrix[st]));
    }
    ctx->tex_obj = d->textures[0];
    ctx->sampler_state = d3d9_pack_sampler_state(d->sampler_state[0]);
    for (int st = 0; st < 16; st++) {
        ctx->stage_tex_obj[st] = d->textures[st];
        ctx->stage_sampler_state[st] = d3d9_pack_sampler_state(d->sampler_state[st]);
    }
    d3d9_build_fixed_pixel(d, ctx->stage_tex_obj, &ctx->fixed_pixel);
    for (int k = 0; k < 4; k++) {
        uint32_t obj = 0u;
        uint32_t packed = 0u;
        if (d->vs_textures[k + 1]) {
            obj = d->vs_textures[k + 1];
            packed = d3d9_pack_sampler_state(d->vs_sampler_state[k + 1]);
        } else if (k == 0 && d->vs_textures[0]) {
            obj = d->vs_textures[0];
            packed = d3d9_pack_sampler_state(d->vs_sampler_state[0]);
        } else if (d->textures[k]) {
            obj = d->textures[k];
            packed = d3d9_pack_sampler_state(d->sampler_state[k]);
        } else {
            packed = d3d9_pack_sampler_state(d->vs_sampler_state[k + 1]);
        }
        ctx->vs_tex_obj[k] = obj;
        ctx->vs_sampler_state[k] = packed;
    }
    uint32_t tf = d->render_state[60];
    ctx->tex_factor[0] = (float)((tf >> 16) & 0xFFu) / 255.0f;
    ctx->tex_factor[1] = (float)((tf >> 8) & 0xFFu) / 255.0f;
    ctx->tex_factor[2] = (float)(tf & 0xFFu) / 255.0f;
    ctx->tex_factor[3] = (float)((tf >> 24) & 0xFFu) / 255.0f;
    ctx->blend_state = d3d9_pack_blend(d);
    ctx->viewport[0] = (float)d->viewport[0];
    ctx->viewport[1] = (float)d->viewport[1];
    ctx->viewport[2] = (float)d->viewport[2];
    ctx->viewport[3] = (float)d->viewport[3];
    ctx->fog_color[0] = ctx->fixed_pixel.fog_color[0];
    ctx->fog_color[1] = ctx->fixed_pixel.fog_color[1];
    ctx->fog_color[2] = ctx->fixed_pixel.fog_color[2];
    ctx->fog_color[3] = ctx->fixed_pixel.fog_color[3];
    ctx->blend_op_rgb = d->render_state[171] ? d->render_state[171] : 1u;
    ctx->blend_op_alpha = d->render_state[206] ? (d->render_state[209] ? d->render_state[209] : 1u) : ctx->blend_op_rgb;
    ctx->blend_factor = d->render_state[193];
    ctx->depth_test = d->render_state[7] != 0u ? 1u : 0u;
    ctx->depth_write = d->render_state[14] != 0u ? 1u : 0u;
    ctx->depth_func = d->render_state[23] ? d->render_state[23] : 4u;
    ctx->cull_mode = d->render_state[22] ? (d->render_state[22] & 0xFu) : 3u;
    ctx->scissor_enable = d->render_state[174] != 0u ? 1u : 0u;
    if (d->scissor_set) {
        ctx->scissor[0] = (float)d->scissor[0];
        ctx->scissor[1] = (float)d->scissor[1];
        ctx->scissor[2] = (float)d->scissor[2];
        ctx->scissor[3] = (float)d->scissor[3];
    } else {
        ctx->scissor[0] = 0.0f;
        ctx->scissor[1] = 0.0f;
        ctx->scissor[2] = (float)d->width;
        ctx->scissor[3] = (float)d->height;
    }
    ctx->color_write_mask = d->render_state[168] & 0xFu;
    /* 0.16.57: depth bias (D3DRS_DEPTHBIAS=195, D3DRS_SLOPESCALEDEPTHBIAS=175)
     * and stencil test state (D3DRS_STENCILENABLE=52 .. STENCILWRITEMASK=59). */
    {
        uint32_t rb = d->render_state[195];
        uint32_t rslope = d->render_state[175];
        float bias_f = 0.0f, slope_f = 0.0f;
        if (rb != 0u && rb != 0x80000000u) memcpy(&bias_f, &rb, 4u);
        if (rslope != 0u && rslope != 0x80000000u) memcpy(&slope_f, &rslope, 4u);
        ctx->depth_bias = bias_f;
        ctx->slope_depth_bias = slope_f;
    }
    ctx->stencil_enable = d->render_state[52] != 0u ? 1u : 0u;
    ctx->stencil_func = d->render_state[56] ? d->render_state[56] : 8u;
    ctx->stencil_ref = d->render_state[57] & 0xFFu;
    ctx->stencil_mask = d->render_state[58] ? d->render_state[58] : 0xFFFFFFFFu;
    ctx->stencil_write_mask = d->render_state[59] ? d->render_state[59] : 0xFFFFFFFFu;
    ctx->stencil_fail = d->render_state[53] ? d->render_state[53] : 1u;
    ctx->stencil_zfail = d->render_state[54] ? d->render_state[54] : 1u;
    ctx->stencil_pass = d->render_state[55] ? d->render_state[55] : 1u;

    /* 0.16.7: when the game sets a vertex shader, run it through the Metal
     * shader pipeline (translated SM2 bytecode) instead of the fixed-function
     * vertex transform. This replaces the old ShaderPipeline::slot_0
     * placeholder that logged a missing D3D9 method. */
    D3D9Shader *vs = d3d9_vs_from_obj(d->vs_obj);
    D3D9Shader *ps = d3d9_ps_from_obj(d->ps_obj);
    int vs_ok = (vs && d3d9_shader_ensure_msl(vs, 0)) ? 1 : 0;
    int ps_ok = (ps && d3d9_shader_ensure_msl(ps, 1)) ? 1 : 0;
    /* 0.16.64: SM1 pixel shaders have no dcl_cube token; the texture bound to
     * the stage decides whether its sampler is a cube map. */
    uint32_t ps_depth_mask = 0u, ps_cube_mask = 0u;
    if (ps_ok) {
        ps_cube_mask = ps->info.cube_sampler_mask;
        if (ps->info.version_major < 2) {
            for (int k = 0; k < 16; k++) {
                if (!(ps->info.used_sampler_mask & (1u << k))) continue;
                D3D9Texture *ct = d3d9_tex_from_obj(ctx->stage_tex_obj[k]);
                if (ct && ct->is_cube) ps_cube_mask |= 1u << k;
            }
        }
        for (int k = 0; k < 16; k++) {
            if (!(ps->info.used_sampler_mask & (1u << k))) continue;
            if (ps_cube_mask & (1u << k)) continue;
            D3D9Texture *dt = d3d9_tex_from_obj(ctx->stage_tex_obj[k]);
            if (dt && ((dt->usage & 2u) || d3d9_format_is_depth(dt->format))) ps_depth_mask |= 1u << k;
        }
    }
    {
        D3D9Texture *ds_game = d3d9_tex_from_obj(d->textures[0]);
        D3D9Texture *ds_draw = d3d9_tex_from_obj(ctx->stage_tex_obj[0]);
        uint32_t ds_cop = ctx->fixed_pixel.stages[0].color_op;
        uint32_t ds_rev = ds_draw ? ds_draw->rgba_revision : 0u;
        if (g_d3d9_draw_state_logs < 96 &&
            (!g_d3d9_last_ds_valid ||
             d->vs_obj != g_d3d9_last_ds_vs || d->ps_obj != g_d3d9_last_ds_ps ||
             ctx->tex_obj != g_d3d9_last_ds_tex ||
             (ds_draw ? ds_draw->format : 0u) != g_d3d9_last_ds_fmt ||
             ds_rev != g_d3d9_last_ds_rev ||
             ctx->fixed_pixel.stage_count != g_d3d9_last_ds_stages ||
             ds_cop != g_d3d9_last_ds_cop)) {
            g_d3d9_draw_state_logs++;
            g_d3d9_last_ds_valid = 1;
            g_d3d9_last_ds_vs = d->vs_obj;
            g_d3d9_last_ds_ps = d->ps_obj;
            g_d3d9_last_ds_tex = ctx->tex_obj;
            g_d3d9_last_ds_fmt = ds_draw ? ds_draw->format : 0u;
            g_d3d9_last_ds_stages = ctx->fixed_pixel.stage_count;
            g_d3d9_last_ds_cop = ds_cop;
            g_d3d9_last_ds_rev = ds_rev;
            log_line("D3D9 draw state change #%d: vs=0x%08X ps=0x%08X game_set=0x%08X \"%s\" "
                     "draw_used=0x%08X \"%s\" fmt=%u %ux%u tss0=(cop=%u ca1=0x%X ca2=0x%X aop=%u) "
                     "stages=%u pixel=%s\n",
                     g_d3d9_draw_state_logs, d->vs_obj, d->ps_obj,
                     d->textures[0], ds_game && ds_game->name[0] ? ds_game->name : "-",
                     ctx->stage_tex_obj[0], ds_draw && ds_draw->name[0] ? ds_draw->name : "-",
                     ds_draw ? ds_draw->format : 0u, ds_draw ? ds_draw->width : 0u,
                     ds_draw ? ds_draw->height : 0u,
                     ctx->fixed_pixel.stages[0].color_op,
                     ctx->fixed_pixel.stages[0].color_arg1,
                     ctx->fixed_pixel.stages[0].color_arg2,
                     ctx->fixed_pixel.stages[0].alpha_op,
                     ctx->fixed_pixel.stage_count, ps_ok ? "shader" : "fixed-function");
        }
    }
    /* 0.16.66: D3D9 also allows a pixel shader with fixed-function vertex
     * processing (D3DVS_NULL). In that case the fixed-function vertex path
     * still computes positions, colors and the per-stage texture coordinates
     * (including camera-space reflection vectors for cube stages), and the
     * translated pixel shader consumes them from the scene vertex shader. */
    int fixed_vs_ok = (!vs_ok && !d->vs_obj && ps_ok && ps->msl) ? 1 : 0;
    if (vs_ok || fixed_vs_ok) {
        ctx->use_shader = 1;
        ctx->fixed_vs = fixed_vs_ok;
        if (vs_ok) {
            /* Programmable vertex shaders ignore D3DTTFF and output their own
             * texture coordinates; fixed-function draws use the per-stage
             * final coordinates computed in d3d9_fetch_vertex. */
            for (uint32_t st = 0u; st < TMNF_FIXED_MAX_STAGES; st++)
                ctx->fixed_pixel.stages[st].projected = 0u;
        }
        ctx->vs_shader = vs_ok ? vs : NULL;
        ctx->ps_shader = ps_ok ? ps : NULL;
        ctx->vs_msl = vs_ok ? vs->msl : NULL;
        ctx->ps_msl = (ps_ok && ps->msl) ? ps->msl : NULL;
        ctx->ps_msl_hash = (ps_ok && ps->msl) ? ps->msl_hash : 0u;
        if (ps_ok && ps->msl) {
            /* 0.16.60: pick the depth-compare MSL variant when a sampler is
             * bound to a D3D9 depth-stencil texture (shadow map).
             * 0.16.64: also pick the cube-sampler variant for SM1 stages. */
            if (ps_depth_mask != 0u || (ps_cube_mask & ~ps->info.cube_sampler_mask) != 0u) {
                const char *vmsl = NULL;
                uint64_t vhash = 0u;
                if (d3d9_shader_ensure_msl_mask(ps, 1, ps_depth_mask, ps_cube_mask, &vmsl, &vhash) &&
                    vmsl) {
                    ctx->ps_msl = vmsl;
                    ctx->ps_msl_hash = vhash;
                    static int variant_logs = 0;
                    if (variant_logs < 4) {
                        variant_logs++;
                        log_line("D3D9 pixel shader 0x%08X uses sampler variant depth=0x%X cube=0x%X\n",
                                 ps->obj, ps_depth_mask, ps_cube_mask);
                    }
                }
            }
        }
        uint32_t vsmask = 0u, vscube = 0u;
        if (vs_ok) {
            for (int k = 0; k < 16; k++) {
                if (vs->info.used_sampler_mask & (1u << k)) vsmask |= 1u << (k & 3);
            }
            for (int k = 0; k < 16; k++) {
                if (vs->info.cube_sampler_mask & (1u << k)) vscube |= 1u << (k & 3);
            }
            uint32_t mask = vs->info.used_input_mask;
            if (mask == 0u) mask = 1u;
            for (int reg = 0; reg < 16; reg++) {
                if (!(mask & (1u << reg))) continue;
                D3D9ShaderInput *in = &ctx->shader_inputs[ctx->shader_input_count];
                (void)d3d9_shader_find_input(d, ctx, reg, &vs->info, in);
                in->reg = (uint32_t)reg;
                ctx->shader_input_count++;
            }
        } else if (fixed_vs_ok) {
            /* The fixed-function vertex path computes texture coordinates for
             * each stage in ctx->fixed_pixel.stage_count. Make sure every
             * stage the pixel shader samples has coordinates, even when its
             * D3D9 stage color op is disabled or unset. */
            uint32_t need = ctx->fixed_pixel.stage_count;
            for (int k = 0; k < TMNF_FIXED_MAX_STAGES; k++) {
                if ((ps->info.used_sampler_mask & (1u << k)) && (uint32_t)k + 1u > need)
                    need = (uint32_t)k + 1u;
            }
            if (need > TMNF_FIXED_MAX_STAGES) need = TMNF_FIXED_MAX_STAGES;
            ctx->fixed_pixel.stage_count = need;
            static uint32_t last_fixed_vs_ps = 0u;
            static int fixed_vs_logs = 0;
            if (last_fixed_vs_ps != d->ps_obj && fixed_vs_logs < 4) {
                last_fixed_vs_ps = d->ps_obj;
                fixed_vs_logs++;
                log_line("D3D9 fixed vertex + pixel shader 0x%08X: stages=%u cube=0x%X depth=0x%X\n",
                         d->ps_obj, ctx->fixed_pixel.stage_count, ps_cube_mask, ps_depth_mask);
            }
        }
        ctx->vs_sampler_mask = vsmask;
        ctx->ps_sampler_mask = ps_ok ? ps->info.used_sampler_mask : 0u;
        ctx->vs_cube_mask = vscube;
        ctx->ps_cube_mask = ps_ok ? ps_cube_mask : 0u;
        if (g_d3d9_shader_draw_logs < 4) {
            g_d3d9_shader_draw_logs++;
            log_line("D3D9 shader draw (vs=0x%08X ps=0x%08X): %s inputs=%u pixel=%s\n",
                     d->vs_obj, d->ps_obj,
                     fixed_vs_ok ? "Metal fixed-function vertex + pixel shader pipeline"
                                 : "Metal vertex shader pipeline",
                     ctx->shader_input_count,
                     ctx->ps_msl ? "shader" : "fixed-function");
            D3D9Texture *t0 = d3d9_tex_from_obj(ctx->stage_tex_obj[0]);
            log_line("D3D9 draw state: stage0_tex=0x%08X%s%ux%u fmt=%u tss0=(cop=%u ca1=0x%X ca2=0x%X aop=%u) "
                     "stages=%u blend=0x%X\n",
                     ctx->stage_tex_obj[0], t0 ? " " : " missing ", t0 ? t0->width : 0u,
                     t0 ? t0->height : 0u, t0 ? t0->format : 0u,
                     ctx->fixed_pixel.stages[0].color_op,
                     ctx->fixed_pixel.stages[0].color_arg1,
                     ctx->fixed_pixel.stages[0].color_arg2,
                     ctx->fixed_pixel.stages[0].alpha_op,
                     ctx->fixed_pixel.stage_count, ctx->blend_state);
        }
    } else if (d->vs_obj || d->ps_obj) {
        if (!g_d3d9_shader_draw_warned) {
            g_d3d9_shader_draw_warned = 1;
            log_line("D3D9 shader draw fallback (vs=0x%08X ps=0x%08X): shader bytecode not translated, using fixed function\n",
                     d->vs_obj, d->ps_obj);
        }
    }
    /* 0.16.18: D3D9 fixed-function pixel stage takes stage i's texture
     * coordinates from vertex shader output oT<i> when a vertex shader is
     * active (D3DTSS_TEXCOORDINDEX is ignored), and the fixed-function vertex
     * path already stores each stage's final coordinates in uv[i]. Both
     * paths therefore sample uv<stage> in the Metal pixel stage. */
    for (uint32_t st = 0u; st < TMNF_FIXED_MAX_STAGES; st++)
        ctx->fixed_pixel.stages[st].tci = st;
    if (ctx->use_shader) {
        /* Constant dumps are useful for the first few shaders of a run; the
         * game alternates shader objects every draw, so cap them to keep the
         * game log and the log panel light. */
        if (d->vs_obj && g_d3d9_vs_const_logged_obj != d->vs_obj &&
            g_d3d9_vs_const_logs < 12) {
            g_d3d9_vs_const_logged_obj = d->vs_obj;
            g_d3d9_vs_const_logs++;
            log_line("D3D9 vs constants vs=0x%08X c0=(%.4g,%.4g,%.4g,%.4g) c1=(%.4g,%.4g,%.4g,%.4g) "
                     "c2=(%.4g,%.4g,%.4g,%.4g) c3=(%.4g,%.4g,%.4g,%.4g) c4=(%.4g,%.4g,%.4g,%.4g) "
                     "c5=(%.4g,%.4g,%.4g,%.4g) c6=(%.4g,%.4g,%.4g,%.4g) c7=(%.4g,%.4g,%.4g,%.4g)\n",
                     d->vs_obj,
                     d->vs_const_f[0], d->vs_const_f[1], d->vs_const_f[2], d->vs_const_f[3],
                     d->vs_const_f[4], d->vs_const_f[5], d->vs_const_f[6], d->vs_const_f[7],
                     d->vs_const_f[8], d->vs_const_f[9], d->vs_const_f[10], d->vs_const_f[11],
                     d->vs_const_f[12], d->vs_const_f[13], d->vs_const_f[14], d->vs_const_f[15],
                     d->vs_const_f[16], d->vs_const_f[17], d->vs_const_f[18], d->vs_const_f[19],
                     d->vs_const_f[20], d->vs_const_f[21], d->vs_const_f[22], d->vs_const_f[23],
                     d->vs_const_f[24], d->vs_const_f[25], d->vs_const_f[26], d->vs_const_f[27],
                     d->vs_const_f[28], d->vs_const_f[29], d->vs_const_f[30], d->vs_const_f[31]);
        }
    }
    d3d9_build_fast_vertex_plan(ctx);
}

/* 0.16.44: fetch one vertex attribute directly from host memory. This is the
 * hottest helper in a race frame (hundreds of thousands of vertices), so it
 * checks the guest bounds once for the whole element and decodes without the
 * per-component guest_ok() calls of the old path. */
static int d3d9_fetch_attr(const D3D9DrawCtx *ctx, const D3D9VAttr *a,
                           uint32_t vertex_index, float out[4]) {
    out[0] = 0.0f; out[1] = 0.0f; out[2] = 0.0f; out[3] = 1.0f;
    if (!a || !a->valid) return 0;
    uint32_t base, stride;
    if (ctx->use_up) {
        base = ctx->up_base;
        stride = ctx->up_stride;
    } else {
        int s = a->stream & 15;
        base = ctx->stream_base[s];
        stride = (uint32_t)(ctx->stream_stride[s] > 0 ? ctx->stream_stride[s] : 1);
    }
    if (!base) return 0;
    int sz = d3d9_decl_type_size(a->type);
    if (sz <= 0) return 0;
    uint64_t off = (uint64_t)vertex_index * (uint64_t)stride + (uint64_t)(uint32_t)a->offset;
    if (off > 0xFFFFFFFFULL) return 0;
    uint32_t addr = base + (uint32_t)off;
    if (!guest_ok(addr, (uint32_t)sz)) return 0;
    return d3d9_decode_decl_elem_host(guest_base() + addr, a->type, out);
}

/* 0.16.45: a race frame transforms ~360k fixed-function vertices. The scalar
 * matrix transform is 16 multiplies/adds per vertex; four NEON lanes compute
 * the whole clip-space vector with three fused multiply-adds. */
static inline void d3d9_xform_p4(const float m[16], const float p[4], float out[4]) {
#if defined(TMNF_D3D9_HAVE_NEON)
    float32x4_t r = vmulq_n_f32(vld1q_f32(m + 12), p[3]);
    r = vfmaq_n_f32(r, vld1q_f32(m + 0), p[0]);
    r = vfmaq_n_f32(r, vld1q_f32(m + 4), p[1]);
    r = vfmaq_n_f32(r, vld1q_f32(m + 8), p[2]);
    vst1q_f32(out, r);
#else
    for (int j = 0; j < 4; j++)
        out[j] = p[0] * m[j] + p[1] * m[4 + j] + p[2] * m[8 + j] + p[3] * m[12 + j];
#endif
}

static inline void d3d9_xform_pos(const float m[16], float x, float y, float z, float out[4]) {
#if defined(TMNF_D3D9_HAVE_NEON)
    float32x4_t r = vld1q_f32(m + 12);
    r = vfmaq_n_f32(r, vld1q_f32(m + 0), x);
    r = vfmaq_n_f32(r, vld1q_f32(m + 4), y);
    r = vfmaq_n_f32(r, vld1q_f32(m + 8), z);
    vst1q_f32(out, r);
#else
    out[0] = x * m[0] + y * m[4] + z * m[8] + m[12];
    out[1] = x * m[1] + y * m[5] + z * m[9] + m[13];
    out[2] = x * m[2] + y * m[6] + z * m[10] + m[14];
    out[3] = x * m[3] + y * m[7] + z * m[11] + m[15];
#endif
}

static void d3d9_cam_position(const float wv[16], const float p[4], float out[4]) {
    d3d9_xform_p4(wv, p, out);
    if (out[3] != 0.0f && out[3] != 1.0f) {
        out[0] /= out[3]; out[1] /= out[3]; out[2] /= out[3];
    }
    out[3] = 1.0f;
}

/* Normals transform with the inverse of the world-view 3x3 (row-vector
 * convention), matching camera-space normal texture coordinate generation. */
static void d3d9_cam_normal(const float wv[16], const float n[3], float out[3]) {
    float a00 = wv[0], a01 = wv[1], a02 = wv[2];
    float a10 = wv[4], a11 = wv[5], a12 = wv[6];
    float a20 = wv[8], a21 = wv[9], a22 = wv[10];
    float c00 = a11 * a22 - a12 * a21;
    float c01 = -(a10 * a22 - a12 * a20);
    float c02 = a10 * a21 - a11 * a20;
    float c10 = -(a01 * a22 - a02 * a21);
    float c11 = a00 * a22 - a02 * a20;
    float c12 = -(a00 * a21 - a01 * a20);
    float c20 = a01 * a12 - a02 * a11;
    float c21 = -(a00 * a12 - a02 * a10);
    float c22 = a00 * a11 - a01 * a10;
    float det = a00 * c00 + a01 * c01 + a02 * c02;
    float b[3][3];
    if (fabsf(det) > 1e-20f) {
        float id = 1.0f / det;
        b[0][0] = c00 * id; b[0][1] = c10 * id; b[0][2] = c20 * id;
        b[1][0] = c01 * id; b[1][1] = c11 * id; b[1][2] = c21 * id;
        b[2][0] = c02 * id; b[2][1] = c12 * id; b[2][2] = c22 * id;
    } else {
        b[0][0] = a00; b[0][1] = a01; b[0][2] = a02;
        b[1][0] = a10; b[1][1] = a11; b[1][2] = a12;
        b[2][0] = a20; b[2][1] = a21; b[2][2] = a22;
    }
    out[0] = n[0] * b[0][0] + n[1] * b[1][0] + n[2] * b[2][0];
    out[1] = n[0] * b[0][1] + n[1] * b[1][1] + n[2] * b[2][1];
    out[2] = n[0] * b[0][2] + n[1] * b[1][2] + n[2] * b[2][2];
}

static void d3d9_vec3_norm(float v[3]) {
    float len2 = v[0] * v[0] + v[1] * v[1] + v[2] * v[2];
    if (len2 > 1e-20f) {
        float inv = 1.0f / sqrtf(len2);
        v[0] *= inv; v[1] *= inv; v[2] *= inv;
    }
}

static int d3d9_fetch_vertex_slow(const D3D9DrawCtx *ctx, const D3D9DeviceState *d,
                                  uint32_t vertex_index, TmnfMetalVertex *out) {
    if (!ctx->lay.valid || !ctx->lay.pos.valid) return 0;
    uint32_t nstages = ctx->fixed_pixel.stage_count;
    if (nstages > TMNF_FIXED_MAX_STAGES) nstages = TMNF_FIXED_MAX_STAGES;
    float pv[4];
    if (!d3d9_fetch_attr(ctx, &ctx->lay.pos, vertex_index, pv)) return 0;
    if (ctx->lay.is_transformed) {
        float x = pv[0], y = pv[1], z = pv[2];
        float rhw = (ctx->lay.pos.type == 3u) ? pv[3] : 1.0f;
        if (rhw != 0.0f && rhw != 1.0f) { x /= rhw; y /= rhw; z /= rhw; }
        float vw = ctx->viewport[2] > 0.0f ? ctx->viewport[2] : (float)d->width;
        float vh = ctx->viewport[3] > 0.0f ? ctx->viewport[3] : (float)d->height;
        float vx = ctx->viewport[0];
        float vy = ctx->viewport[1];
        out->pos[0] = ((x - vx) / vw) * 2.0f - 1.0f;
        out->pos[1] = 1.0f - ((y - vy) / vh) * 2.0f;
        out->pos[2] = z;
        out->pos[3] = 1.0f;
    } else {
        d3d9_xform_pos(ctx->wvp, pv[0], pv[1], pv[2], out->pos);
    }
    float c0[4], c1[4];
    d3d9_fetch_attr(ctx, &ctx->lay.color, vertex_index, c0);
    if (!ctx->lay.color.valid) { c0[0] = c0[1] = c0[2] = c0[3] = 1.0f; }
    if (ctx->lay.color1.valid) d3d9_fetch_attr(ctx, &ctx->lay.color1, vertex_index, c1);
    else { c1[0] = c1[1] = c1[2] = c1[3] = 0.0f; }
    memcpy(out->color, c0, sizeof(c0));
    memcpy(out->color1, c1, sizeof(c1));
    for (uint32_t i = 0u; i < TMNF_FIXED_MAX_STAGES; i++) {
        out->uv[i][0] = 0.0f; out->uv[i][1] = 0.0f; out->uv[i][2] = 0.0f; out->uv[i][3] = 1.0f;
    }

    int need_gen = 0;
    for (uint32_t i = 0u; i < nstages; i++) {
        uint32_t raw = ctx->stage_tci_raw[i];
        if (raw != 0xFFFFFFFFu && (raw & 0xFFFF0000u) != 0u) { need_gen = 1; break; }
    }
    float cam[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
    float nrm[3] = { 0.0f, 0.0f, 0.0f };
    if (need_gen && !ctx->lay.is_transformed) {
        float p4[4] = { pv[0], pv[1], pv[2], 1.0f };
        d3d9_cam_position(ctx->world_view, p4, cam);
        float nraw[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
        if (ctx->lay.normal.valid) (void)d3d9_fetch_attr(ctx, &ctx->lay.normal, vertex_index, nraw);
        d3d9_cam_normal(ctx->world_view, nraw, nrm);
        if (d->render_state[143] != 0u) d3d9_vec3_norm(nrm);
    }

    /* 0.16.44: fetch only the texture coordinate sets the active stages use.
     * The old path decoded all eight sets on every vertex, even when only one
     * was bound. */
    float texraw[8][4];
    uint8_t tex_done = 0u;
    for (uint32_t i = 0u; i < nstages; i++) {
        float c[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
        uint32_t raw = ctx->stage_tci_raw[i];
        uint32_t gen = (raw == 0xFFFFFFFFu) ? 0u : (raw & 0xFFFF0000u);
        int idx = (raw == 0xFFFFFFFFu) ? (int)i : (int)(raw & 0xFFFFu);
        int want_tex = -1;
        if (!ctx->lay.is_transformed && gen != 0u) {
            if (gen == 0x10000u) { /* CAMERASPACENORMAL */
                c[0] = nrm[0]; c[1] = nrm[1]; c[2] = nrm[2]; c[3] = 1.0f;
            } else if (gen == 0x20000u) { /* CAMERASPACEPOSITION */
                c[0] = cam[0]; c[1] = cam[1]; c[2] = cam[2]; c[3] = 1.0f;
            } else if (gen == 0x30000u || gen == 0x40000u) { /* reflection / spheremap */
                float iv[3] = { cam[0], cam[1], cam[2] };
                float nv[3] = { nrm[0], nrm[1], nrm[2] };
                d3d9_vec3_norm(iv);
                d3d9_vec3_norm(nv);
                float dt = nv[0] * iv[0] + nv[1] * iv[1] + nv[2] * iv[2];
                float r[3] = { iv[0] - 2.0f * dt * nv[0],
                               iv[1] - 2.0f * dt * nv[1],
                               iv[2] - 2.0f * dt * nv[2] };
                if (gen == 0x30000u) {
                    c[0] = r[0]; c[1] = r[1]; c[2] = r[2]; c[3] = 1.0f;
                } else {
                    float dx = r[0], dy = r[1], dz = r[2] - 1.0f;
                    float m = 2.0f * sqrtf(dx * dx + dy * dy + dz * dz);
                    if (m > 1e-12f) { c[0] = r[0] / m + 0.5f; c[1] = r[1] / m + 0.5f; }
                    c[2] = 0.0f; c[3] = 1.0f;
                }
            } else if (idx >= 0 && idx < 8 && ctx->lay.tex[idx].valid) {
                want_tex = idx;
            }
        } else if (idx >= 0 && idx < 8 && ctx->lay.tex[idx].valid) {
            want_tex = idx;
        }
        if (want_tex >= 0) {
            if (!(tex_done & (uint8_t)(1u << want_tex))) {
                tex_done |= (uint8_t)(1u << want_tex);
                texraw[want_tex][0] = 0.0f; texraw[want_tex][1] = 0.0f;
                texraw[want_tex][2] = 0.0f; texraw[want_tex][3] = 1.0f;
                (void)d3d9_fetch_attr(ctx, &ctx->lay.tex[want_tex], vertex_index, texraw[want_tex]);
            }
            memcpy(c, texraw[want_tex], sizeof(c));
        }
        uint32_t ttf = ctx->stage_ttf_raw[i];
        uint32_t count = (ttf == 0xFFFFFFFFu) ? 0u : (ttf & 0xFFu);
        if (!ctx->lay.is_transformed && count >= 1u && count <= 4u) {
            const float *m = ctx->tex_matrix[i];
            float r[4];
            d3d9_xform_p4(m, c, r);
            memcpy(c, r, sizeof(c));
            if ((ttf & 0x100u) != 0u) {
                float div = (count >= 4u) ? c[3] : (count == 3u ? c[2] : (count == 2u ? c[1] : c[0]));
                out->uv[i][0] = c[0]; out->uv[i][1] = c[1]; out->uv[i][2] = c[2];
                out->uv[i][3] = div;
                continue;
            }
        }
        out->uv[i][0] = c[0];
        out->uv[i][1] = c[1];
        out->uv[i][2] = c[2];
        out->uv[i][3] = 1.0f;
    }
    return 1;
}

static float d3d9_half_to_float(uint16_t h) {
    uint32_t sign = (h >> 15) & 1u;
    uint32_t exp = (h >> 10) & 0x1Fu;
    uint32_t mant = h & 0x3FFu;
    float f;
    if (exp == 0u) f = ldexpf((float)mant, -24);
    else if (exp == 31u) f = 0.0f;
    else f = ldexpf((float)(1024u + mant), (int)exp - 25);
    return sign ? -f : f;
}
static float d3d9_clamp_snorm(float v) {
    if (v < -1.0f) return -1.0f;
    if (v > 1.0f) return 1.0f;
    return v;
}
static uint16_t d3d9_rd16_host(const uint8_t *p) {
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}
static uint32_t d3d9_rd32_host(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
/* 0.16.44: decode one declaration element from an already bounds-checked host
 * pointer. Only one switch and direct loads per vertex attribute. */
static int d3d9_decode_decl_elem_host(const uint8_t *p, uint8_t type, float out[4]) {
    out[0] = 0.0f; out[1] = 0.0f; out[2] = 0.0f; out[3] = 1.0f;
    switch (type) {
        case 0u: memcpy(&out[0], p, 4u); break;
        case 1u: memcpy(out, p, 8u); break;
        case 2u: memcpy(out, p, 12u); break;
        case 3u: memcpy(out, p, 16u); break;
        case 4u: {
            uint32_t v = d3d9_rd32_host(p);
            out[0] = (float)((v >> 16) & 0xFFu) / 255.0f;
            out[1] = (float)((v >> 8) & 0xFFu) / 255.0f;
            out[2] = (float)(v & 0xFFu) / 255.0f;
            out[3] = (float)((v >> 24) & 0xFFu) / 255.0f;
            break;
        }
        case 5u: for (int k = 0; k < 4; k++) out[k] = (float)p[k]; break;
        case 6u: out[0] = (float)(int16_t)d3d9_rd16_host(p);
                 out[1] = (float)(int16_t)d3d9_rd16_host(p + 2u); break;
        case 7u: for (int k = 0; k < 4; k++) out[k] = (float)(int16_t)d3d9_rd16_host(p + (uint32_t)k * 2u); break;
        case 8u: for (int k = 0; k < 4; k++) out[k] = (float)p[k] / 255.0f; break;
        case 9u: out[0] = d3d9_clamp_snorm((float)(int16_t)d3d9_rd16_host(p) / 32767.0f);
                 out[1] = d3d9_clamp_snorm((float)(int16_t)d3d9_rd16_host(p + 2u) / 32767.0f); break;
        case 10u: for (int k = 0; k < 4; k++)
                      out[k] = d3d9_clamp_snorm((float)(int16_t)d3d9_rd16_host(p + (uint32_t)k * 2u) / 32767.0f);
                  break;
        case 11u: out[0] = (float)d3d9_rd16_host(p) / 65535.0f;
                  out[1] = (float)d3d9_rd16_host(p + 2u) / 65535.0f; break;
        case 12u: for (int k = 0; k < 4; k++)
                      out[k] = (float)d3d9_rd16_host(p + (uint32_t)k * 2u) / 65535.0f;
                  break;
        case 13u: {
            uint32_t v = d3d9_rd32_host(p);
            out[0] = (float)(v & 0x3FFu) / 1023.0f;
            out[1] = (float)((v >> 10) & 0x3FFu) / 1023.0f;
            out[2] = (float)((v >> 20) & 0x3FFu) / 1023.0f;
            out[3] = 1.0f;
            break;
        }
        case 14u: {
            uint32_t v = d3d9_rd32_host(p);
            int x = (int)(v & 0x3FFu); if (x & 0x200) x -= 0x400;
            int y = (int)((v >> 10) & 0x3FFu); if (y & 0x200) y -= 0x400;
            int z = (int)((v >> 20) & 0x3FFu); if (z & 0x200) z -= 0x400;
            out[0] = d3d9_clamp_snorm((float)x / 511.0f);
            out[1] = d3d9_clamp_snorm((float)y / 511.0f);
            out[2] = d3d9_clamp_snorm((float)z / 511.0f);
            out[3] = 1.0f;
            break;
        }
        case 15u: out[0] = d3d9_half_to_float(d3d9_rd16_host(p));
                  out[1] = d3d9_half_to_float(d3d9_rd16_host(p + 2u)); break;
        case 16u: for (int k = 0; k < 4; k++)
                      out[k] = d3d9_half_to_float(d3d9_rd16_host(p + (uint32_t)k * 2u));
                  break;
        default: return 0;
    }
    return 1;
}
/* 0.16.77: fast fixed-function vertex fetch. The plan verified at draw setup
 * that every attribute is inside the vertex stride and in one stream, so the
 * per-vertex path does one guest bounds check on the vertex and direct loads
 * for the common float/colour element types. */
static inline void d3d9_decode_fast_attr(const uint8_t *p, uint8_t type, float out[4]) {
    out[0] = 0.0f; out[1] = 0.0f; out[2] = 0.0f; out[3] = 1.0f;
    switch (type) {
        case 1u: __builtin_memcpy(out, p, 8u); break;        /* FLOAT2 */
        case 2u: __builtin_memcpy(out, p, 12u); break;       /* FLOAT3 */
        case 3u: __builtin_memcpy(out, p, 16u); break;       /* FLOAT4 */
        case 4u: {                                            /* D3DCOLOR */
            uint32_t v = d3d9_rd32_host(p);
            out[0] = (float)((v >> 16) & 0xFFu) / 255.0f;
            out[1] = (float)((v >> 8) & 0xFFu) / 255.0f;
            out[2] = (float)(v & 0xFFu) / 255.0f;
            out[3] = (float)((v >> 24) & 0xFFu) / 255.0f;
            break;
        }
        default:
            (void)d3d9_decode_decl_elem_host(p, type, out);
            break;
    }
}

static int d3d9_fetch_vertex_fast(const D3D9DrawCtx *ctx, const D3D9DeviceState *d,
                                  uint32_t vertex_index, TmnfMetalVertex *out) {
    const D3D9FastVertexPlan *P = &ctx->fast;
    if (!g_tmnf_guest_base) return d3d9_fetch_vertex_slow(ctx, d, vertex_index, out);
    uint64_t off = (uint64_t)vertex_index * (uint64_t)P->stride;
    uint64_t a64 = (uint64_t)P->base + off;
    if (a64 >= (uint64_t)g_tmnf_guest_size ||
        (uint64_t)P->stride > (uint64_t)g_tmnf_guest_size - a64)
        return d3d9_fetch_vertex_slow(ctx, d, vertex_index, out);
    const uint8_t *vp = g_tmnf_guest_base + (size_t)a64;
    float pv[4];
    d3d9_decode_fast_attr(vp + P->pos_off, P->pos_type, pv);
    if (ctx->lay.is_transformed) {
        float x = pv[0], y = pv[1], z = pv[2];
        float rhw = (P->pos_type == 3u) ? pv[3] : 1.0f;
        if (rhw != 0.0f && rhw != 1.0f) { x /= rhw; y /= rhw; z /= rhw; }
        float vw = ctx->viewport[2] > 0.0f ? ctx->viewport[2] : (float)d->width;
        float vh = ctx->viewport[3] > 0.0f ? ctx->viewport[3] : (float)d->height;
        float vx = ctx->viewport[0];
        float vy = ctx->viewport[1];
        out->pos[0] = ((x - vx) / vw) * 2.0f - 1.0f;
        out->pos[1] = 1.0f - ((y - vy) / vh) * 2.0f;
        out->pos[2] = z;
        out->pos[3] = 1.0f;
    } else {
        d3d9_xform_pos(ctx->wvp, pv[0], pv[1], pv[2], out->pos);
    }
    if (P->color_valid) {
        d3d9_decode_fast_attr(vp + P->color_off, P->color_type, out->color);
    } else {
        out->color[0] = out->color[1] = out->color[2] = out->color[3] = 1.0f;
    }
    if (P->color1_valid) {
        d3d9_decode_fast_attr(vp + P->color1_off, P->color1_type, out->color1);
    } else {
        out->color1[0] = out->color1[1] = out->color1[2] = out->color1[3] = 0.0f;
    }
    for (uint32_t i = 0u; i < TMNF_FIXED_MAX_STAGES; i++) {
        out->uv[i][0] = 0.0f; out->uv[i][1] = 0.0f; out->uv[i][2] = 0.0f; out->uv[i][3] = 1.0f;
    }
    for (uint32_t i = 0u; i < P->nstages; i++) {
        if (!P->tex_valid[i]) continue;
        d3d9_decode_fast_attr(vp + P->tex_off[i], P->tex_type[i], out->uv[i]);
        out->uv[i][3] = 1.0f;
    }
    return 1;
}

static int d3d9_fetch_vertex(const D3D9DrawCtx *ctx, const D3D9DeviceState *d,
                             uint32_t vertex_index, TmnfMetalVertex *out) {
    if (ctx->fast.ok) return d3d9_fetch_vertex_fast(ctx, d, vertex_index, out);
    return d3d9_fetch_vertex_slow(ctx, d, vertex_index, out);
}

static int d3d9_decode_decl_elem(uint32_t addr, uint8_t type, float out[4]) {
    out[0] = 0.0f; out[1] = 0.0f; out[2] = 0.0f; out[3] = 1.0f;
    int sz = d3d9_decl_type_size(type);
    if (sz <= 0 || !guest_ok(addr, (uint32_t)sz)) return 0;
    return d3d9_decode_decl_elem_host(guest_base() + addr, type, out);
}

static int d3d9_fetch_shader_vertex(const D3D9DrawCtx *ctx, uint32_t vertex_index, float *out) {
    if (!ctx->use_shader || !out) return 0;
    for (uint32_t i = 0u; i < ctx->shader_input_count; i++) {
        const D3D9ShaderInput *in = &ctx->shader_inputs[i];
        float *dst = out + i * 4u;
        dst[0] = 0.0f; dst[1] = 0.0f; dst[2] = 0.0f; dst[3] = 1.0f;
        if (!in->found) continue;
        uint32_t base, stride;
        if (ctx->use_up) {
            base = ctx->up_base;
            stride = ctx->up_stride;
        } else {
            base = ctx->stream_base[in->stream & 15u];
            stride = (uint32_t)ctx->stream_stride[in->stream & 15u];
        }
        if (!base || stride == 0u) continue;
        uint64_t off = (uint64_t)vertex_index * (uint64_t)stride + in->offset;
        if (off > 0xFFFFFFFFULL) continue;
        uint32_t addr = base + (uint32_t)off;
        int sz = d3d9_decl_type_size(in->type);
        if (sz > 0 && guest_ok(addr, (uint32_t)sz))
            (void)d3d9_decode_decl_elem_host(guest_base() + addr, in->type, dst);
    }
    return 1;
}

static int d3d9_frame_reserve_vertices(uint32_t extra) {
    if (g_d3d9_frame_vert_count + extra <= g_d3d9_frame_vert_cap) return 1;
    uint32_t cap = g_d3d9_frame_vert_cap ? g_d3d9_frame_vert_cap * 2u : 256u;
    while (cap < g_d3d9_frame_vert_count + extra) cap *= 2u;
    TmnfMetalVertex *np = (TmnfMetalVertex *)realloc(g_d3d9_frame_verts, (size_t)cap * sizeof(TmnfMetalVertex));
    if (!np) return 0;
    g_d3d9_frame_verts = np;
    g_d3d9_frame_vert_cap = cap;
    return 1;
}

static int d3d9_frame_reserve_shader_floats(uint32_t extra) {
    if (g_d3d9_frame_shader_float_count + extra <= g_d3d9_frame_shader_float_cap) return 1;
    uint32_t cap = g_d3d9_frame_shader_float_cap ? g_d3d9_frame_shader_float_cap * 2u : 1024u;
    while (cap < g_d3d9_frame_shader_float_count + extra) cap *= 2u;
    float *np = (float *)realloc(g_d3d9_frame_shader_verts, (size_t)cap * sizeof(float));
    if (!np) return 0;
    g_d3d9_frame_shader_verts = np;
    g_d3d9_frame_shader_float_cap = cap;
    return 1;
}

static int d3d9_frame_reserve_const_floats(uint32_t extra) {
    if (g_d3d9_frame_const_float_count + extra <= g_d3d9_frame_const_float_cap) return 1;
    uint32_t cap = g_d3d9_frame_const_float_cap ? g_d3d9_frame_const_float_cap * 2u : 2048u;
    while (cap < g_d3d9_frame_const_float_count + extra) cap *= 2u;
    float *np = (float *)realloc(g_d3d9_frame_consts, (size_t)cap * sizeof(float));
    if (!np) return 0;
    g_d3d9_frame_consts = np;
    g_d3d9_frame_const_float_cap = cap;
    return 1;
}

/* Snapshots the current shader constant registers for this draw (unless the
 * same serial was already copied this frame). */
static int d3d9_frame_snapshot_consts(const float *src, uint32_t nfloats, uint32_t serial,
                                      int is_ps, uint32_t *out_offset, uint32_t *out_count) {
    int *valid = is_ps ? &g_d3d9_snap_ps_valid : &g_d3d9_snap_vs_valid;
    uint32_t *s_serial = is_ps ? &g_d3d9_snap_ps_serial : &g_d3d9_snap_vs_serial;
    uint32_t *s_offset = is_ps ? &g_d3d9_snap_ps_offset : &g_d3d9_snap_vs_offset;
    uint32_t *s_count = is_ps ? &g_d3d9_snap_ps_count : &g_d3d9_snap_vs_count;
    if (*valid && *s_serial == serial && *s_count == nfloats) {
        *out_offset = *s_offset;
        *out_count = nfloats / 4u;
        return 1;
    }
    if (!d3d9_frame_reserve_const_floats(nfloats)) return 0;
    uint32_t off = g_d3d9_frame_const_float_count;
    memcpy(&g_d3d9_frame_consts[off], src, (size_t)nfloats * sizeof(float));
    g_d3d9_frame_const_float_count += nfloats;
    *valid = 1;
    *s_serial = serial;
    *s_offset = off;
    *s_count = nfloats;
    *out_offset = off;
    *out_count = nfloats / 4u;
    return 1;
}

static int d3d9_frame_reserve_draws(uint32_t extra) {
    if (g_d3d9_frame_draw_count + extra <= g_d3d9_frame_draw_cap) return 1;
    uint32_t cap = g_d3d9_frame_draw_cap ? g_d3d9_frame_draw_cap * 2u : 32u;
    while (cap < g_d3d9_frame_draw_count + extra) cap *= 2u;
    D3D9FrameDraw *np = (D3D9FrameDraw *)realloc(g_d3d9_frame_draws, (size_t)cap * sizeof(D3D9FrameDraw));
    if (!np) return 0;
    g_d3d9_frame_draws = np;
    g_d3d9_frame_draw_cap = cap;
    return 1;
}

/* 0.16.57: registers the occlusion query that is currently open (between
 * Issue(BEGIN) and Issue(END)) in the frame's query list and returns its
 * 1-based slot, or 0 when no query is open. */
static uint32_t d3d9_active_query_frame_slot(void) {
    D3D9DeviceState *d = &g_d3d9_dev;
    if (!d->active_query_obj) return 0u;
    if (d->active_query_slot) return d->active_query_slot;
    if (g_d3d9_frame_query_count >= D3D9_MAX_FRAME_QUERIES) {
        static int query_full_logs = 0;
        if (query_full_logs < 4) {
            query_full_logs++;
            log_line("D3D9 frame query list full (%u); extra queries get no result\n",
                     (unsigned)D3D9_MAX_FRAME_QUERIES);
        }
        return 0u;
    }
    uint32_t slot = g_d3d9_frame_query_count++;
    g_d3d9_frame_query_objs[slot] = d->active_query_obj;
    g_d3d9_frame_query_serials[slot] = d->active_query_serial;
    d->active_query_slot = slot + 1u;
    return d->active_query_slot;
}

static void d3d9_append_frame_draw(const D3D9DrawCtx *ctx, const D3D9DeviceState *d,
                                   uint32_t first_vertex, uint32_t vertex_count,
                                   uint32_t shader_first_float) {
    if (vertex_count == 0u || !d3d9_frame_reserve_draws(1u)) return;
    D3D9FrameDraw *fd = &g_d3d9_frame_draws[g_d3d9_frame_draw_count++];
    memset(fd, 0, sizeof(*fd));
    fd->first_vertex = first_vertex;
    fd->vertex_count = vertex_count;
    d3d9_current_render_target(d, &fd->rt_obj, &fd->rt_w, &fd->rt_h, &fd->rt_face,
                               &fd->ds_obj, &fd->ds_w, &fd->ds_h);
    fd->vs_obj = ctx->vs_obj;
    fd->ps_obj = ctx->ps_obj;
    fd->tex_obj = ctx->tex_obj;
    fd->sampler_state = ctx->sampler_state;
    memcpy(fd->texture_factor, ctx->tex_factor, sizeof(fd->texture_factor));
    fd->blend_state = ctx->blend_state;
    memcpy(fd->viewport, ctx->viewport, sizeof(fd->viewport));
    memcpy(fd->vs_tex_obj, ctx->vs_tex_obj, sizeof(fd->vs_tex_obj));
    memcpy(fd->vs_sampler_state, ctx->vs_sampler_state, sizeof(fd->vs_sampler_state));
    memcpy(fd->stage_tex_obj, ctx->stage_tex_obj, sizeof(fd->stage_tex_obj));
    memcpy(fd->stage_sampler_state, ctx->stage_sampler_state, sizeof(fd->stage_sampler_state));
    fd->fixed_pixel = ctx->fixed_pixel;
    memcpy(fd->fog_color, ctx->fog_color, sizeof(fd->fog_color));
    fd->blend_op_rgb = ctx->blend_op_rgb;
    fd->blend_op_alpha = ctx->blend_op_alpha;
    fd->blend_factor = ctx->blend_factor;
    fd->depth_test = ctx->depth_test;
    fd->depth_write = ctx->depth_write;
    fd->depth_func = ctx->depth_func;
    fd->cull_mode = ctx->cull_mode;
    fd->scissor_enable = ctx->scissor_enable;
    memcpy(fd->scissor, ctx->scissor, sizeof(fd->scissor));
    fd->color_write_mask = ctx->color_write_mask;
    fd->depth_bias = ctx->depth_bias;
    fd->slope_depth_bias = ctx->slope_depth_bias;
    fd->stencil_enable = ctx->stencil_enable;
    fd->stencil_func = ctx->stencil_func;
    fd->stencil_ref = ctx->stencil_ref;
    fd->stencil_mask = ctx->stencil_mask;
    fd->stencil_write_mask = ctx->stencil_write_mask;
    fd->stencil_fail = ctx->stencil_fail;
    fd->stencil_zfail = ctx->stencil_zfail;
    fd->stencil_pass = ctx->stencil_pass;
    fd->occlusion_query = d3d9_active_query_frame_slot();
    if (ctx->has_bounds) {
        fd->has_bounds = 1;
        memcpy(fd->pos_min, ctx->pos_min, sizeof(fd->pos_min));
        memcpy(fd->pos_max, ctx->pos_max, sizeof(fd->pos_max));
        memcpy(fd->uv_min, ctx->uv_min, sizeof(fd->uv_min));
        memcpy(fd->uv_max, ctx->uv_max, sizeof(fd->uv_max));
    }
    if (ctx->use_shader) {
        fd->use_shader = 1u;
        fd->shader_fixed_vs = ctx->fixed_vs ? 1u : 0u;
        fd->shader_vs_msl = ctx->vs_msl;
        fd->shader_ps_msl = ctx->ps_msl;
        fd->shader_vs_hash = ctx->vs_shader ? ctx->vs_shader->msl_hash : 0u;
        fd->shader_ps_hash = ctx->ps_msl ? ctx->ps_msl_hash : 0u;
        fd->shader_input_count = ctx->shader_input_count;
        for (uint32_t i = 0u; i < ctx->shader_input_count && i < 16u; i++) {
            fd->shader_input_regs[i] = ctx->shader_inputs[i].reg;
        }
        fd->shader_first_float = shader_first_float;
        fd->shader_vertex_count = vertex_count;
        fd->shader_vs_sampler_mask = ctx->vs_sampler_mask;
        fd->shader_ps_sampler_mask = ctx->ps_sampler_mask;
        fd->shader_vs_cube_mask = ctx->vs_cube_mask;
        fd->shader_ps_cube_mask = ctx->ps_cube_mask;
        uint32_t coff = 0u, cc = 0u;
        if (ctx->vs_shader) {
            uint32_t regs = ctx->vs_shader->info.const_count;
            if (regs > 256u) regs = 256u;
            if (regs > 0u &&
                d3d9_frame_snapshot_consts(d->vs_const_f, regs * 4u, d->vs_const_serial,
                                           0, &coff, &cc)) {
                fd->shader_has_vs_consts = 1;
                fd->shader_vs_const_offset = coff;
                fd->shader_vs_const_count = cc;
            }
        }
        if (ctx->ps_msl && ctx->ps_shader) {
            uint32_t regs = ctx->ps_shader->info.const_count;
            if (regs > 224u) regs = 224u;
            if (regs > 0u &&
                d3d9_frame_snapshot_consts(d->ps_const_f, regs * 4u, d->ps_const_serial,
                                           1, &coff, &cc)) {
                fd->shader_has_ps_consts = 1;
                fd->shader_ps_const_offset = coff;
                fd->shader_ps_const_count = cc;
            }
        }
    }
}

/* 0.16.16: a D3D9 Clear after draws were already collected in this frame.
 * D3D9 clears the render target, not the draw list: the marker splits the
 * Metal frame into passes so earlier draws stay and the clear applies to what
 * follows (the game clears depth between the 3D planet scene and the 2D UI). */
static void d3d9_append_clear_marker(uint32_t flags, uint32_t color, float z, uint32_t stencil) {
    if (flags == 0u || !d3d9_frame_reserve_draws(1u)) return;
    D3D9FrameDraw *fd = &g_d3d9_frame_draws[g_d3d9_frame_draw_count++];
    memset(fd, 0, sizeof(*fd));
    fd->is_clear = 1u;
    fd->clear_flags = flags;
    fd->clear_color = color;
    fd->clear_z = z;
    fd->clear_stencil = stencil;
    d3d9_current_render_target(&g_d3d9_dev, &fd->rt_obj, &fd->rt_w, &fd->rt_h, &fd->rt_face,
                               &fd->ds_obj, &fd->ds_w, &fd->ds_h);
}

/* 0.16.16: once per run, when the steady menu frame has been collected, log a
 * compact table of every draw: vs/ps, vertex count, blend/depth state, the
 * texture of stages 0..2 with name/size/format/combine, and the vertex shader
 * sampler texture (stage 256..260 fallback). This shows which draw paints the
 * background and which texture it samples. */
static void d3d9_log_menu_frame_table(void) {
    if (g_d3d9_menu_table_logged || g_d3d9_frame_draw_count < 30u) return;
    g_d3d9_menu_table_logged = 1;
    log_line("D3D9 menu frame table: draws=%u heap_free=0x%08X\n",
             g_d3d9_frame_draw_count, tmnf_win32_heap_available());
    uint32_t n = g_d3d9_frame_draw_count;
    if (n > 80u) n = 80u;
    uint32_t probe_shader_quads = 0u;
    for (uint32_t i = 0u; i < n; i++) {
        D3D9FrameDraw *fd = &g_d3d9_frame_draws[i];
        if (fd->is_clear) {
            log_line("  #%u CLEAR flags=0x%X color=0x%08X z=%.3f\n",
                     i, fd->clear_flags, fd->clear_color, fd->clear_z);
            continue;
        }
        char line[480];
        int m = snprintf(line, sizeof(line),
                         "  #%u %s vs=0x%08X ps=0x%08X v=%u bl=0x%X z=%u/%u/%u cm=0x%X p=%u",
                         i, fd->use_shader ? "S" : "F", fd->vs_obj, fd->ps_obj,
                         fd->use_shader ? fd->shader_vertex_count : fd->vertex_count,
                         fd->blend_state, fd->depth_test, fd->depth_write, fd->depth_func,
                         fd->color_write_mask, fd->fixed_pixel.alpha_test);
        for (uint32_t k = 0u; k < 3u && m > 0 && (size_t)m < sizeof(line) - 100u; k++) {
            D3D9Texture *t = d3d9_tex_from_obj(fd->stage_tex_obj[k]);
            const char *nm = t && t->name[0] ? t->name : "-";
            if (k < fd->fixed_pixel.stage_count) {
                const TmnfMetalFixedStage *st = &fd->fixed_pixel.stages[k];
                m += snprintf(line + m, sizeof(line) - (size_t)m,
                              " s%u=0x%08X\"%.16s\"%ux%u/%u op%u/%u",
                              k, fd->stage_tex_obj[k], nm, t ? t->width : 0u,
                              t ? t->height : 0u, t ? t->format : 0u,
                              st->color_op, st->alpha_op);
            } else {
                m += snprintf(line + m, sizeof(line) - (size_t)m,
                              " s%u=0x%08X\"%.16s\"%ux%u/%u off",
                              k, fd->stage_tex_obj[k], nm, t ? t->width : 0u,
                              t ? t->height : 0u, t ? t->format : 0u);
            }
        }
        if (fd->use_shader && m > 0 && (size_t)m < sizeof(line) - 60u) {
            D3D9Texture *vt = d3d9_tex_from_obj(fd->vs_tex_obj[0]);
            snprintf(line + m, sizeof(line) - (size_t)m,
                     " vt=0x%08X\"%.16s\"%ux%u/%u",
                     fd->vs_tex_obj[0], vt && vt->name[0] ? vt->name : "-",
                     vt ? vt->width : 0u, vt ? vt->height : 0u, vt ? vt->format : 0u);
        }
        log_line("%s\n", line);
        /* 0.16.16: for small shader quads (background/sprite/UI draws) log the
         * first vertex inputs and the first 8 vertex shader constants so the
         * texture coordinate math can be checked against the shader source. */
        if (fd->use_shader && fd->shader_vertex_count <= 6u && fd->shader_input_count <= 4u &&
            fd->shader_has_vs_consts && probe_shader_quads < 4u) {
            probe_shader_quads++;
            char pline[460];
            int pn = snprintf(pline, sizeof(pline), "    probe #%u inputs=%u", i, fd->shader_input_count);
            if (fd->shader_first_float + fd->shader_input_count * 4u <= g_d3d9_frame_shader_float_count) {
                for (uint32_t k = 0u; k < fd->shader_input_count && pn > 0 && (size_t)pn < sizeof(pline) - 90u; k++) {
                    const float *v = &g_d3d9_frame_shader_verts[fd->shader_first_float + k * 4u];
                    pn += snprintf(pline + pn, sizeof(pline) - (size_t)pn, " v%u=(%.3g,%.3g,%.3g,%.3g)",
                                   fd->shader_input_regs[k], v[0], v[1], v[2], v[3]);
                }
            }
            for (uint32_t k = 0u; k < 8u && pn > 0 && (size_t)pn < sizeof(pline) - 70u; k++) {
                if (k >= fd->shader_vs_const_count) break;
                if (fd->shader_vs_const_offset + k * 4u + 4u > g_d3d9_frame_const_float_count) break;
                const float *c = &g_d3d9_frame_consts[fd->shader_vs_const_offset + k * 4u];
                pn += snprintf(pline + pn, sizeof(pline) - (size_t)pn, " c%u=(%.3g,%.3g,%.3g,%.3g)",
                               k, c[0], c[1], c[2], c[3]);
            }
            log_line("%s\n", pline);
        }
    }
}

/* 0.16.18: fingerprint of a texture's decoded RGBA so the steady-frame table
 * shows whether the texels a draw samples are the expected image. */
static void d3d9_tex_fingerprint(uint32_t tex_obj, uint32_t *pix0, uint32_t *sum, int *ov) {
    if (pix0) *pix0 = 0u;
    if (sum) *sum = 0u;
    if (ov) *ov = 0;
    D3D9Texture *t = d3d9_tex_from_obj(tex_obj);
    if (!t) return;
    if (ov) *ov = t->rgba_override ? 1 : 0;
    uint8_t *rgba = texture_ensure_rgba(t);
    if (!rgba || t->width == 0u || t->height == 0u) return;
    if (pix0) memcpy(pix0, rgba, 4u);
    uint32_t s = 2166136261u;
    size_t n = (size_t)t->width * (size_t)t->height * 4u;
    for (size_t i = 0u; i + 3u < n; i += 49u) {
        s = (s ^ rgba[i]) * 16777619u;
        s = (s ^ rgba[i + 1u]) * 16777619u;
        s = (s ^ rgba[i + 2u]) * 16777619u;
    }
    if (sum) *sum = s;
}

/* 0.16.18: one draw table from a steady menu frame (after the UI textures are
 * loaded) with each stage texture's decoded pixel fingerprint, texture
 * coordinate index and the first vertex shader's constants and inputs. */
static void d3d9_log_steady_frame_table(void) {
    if (g_d3d9_steady_table_logged) return;
    if (g_d3d9_present_count < 20 || g_d3d9_frame_draw_count < 45u) return;
    g_d3d9_steady_table_logged = 1;
    log_line("D3D9 steady frame table: present=%d draws=%u heap_free=0x%08X sb_capture=%u sb_apply=%u "
             "sb_created=%u sb_recorded=%u gettex=%u gettss=%u\n",
             g_d3d9_present_count, g_d3d9_frame_draw_count, tmnf_win32_heap_available(),
             g_d3d9_sb_capture_count, g_d3d9_sb_apply_count,
             g_d3d9_sb_created_count, g_d3d9_sb_recorded_count,
             g_d3d9_gettex_calls, g_d3d9_gettss_calls);
    uint32_t n = g_d3d9_frame_draw_count;
    if (n > 32u) n = 32u;
    for (uint32_t i = 0u; i < n; i++) {
        D3D9FrameDraw *fd = &g_d3d9_frame_draws[i];
        if (fd->is_clear) {
            log_line("  #%u CLEAR flags=0x%X color=0x%08X\n", i, fd->clear_flags, fd->clear_color);
            continue;
        }
        char line[560];
        int m = snprintf(line, sizeof(line),
                         "  #%u %s vs=0x%08X ps=0x%08X v=%u bl=0x%X z=%u/%u/%u stages=%u",
                         i, fd->use_shader ? "S" : "F", fd->vs_obj, fd->ps_obj,
                         fd->use_shader ? fd->shader_vertex_count : fd->vertex_count,
                         fd->blend_state, fd->depth_test, fd->depth_write, fd->depth_func,
                         fd->fixed_pixel.stage_count);
        for (uint32_t k = 0u; k < 3u && m > 0 && (size_t)m < sizeof(line) - 160u; k++) {
            D3D9Texture *t = d3d9_tex_from_obj(fd->stage_tex_obj[k]);
            uint32_t pix0 = 0u, sum = 0u;
            int ov = 0;
            d3d9_tex_fingerprint(fd->stage_tex_obj[k], &pix0, &sum, &ov);
            if (k < fd->fixed_pixel.stage_count) {
                const TmnfMetalFixedStage *st = &fd->fixed_pixel.stages[k];
                m += snprintf(line + m, sizeof(line) - (size_t)m,
                              " s%u=0x%08X\"%.14s\"%ux%u/%u ov=%d pix=%08X sum=%08X op%u/%u tci=%u",
                              k, fd->stage_tex_obj[k], t && t->name[0] ? t->name : "-",
                              t ? t->width : 0u, t ? t->height : 0u, t ? t->format : 0u,
                              ov, pix0, sum, st->color_op, st->alpha_op, st->tci);
            } else {
                m += snprintf(line + m, sizeof(line) - (size_t)m,
                              " s%u=0x%08X\"%.14s\"%ux%u/%u ov=%d pix=%08X sum=%08X off",
                              k, fd->stage_tex_obj[k], t && t->name[0] ? t->name : "-",
                              t ? t->width : 0u, t ? t->height : 0u, t ? t->format : 0u,
                              ov, pix0, sum);
            }
        }
        log_line("%s\n", line);
        if (fd->use_shader && fd->shader_has_vs_consts && i < 8u &&
            fd->shader_input_count > 0u) {
            char cline[460];
            int cn = snprintf(cline, sizeof(cline), "    shader #%u c:", i);
            for (uint32_t k = 0u; k < 10u && cn > 0 && (size_t)cn < sizeof(cline) - 70u; k++) {
                if (k >= fd->shader_vs_const_count) break;
                if (fd->shader_vs_const_offset + k * 4u + 4u > g_d3d9_frame_const_float_count) break;
                const float *c = &g_d3d9_frame_consts[fd->shader_vs_const_offset + k * 4u];
                cn += snprintf(cline + cn, sizeof(cline) - (size_t)cn,
                               " c%u=(%.3g,%.3g,%.3g,%.3g)", k, c[0], c[1], c[2], c[3]);
            }
            if (fd->shader_first_float + fd->shader_input_count * 4u <= g_d3d9_frame_shader_float_count) {
                const float *v = &g_d3d9_frame_shader_verts[fd->shader_first_float];
                for (uint32_t k = 0u; k < fd->shader_input_count && cn > 0 &&
                     (size_t)cn < sizeof(cline) - 60u; k++) {
                    const float *kv = v + k * 4u;
                    cn += snprintf(cline + cn, sizeof(cline) - (size_t)cn,
                                   " v%u=(%.2g,%.2g,%.2g,%.2g)",
                                   fd->shader_input_regs[k], kv[0], kv[1], kv[2], kv[3]);
                }
            }
            log_line("%s\n", cline);
        }
    }
}

/* 0.16.21: steady-frame diagnostics for the menu background problem. Logs the
 * full render state, texture stage state, transform and bounds of draws 0..18
 * on one steady frame (presented as #25), plus a grid of rendered pixels and
 * the raw vertex positions/clip positions of the small fixed-function draws. */
static void d3d9_log_steady_detail(void) {
    if (g_d3d9_present_count != 25) return;
    uint32_t n = g_d3d9_frame_draw_count;
    if (n < 30u) return;
    if (n > 20u) n = 20u;
    log_line("D3D9 steady detail: draws=%u clear_color=0x%08X\n", g_d3d9_frame_draw_count, g_d3d9_dev.clear_color);
    for (uint32_t i = 0u; i < n; i++) {
        D3D9FrameDraw *fd = &g_d3d9_frame_draws[i];
        if (fd->is_clear) {
            log_line("  #%u CLEAR flags=0x%X color=0x%08X z=%.3f\n",
                     i, fd->clear_flags, fd->clear_color, fd->clear_z);
            continue;
        }
        uint32_t bl = fd->blend_state;
        log_line("  #%u %s v=%u bl=0x%X[e=%u s=%u d=%u sa=%u da=%u op=%u/%u] z=%u/%u/%u cm=0x%X cull=%u at=%u/af=%u/ref=%.2f "
                 "vp=(%.0f,%.0f,%.0f,%.0f) scissor=%u/%.0f,%.0f,%.0f,%.0f\n",
                 i, fd->use_shader ? "S" : "F",
                 fd->use_shader ? fd->shader_vertex_count : fd->vertex_count,
                 bl, bl & 1u, (bl >> 1) & 0xFu, (bl >> 5) & 0xFu,
                 (bl >> 9) & 0xFu, (bl >> 13) & 0xFu,
                 fd->blend_op_rgb, fd->blend_op_alpha,
                 fd->depth_test, fd->depth_write, fd->depth_func, fd->color_write_mask,
                 fd->cull_mode, fd->fixed_pixel.alpha_test, fd->fixed_pixel.alpha_func,
                 fd->fixed_pixel.alpha_ref,
                 fd->viewport[0], fd->viewport[1], fd->viewport[2], fd->viewport[3],
                 fd->scissor_enable, fd->scissor[0], fd->scissor[1], fd->scissor[2], fd->scissor[3]);
        if (fd->has_bounds) {
            log_line("    bounds screen=(%.1f..%.1f, %.1f..%.1f) uv0=(%.3f..%.3f, %.3f..%.3f)\n",
                     fd->pos_min[0], fd->pos_max[0], fd->pos_min[1], fd->pos_max[1],
                     fd->uv_min[0], fd->uv_max[0], fd->uv_min[1], fd->uv_max[1]);
        } else {
            log_line("    bounds none (shader draw)\n");
        }
        for (uint32_t k = 0u; k < 3u; k++) {
            D3D9Texture *t = d3d9_tex_from_obj(fd->stage_tex_obj[k]);
            const TmnfMetalFixedStage *st = &fd->fixed_pixel.stages[k];
            if (k >= fd->fixed_pixel.stage_count && fd->stage_tex_obj[k] == 0u) continue;
            log_line("    s%u=0x%08X \"%s\" %ux%u/%u cop=%u ca1=0x%X ca2=0x%X aop=%u aa1=0x%X aa2=0x%X tci=%u proj=%u\n",
                     k, fd->stage_tex_obj[k], t && t->name[0] ? t->name : "-",
                     t ? t->width : 0u, t ? t->height : 0u, t ? t->format : 0u,
                     st->color_op, st->color_arg1, st->color_arg2,
                     st->alpha_op, st->alpha_arg1, st->alpha_arg2,
                     st->tci, st->projected);
        }
    }
}

/* 0.16.21: one draw's full state, transform and raw vertices, logged for
 * draws 0..14 of the frame that is about to be presented as #25. */
static void d3d9_log_detail_draw_state(const D3D9DeviceState *d, const D3D9DrawCtx *ctx,
                                       uint32_t prim_type, uint32_t prim_count,
                                       uint32_t start_vertex, int use_indices) {
    uint32_t idx = g_d3d9_frame_draw_count;
    uint32_t bl = ctx->blend_state;
    log_line("D3D9 detail draw #%u: prim=%u count=%u start=%u idx=%d vs=0x%08X ps=0x%08X stages=%u "
             "bl=0x%X[e=%u s=%u d=%u sa=%u da=%u op=%u/%u] z=%u/%u/%u cm=0x%X cull=%u fvf=0x%X vdecl=0x%08X\n",
             idx, prim_type, prim_count, start_vertex, use_indices, ctx->vs_obj, ctx->ps_obj,
             ctx->fixed_pixel.stage_count, bl, bl & 1u, (bl >> 1) & 0xFu, (bl >> 5) & 0xFu,
             (bl >> 9) & 0xFu, (bl >> 13) & 0xFu, ctx->blend_op_rgb, ctx->blend_op_alpha,
             ctx->depth_test, ctx->depth_write, ctx->depth_func, ctx->color_write_mask,
             ctx->cull_mode, d->fvf, d->vdecl_obj);
    log_line("    tci0 raw=0x%X ttf0 raw=0x%X tci1 raw=0x%X ttf1 raw=0x%X stage0tex=0x%08X\n",
             ctx->stage_tci_raw[0], ctx->stage_ttf_raw[0], ctx->stage_tci_raw[1], ctx->stage_ttf_raw[1],
             ctx->stage_tex_obj[0]);
    log_line("    wvp=[%.4g %.4g %.4g %.4g | %.4g %.4g %.4g %.4g | %.4g %.4g %.4g %.4g | %.4g %.4g %.4g %.4g]\n",
             ctx->wvp[0], ctx->wvp[1], ctx->wvp[2], ctx->wvp[3],
             ctx->wvp[4], ctx->wvp[5], ctx->wvp[6], ctx->wvp[7],
             ctx->wvp[8], ctx->wvp[9], ctx->wvp[10], ctx->wvp[11],
             ctx->wvp[12], ctx->wvp[13], ctx->wvp[14], ctx->wvp[15]);
    log_line("    world=[%.4g %.4g %.4g %.4g | %.4g %.4g %.4g %.4g | %.4g %.4g %.4g %.4g | %.4g %.4g %.4g %.4g]\n",
             d->world[0], d->world[1], d->world[2], d->world[3],
             d->world[4], d->world[5], d->world[6], d->world[7],
             d->world[8], d->world[9], d->world[10], d->world[11],
             d->world[12], d->world[13], d->world[14], d->world[15]);
    log_line("    view=[%.4g %.4g %.4g %.4g | %.4g %.4g %.4g %.4g | %.4g %.4g %.4g %.4g | %.4g %.4g %.4g %.4g]\n",
             d->view[0], d->view[1], d->view[2], d->view[3],
             d->view[4], d->view[5], d->view[6], d->view[7],
             d->view[8], d->view[9], d->view[10], d->view[11],
             d->view[12], d->view[13], d->view[14], d->view[15]);
    log_line("    proj=[%.4g %.4g %.4g %.4g | %.4g %.4g %.4g %.4g | %.4g %.4g %.4g %.4g | %.4g %.4g %.4g %.4g]\n",
             d->proj[0], d->proj[1], d->proj[2], d->proj[3],
             d->proj[4], d->proj[5], d->proj[6], d->proj[7],
             d->proj[8], d->proj[9], d->proj[10], d->proj[11],
             d->proj[12], d->proj[13], d->proj[14], d->proj[15]);
    /* 0.16.22: the texture names and the vertex-sampler binding of this draw,
     * so the log shows whether the background image ever reaches the draw. */
    {
        D3D9Texture *t0 = d3d9_tex_from_obj(ctx->stage_tex_obj[0]);
        D3D9Texture *t1 = d3d9_tex_from_obj(ctx->stage_tex_obj[1]);
        D3D9Texture *vt0 = d3d9_tex_from_obj(ctx->vs_tex_obj[0]);
        D3D9Texture *vt1 = d3d9_tex_from_obj(ctx->vs_tex_obj[1]);
        log_line("    textures: s0=0x%08X \"%s\" %ux%u/%u s1=0x%08X \"%s\" %ux%u/%u "
                 "vs0=0x%08X \"%s\" %ux%u/%u vs1=0x%08X \"%s\" %ux%u/%u vsmask=0x%X psmask=0x%X\n",
                 ctx->stage_tex_obj[0], t0 && t0->name[0] ? t0->name : "-",
                 t0 ? t0->width : 0u, t0 ? t0->height : 0u, t0 ? t0->format : 0u,
                 ctx->stage_tex_obj[1], t1 && t1->name[0] ? t1->name : "-",
                 t1 ? t1->width : 0u, t1 ? t1->height : 0u, t1 ? t1->format : 0u,
                 ctx->vs_tex_obj[0], vt0 && vt0->name[0] ? vt0->name : "-",
                 vt0 ? vt0->width : 0u, vt0 ? vt0->height : 0u, vt0 ? vt0->format : 0u,
                 ctx->vs_tex_obj[1], vt1 && vt1->name[0] ? vt1->name : "-",
                 vt1 ? vt1->width : 0u, vt1 ? vt1->height : 0u, vt1 ? vt1->format : 0u,
                 ctx->vs_sampler_mask, ctx->ps_sampler_mask);
    }
}

static void d3d9_log_detail_vertex(const D3D9DrawCtx *ctx, uint32_t vi, const TmnfMetalVertex *tv) {
    float rp[4] = {0,0,0,1}, ruv[4] = {0,0,0,1}, rc[4] = {1,1,1,1};
    if (ctx->lay.pos.valid) (void)d3d9_fetch_attr(ctx, &ctx->lay.pos, vi, rp);
    if (ctx->lay.tex[0].valid) (void)d3d9_fetch_attr(ctx, &ctx->lay.tex[0], vi, ruv);
    if (ctx->lay.color.valid) (void)d3d9_fetch_attr(ctx, &ctx->lay.color, vi, rc);
    log_line("    v%u raw=(%.4g,%.4g,%.4g) uv=(%.4g,%.4g) col=(%.3g,%.3g,%.3g,%.3g) clip=(%.4g,%.4g,%.4g,%.4g)\n",
             vi, rp[0], rp[1], rp[2], ruv[0], ruv[1],
             rc[0], rc[1], rc[2], rc[3],
             tv->pos[0], tv->pos[1], tv->pos[2], tv->pos[3]);
}

static void d3d9_log_capture_grid(const uint8_t *rgba, uint32_t w, uint32_t h) {
    if (!rgba || w < 8u || h < 8u) return;
    static const float kFx[4] = { 0.05f, 0.35f, 0.65f, 0.95f };
    static const float kFy[3] = { 0.05f, 0.50f, 0.95f };
    for (int r = 0; r < 3; r++) {
        char line[400];
        int m = snprintf(line, sizeof(line), "D3D9 steady framebuffer y=%.2f:", kFy[r]);
        for (int c = 0; c < 4; c++) {
            uint32_t x = (uint32_t)(kFx[c] * (float)(w - 1u));
            uint32_t y = (uint32_t)(kFy[r] * (float)(h - 1u));
            const uint8_t *p = rgba + ((size_t)y * (size_t)w + (size_t)x) * 4u;
            if (m > 0 && (size_t)m < sizeof(line) - 16u) {
                m += snprintf(line + m, sizeof(line) - (size_t)m, " %02X%02X%02X%02X",
                              p[0], p[1], p[2], p[3]);
            }
        }
        log_line("%s\n", line);
    }
}

/* 0.16.22: once at the steady frame, list every live texture in the pool with
 * the device stage (if any) that currently references it, so the log shows
 * whether the menu background texture exists and where it is bound. */
static void d3d9_log_texture_pool(void) {
    if (g_d3d9_texture_pool_logged || g_d3d9_present_count != 25) return;
    g_d3d9_texture_pool_logged = 1;
    int live = 0;
    for (int i = 0; i < D3D9_MAX_TEX; i++) if (g_d3d9_tex[i].used) live++;
    log_line("D3D9 texture pool: present=%d live=%d created=%u stage0=0x%08X vs0=0x%08X heap_free=0x%08X\n",
             g_d3d9_present_count, live, g_d3d9_textures_created,
             g_d3d9_dev.textures[0], g_d3d9_dev.vs_textures[0], tmnf_win32_heap_available());
    for (int i = 0; i < D3D9_MAX_TEX; i++) {
        D3D9Texture *t = &g_d3d9_tex[i];
        if (!t->used) continue;
        int bound_at = -1;
        for (int s = 0; s < 16; s++) if (g_d3d9_dev.textures[s] == t->obj) { bound_at = s; break; }
        if (bound_at < 0) {
            for (int s = 0; s < 5; s++) if (g_d3d9_dev.vs_textures[s] == t->obj) { bound_at = 256 + s; break; }
        }
        log_line("  tex 0x%08X \"%s\" %ux%u fmt=%u levels=%u refs=%d retired=%d bound=%d ov=%d\n",
                 t->obj, t->name[0] ? t->name : "-", t->width, t->height, t->format,
                 t->levels, t->refs, t->retired, bound_at, t->rgba_override ? 1 : 0);
    }
}

/* 0.16.22: the stage-0..2 and vertex-sampler textures the device holds at the
 * start of present 24/25/26 (end of the previous frame's UI pass / 3D pass). */
static void d3d9_log_stage_bindings(const char *when) {
    int p = g_d3d9_present_count;
    if (!(p == 24 || p == 25 || p == 26)) return;
    if (g_d3d9_tex_diag_logs > 1400) return;
    g_d3d9_tex_diag_logs++;
    char line[520];
    int n = snprintf(line, sizeof(line), "D3D9 stages %s p=%d d=%u:", when, p, g_d3d9_frame_draw_count);
    for (uint32_t s = 0u; s < 3u && n > 0 && (size_t)n < sizeof(line) - 150u; s++) {
        D3D9Texture *t = d3d9_tex_from_obj(g_d3d9_dev.textures[s]);
        n += snprintf(line + n, sizeof(line) - (size_t)n, " s%u=0x%08X\"%.12s\"%ux%u",
                      s, g_d3d9_dev.textures[s], t && t->name[0] ? t->name : "-",
                      t ? t->width : 0u, t ? t->height : 0u);
    }
    for (uint32_t s = 0u; s < 3u && n > 0 && (size_t)n < sizeof(line) - 60u; s++) {
        D3D9Texture *t = d3d9_tex_from_obj(g_d3d9_dev.vs_textures[1u + s]);
        n += snprintf(line + n, sizeof(line) - (size_t)n, " v%u=0x%08X\"%.12s\"%ux%u",
                      257u + s, g_d3d9_dev.vs_textures[1u + s], t && t->name[0] ? t->name : "-",
                      t ? t->width : 0u, t ? t->height : 0u);
    }
    log_line("%s\n", line);
}

typedef struct {
    int indexed;
    uint32_t ib_obj;
    uint32_t ib_data_ptr;
    uint32_t ib_length;
    uint32_t index_format;
    uint32_t start_index;
    uint32_t up_index_base;
    int32_t base_vertex;
    uint32_t ib_revision;
} D3D9IndexSource;

static int d3d9_fetch_index(const D3D9IndexSource *is, uint32_t i, uint32_t *out_vertex_index) {
    uint32_t raw = 0u;
    uint32_t stride = (is->index_format == 102u) ? 4u : 2u;
    uint64_t pos = (uint64_t)is->start_index + (uint64_t)i;
    if (is->up_index_base) {
        uint64_t a64 = (uint64_t)is->up_index_base + pos * stride;
        if (a64 > 0xFFFFFFFFULL) return 0;
        uint32_t a = (uint32_t)a64;
        if (!guest_ok(a, stride)) return 0;
        raw = (stride == 4u) ? gr32(a) : (uint32_t)rd16g(a);
    } else if (is->ib_obj) {
        uint64_t a64 = (uint64_t)is->ib_data_ptr + pos * stride;
        if (a64 + stride > (uint64_t)is->ib_data_ptr + is->ib_length) return 0;
        uint32_t a = (uint32_t)a64;
        if (!guest_ok(a, stride)) return 0;
        raw = (stride == 4u) ? gr32(a) : (uint32_t)rd16g(a);
    } else {
        return 0;
    }
    int64_t vi = (int64_t)raw + (int64_t)is->base_vertex;
    if (vi < 0 || vi > 0x7FFFFFFFLL) return 0;
    *out_vertex_index = (uint32_t)vi;
    return 1;
}

static inline int d3d9_fast_fetch_index(int fast_ok, const uint8_t *ptr, uint32_t stride,
                                        uint32_t avail, int32_t base_vertex,
                                        const D3D9IndexSource *is, uint32_t i,
                                        uint32_t *out_vertex_index) {
    if (!fast_ok) return d3d9_fetch_index(is, i, out_vertex_index);
    if (i >= avail) return 0;
    const uint8_t *p = ptr + (size_t)i * stride;
    uint32_t raw;
    if (stride == 4u) {
        raw = (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
    } else {
        raw = (uint32_t)p[0] | ((uint32_t)p[1] << 8);
    }
    int64_t vi = (int64_t)raw + (int64_t)base_vertex;
    if (vi < 0 || vi > 0x7FFFFFFFLL) return 0;
    *out_vertex_index = (uint32_t)vi;
    return 1;
}

static void d3d9_log_draw_index(const D3D9DrawCtx *ctx, uint32_t idx, uint32_t verts) {
    if (!ctx || idx >= 64u || g_d3d9_draw_index_logged[idx]) return;
    g_d3d9_draw_index_logged[idx] = 1u;
    char line[480];
    int n = snprintf(line, sizeof(line),
                     "D3D9 draw #%u: vs=0x%08X ps=0x%08X verts=%u stages=%u blend=0x%X",
                     idx, ctx->vs_obj, ctx->ps_obj, verts,
                     ctx->fixed_pixel.stage_count, ctx->blend_state);
    for (uint32_t k = 0u; k < 3u && n > 0 && (size_t)n < sizeof(line) - 110u; k++) {
        D3D9Texture *t = d3d9_tex_from_obj(ctx->stage_tex_obj[k]);
        const char *nm = t && t->name[0] ? t->name : "-";
        uint32_t w = t ? t->width : 0u, h = t ? t->height : 0u, fmt = t ? t->format : 0u;
        if (k < ctx->fixed_pixel.stage_count) {
            const TmnfMetalFixedStage *st = &ctx->fixed_pixel.stages[k];
            n += snprintf(line + n, sizeof(line) - (size_t)n,
                          " s%u=0x%08X \"%s\" %ux%u fmt=%u tss=(cop=%u ca1=0x%X ca2=0x%X aop=%u)",
                          k, ctx->stage_tex_obj[k], nm, w, h, fmt,
                          st->color_op, st->color_arg1, st->color_arg2, st->alpha_op);
        } else {
            n += snprintf(line + n, sizeof(line) - (size_t)n,
                          " s%u=0x%08X \"%s\" %ux%u fmt=%u tss=off",
                          k, ctx->stage_tex_obj[k], nm, w, h, fmt);
        }
    }
    log_line("%s\n", line);
    if (ctx->has_bounds) {
        log_line("D3D9 draw #%u bounds: screen=(%.1f..%.1f, %.1f..%.1f) uv0=(%.3f..%.3f, %.3f..%.3f)\n",
                 idx, ctx->pos_min[0], ctx->pos_max[0], ctx->pos_min[1], ctx->pos_max[1],
                 ctx->uv_min[0], ctx->uv_max[0], ctx->uv_min[1], ctx->uv_max[1]);
    }
    {
        const D3D9VertexLayout *L = &ctx->lay;
        log_line("D3D9 draw #%u layout: pos=%d/%d/%d nrm=%d/%d/%d col=%d/%d/%d t0=%d/%d/%d t1=%d/%d/%d "
                 "tci=(0x%X,0x%X,0x%X) ttf=(0x%X,0x%X,0x%X)\n",
                 idx, L->pos.valid, L->pos.stream, L->pos.type,
                 L->normal.valid, L->normal.stream, L->normal.type,
                 L->color.valid, L->color.stream, L->color.type,
                 L->tex[0].valid, L->tex[0].stream, L->tex[0].type,
                 L->tex[1].valid, L->tex[1].stream, L->tex[1].type,
                 ctx->stage_tci_raw[0], ctx->stage_tci_raw[1], ctx->stage_tci_raw[2],
                 ctx->stage_ttf_raw[0], ctx->stage_ttf_raw[1], ctx->stage_ttf_raw[2]);
    }
}

/* 0.16.59: persistent converted-vertex cache for shader draws. Static race
 * geometry is decoded once per (buffers, revisions, stream bindings, shader
 * input layout, primitive range) and reused every frame, skipping per-vertex
 * attribute decode and the copy into the per-frame float buffer. Entries used
 * by the current frame are pinned until after Present frees the trash list. */
#define D3D9_VCACHE_SLOTS 4096u
#define D3D9_VCACHE_MAX_STREAMS 4u
#define D3D9_VCACHE_MAX_BYTES (96u * 1024u * 1024u)
typedef struct {
    uint32_t stream;
    uint32_t obj;
    uint32_t revision;
    uint32_t offset;
    uint32_t stride;
} D3D9VCacheStream;
typedef struct {
    int used;
    uint64_t hash;
    uint32_t prim_type;
    uint32_t prim_count;
    uint32_t start_vertex;
    uint32_t indexed;
    uint32_t ib_obj;
    uint32_t ib_revision;
    uint32_t ib_start;
    uint32_t ib_basev;
    uint32_t ib_format;
    uint32_t input_count;
    uint64_t input_sig;
    uint32_t stream_count;
    D3D9VCacheStream streams[D3D9_VCACHE_MAX_STREAMS];
    uint32_t out_vertex_count;
    float *data;
    uint32_t data_floats;
    uint32_t last_frame;
    uint32_t last_use;
} D3D9VCacheEntry;
static D3D9VCacheEntry g_d3d9_vcache[D3D9_VCACHE_SLOTS];
static float *g_d3d9_vcache_trash[1024];
static uint32_t g_d3d9_vcache_trash_count = 0u;
static uint32_t g_d3d9_vcache_clock = 0u;
static uint64_t g_d3d9_vcache_bytes = 0u;

static uint64_t vcache_hash(const D3D9VCacheEntry *e) {
    uint64_t h = 1469598103934665603ULL;
    #define VH(v) do { h ^= (uint64_t)(uint32_t)(v); h *= 1099511628211ULL; } while (0)
    VH(e->prim_type); VH(e->prim_count); VH(e->start_vertex);
    VH(e->indexed); VH(e->ib_obj); VH(e->ib_revision); VH(e->ib_start);
    VH(e->ib_basev); VH(e->ib_format); VH(e->input_count);
    VH((uint32_t)e->input_sig); VH((uint32_t)(e->input_sig >> 32));
    VH(e->stream_count);
    for (uint32_t i = 0u; i < e->stream_count && i < D3D9_VCACHE_MAX_STREAMS; i++) {
        VH(e->streams[i].stream); VH(e->streams[i].obj); VH(e->streams[i].revision);
        VH(e->streams[i].offset); VH(e->streams[i].stride);
    }
    #undef VH
    return h;
}
static int vcache_key_eq(const D3D9VCacheEntry *a, const D3D9VCacheEntry *b) {
    if (a->prim_type != b->prim_type || a->prim_count != b->prim_count ||
        a->start_vertex != b->start_vertex || a->indexed != b->indexed ||
        a->ib_obj != b->ib_obj || a->ib_revision != b->ib_revision ||
        a->ib_start != b->ib_start || a->ib_basev != b->ib_basev ||
        a->ib_format != b->ib_format || a->input_count != b->input_count ||
        a->input_sig != b->input_sig || a->stream_count != b->stream_count) return 0;
    for (uint32_t i = 0u; i < a->stream_count; i++) {
        if (a->streams[i].stream != b->streams[i].stream ||
            a->streams[i].obj != b->streams[i].obj ||
            a->streams[i].revision != b->streams[i].revision ||
            a->streams[i].offset != b->streams[i].offset ||
            a->streams[i].stride != b->streams[i].stride) return 0;
    }
    return 1;
}
static void vcache_free_trash(void) {
    for (uint32_t i = 0u; i < g_d3d9_vcache_trash_count; i++) free(g_d3d9_vcache_trash[i]);
    g_d3d9_vcache_trash_count = 0u;
}
static void vcache_clear_all(void) {
    for (uint32_t i = 0u; i < D3D9_VCACHE_SLOTS; i++) {
        if (g_d3d9_vcache[i].data) free(g_d3d9_vcache[i].data);
        memset(&g_d3d9_vcache[i], 0, sizeof(g_d3d9_vcache[i]));
    }
    vcache_free_trash();
    g_d3d9_vcache_clock = 0u;
    g_d3d9_vcache_bytes = 0u;
}
static D3D9VCacheEntry *vcache_lookup(const D3D9VCacheEntry *key, uint64_t hash) {
    D3D9VCacheEntry *e = &g_d3d9_vcache[hash & (D3D9_VCACHE_SLOTS - 1u)];
    if (!e->used || e->hash != hash) return NULL;
    if (!vcache_key_eq(e, key)) return NULL;
    return e;
}
static D3D9VCacheEntry *vcache_insert(const D3D9VCacheEntry *key, uint64_t hash,
                                      float *data, uint32_t floats, uint32_t out_vertices) {
    D3D9VCacheEntry *e = &g_d3d9_vcache[hash & (D3D9_VCACHE_SLOTS - 1u)];
    if (e->used && e->data) {
        if (e->last_frame == g_d3d9_frame_serial) {
            if (g_d3d9_vcache_trash_count >= sizeof(g_d3d9_vcache_trash) / sizeof(g_d3d9_vcache_trash[0]))
                return NULL;
            g_d3d9_vcache_trash[g_d3d9_vcache_trash_count++] = e->data;
        } else {
            free(e->data);
        }
        if (g_d3d9_vcache_bytes >= (uint64_t)e->data_floats * 4u)
            g_d3d9_vcache_bytes -= (uint64_t)e->data_floats * 4u;
        else
            g_d3d9_vcache_bytes = 0u;
    }
    memset(e, 0, sizeof(*e));
    e->used = 1;
    e->hash = hash;
    e->prim_type = key->prim_type;
    e->prim_count = key->prim_count;
    e->start_vertex = key->start_vertex;
    e->indexed = key->indexed;
    e->ib_obj = key->ib_obj;
    e->ib_revision = key->ib_revision;
    e->ib_start = key->ib_start;
    e->ib_basev = key->ib_basev;
    e->ib_format = key->ib_format;
    e->input_count = key->input_count;
    e->input_sig = key->input_sig;
    e->stream_count = key->stream_count;
    for (uint32_t i = 0u; i < key->stream_count && i < D3D9_VCACHE_MAX_STREAMS; i++)
        e->streams[i] = key->streams[i];
    e->out_vertex_count = out_vertices;
    e->data = data;
    e->data_floats = floats;
    e->last_frame = g_d3d9_frame_serial;
    e->last_use = ++g_d3d9_vcache_clock;
    g_d3d9_vcache_bytes += (uint64_t)floats * 4u;
    if (g_d3d9_vcache_bytes > D3D9_VCACHE_MAX_BYTES) {
        for (uint32_t n = 1u; n < D3D9_VCACHE_SLOTS && g_d3d9_vcache_bytes > D3D9_VCACHE_MAX_BYTES; n++) {
            D3D9VCacheEntry *v = &g_d3d9_vcache[(hash + n) & (D3D9_VCACHE_SLOTS - 1u)];
            if (!v->used || !v->data || v == e || v->last_frame == g_d3d9_frame_serial) continue;
            g_d3d9_vcache_bytes -= (uint64_t)v->data_floats * 4u;
            free(v->data);
            memset(v, 0, sizeof(*v));
        }
    }
    return e;
}

static void d3d9_emit_primitive_impl(const D3D9DeviceState *d, uint32_t prim_type,
                                     uint32_t prim_count, uint32_t start_vertex,
                                     int use_indices, const D3D9IndexSource *is,
                                     int use_up_vertices, uint32_t up_base, uint32_t up_stride) {
    if (prim_count == 0u) return;
    if (prim_type != 1u && prim_type != 4u && prim_type != 5u && prim_type != 6u) {
        d3d9_missing("PrimitiveType", prim_type, NULL);
        return;
    }
    D3D9DrawCtx ctx;
    d3d9_prepare_draw(d, &ctx, use_up_vertices, up_base, up_stride);
    int detail = (g_d3d9_present_count == 24 && g_d3d9_frame_draw_count <= 14u) ? 1 : 0;
    if (detail) {
        d3d9_log_detail_draw_state(d, &ctx, prim_type, prim_count, start_vertex, use_indices);
    }
    uint32_t first = g_d3d9_frame_vert_count;
    uint32_t first_shader_float = g_d3d9_frame_shader_float_count;
    uint32_t emitted = 0u;
    /* 0.16.58: point lists. CDx9FlareOcc draws a single point inside an
     * occlusion query to test whether a light is hidden by geometry, so the
     * old triangle-only path dropped every lens-flare visibility probe.
     * Expand each point to a screen-aligned quad (both windings so backface
     * culling does not hide it) at the point's clip-space position. */
    if (prim_type == 1u) {
        uint32_t ps_bits = d->render_state[154];
        float point_size = 0.0f;
        memcpy(&point_size, &ps_bits, 4u);
        if (!(point_size > 0.0f)) point_size = 1.0f;
        if (point_size < 2.0f) point_size = 2.0f;
        if (point_size > 64.0f) point_size = 64.0f;
        float dw = (float)(d->width ? d->width : 1u);
        float dh = (float)(d->height ? d->height : 1u);
        if (ctx.use_shader && !ctx.fixed_vs) {
            uint32_t fv = ctx.shader_input_count * 4u;
            float tmpin[64];
            int pos_idx = -1;
            for (uint32_t i = 0u; i < ctx.shader_input_count; i++) {
                if (ctx.shader_inputs[i].is_position) { pos_idx = (int)i; break; }
            }
            for (uint32_t p = 0u; p < prim_count; p++) {
                uint32_t vi = 0u;
                if (use_indices) {
                    if (!d3d9_fetch_index(is, p, &vi)) break;
                } else {
                    vi = start_vertex + p;
                }
                if (fv > 64u || !d3d9_frame_reserve_shader_floats(3u * fv)) break;
                if (!d3d9_fetch_shader_vertex(&ctx, vi, tmpin)) break;
                float *dst = &g_d3d9_frame_shader_verts[g_d3d9_frame_shader_float_count];
                for (int k = 0; k < 3; k++)
                    memcpy(dst + (uint32_t)k * fv, tmpin, (size_t)fv * sizeof(float));
                if (pos_idx >= 0) {
                    /* Offset the position input so the three vertices form a
                     * small non-degenerate triangle (the vertex shader outputs
                     * clip space from it), keeping the occlusion probe valid. */
                    float *pp = dst + (uint32_t)pos_idx * 4u;
                    float wv = pp[3] != 0.0f ? pp[3] : 1.0f;
                    if (wv < 0.0f) wv = -wv;
                    float dx = 2.0f * point_size * wv / dw;
                    float dy = 2.0f * point_size * wv / dh;
                    for (int k = 0; k < 3; k++) {
                        float *p3 = pp + (uint32_t)k * fv;
                        if (k == 1) { p3[0] += dx; }
                        else if (k == 2) { p3[1] += dy; }
                    }
                }
                g_d3d9_frame_shader_float_count += 3u * fv;
                emitted += 3u;
            }
        } else {
            for (uint32_t p = 0u; p < prim_count; p++) {
                uint32_t vi = 0u;
                if (use_indices) {
                    if (!d3d9_fetch_index(is, p, &vi)) break;
                } else {
                    vi = start_vertex + p;
                }
                TmnfMetalVertex center;
                if (!d3d9_fetch_vertex(&ctx, d, vi, &center)) break;
                if (!d3d9_frame_reserve_vertices(12u)) break;
                TmnfMetalVertex *dst = &g_d3d9_frame_verts[g_d3d9_frame_vert_count];
                float w = center.pos[3];
                if (w == 0.0f) w = 1.0f;
                if (w < 0.0f) w = -w;
                float dx = point_size * w / dw;
                float dy = point_size * w / dh;
                TmnfMetalVertex corner[4];
                for (int k = 0; k < 4; k++) {
                    corner[k] = center;
                    corner[k].pos[0] = center.pos[0] + ((k & 1) ? dx : -dx);
                    corner[k].pos[1] = center.pos[1] + ((k & 2) ? dy : -dy);
                }
                static const int tri[12] = { 0, 1, 2, 2, 1, 3, 0, 2, 1, 2, 3, 1 };
                for (int k = 0; k < 12; k++) dst[k] = corner[tri[k]];
                g_d3d9_frame_vert_count += 12u;
                emitted += 12u;
            }
        }
        if (emitted > 0u) {
            uint32_t draw_idx = g_d3d9_frame_draw_count;
            d3d9_append_frame_draw(&ctx, d, first, emitted, first_shader_float);
            if (draw_idx < 64u && !g_d3d9_draw_index_logged[draw_idx]) {
                d3d9_log_draw_index(&ctx, draw_idx, emitted);
            }
            g_d3d9_draw_calls_total++;
            g_d3d9_vertices_total += emitted;
            if (ctx.use_shader) {
                g_d3d9_shader_draw_calls_total++;
                g_d3d9_shader_draw_vertices_total += emitted;
            }
        }
        return;
    }
    /* 0.16.44: a race frame converts ~120k triangles (360k vertices) every
     * frame. Indexed meshes and strips/fans reuse vertices several times, so a
     * small direct-mapped cache per draw keeps the decoded/transformed result
     * instead of re-reading and re-transforming the same vertex for every
     * triangle. Bounds are diagnostic-only and only computed while the first
     * draw logs or the steady-frame capture still reads them. */
    #define D3D9_VERTEX_CACHE 64u
    #define D3D9_SHADER_CACHE 32u
    TmnfMetalVertex vcache[D3D9_VERTEX_CACHE];
    uint32_t vcache_key[D3D9_VERTEX_CACHE];
    uint8_t vcache_valid[D3D9_VERTEX_CACHE];
    float scache[D3D9_SHADER_CACHE][16 * 4];
    uint32_t scache_key[D3D9_SHADER_CACHE];
    uint8_t scache_valid[D3D9_SHADER_CACHE];
    memset(vcache_valid, 0, sizeof(vcache_valid));
    memset(scache_valid, 0, sizeof(scache_valid));
    /* 0.16.45: non-indexed triangle lists use every vertex once, so the
     * cache only adds a second 112-byte copy per vertex. */
    int use_vcache = use_indices || prim_type != 4u;
    /* Resolve the index buffer to a host pointer once and bounds check the
     * whole range up front instead of calling guest_ok per index. */
    int fast_idx_ok = 0;
    const uint8_t *fast_idx_ptr = NULL;
    uint32_t fast_idx_stride = 2u, fast_idx_avail = 0u;
    int32_t fast_idx_basev = 0;
    if (use_indices && is) {
        uint32_t stride = (is->index_format == 102u) ? 4u : 2u;
        uint64_t start = (uint64_t)is->start_index * (uint64_t)stride;
        uint64_t a64 = ~0ULL, limit = 0u;
        if (is->up_index_base) {
            a64 = (uint64_t)is->up_index_base + start;
            limit = (uint64_t)g_tmnf_guest_size;
        } else if (is->ib_obj) {
            uint64_t base = is->ib_data_ptr;
            limit = base + (uint64_t)is->ib_length;
            if (start <= (uint64_t)is->ib_length) a64 = base + start;
        }
        if (limit > (uint64_t)g_tmnf_guest_size) limit = (uint64_t)g_tmnf_guest_size;
        if (a64 <= 0xFFFFFFFFULL && a64 < limit && g_tmnf_guest_base) {
            uint64_t avail = (limit - a64) / (uint64_t)stride;
            if (avail > 0xFFFFFFFFULL) avail = 0xFFFFFFFFULL;
            fast_idx_ptr = (const uint8_t *)g_tmnf_guest_base + a64;
            fast_idx_stride = stride;
            fast_idx_avail = (uint32_t)avail;
            fast_idx_basev = is->base_vertex;
            fast_idx_ok = 1;
        }
    }
    int want_bounds = (g_d3d9_present_count == 24 || g_d3d9_present_count == 25 ||
                       (g_d3d9_present_count >= 20 && !g_d3d9_steady_table_logged)) ||
                      (g_d3d9_frame_draw_count < 64u &&
                       !g_d3d9_draw_index_logged[g_d3d9_frame_draw_count]);
    /* 0.16.59: persistent converted-vertex cache lookup for shader draws. */
    int cache_ok = 0;
    D3D9VCacheEntry cache_key;
    uint64_t cache_hash = 0u;
    memset(&cache_key, 0, sizeof(cache_key));
    if (ctx.use_shader && !ctx.fixed_vs && !use_up_vertices && !want_bounds && !detail &&
        (prim_type == 4u || prim_type == 5u || prim_type == 6u) && prim_count >= 3u) {
        int ok = 1;
        cache_key.prim_type = prim_type;
        cache_key.prim_count = prim_count;
        cache_key.start_vertex = start_vertex;
        if (use_indices) {
            if (!is || !is->ib_obj || is->up_index_base) ok = 0;
            else {
                D3D9Buffer *ib = d3d9_ib_from_obj(is->ib_obj);
                if (!ib || !ib->used || ib->retired || ib->lock_count > 0) ok = 0;
                else {
                    cache_key.indexed = 1u;
                    cache_key.ib_obj = is->ib_obj;
                    cache_key.ib_revision = ib->revision;
                    cache_key.ib_start = is->start_index;
                    cache_key.ib_basev = (uint32_t)is->base_vertex;
                    cache_key.ib_format = is->index_format;
                }
            }
        }
        uint32_t ns = 0u;
        for (uint32_t i = 0u; i < ctx.shader_input_count && ok; i++) {
            const D3D9ShaderInput *in = &ctx.shader_inputs[i];
            if (!in->found) continue;
            uint32_t s = in->stream & 15u;
            uint32_t si = 0u;
            for (; si < ns; si++) if (cache_key.streams[si].stream == s) break;
            if (si == ns) {
                if (ns >= D3D9_VCACHE_MAX_STREAMS) { ok = 0; break; }
                D3D9Buffer *vb = d3d9_vb_from_obj(d->stream_vb[s]);
                int32_t stride = ctx.stream_stride[s];
                if (!vb || !vb->used || vb->retired || vb->lock_count > 0 ||
                    ctx.stream_base[s] == 0u || stride <= 0) { ok = 0; break; }
                cache_key.streams[ns].stream = s;
                cache_key.streams[ns].obj = d->stream_vb[s];
                cache_key.streams[ns].revision = vb->revision;
                cache_key.streams[ns].offset = d->stream_offset[s];
                cache_key.streams[ns].stride = (uint32_t)stride;
                ns = si + 1u;
            }
        }
        cache_key.stream_count = ns;
        cache_key.input_count = ctx.shader_input_count;
        uint64_t sig = 1469598103934665603ULL;
        for (uint32_t i = 0u; i < ctx.shader_input_count; i++) {
            const D3D9ShaderInput *in = &ctx.shader_inputs[i];
            uint32_t v = (in->reg & 0xFFFFu) | ((uint32_t)(in->found ? 1 : 0) << 16) |
                         ((uint32_t)(in->stream & 15u) << 17) |
                         ((uint32_t)(in->offset & 0xFFFFu) << 21) |
                         ((uint32_t)in->type << 37) |
                         ((uint32_t)(in->is_position ? 1 : 0) << 45);
            sig ^= (uint64_t)v + 0x9E3779B97F4A7C15ULL + (sig << 6) + (sig >> 2);
        }
        cache_key.input_sig = sig;
        if (ok && prim_type == 4u) {
            uint64_t em = (uint64_t)prim_count * 3u;
            if (em > 0xFFFFFFFFULL) ok = 0;
        } else if (ok) {
            if (prim_count <= 2u) ok = 0;
        }
        if (ok) {
            cache_hash = vcache_hash(&cache_key);
            D3D9VCacheEntry *hit = vcache_lookup(&cache_key, cache_hash);
            if (hit && hit->data && hit->out_vertex_count > 0u) {
                hit->last_frame = g_d3d9_frame_serial;
                hit->last_use = ++g_d3d9_vcache_clock;
                uint32_t emitted_hit = hit->out_vertex_count;
                uint32_t draw_idx = g_d3d9_frame_draw_count;
                d3d9_append_frame_draw(&ctx, d, first, emitted_hit, first_shader_float);
                if (draw_idx < g_d3d9_frame_draw_count)
                    g_d3d9_frame_draws[draw_idx].shader_vertices_direct = hit->data;
                if (draw_idx < 64u && !g_d3d9_draw_index_logged[draw_idx])
                    d3d9_log_draw_index(&ctx, draw_idx, emitted_hit);
                g_d3d9_draw_calls_total++;
                g_d3d9_vertices_total += emitted_hit;
                g_d3d9_shader_draw_calls_total++;
                g_d3d9_shader_draw_vertices_total += emitted_hit;
                return;
            }
            cache_ok = 1;
        }
    }
    for (uint32_t p = 0u; p < prim_count; p++) {
        uint32_t vi[3] = { 0u, 0u, 0u };
        int ok = 1;
        if (prim_type == 4u) {
            for (int k = 0; k < 3; k++) {
                uint32_t pos = p * 3u + (uint32_t)k;
                if (use_indices) {
                    if (!d3d9_fast_fetch_index(fast_idx_ok, fast_idx_ptr, fast_idx_stride,
                                               fast_idx_avail, fast_idx_basev, is, pos, &vi[k])) { ok = 0; break; }
                } else {
                    vi[k] = start_vertex + pos;
                }
            }
        } else if (prim_type == 5u) {
            for (int k = 0; k < 3; k++) {
                uint32_t pos = p + (uint32_t)k;
                if (use_indices) {
                    if (!d3d9_fast_fetch_index(fast_idx_ok, fast_idx_ptr, fast_idx_stride,
                                               fast_idx_avail, fast_idx_basev, is, pos, &vi[k])) { ok = 0; break; }
                } else {
                    vi[k] = start_vertex + pos;
                }
            }
        } else {
            if (use_indices) {
                if (!d3d9_fast_fetch_index(fast_idx_ok, fast_idx_ptr, fast_idx_stride,
                                           fast_idx_avail, fast_idx_basev, is, 0u, &vi[0]) ||
                    !d3d9_fast_fetch_index(fast_idx_ok, fast_idx_ptr, fast_idx_stride,
                                           fast_idx_avail, fast_idx_basev, is, p + 1u, &vi[1]) ||
                    !d3d9_fast_fetch_index(fast_idx_ok, fast_idx_ptr, fast_idx_stride,
                                           fast_idx_avail, fast_idx_basev, is, p + 2u, &vi[2])) ok = 0;
            } else {
                vi[0] = start_vertex;
                vi[1] = start_vertex + p + 1u;
                vi[2] = start_vertex + p + 2u;
            }
        }
        if (!ok) break;
        if (ctx.use_shader && !ctx.fixed_vs) {
            uint32_t fv = ctx.shader_input_count * 4u;
            if (!d3d9_frame_reserve_shader_floats(3u * fv)) break;
            float *dst = &g_d3d9_frame_shader_verts[g_d3d9_frame_shader_float_count];
            for (int k = 0; k < 3; k++) {
                if (use_vcache) {
                    uint32_t slot = (vi[k] * 2654435761u) >> 27; /* top 5 bits: 0..31 */
                    if (scache_valid[slot] && scache_key[slot] == vi[k]) {
                        memcpy(dst + (uint32_t)k * fv, scache[slot], (size_t)fv * sizeof(float));
                    } else if (d3d9_fetch_shader_vertex(&ctx, vi[k], dst + (uint32_t)k * fv)) {
                        memcpy(scache[slot], dst + (uint32_t)k * fv, (size_t)fv * sizeof(float));
                        scache_key[slot] = vi[k];
                        scache_valid[slot] = 1u;
                    } else {
                        ok = 0;
                        break;
                    }
                } else if (!d3d9_fetch_shader_vertex(&ctx, vi[k], dst + (uint32_t)k * fv)) {
                    ok = 0;
                    break;
                }
            }
            if (!ok) break;
            g_d3d9_frame_shader_float_count += 3u * fv;
        } else {
            if (!d3d9_frame_reserve_vertices(3u)) break;
            TmnfMetalVertex *dst = &g_d3d9_frame_verts[g_d3d9_frame_vert_count];
            for (int k = 0; k < 3; k++) {
                if (use_vcache) {
                    uint32_t slot = (vi[k] * 2654435761u) >> 26; /* top 6 bits: 0..63 */
                    if (vcache_valid[slot] && vcache_key[slot] == vi[k]) {
                        memcpy(&dst[k], &vcache[slot], sizeof(TmnfMetalVertex));
                    } else if (d3d9_fetch_vertex(&ctx, d, vi[k], &dst[k])) {
                        memcpy(&vcache[slot], &dst[k], sizeof(TmnfMetalVertex));
                        vcache_key[slot] = vi[k];
                        vcache_valid[slot] = 1u;
                    } else {
                        ok = 0;
                        break;
                    }
                } else if (!d3d9_fetch_vertex(&ctx, d, vi[k], &dst[k])) {
                    ok = 0;
                    break;
                }
            }
            if (!ok) break;
            if (detail && emitted < 6u) {
                for (int k = 0; k < 3 && emitted + (uint32_t)k < 6u; k++) {
                    d3d9_log_detail_vertex(&ctx, vi[k], &dst[k]);
                }
            }
            if (want_bounds) {
                for (int k = 0; k < 3; k++) {
                    float w = dst[k].pos[3] != 0.0f ? dst[k].pos[3] : 1.0f;
                    float ndx = dst[k].pos[0] / w, ndy = dst[k].pos[1] / w;
                    float sx = (ndx * 0.5f + 0.5f) * (float)d->width;
                    float sy = (0.5f - ndy * 0.5f) * (float)d->height;
                    float u = dst[k].uv[0][0], vv = dst[k].uv[0][1];
                    if (!ctx.has_bounds) {
                        ctx.has_bounds = 1;
                        ctx.pos_min[0] = ctx.pos_max[0] = sx;
                        ctx.pos_min[1] = ctx.pos_max[1] = sy;
                        ctx.uv_min[0] = ctx.uv_max[0] = u;
                        ctx.uv_min[1] = ctx.uv_max[1] = vv;
                    } else {
                        if (sx < ctx.pos_min[0]) ctx.pos_min[0] = sx;
                        if (sx > ctx.pos_max[0]) ctx.pos_max[0] = sx;
                        if (sy < ctx.pos_min[1]) ctx.pos_min[1] = sy;
                        if (sy > ctx.pos_max[1]) ctx.pos_max[1] = sy;
                        if (u < ctx.uv_min[0]) ctx.uv_min[0] = u;
                        if (u > ctx.uv_max[0]) ctx.uv_max[0] = u;
                        if (vv < ctx.uv_min[1]) ctx.uv_min[1] = vv;
                        if (vv > ctx.uv_max[1]) ctx.uv_max[1] = vv;
                    }
                }
            }
            g_d3d9_frame_vert_count += 3u;
        }
        emitted += 3u;
    }
    #undef D3D9_VERTEX_CACHE
    #undef D3D9_SHADER_CACHE
    if (cache_ok && emitted > 0u && ctx.use_shader) {
        uint32_t fv = ctx.shader_input_count * 4u;
        uint64_t floats64 = (uint64_t)emitted * fv;
        if (floats64 > 0u && floats64 < 0x10000000ULL &&
            (uint64_t)first_shader_float + floats64 <= (uint64_t)g_d3d9_frame_shader_float_count) {
            float *copy = (float *)malloc((size_t)floats64 * sizeof(float));
            if (copy) {
                memcpy(copy, &g_d3d9_frame_shader_verts[first_shader_float],
                       (size_t)floats64 * sizeof(float));
                D3D9VCacheEntry *ins = vcache_insert(&cache_key, cache_hash, copy,
                                                     (uint32_t)floats64, emitted);
                if (!ins) free(copy);
            }
        }
    }
    if (emitted > 0u) {
        uint32_t draw_idx = g_d3d9_frame_draw_count;
        d3d9_append_frame_draw(&ctx, d, first, emitted, first_shader_float);
        if (draw_idx < 64u && !g_d3d9_draw_index_logged[draw_idx]) {
            d3d9_log_draw_index(&ctx, draw_idx, emitted);
        }
        g_d3d9_draw_calls_total++;
        g_d3d9_vertices_total += emitted;
        if (ctx.use_shader) {
            g_d3d9_shader_draw_calls_total++;
            g_d3d9_shader_draw_vertices_total += emitted;
        }
    }
}

/* 0.16.47: draw primitive HLE conversion and vertex fetching time. */
static void d3d9_emit_primitive(const D3D9DeviceState *d, uint32_t prim_type,
                                uint32_t prim_count, uint32_t start_vertex,
                                int use_indices, const D3D9IndexSource *is,
                                int use_up_vertices, uint32_t up_base, uint32_t up_stride) {
    uint64_t started_us = d3d9_now_us();
    d3d9_emit_primitive_impl(d, prim_type, prim_count, start_vertex,
                             use_indices, is, use_up_vertices, up_base, up_stride);
    uint64_t ended_us = d3d9_now_us();
    if (ended_us >= started_us) g_d3d9_draw_us_total += ended_us - started_us;
}



#define D3D9_MAX_STATEMB 16
#define D3D9_STATEMB_BASE (D3D9_PS_BASE + D3D9_MAX_PS * D3D9_RES_STRIDE)
/* 0.15.9 follow-up: the game creates and releases many occlusion queries;
 * 16 slots ran out and CreateQuery then returned S_OK with a null out
 * pointer (the 0x98B7E8 null deref). Release frees the slot now and the
 * pool is large enough for a whole frame's queries (the low D3D9 object
 * region has room for 1024 queries before the D3DX buffer objects).
 * 0.16.52: 1024 was not enough. The 0.16.51 race log stopped at
 * CDx9FlareOcc::IssueBegin (0x9849E0) after its CFastBuffer of queries grew
 * to 1023 entries (one occlusion query per lens flare wheel slot, none
 * released while the flare lives) and CDx9SyncGpu's EVENT queries came from
 * the same pool: the 1024th CreateQuery filled the pool, the next one
 * returned E_OUTOFMEMORY with a null query pointer and IssueBegin faulted
 * reading [query] at 0x984AB2. 16384 slots (512 KB of guest objects below
 * the heap at 0x02000000) leave room for thousands of live flares. */
#define D3D9_MAX_QUERY 16384
#define D3D9_QUERY_BASE (D3D9_STATEMB_BASE + D3D9_MAX_STATEMB * D3D9_RES_STRIDE)
#define D3D9_TYPE_STATEMB 9u
#define D3D9_TYPE_QUERY 10u
#define D3D9_TYPE_D3DXBUF 11u

/* 0.16.20: IDirect3DStateBlock9 snapshot. Capture saves the device state and
 * Apply puts it back. The menu's 2D UI pass saves the 3D scene state around
 * its draws; with stubbed Capture/Apply the next frame's 3D background draws
 * inherited the UI's stage-0 icon sheet texture and stage state. */
typedef struct {
    uint32_t render_state[512];
    uint32_t sampler_state[16][16];
    uint32_t vs_sampler_state[5][16];
    uint32_t tex_stage_state[8][32];
    uint32_t textures[16];
    uint32_t vs_textures[5];
    uint32_t stream_vb[16];
    uint32_t stream_offset[16];
    uint32_t stream_stride[16];
    uint32_t ib_obj, vdecl_obj, fvf;
    uint32_t vs_obj, ps_obj;
    uint32_t viewport[4];
    float viewport_minz, viewport_maxz;
    int32_t scissor[4];
    int scissor_set;
    float world[16], view[16], proj[16];
    float tex_matrix[8][16];
    float vs_const_f[256 * 4];
    float ps_const_f[224 * 4];
    int32_t vs_const_i[16 * 4];
    int32_t vs_const_b[16];
    int32_t ps_const_i[16 * 4];
    int32_t ps_const_b[16];
    float material[17];
    int material_set;
} D3D9StateSnapshot;

#define D3D9_SB_F_PIXEL 1u
#define D3D9_SB_F_VERTEX 2u
#define D3D9_SB_F_BOTH (D3D9_SB_F_PIXEL | D3D9_SB_F_VERTEX)
#define D3D9_SB_FIELD(field, grp) \
    { offsetof(D3D9StateSnapshot, field), offsetof(D3D9DeviceState, field), \
      sizeof(((D3D9StateSnapshot *)0)->field), (grp) }
typedef struct { size_t snap_off, dev_off, size; uint32_t group; } D3D9SbField;
static const D3D9SbField g_d3d9_sb_fields[] = {
    D3D9_SB_FIELD(render_state, D3D9_SB_F_PIXEL),
    D3D9_SB_FIELD(sampler_state, D3D9_SB_F_PIXEL),
    D3D9_SB_FIELD(tex_stage_state, D3D9_SB_F_PIXEL),
    D3D9_SB_FIELD(textures, D3D9_SB_F_PIXEL),
    D3D9_SB_FIELD(ps_obj, D3D9_SB_F_PIXEL),
    D3D9_SB_FIELD(ps_const_f, D3D9_SB_F_PIXEL),
    D3D9_SB_FIELD(ps_const_i, D3D9_SB_F_PIXEL),
    D3D9_SB_FIELD(ps_const_b, D3D9_SB_F_PIXEL),
    D3D9_SB_FIELD(scissor, D3D9_SB_F_PIXEL),
    D3D9_SB_FIELD(scissor_set, D3D9_SB_F_PIXEL),
    D3D9_SB_FIELD(vs_sampler_state, D3D9_SB_F_VERTEX),
    D3D9_SB_FIELD(vs_textures, D3D9_SB_F_VERTEX),
    D3D9_SB_FIELD(stream_vb, D3D9_SB_F_VERTEX),
    D3D9_SB_FIELD(stream_offset, D3D9_SB_F_VERTEX),
    D3D9_SB_FIELD(stream_stride, D3D9_SB_F_VERTEX),
    D3D9_SB_FIELD(ib_obj, D3D9_SB_F_VERTEX),
    D3D9_SB_FIELD(vdecl_obj, D3D9_SB_F_VERTEX),
    D3D9_SB_FIELD(fvf, D3D9_SB_F_VERTEX),
    D3D9_SB_FIELD(vs_obj, D3D9_SB_F_VERTEX),
    D3D9_SB_FIELD(viewport, D3D9_SB_F_VERTEX),
    D3D9_SB_FIELD(viewport_minz, D3D9_SB_F_VERTEX),
    D3D9_SB_FIELD(viewport_maxz, D3D9_SB_F_VERTEX),
    D3D9_SB_FIELD(world, D3D9_SB_F_VERTEX),
    D3D9_SB_FIELD(view, D3D9_SB_F_VERTEX),
    D3D9_SB_FIELD(proj, D3D9_SB_F_VERTEX),
    D3D9_SB_FIELD(tex_matrix, D3D9_SB_F_VERTEX),
    D3D9_SB_FIELD(vs_const_f, D3D9_SB_F_VERTEX),
    D3D9_SB_FIELD(vs_const_i, D3D9_SB_F_VERTEX),
    D3D9_SB_FIELD(vs_const_b, D3D9_SB_F_VERTEX),
    D3D9_SB_FIELD(material, D3D9_SB_F_BOTH),
    D3D9_SB_FIELD(material_set, D3D9_SB_F_BOTH),
};
#undef D3D9_SB_FIELD
#define D3D9_SB_FIELD_COUNT ((int)(sizeof(g_d3d9_sb_fields) / sizeof(g_d3d9_sb_fields[0])))

typedef struct {
    int used;
    int refs;
    uint32_t obj;
    uint32_t block_type;
    int from_record;
    int has_snap;
    D3D9StateSnapshot *snap;
    uint8_t *changed; /* per-field flags for Begin/EndStateBlock blocks */
} D3D9StateBlock;
typedef struct {
    int used;
    int refs;
    uint32_t obj;
    uint32_t qtype;
    /* 0.16.57: occlusion query results are delivered asynchronously from the
     * Metal renderer; serial tells a reused slot's old result apart.
     * 0.16.60: accept the newest delivered result even after the game has
     * re-issued the same IDirect3DQuery9 (otherwise late GPU results were
     * dropped and lights stayed visible behind walls). */
    uint32_t serial;
    uint32_t birth_serial;
    uint32_t result_serial;
    uint32_t issued;
    uint32_t issued_present;
    uint32_t last_val;
} D3D9Query;
static D3D9StateBlock g_d3d9_sb[D3D9_MAX_STATEMB];
static D3D9Query g_d3d9_query[D3D9_MAX_QUERY];
static int g_d3d9_sb_recording = 0;
static D3D9StateSnapshot *g_d3d9_sb_rec_base = NULL;
static int g_d3d9_sb_logs = 0;
static int g_d3d9_sb_capture_logs = 0;
static int g_d3d9_sb_apply_logs = 0;

static void d3d9_sb_snapshot_save(D3D9StateSnapshot *s) {
    if (!s) return;
    for (int f = 0; f < D3D9_SB_FIELD_COUNT; f++) {
        const D3D9SbField *fd = &g_d3d9_sb_fields[f];
        memcpy((uint8_t *)s + fd->snap_off, (const uint8_t *)&g_d3d9_dev + fd->dev_off, fd->size);
    }
}

static D3D9StateBlock *d3d9_sb_new(uint32_t block_type) {
    int idx = -1;
    for (int i = 0; i < D3D9_MAX_STATEMB; i++) if (!g_d3d9_sb[i].used) { idx = i; break; }
    if (idx < 0) return NULL;
    D3D9StateBlock *sb = &g_d3d9_sb[idx];
    memset(sb, 0, sizeof(*sb));
    sb->used = 1;
    sb->refs = 1;
    sb->block_type = block_type;
    sb->obj = D3D9_STATEMB_BASE + (uint32_t)idx * D3D9_RES_STRIDE;
    d3d9_init_res_obj(sb->obj, D3D9_TYPE_STATEMB, (uint32_t)idx);
    return sb;
}

static void d3d9_sb_release_data(D3D9StateBlock *sb) {
    if (!sb) return;
    if (sb->snap) { free(sb->snap); sb->snap = NULL; }
    if (sb->changed) { free(sb->changed); sb->changed = NULL; }
    sb->has_snap = 0;
    sb->from_record = 0;
}

static void d3d9_sb_capture(D3D9StateBlock *sb) {
    if (!sb) return;
    if (!sb->snap) sb->snap = (D3D9StateSnapshot *)malloc(sizeof(D3D9StateSnapshot));
    if (!sb->snap) return;
    d3d9_sb_snapshot_save(sb->snap);
    if (sb->changed) { free(sb->changed); sb->changed = NULL; }
    sb->from_record = 0;
    sb->has_snap = 1;
    g_d3d9_sb_capture_count++;
    if (g_d3d9_sb_capture_logs < 10) {
        g_d3d9_sb_capture_logs++;
        D3D9Texture *t0 = d3d9_tex_from_obj(g_d3d9_dev.textures[0]);
        log_line("D3D9 StateBlock Capture sb=%u type=%u tex0=0x%08X \"%s\" rs(Z=%u A=%u cull=%u) #%u\n",
                 (unsigned)((sb->obj - D3D9_STATEMB_BASE) / D3D9_RES_STRIDE), sb->block_type,
                 g_d3d9_dev.textures[0], t0 && t0->name[0] ? t0->name : "-",
                 g_d3d9_dev.render_state[7], g_d3d9_dev.render_state[27],
                 g_d3d9_dev.render_state[22], g_d3d9_sb_capture_count);
    }
}

static void d3d9_sb_apply(D3D9StateBlock *sb) {
    if (!sb || !sb->has_snap || !sb->snap) return;
    uint32_t before0 = g_d3d9_dev.textures[0];
    int applied_fields = 0;
    for (int f = 0; f < D3D9_SB_FIELD_COUNT; f++) {
        const D3D9SbField *fd = &g_d3d9_sb_fields[f];
        int apply = 0;
        if (sb->from_record) {
            apply = (sb->changed && sb->changed[f]) ? 1 : 0;
        } else if (sb->block_type == 1u) {
            apply = (fd->group & D3D9_SB_F_PIXEL) != 0u;
        } else if (sb->block_type == 2u) {
            apply = (fd->group & D3D9_SB_F_VERTEX) != 0u;
        } else {
            apply = 1;
        }
        if (apply) {
            memcpy((uint8_t *)&g_d3d9_dev + fd->dev_off, (const uint8_t *)sb->snap + fd->snap_off, fd->size);
            applied_fields++;
        }
    }
    g_d3d9_dev.vs_const_serial++;
    g_d3d9_dev.ps_const_serial++;
    g_d3d9_sb_apply_count++;
    if (g_d3d9_sb_apply_logs < 12) {
        g_d3d9_sb_apply_logs++;
        D3D9Texture *tb = d3d9_tex_from_obj(before0);
        D3D9Texture *ta = d3d9_tex_from_obj(g_d3d9_dev.textures[0]);
        log_line("D3D9 StateBlock Apply sb=%u type=%u rec=%d fields=%d tex0=0x%08X \"%s\" -> 0x%08X \"%s\" "
                 "rs(Z=%u A=%u) #%u\n",
                 (unsigned)((sb->obj - D3D9_STATEMB_BASE) / D3D9_RES_STRIDE), sb->block_type,
                 sb->from_record, applied_fields,
                 before0, tb && tb->name[0] ? tb->name : "-",
                 g_d3d9_dev.textures[0], ta && ta->name[0] ? ta->name : "-",
                 g_d3d9_dev.render_state[7], g_d3d9_dev.render_state[27], g_d3d9_sb_apply_count);
    }
}

/* D3DX buffer objects (ID3DXBuffer from D3DXCreateBuffer and
 * D3DXAssembleShader, 0.15.6): vtable slots 0..4 are QueryInterface,
 * AddRef, Release, GetBufferPointer and GetBufferSize. GetBufferPointer and
 * GetBufferSize take no arguments and return their value in eax (0.15.9:
 * GetBufferPointer used to take an out pointer and pop one arg, which
 * shifted the game's stack and returned 0 as the shader pointer). */
#define D3D9_MAX_D3DXBUF 16
#define D3D9_D3DXBUF_BASE (D3D9_QUERY_BASE + D3D9_MAX_QUERY * D3D9_RES_STRIDE)
typedef struct {
    int used;
    int refs;
    uint32_t obj;
    uint32_t data_ptr;
    uint32_t data_size;
} D3D9D3dxBuffer;
static D3D9D3dxBuffer g_d3d9_d3dxbuf[D3D9_MAX_D3DXBUF];

static void d3d9_free_d3dx_buffers(void) {
    memset(g_d3d9_d3dxbuf, 0, sizeof(g_d3d9_d3dxbuf));
}

/* State blocks and queries live in the same low guest region as the other
 * D3D9 objects; clear them when the device is reset (a new startup run in
 * the same app process starts from a clean device). */
static void d3d9_free_extra_objects(void) {
    for (int i = 0; i < D3D9_MAX_STATEMB; i++) d3d9_sb_release_data(&g_d3d9_sb[i]);
    memset(g_d3d9_sb, 0, sizeof(g_d3d9_sb));
    if (g_d3d9_sb_rec_base) { free(g_d3d9_sb_rec_base); g_d3d9_sb_rec_base = NULL; }
    g_d3d9_sb_recording = 0;
    g_d3d9_sb_logs = 0;
    g_d3d9_sb_capture_logs = 0;
    g_d3d9_sb_apply_logs = 0;
    g_d3d9_sb_capture_count = 0u;
    g_d3d9_sb_apply_count = 0u;
    g_d3d9_sb_created_count = 0u;
    g_d3d9_sb_recorded_count = 0u;
    memset(g_d3d9_query, 0, sizeof(g_d3d9_query));
}

uint32_t tmnf_d3d9_d3dx_create_buffer(const void *data, uint32_t size) {
    if (!guest_base()) return 0u;
    d3d9_init_if_needed();
    int idx = -1;
    for (int i = 0; i < D3D9_MAX_D3DXBUF; i++) {
        if (!g_d3d9_d3dxbuf[i].used) { idx = i; break; }
    }
    if (idx < 0) return 0u;
    if (size == 0u) size = 1u;
    uint32_t ptr = d3d9_guest_alloc(size);
    if (!ptr) return 0u;
    if (data && guest_ok(ptr, size)) memcpy(guest_base() + ptr, data, size);
    D3D9D3dxBuffer *b = &g_d3d9_d3dxbuf[idx];
    memset(b, 0, sizeof(*b));
    b->used = 1;
    b->refs = 1;
    b->data_ptr = ptr;
    b->data_size = size;
    b->obj = D3D9_D3DXBUF_BASE + (uint32_t)idx * D3D9_RES_STRIDE;
    gzero(b->obj, D3D9_RES_STRIDE);
    gw32(b->obj + 0u, D3DX9_BUFFER_VTABLE);
    gw32(b->obj + 4u, D3D9_MAGIC);
    gw32(b->obj + 8u, D3D9_TYPE_D3DXBUF);
    gw32(b->obj + 12u, (uint32_t)idx);
    return b->obj;
}

static void d3d9_collect_occlusion_results(void);

static int d3d9_extra_resource_dispatch(CpuState *c, uint32_t this_ptr, uint32_t slot) {
    uint32_t type = gr32(this_ptr + 8u);
    if (type == D3D9_TYPE_STATEMB) {
        if (this_ptr < D3D9_STATEMB_BASE) return 0;
        uint32_t off = this_ptr - D3D9_STATEMB_BASE;
        if (off % D3D9_RES_STRIDE) return 0;
        uint32_t idx = off / D3D9_RES_STRIDE;
        if (idx >= D3D9_MAX_STATEMB) return 0;
        D3D9StateBlock *sb = &g_d3d9_sb[idx];
        if (!sb->used || sb->obj != this_ptr) return 0;
        if (slot == 0u) { uint32_t ppv = com_arg(c, 1); if (ppv) gw32(ppv, this_ptr); com_ret(c, 2u, 0u); return 1; }
        if (slot == 1u) { sb->refs++; com_ret(c, 0u, (uint32_t)sb->refs); return 1; }
        if (slot == 2u) {
            if (sb->refs > 0) sb->refs--;
            if (sb->refs == 0) { d3d9_sb_release_data(sb); sb->used = 0; }
            com_ret(c, 0u, (uint32_t)sb->refs);
            return 1;
        }
        if (slot == 3u) { uint32_t out = com_arg(c, 0); if (out) gw32(out, D3D9_DEV_OBJ); com_ret(c, 1u, 0u); return 1; }
        if (slot == 4u) { d3d9_sb_capture(sb); com_ret(c, 0u, 0u); return 1; }
        if (slot == 5u) { d3d9_sb_apply(sb); com_ret(c, 0u, 0u); return 1; }
        com_ret(c, 0u, 0u);
        return 1;
    }
    if (type == D3D9_TYPE_QUERY) {
        if (this_ptr < D3D9_QUERY_BASE) return 0;
        uint32_t off = this_ptr - D3D9_QUERY_BASE;
        if (off % D3D9_RES_STRIDE) return 0;
        uint32_t idx = off / D3D9_RES_STRIDE;
        if (idx >= D3D9_MAX_QUERY) return 0;
        D3D9Query *q = &g_d3d9_query[idx];
        if (!q->used || q->obj != this_ptr) return 0;
        if (slot == 0u) { uint32_t ppv = com_arg(c, 1); if (ppv) gw32(ppv, this_ptr); com_ret(c, 2u, 0u); return 1; }
        if (slot == 1u) { q->refs++; com_ret(c, 0u, (uint32_t)q->refs); return 1; }
        if (slot == 2u) {
            if (q->refs > 0) q->refs--;
            if (q->refs == 0) {
                if (g_d3d9_dev.active_query_obj == this_ptr) {
                    g_d3d9_dev.active_query_obj = 0u;
                    g_d3d9_dev.active_query_slot = 0u;
                }
                q->used = 0;
            }
            com_ret(c, 0u, (uint32_t)q->refs);
            return 1;
        }
        if (slot == 3u) { uint32_t out = com_arg(c, 0); if (out) gw32(out, D3D9_DEV_OBJ); com_ret(c, 1u, 0u); return 1; }
        if (slot == 4u) { com_ret(c, 0u, q->qtype); return 1; }
        if (slot == 5u) { com_ret(c, 0u, 4u); return 1; }
        if (slot == 6u) {
            uint32_t flags = com_arg(c, 0);
            if (q->qtype == 9u) {
                if (flags & 2u) { /* D3DISSUE_BEGIN */
                    /* New serial so a result from an earlier issue of this
                     * query object cannot be mistaken for the new one. */
                    q->serial = ++g_d3d9_query_serial_seq;
                    q->issued = 1u;
                    q->issued_present = (uint32_t)g_d3d9_present_count;
                    g_d3d9_dev.active_query_obj = this_ptr;
                    g_d3d9_dev.active_query_serial = q->serial;
                    g_d3d9_dev.active_query_slot = 0u;
                    (void)d3d9_active_query_frame_slot();
                } else if (flags & 1u) { /* D3DISSUE_END */
                    if (g_d3d9_dev.active_query_obj == this_ptr) {
                        (void)d3d9_active_query_frame_slot();
                        g_d3d9_dev.active_query_obj = 0u;
                        g_d3d9_dev.active_query_serial = 0u;
                        g_d3d9_dev.active_query_slot = 0u;
                    }
                }
            }
            com_ret(c, 1u, 0u);
            return 1;
        }
        if (slot == 7u) {
            uint32_t p = com_arg(c, 0), sz = com_arg(c, 1), flags = com_arg(c, 2);
            if (q->qtype == 9u) {
                d3d9_collect_occlusion_results();
                /* 0.16.60: report S_FALSE until the result of the latest issue
                 * has arrived, like a real driver. The engine then keeps its
                 * previous visibility decision instead of using a stale count
                 * (which made lens flares draw over walls).
                 * 0.16.62: a blocking flush (D3DGETDATA_FLUSH) must never spin
                 * the game forever: wait for the command buffer holding this
                 * query when it is still in flight, and report S_OK with the
                 * last value when no submission will ever produce a result
                 * (a frame that failed to render, or a query past the frame
                 * query limit). A blocking flush of a query issued in the
                 * current, not yet presented frame also reports S_OK because
                 * the scene is only submitted at Present. */
                int ready = (q->result_serial != 0u && q->result_serial >= q->serial);
                if (q->issued && !ready) {
                    int same_frame = ((uint32_t)g_d3d9_present_count == q->issued_present);
                    if (same_frame) {
                        if (!(flags & 1u)) {
                            if (p && sz >= 4u) gw32(p, q->last_val);
                            com_ret(c, 3u, 1u); /* S_FALSE */
                            return 1;
                        }
                    } else {
                        int wait_gpu = (flags & 1u) ? 1 : 0;
                        int pending = tmnf_metal_occlusion_query_pending(this_ptr, q->serial, wait_gpu);
                        if (pending) {
                            if (p && sz >= 4u) gw32(p, q->last_val);
                            com_ret(c, 3u, 1u); /* S_FALSE */
                            return 1;
                        }
                        d3d9_collect_occlusion_results();
                        ready = (q->result_serial != 0u && q->result_serial >= q->serial);
                        if (!ready) {
                            static int lost_logs = 0;
                            if (lost_logs < 8) {
                                lost_logs++;
                                log_line("D3D9 GetData query 0x%08X serial=%u has no pending result "
                                         "(present=%u issued=%u flags=%u); resolving with last=%u\n",
                                         this_ptr, q->serial, (unsigned)g_d3d9_present_count,
                                         q->issued_present, flags, q->last_val);
                            }
                            q->result_serial = q->serial;
                        }
                    }
                }
            }
            uint32_t val = (q->qtype == 9u) ? q->last_val : 1u;
            if (p && sz >= 4u) gw32(p, val);
            com_ret(c, 3u, 0u);
            return 1;
        }
        com_ret(c, 0u, 0u);
        return 1;
    }
    if (type == D3D9_TYPE_D3DXBUF) {
        if (this_ptr < D3D9_D3DXBUF_BASE) return 0;
        uint32_t off = this_ptr - D3D9_D3DXBUF_BASE;
        if (off % D3D9_RES_STRIDE) return 0;
        uint32_t idx = off / D3D9_RES_STRIDE;
        if (idx >= D3D9_MAX_D3DXBUF) return 0;
        D3D9D3dxBuffer *b = &g_d3d9_d3dxbuf[idx];
        if (!b->used || b->obj != this_ptr) return 0;
        if (slot == 0u) { uint32_t ppv = com_arg(c, 1); if (ppv) gw32(ppv, this_ptr); com_ret(c, 2u, 0u); return 1; }
        if (slot == 1u) { b->refs++; com_ret(c, 0u, (uint32_t)b->refs); return 1; }
        if (slot == 2u) {
            if (b->refs > 0) b->refs--;
            if (b->refs == 0) b->used = 0;
            com_ret(c, 0u, (uint32_t)b->refs);
            return 1;
        }
        if (slot == 3u) { com_ret(c, 0u, b->data_ptr); return 1; }
        if (slot == 4u) { com_ret(c, 0u, b->data_size); return 1; }
        com_ret(c, 0u, 0u);
        return 1;
    }
    return 0;
}

static void d3d9_clear_frame(void) {
    g_d3d9_frame_vert_count = 0;
    g_d3d9_frame_draw_count = 0;
    g_d3d9_frame_shader_float_count = 0;
    g_d3d9_frame_const_float_count = 0;
    g_d3d9_frame_query_count = 0u;
    g_d3d9_dev.active_query_slot = 0u;
    g_d3d9_snap_vs_valid = 0;
    g_d3d9_snap_ps_valid = 0;
    g_d3d9_frame_serial++;
    if (g_d3d9_frame_serial == 0u) g_d3d9_frame_serial = 1u;
    vcache_free_trash();
}

/* 0.16.57: takes any finished occlusion query results from the Metal renderer
 * and stores the sample counts on the D3D9 query objects. The renderer keeps
 * the results for a few frames; GetData returns the last known value until a
 * new result arrives, like the browser port's non-stalling query path. */
static void d3d9_collect_occlusion_results(void) {
    for (;;) {
        uint32_t qobjs[64], qserials[64], counts[64];
        uint32_t n = 0u;
        if (!tmnf_metal_collect_occlusion_results(qobjs, qserials, counts, 64u, &n) || n == 0u) break;
        for (uint32_t i = 0u; i < n; i++) {
            uint32_t obj = qobjs[i];
            if (obj < D3D9_QUERY_BASE) continue;
            uint32_t off = obj - D3D9_QUERY_BASE;
            if (off % D3D9_RES_STRIDE) continue;
            uint32_t idx = off / D3D9_RES_STRIDE;
            if (idx >= D3D9_MAX_QUERY) continue;
            D3D9Query *q = &g_d3d9_query[idx];
            if (!q->used || q->obj != obj) continue;
            if (qserials[i] < q->birth_serial) continue;
            if (q->result_serial != 0u && qserials[i] < q->result_serial) continue;
            q->last_val = counts[i];
            q->result_serial = qserials[i];
        }
    }
}

static void d3d9_fill_shader_texture(TmnfMetalShaderTexture *out, uint32_t tex_obj) {
    memset(out, 0, sizeof(*out));
    D3D9Texture *t = d3d9_tex_from_obj(tex_obj);
    if (!t) return;
    /* 0.16.59: a render-target texture is sampled from the Metal render-target
     * cache (the game rendered into it with SetRenderTarget), not from CPU
     * pixels. 0.16.60 adds cube render targets (dynamic reflections) and
     * depth-stencil shadow-map textures (sampled as Metal depth textures). */
    if (d3d9_format_is_depth(t->format) || (t->usage & 2u)) {
        if (t->width > 0u && t->height > 0u) {
            out->rt_obj = t->obj;
            out->is_depth = 1u;
            out->width = t->width;
            out->height = t->height;
            out->revision = t->rgba_revision;
            out->mip_levels = 1u;
        }
        return;
    }
    if ((t->usage & 1u) && t->rt_used && t->width > 0u && t->height > 0u) {
        out->rt_obj = t->obj;
        out->width = t->width;
        out->height = t->height;
        out->revision = t->rgba_revision;
        out->mip_levels = 1u;
        out->is_cube = t->is_cube ? 1u : 0u;
        return;
    }
    if (t->is_cube) {
        uint8_t *rgba = d3d9_cube_rgba_ensure(t);
        if (rgba && t->width > 0u && t->height > 0u) {
            out->rgba = rgba;
            out->width = t->width;
            out->height = t->height;
            out->revision = t->rgba_revision;
            out->mip_levels = 1u;
            out->is_cube = 1u;
        }
        return;
    }
    uint8_t *rgba = texture_ensure_rgba(t);
    if (rgba && t->width > 0u && t->height > 0u) {
        out->rgba = rgba;
        out->width = t->width;
        out->height = t->height;
        out->revision = t->rgba_revision;
        out->mip_levels = t->levels > 1u ? t->levels : 1u;
    }
}

static int d3d9_present_device(void) {
    D3D9DeviceState *d = &g_d3d9_dev;
    uint64_t pace_started_us = d3d9_now_us();
    d3d9_pace_present();
    uint64_t present_started_us = d3d9_now_us();
    if (present_started_us >= pace_started_us)
        g_d3d9_pace_us_total += present_started_us - pace_started_us;
    d3d9_collect_occlusion_results();
    d3d9_log_menu_frame_table();
    d3d9_log_steady_frame_table();
    d3d9_log_steady_detail();
    d3d9_log_texture_pool();
    d3d9_log_stage_bindings("end");
    if (g_d3d9_present_count == 25) g_d3d9_capture_next = 1;
    uint32_t dc = g_d3d9_frame_draw_count;
    if (g_d3d9_metal_draw_cap < dc) {
        TmnfMetalDrawCall *np = (TmnfMetalDrawCall *)realloc(g_d3d9_metal_draws, (size_t)(dc ? dc : 1u) * sizeof(TmnfMetalDrawCall));
        if (!np) { log_line("D3D9 Present: out of host memory for %u draws\n", dc); return 0; }
        g_d3d9_metal_draws = np;
        g_d3d9_metal_draw_cap = dc ? dc : 1u;
    }
    if (g_d3d9_metal_shader_cap < dc) {
        TmnfMetalShaderPipeline *sp = (TmnfMetalShaderPipeline *)realloc(
            g_d3d9_metal_shaders, (size_t)(dc ? dc : 1u) * sizeof(TmnfMetalShaderPipeline));
        if (!sp) { log_line("D3D9 Present: out of host memory for %u shader draws\n", dc); return 0; }
        g_d3d9_metal_shaders = sp;
        g_d3d9_metal_shader_cap = dc ? dc : 1u;
    }
    uint32_t triangles = 0u;
    for (uint32_t i = 0u; i < dc; i++) {
        D3D9FrameDraw *fd = &g_d3d9_frame_draws[i];
        TmnfMetalDrawCall *mc = &g_d3d9_metal_draws[i];
        memset(mc, 0, sizeof(*mc));
        memcpy(mc->texture_factor, fd->texture_factor, sizeof(mc->texture_factor));
        mc->blend_state = fd->blend_state;
        memcpy(mc->viewport, fd->viewport, sizeof(mc->viewport));
        memcpy(mc->fog_color, fd->fog_color, sizeof(mc->fog_color));
        mc->blend_op_rgb = fd->blend_op_rgb;
        mc->blend_op_alpha = fd->blend_op_alpha;
        mc->blend_factor = fd->blend_factor;
        mc->depth_test = fd->depth_test;
        mc->depth_write = fd->depth_write;
        mc->depth_func = fd->depth_func;
        mc->cull_mode = fd->cull_mode;
        mc->scissor_enable = fd->scissor_enable;
        memcpy(mc->scissor, fd->scissor, sizeof(mc->scissor));
        mc->color_write_mask = fd->color_write_mask;
        mc->depth_bias = fd->depth_bias;
        mc->slope_depth_bias = fd->slope_depth_bias;
        mc->stencil_enable = fd->stencil_enable;
        mc->stencil_func = fd->stencil_func;
        mc->stencil_ref = fd->stencil_ref;
        mc->stencil_mask = fd->stencil_mask;
        mc->stencil_write_mask = fd->stencil_write_mask;
        mc->stencil_fail = fd->stencil_fail;
        mc->stencil_zfail = fd->stencil_zfail;
        mc->stencil_pass = fd->stencil_pass;
        mc->occlusion_query = fd->occlusion_query;
        mc->alpha_ref = fd->fixed_pixel.alpha_ref;
        mc->alpha_test = fd->fixed_pixel.alpha_test;
        mc->alpha_func = fd->fixed_pixel.alpha_func;
        mc->rt_obj = fd->rt_obj;
        mc->rt_w = fd->rt_w;
        mc->rt_h = fd->rt_h;
        mc->rt_face = fd->rt_face;
        mc->ds_obj = fd->ds_obj;
        mc->ds_w = fd->ds_w;
        mc->ds_h = fd->ds_h;
        if (fd->is_clear) {
            mc->is_clear = 1u;
            mc->clear_flags = fd->clear_flags;
            mc->clear_color = fd->clear_color;
            mc->clear_z = fd->clear_z;
            mc->clear_stencil = fd->clear_stencil;
            continue;
        }
        if (fd->use_shader) {
            TmnfMetalShaderPipeline *sp = &g_d3d9_metal_shaders[i];
            memset(sp, 0, sizeof(*sp));
            sp->fragment_msl = fd->shader_ps_msl;
            sp->fs_hash = fd->shader_ps_hash;
            sp->vertex_count = fd->shader_vertex_count;
            if (fd->shader_fixed_vs) {
                /* 0.16.66: fixed-function vertex data with a translated pixel
                 * shader; the scene vertex shader feeds the PS from
                 * TmnfMetalVertex attributes. */
                if (!fd->shader_ps_msl || fd->shader_vertex_count < 3u) continue;
                if (fd->first_vertex > g_d3d9_frame_vert_count) continue;
                uint32_t avail = g_d3d9_frame_vert_count - fd->first_vertex;
                uint32_t vc = fd->shader_vertex_count < avail ? fd->shader_vertex_count : avail;
                if (vc < 3u) continue;
                sp->fixed_vertex = 1u;
                sp->fixed_vertices = &g_d3d9_frame_verts[fd->first_vertex];
                sp->vertex_count = vc - (vc % 3u);
            } else {
                if (!fd->shader_vs_msl || fd->shader_input_count == 0u || fd->shader_vertex_count < 3u) continue;
                uint32_t fv = fd->shader_input_count * 4u;
                if (!fd->shader_vertices_direct) {
                    if (fd->shader_first_float > g_d3d9_frame_shader_float_count) continue;
                    uint64_t need = (uint64_t)fd->shader_vertex_count * fv;
                    if (need > (uint64_t)(g_d3d9_frame_shader_float_count - fd->shader_first_float)) continue;
                }
                sp->vertex_msl = fd->shader_vs_msl;
                sp->vs_hash = fd->shader_vs_hash;
                sp->input_count = fd->shader_input_count;
                for (uint32_t k = 0u; k < fd->shader_input_count && k < 16u; k++) {
                    sp->input_regs[k] = fd->shader_input_regs[k];
                }
                sp->vertices = fd->shader_vertices_direct
                                   ? fd->shader_vertices_direct
                                   : &g_d3d9_frame_shader_verts[fd->shader_first_float];
            }
            if (fd->shader_has_vs_consts &&
                (uint64_t)fd->shader_vs_const_offset + (uint64_t)fd->shader_vs_const_count * 4u <=
                    (uint64_t)g_d3d9_frame_const_float_count) {
                sp->vs_constants = &g_d3d9_frame_consts[fd->shader_vs_const_offset];
                sp->vs_constant_count = fd->shader_vs_const_count;
            }
            if (fd->shader_has_ps_consts &&
                (uint64_t)fd->shader_ps_const_offset + (uint64_t)fd->shader_ps_const_count * 4u <=
                    (uint64_t)g_d3d9_frame_const_float_count) {
                sp->ps_constants = &g_d3d9_frame_consts[fd->shader_ps_const_offset];
                sp->ps_constant_count = fd->shader_ps_const_count;
            }
            sp->vertex_sampler_mask = fd->shader_vs_sampler_mask & 0xFu;
            sp->fragment_sampler_mask = fd->shader_ps_sampler_mask;
            sp->vertex_cube_mask = fd->shader_vs_cube_mask & 0xFu;
            sp->fragment_cube_mask = fd->shader_ps_cube_mask;
            sp->fixed_pixel = fd->fixed_pixel;
            for (uint32_t k = 0u; k < 4u; k++) {
                sp->vertex_textures[k].sampler_state = fd->vs_sampler_state[k];
                if (sp->vertex_sampler_mask & (1u << k)) {
                    d3d9_fill_shader_texture(&sp->vertex_textures[k], fd->vs_tex_obj[k]);
                    sp->vertex_textures[k].sampler_state = fd->vs_sampler_state[k];
                }
            }
            for (uint32_t st = 0u; st < 16u; st++) {
                sp->fragment_textures[st].sampler_state = fd->stage_sampler_state[st];
                if (fd->shader_ps_msl && (sp->fragment_sampler_mask & (1u << st))) {
                    d3d9_fill_shader_texture(&sp->fragment_textures[st], fd->stage_tex_obj[st]);
                    sp->fragment_textures[st].sampler_state = fd->stage_sampler_state[st];
                }
            }
            for (uint32_t st = 0u; st < TMNF_FIXED_MAX_STAGES; st++) {
                if (st < 16u && fd->fixed_pixel.stages[st].has_texture) {
                    d3d9_fill_shader_texture(&sp->fragment_textures[st], fd->stage_tex_obj[st]);
                    sp->fragment_textures[st].sampler_state = fd->stage_sampler_state[st];
                }
            }
            mc->shader = sp;
            triangles += fd->shader_vertex_count / 3u;
            continue;
        }
        if (fd->first_vertex > g_d3d9_frame_vert_count) continue;
        uint32_t avail = g_d3d9_frame_vert_count - fd->first_vertex;
        uint32_t vc = fd->vertex_count < avail ? fd->vertex_count : avail;
        if (vc < 3u) continue;
        mc->vertices = &g_d3d9_frame_verts[fd->first_vertex];
        mc->vertex_count = vc - (vc % 3u);
        mc->fixed_pixel = fd->fixed_pixel;
        for (uint32_t st = 0u; st < TMNF_FIXED_MAX_STAGES; st++) {
            mc->fixed_textures[st].sampler_state = fd->stage_sampler_state[st];
            if (fd->fixed_pixel.stages[st].has_texture) {
                d3d9_fill_shader_texture(&mc->fixed_textures[st], fd->stage_tex_obj[st]);
                mc->fixed_textures[st].sampler_state = fd->stage_sampler_state[st];
            }
        }
        triangles += mc->vertex_count / 3u;
    }
    TmnfMetalScene scene;
    memset(&scene, 0, sizeof(scene));
    scene.width = d->width;
    scene.height = d->height;
    uint32_t cc = d->clear_color;
    scene.clear_color[0] = (float)((cc >> 16) & 0xFFu) / 255.0f;
    scene.clear_color[1] = (float)((cc >> 8) & 0xFFu) / 255.0f;
    scene.clear_color[2] = (float)(cc & 0xFFu) / 255.0f;
    scene.clear_color[3] = (float)((cc >> 24) & 0xFFu) / 255.0f;
    scene.draw_count = dc;
    scene.draws = g_d3d9_metal_draws;
    scene.occlusion_count = g_d3d9_frame_query_count;
    scene.occlusion_queries = g_d3d9_frame_query_objs;
    scene.occlusion_serials = g_d3d9_frame_query_serials;
    char metal_log[2048];
    metal_log[0] = '\0';
    uint8_t *rb = NULL;
    size_t rb_cap = 0u;
    if (g_d3d9_capture_next) {
        size_t need = (size_t)d->width * (size_t)d->height * 4u;
        if (need > 0u && need <= 64ULL * 1024ULL * 1024ULL) {
            uint8_t *np = (uint8_t *)realloc(g_d3d9_capture, need);
            if (np) {
                g_d3d9_capture = np;
                g_d3d9_capture_w = d->width;
                g_d3d9_capture_h = d->height;
                rb = np;
                rb_cap = need;
            }
        }
        g_d3d9_capture_next = 0;
    }
    uint64_t bd_wait0 = 0u, bd_pipe0 = 0u, bd_upload0 = 0u;
    uint32_t bd_pipes0 = 0u;
    tmnf_metal_scene_breakdown(&bd_wait0, &bd_pipe0, &bd_upload0, &bd_pipes0);
    uint64_t scene_started_us = d3d9_now_us();
    int ok = tmnf_metal_render_scene(&scene, rb, rb_cap, metal_log, sizeof(metal_log));
    uint64_t scene_ended_us = d3d9_now_us();
    if (scene_ended_us >= scene_started_us) {
        uint64_t scene_us = scene_ended_us - scene_started_us;
        static int slow_scene_logs = 0;
        if (scene_us >= 12000u && slow_scene_logs < 12) {
            slow_scene_logs++;
            uint64_t bd_wait1 = 0u, bd_pipe1 = 0u, bd_upload1 = 0u;
            uint32_t bd_pipes1 = 0u;
            tmnf_metal_scene_breakdown(&bd_wait1, &bd_pipe1, &bd_upload1, &bd_pipes1);
            log_line("D3D9 Present #%d slow scene %llums: wait=%llums newpipe=%llums (%u) upload=%llums draws=%u\n",
                     g_d3d9_present_count, (unsigned long long)(scene_us / 1000u),
                     (unsigned long long)((bd_wait1 - bd_wait0) / 1000u),
                     (unsigned long long)((bd_pipe1 - bd_pipe0) / 1000u),
                     (unsigned)(bd_pipes1 - bd_pipes0),
                     (unsigned long long)((bd_upload1 - bd_upload0) / 1000u), dc);
        }
    }
    if (rb && g_d3d9_present_count == 25) d3d9_log_capture_grid(g_d3d9_capture, g_d3d9_capture_w, g_d3d9_capture_h);
    if (!ok) {
        log_line("D3D9 Present #%d -> Metal present FAILED: %s elapsed_ms=%llu\n",
                 g_d3d9_present_count, metal_log, (unsigned long long)tmnf_core_elapsed_ms());
    } else if (g_d3d9_present_count <= 3) {
        log_line("D3D9 Present #%d -> Metal: %s (game draws=%u triangles=%u textures=%u) elapsed_ms=%llu\n",
                 g_d3d9_present_count, metal_log, dc, triangles, g_d3d9_textures_created,
                 (unsigned long long)tmnf_core_elapsed_ms());
    } else {
        /* 0.16.59: runtime shader failures/notes are logged once in a while
         * even after the first frames so translation problems are visible. */
        static int note_logs = 0, fail_logs = 0;
        if (strstr(metal_log, "FAIL") && fail_logs < 24) {
            fail_logs++;
            log_line("D3D9 Present #%d Metal FAIL: %s\n", g_d3d9_present_count, metal_log);
        } else if (strstr(metal_log, "note") && note_logs < 16) {
            note_logs++;
            log_line("D3D9 Present #%d Metal note: %s\n", g_d3d9_present_count, metal_log);
        }
    }
    g_d3d9_last_draws = dc;
    g_d3d9_last_triangles = triangles;
    g_d3d9_last_present_ok = ok;
    d3d9_clear_frame();
    d3d9_sweep_retired_objects();
    uint64_t present_ended_us = d3d9_now_us();
    if (present_ended_us >= present_started_us)
        g_d3d9_present_us_total += present_ended_us - present_started_us;
    return ok;
}



static const uint8_t kD3d9DevNargs[119] = {
    2,0,0,0,0,0,1,1,2,1,    /* 0-9 */
    3,3,1,2,2,0,1,4,4,2,    /* 10-19 */
    1,3,2,8,9,7,6,6,8,8,    /* 20-29 */
    4,2,2,2,5,3,6,2,2,1,    /* 30-39 */
    1,0,0,6,2,2,2,1,1,1,    /* 40-49 */
    1,2,2,2,2,2,2,2,2,2,    /* 50-59 */
    0,1,1,1,2,2,3,3,3,3,    /* 60-69 */
    1,2,2,1,1,1,1,1,0,1,    /* 70-79 */
    0,3,6,4,8,6,2,1,1,1,    /* 80-89 */
    1,2,1,1,3,3,3,3,3,3,    /* 90-99 */
    4,4,2,2,1,1,2,1,1,3,    /* 100-109 */
    3,3,3,3,3,3,3,1,2       /* 110-118 */
};

static uint32_t d3d9_dev_read_token_count(uint32_t ptr) {
    if (!ptr || !guest_ok(ptr, 4u)) return 0u;
    for (uint32_t i = 0u; i < 65536u; i++) {
        uint32_t tok = gr32(ptr + i * 4u);
        if (tok == 0x0000FFFFu) return i + 1u;
    }
    return 65536u;
}

static int d3d9_device_dispatch(CpuState *c, uint32_t slot) {
    D3D9DeviceState *d = &g_d3d9_dev;
    switch (slot) {
        case 0u: { uint32_t ppv = com_arg(c, 1); if (ppv) gw32(ppv, D3D9_DEV_OBJ); com_ret(c, 2u, 0u); return 1; }
        case 1u: case 2u: com_ret(c, 0u, 1u); return 1;
        case 3u: com_ret(c, 0u, 0u); return 1;
        case 4u: com_ret(c, 0u, 512u * 1024u * 1024u); return 1;
        case 5u: com_ret(c, 0u, 0u); return 1;
        case 6u: { uint32_t out = com_arg(c, 0); if (out) gw32(out, D3D9_OBJ); com_ret(c, 1u, 0u); return 1; }
        case 7u: d3d9_fill_caps(com_arg(c, 0)); com_ret(c, 1u, 0u); return 1;
        case 8u: {
            uint32_t p = com_arg(c, 1);
            if (p && guest_ok(p, 16u)) {
                gw32(p + 0u, d->width);
                gw32(p + 4u, d->height);
                gw32(p + 8u, 60u);
                gw32(p + 12u, 22u);
            }
            com_ret(c, 2u, 0u);
            return 1;
        }
        case 9u: {
            uint32_t p = com_arg(c, 0);
            if (p && guest_ok(p, 16u)) {
                gw32(p + 0u, 0u);
                gw32(p + 4u, 1u);
                gw32(p + 8u, d->hwnd);
                gw32(p + 12u, 0x40u);
            }
            com_ret(c, 1u, 0u);
            return 1;
        }
        case 10u: com_ret(c, 3u, 0u); return 1;  /* SetCursorProperties */
        case 11u: com_ret(c, 3u, 0u); return 1;  /* SetCursorPosition */
        case 12u: com_ret(c, 1u, 1u); return 1;  /* ShowCursor -> previous TRUE */
        case 13u: {                               /* CreateAdditionalSwapChain */
            uint32_t out = com_arg(c, 1);
            if (out) gw32(out, 0u);
            com_ret(c, 2u, 0x80004001u);
            return 1;
        }
        case 14u: {                               /* GetSwapChain */
            uint32_t out = com_arg(c, 1);
            if (out) gw32(out, 0u);
            com_ret(c, 2u, 0x80004001u);
            return 1;
        }
        case 15u: com_ret(c, 0u, 1u); return 1;
        case 16u: {
            uint32_t pp = com_arg(c, 0);
            if (pp && guest_ok(pp, 8u)) {
                uint32_t w = gr32(pp), h = gr32(pp + 4u);
                if (w > 0u && w <= 4096u) d->width = w;
                if (h > 0u && h <= 4096u) d->height = h;
                d->viewport[0] = 0u; d->viewport[1] = 0u;
                d->viewport[2] = d->width; d->viewport[3] = d->height;
                d->scissor[0] = 0; d->scissor[1] = 0;
                d->scissor[2] = (int32_t)d->width; d->scissor[3] = (int32_t)d->height;
                d->scissor_set = 1;
                D3D9Surface *bb = d3d9_surf_from_obj(d->backbuffer_obj);
                if (bb) { bb->width = d->width; bb->height = d->height; }
                D3D9Surface *ds = d3d9_surf_from_obj(d->depth_obj);
                if (ds) { ds->width = d->width; ds->height = d->height; }
                d->render_target_obj = d->backbuffer_obj;
                if (d->default_depth_obj) d->depth_obj = d->default_depth_obj;
            }
            log_line("D3D9 Reset(%ux%u)\n", d->width, d->height);
            com_ret(c, 1u, 0u);
            return 1;
        }
        case 17u: {
            g_d3d9_present_count++;
            int ok = d3d9_present_device();
            com_ret(c, 4u, 0u);
            if (ok) {
                tmnf_core_request_frame_stop();
                /* 0.16.5: yield right at the Present return so the frame runner
                 * can present the scene and resume the game at this frame. */
                c->stop_reason = STOP_YIELD;
            }
            return 1;
        }
        case 18u: {
            uint32_t out = com_arg(c, 3);
            if (out) gw32(out, d->backbuffer_obj);
            com_ret(c, 4u, 0u);
            return 1;
        }
        case 19u: {
            uint32_t p = com_arg(c, 1);
            if (p && guest_ok(p, 8u)) { gw32(p + 0u, 0u); gw32(p + 4u, 0u); }
            com_ret(c, 2u, 0u);
            return 1;
        }
        case 20u: case 21u: case 22u: com_ret(c, slot == 20u ? 1u : (slot == 21u ? 3u : 2u), 0u); return 1;
        case 23u: {
            uint32_t w = com_arg(c, 0), h = com_arg(c, 1), lvls = com_arg(c, 2);
            uint32_t usage = com_arg(c, 3), fmt = com_arg(c, 4), pool = com_arg(c, 5);
            uint32_t out = com_arg(c, 6);
            uint32_t obj = d3d9_create_texture_resource(w, h, lvls, usage, fmt, pool);
            if (obj) {
                const char *recent = tmnf_win32_last_read_image();
                if (recent && recent[0]) tmnf_d3d9_set_texture_name(obj, recent);
            }
            if (out) gw32(out, obj);
            if (obj) {
                static int tex_create_logs = 0;
                if (tex_create_logs < 128) {
                    tex_create_logs++;
                    D3D9Texture *nt = d3d9_tex_from_obj(obj);
                    log_line("D3D9 CreateTexture(%ux%u fmt=%u levels=%u) -> 0x%08X \"%s\"%s heap_free=0x%08X\n",
                             w, h, fmt, lvls, obj, nt && nt->name[0] ? nt->name : "-",
                             (nt && !nt->data_ptr) ? " NO-DATA" : "",
                             tmnf_win32_heap_available());
                    if (usage & 3u) {
                        static int rt_tex_logs = 0;
                        if (rt_tex_logs < 32) {
                            rt_tex_logs++;
                            log_line("D3D9 CreateTexture RT/DS usage=0x%X fmt=%u %ux%u -> 0x%08X\n",
                                     usage, fmt, w, h, obj);
                        }
                    }
                }
            } else {
                static int tex_fail_logs = 0;
                if (++tex_fail_logs <= 16) {
                    log_line("D3D9 CreateTexture(%ux%u fmt=%u) FAILED: pool full (%u slots, created=%u) heap_free=0x%08X\n",
                             w, h, fmt, D3D9_MAX_TEX, g_d3d9_textures_created, tmnf_win32_heap_available());
                }
            }
            com_ret(c, 8u, obj ? 0u : 0x8007000Eu);
            return 1;
        }
        case 24u: {                               /* CreateVolumeTexture */
            uint32_t out = com_arg(c, 7);
            if (out) gw32(out, 0u);
            com_ret(c, 9u, 0x80004001u);
            return 1;
        }
        case 25u: {                               /* CreateCubeTexture */
            uint32_t edge = com_arg(c, 0), lvls = com_arg(c, 1);
            uint32_t usage = com_arg(c, 2), fmt = com_arg(c, 3), pool = com_arg(c, 4);
            uint32_t out = com_arg(c, 5);
            uint32_t obj = d3d9_create_cube_texture_resource(edge, lvls, usage, fmt, pool);
            if (out) gw32(out, obj);
            static int cube_logs = 0;
            if (cube_logs < 12) {
                cube_logs++;
                log_line("D3D9 CreateCubeTexture(edge=%u levels=%u fmt=%u usage=0x%X) -> 0x%08X%s p=%d\n",
                         edge, lvls, fmt, usage, obj, obj ? "" : " FAILED", g_d3d9_present_count);
            }
            com_ret(c, 7u, obj ? 0u : 0x8007000Eu);
            return 1;
        }
        case 26u: {
            uint32_t len = com_arg(c, 0), usage = com_arg(c, 1), fvf = com_arg(c, 2);
            uint32_t pool = com_arg(c, 3), out = com_arg(c, 4);
            int idx = -1;
            for (int i = 0; i < D3D9_MAX_VB; i++) if (!g_d3d9_vb[i].used) { idx = i; break; }
            if (idx < 0 && d3d9_reclaim_retired_vbs() > 0) {
                for (int i = 0; i < D3D9_MAX_VB; i++) if (!g_d3d9_vb[i].used) { idx = i; break; }
            }
            uint32_t obj = 0u;
            if (idx >= 0) {
                D3D9Buffer *b = &g_d3d9_vb[idx];
                memset(b, 0, sizeof(*b));
                b->used = 1; b->refs = 1;
                b->type = D3D9_TYPE_VB;
                b->length = len < 16u ? 16u : len;
                b->usage = usage; b->fvf_or_format = fvf; b->pool = pool;
                b->data_ptr = d3d9_guest_alloc(b->length);
                b->dirty = 1;
                b->revision = ++g_d3d9_buffer_seq;
                b->obj = D3D9_VB_BASE + (uint32_t)idx * D3D9_RES_STRIDE;
                d3d9_init_res_obj(b->obj, D3D9_TYPE_VB, (uint32_t)idx);
                obj = b->obj;
            } else {
                static int vb_full_logs = 0;
                if (++vb_full_logs <= 8) {
                    int live = 0, retired = 0, held = 0;
                    for (int i = 0; i < D3D9_MAX_VB; i++) {
                        const D3D9Buffer *b = &g_d3d9_vb[i];
                        if (!b->used) continue;
                        live++;
                        if (b->retired) retired++;
                        if (b->refs > 0) held++;
                    }
                    log_line("D3D9 CreateVertexBuffer(%u bytes) FAILED: vertex buffer pool full "
                             "(%d/%d used, %d retired, %d refs>0)\n",
                             len, live, (int)D3D9_MAX_VB, retired, held);
                }
            }
            if (out) gw32(out, obj);
            if (obj) {
                static int vb_logs = 0;
                if (++vb_logs <= 8) log_line("D3D9 CreateVertexBuffer(%u bytes, fvf=0x%08X) -> 0x%08X\n", len, fvf, obj);
            }
            com_ret(c, 6u, obj ? 0u : 0x8007000Eu);
            return 1;
        }
        case 27u: {
            uint32_t len = com_arg(c, 0), usage = com_arg(c, 1), fmt = com_arg(c, 2);
            uint32_t pool = com_arg(c, 3), out = com_arg(c, 4);
            int idx = -1;
            for (int i = 0; i < D3D9_MAX_IB; i++) if (!g_d3d9_ib[i].used) { idx = i; break; }
            if (idx < 0 && d3d9_reclaim_retired_ibs() > 0) {
                for (int i = 0; i < D3D9_MAX_IB; i++) if (!g_d3d9_ib[i].used) { idx = i; break; }
            }
            uint32_t obj = 0u;
            if (idx >= 0) {
                D3D9Buffer *b = &g_d3d9_ib[idx];
                memset(b, 0, sizeof(*b));
                b->used = 1; b->refs = 1;
                b->type = D3D9_TYPE_IB;
                b->length = len < 16u ? 16u : len;
                b->usage = usage; b->fvf_or_format = fmt; b->pool = pool;
                b->data_ptr = d3d9_guest_alloc(b->length);
                b->dirty = 1;
                b->revision = ++g_d3d9_buffer_seq;
                b->obj = D3D9_IB_BASE + (uint32_t)idx * D3D9_RES_STRIDE;
                d3d9_init_res_obj(b->obj, D3D9_TYPE_IB, (uint32_t)idx);
                obj = b->obj;
            } else {
                static int ib_full_logs = 0;
                if (++ib_full_logs <= 8) {
                    int live = 0, retired = 0, held = 0;
                    for (int i = 0; i < D3D9_MAX_IB; i++) {
                        const D3D9Buffer *b = &g_d3d9_ib[i];
                        if (!b->used) continue;
                        live++;
                        if (b->retired) retired++;
                        if (b->refs > 0) held++;
                    }
                    log_line("D3D9 CreateIndexBuffer(%u bytes) FAILED: index buffer pool full "
                             "(%d/%d used, %d retired, %d refs>0)\n",
                             len, live, (int)D3D9_MAX_IB, retired, held);
                }
            }
            if (out) gw32(out, obj);
            if (obj) {
                static int ib_logs = 0;
                if (++ib_logs <= 8) log_line("D3D9 CreateIndexBuffer(%u bytes, fmt=%u) -> 0x%08X\n", len, fmt, obj);
            }
            com_ret(c, 6u, obj ? 0u : 0x8007000Eu);
            return 1;
        }
        case 28u: {
            uint32_t w = com_arg(c, 0), h = com_arg(c, 1), fmt = com_arg(c, 2);
            uint32_t out = com_arg(c, 6);
            uint32_t obj = d3d9_create_surface_resource(w, h, fmt, 1u, 0u, 0u, 0u, 0u, 0, 0);
            if (out) gw32(out, obj);
            log_line("D3D9 CreateRenderTarget(%ux%u fmt=%u) -> 0x%08X\n", w, h, fmt, obj);
            com_ret(c, 8u, obj ? 0u : 0x8007000Eu);
            return 1;
        }
        case 29u: {
            uint32_t w = com_arg(c, 0), h = com_arg(c, 1), fmt = com_arg(c, 2);
            uint32_t out = com_arg(c, 6);
            uint32_t obj = d3d9_create_surface_resource(w, h, fmt, 2u, 0u, 0u, 0u, 0u, 1, 0);
            if (out) gw32(out, obj);
            log_line("D3D9 CreateDepthStencilSurface(%ux%u fmt=%u) -> 0x%08X\n", w, h, fmt, obj);
            com_ret(c, 8u, obj ? 0u : 0x8007000Eu);
            return 1;
        }
        case 30u: {
            static int logs = 0;
            if (logs++ < 8) {
                log_line("D3D9 UpdateSurface src=0x%08X srcRect=0x%08X dst=0x%08X dstRect=0x%08X\n",
                         com_arg(c, 0), com_arg(c, 1), com_arg(c, 2), com_arg(c, 3));
            }
            com_ret(c, 4u, 0u);
            return 1;  /* UpdateSurface */
        }
        case 31u: {
            uint32_t src_obj = com_arg(c, 0), dst_obj = com_arg(c, 1);
            static int logs = 0;
            if (logs++ < 8) {
                log_line("D3D9 UpdateTexture src=0x%08X dst=0x%08X\n", src_obj, dst_obj);
            }
            D3D9Texture *s = d3d9_tex_from_obj(src_obj);
            D3D9Texture *t = d3d9_tex_from_obj(dst_obj);
            if (s && t && s != t) {
                if (s->rgba_override && s->rgba && s->rgba_w == t->width && s->rgba_h == t->height) {
                    size_t tb = (size_t)t->width * t->height * 4u;
                    uint8_t *buf = (uint8_t *)realloc(t->rgba, tb);
                    if (buf) {
                        t->rgba = buf;
                        t->rgba_w = t->width;
                        t->rgba_h = t->height;
                        memcpy(t->rgba, s->rgba, tb);
                        t->rgba_override = 1;
                        t->dirty = 0;
                        t->rgba_revision = ++g_d3d9_rgba_revision_seq;
                    }
                } else if (s->data_ptr && t->data_ptr) {
                    uint32_t n = s->byte_size < t->byte_size ? s->byte_size : t->byte_size;
                    if (n > 0u && guest_ok(s->data_ptr, n) && guest_ok(t->data_ptr, n)) {
                        memcpy(guest_base() + t->data_ptr, guest_base() + s->data_ptr, n);
                        t->dirty = 1;
                        t->rgba_override = 0;
                    }
                }
            }
            com_ret(c, 2u, 0u);
            return 1;
        }
        case 32u: {
            static int logs = 0;
            if (logs++ < 8) {
                log_line("D3D9 GetRenderTargetData src=0x%08X dst=0x%08X\n",
                         com_arg(c, 0), com_arg(c, 1));
            }
            com_ret(c, 2u, 0u);
            return 1;  /* GetRenderTargetData */
        }
        case 33u: com_ret(c, 2u, 0u); return 1;  /* GetFrontBufferData */
        case 34u: {
            static int logs = 0;
            if (logs++ < 8) {
                log_line("D3D9 StretchRect src=0x%08X srcRect=0x%08X dst=0x%08X dstRect=0x%08X filter=%u\n",
                         com_arg(c, 0), com_arg(c, 1), com_arg(c, 2), com_arg(c, 3), com_arg(c, 4));
            }
            com_ret(c, 5u, 0u);
            return 1;  /* StretchRect */
        }
        case 35u: {
            static int logs = 0;
            if (logs++ < 8) {
                log_line("D3D9 ColorFill surf=0x%08X rect=0x%08X color=0x%08X\n",
                         com_arg(c, 0), com_arg(c, 1), com_arg(c, 2));
            }
            com_ret(c, 3u, 0u);
            return 1;  /* ColorFill */
        }
        case 36u: {
            uint32_t w = com_arg(c, 0), h = com_arg(c, 1), fmt = com_arg(c, 2);
            uint32_t pool = com_arg(c, 3), out = com_arg(c, 4);
            uint32_t obj = d3d9_create_surface_resource(w, h, fmt, 0u, pool, 0u, 0u, 0u, 0, 0);
            if (out) gw32(out, obj);
            com_ret(c, 6u, obj ? 0u : 0x8007000Eu);
            return 1;
        }
        case 37u: {
            uint32_t idx = com_arg(c, 0), surf = com_arg(c, 1);
            static int rt_logs = 0;
            if (rt_logs < 12) {
                rt_logs++;
                log_line("D3D9 SetRenderTarget idx=%u surf=0x%08X p=%d d=%u\n",
                         idx, surf, g_d3d9_present_count, g_d3d9_frame_draw_count);
            }
            if (idx == 0u) {
                d->render_target_obj = surf ? surf : d->backbuffer_obj;
                D3D9Surface *s = d3d9_surf_from_obj(d->render_target_obj);
                if (s && s->width > 0u && s->height > 0u) {
                    d->viewport[0] = 0u; d->viewport[1] = 0u;
                    d->viewport[2] = s->width; d->viewport[3] = s->height;
                }
            }
            com_ret(c, 2u, 0u);
            return 1;
        }
        case 38u: {
            uint32_t idx = com_arg(c, 0), out = com_arg(c, 1);
            if (out) gw32(out, idx == 0u ? d->render_target_obj : 0u);
            com_ret(c, 2u, 0u);
            return 1;
        }
        case 39u: {
            d->depth_obj = com_arg(c, 0);
            static int ds_logs = 0;
            if (ds_logs < 16) {
                ds_logs++;
                log_line("D3D9 SetDepthStencilSurface surf=0x%08X p=%d d=%u\n",
                         d->depth_obj, g_d3d9_present_count, g_d3d9_frame_draw_count);
            }
            com_ret(c, 1u, 0u);
            return 1;
        }
        case 40u: { uint32_t out = com_arg(c, 0); if (out) gw32(out, d->depth_obj); com_ret(c, 1u, 0u); return 1; }
        case 41u: d->in_scene = 1; com_ret(c, 0u, 0u); return 1;
        case 42u: d->in_scene = 0; com_ret(c, 0u, 0u); return 1;
        case 43u: {
            uint32_t flags = com_arg(c, 2);
            uint32_t color = com_arg(c, 3);
            float z = grf32(c->gpr[REG_ESP] + 8u + 4u * 4u);
            uint32_t stencil = com_arg(c, 5);
            if (g_d3d9_clear_logs < 24 || g_d3d9_present_count == 24) {
                g_d3d9_clear_logs++;
                log_line("D3D9 Clear(flags=0x%X color=0x%08X z=%.3f stencil=%u) draws_so_far=%u p=%d\n",
                         flags, color, z, stencil, g_d3d9_frame_draw_count, g_d3d9_present_count);
            }
            if (g_d3d9_frame_draw_count == 0u) {
                /* Start-of-frame clear: keep the colour as the fallback pass
                 * clear and record a target-aware clear marker too, so clears
                 * to render targets (shadow passes) are honoured. */
                if (flags & 1u) d->clear_color = color;
                d3d9_append_clear_marker(flags, color, z, stencil);
            } else if (flags != 0u) {
                /* Mid-frame clear: keep earlier draws and split the Metal frame. */
                d3d9_append_clear_marker(flags, color, z, stencil);
            }
            com_ret(c, 6u, 0u);
            return 1;
        }
        case 44u: {
            uint32_t type = com_arg(c, 0), mp = com_arg(c, 1);
            float m[16];
            read_matrix(mp, m);
            if (type == 2u) memcpy(d->view, m, sizeof(m));
            else if (type == 3u) memcpy(d->proj, m, sizeof(m));
            else if (type == 256u || type == 257u || type == 258u || type == 259u) memcpy(d->world, m, sizeof(m));
            else if (type >= 16u && type <= 23u) memcpy(d->tex_matrix[type - 16u], m, sizeof(m));
            com_ret(c, 2u, 0u);
            return 1;
        }
        case 45u: {
            uint32_t type = com_arg(c, 0), out = com_arg(c, 1);
            const float *m = d->world;
            if (type == 2u) m = d->view;
            else if (type == 3u) m = d->proj;
            else if (type >= 16u && type <= 23u) m = d->tex_matrix[type - 16u];
            if (out) for (int i = 0; i < 16; i++) gwf32(out + (uint32_t)i * 4u, m[i]);
            com_ret(c, 2u, 0u);
            return 1;
        }
        case 46u: {
            uint32_t type = com_arg(c, 0), mp = com_arg(c, 1);
            float mat[16];
            read_matrix(mp, mat);
            float *dst = d->world;
            if (type == 2u) dst = d->view;
            else if (type == 3u) dst = d->proj;
            else if (type >= 16u && type <= 23u) dst = d->tex_matrix[type - 16u];
            float tmp[16];
            mat_mul(tmp, dst, mat);
            memcpy(dst, tmp, sizeof(tmp));
            com_ret(c, 2u, 0u);
            return 1;
        }
        case 47u: {
            uint32_t p = com_arg(c, 0);
            if (p && guest_ok(p, 24u)) {
                d->viewport[0] = gr32(p + 0u);
                d->viewport[1] = gr32(p + 4u);
                d->viewport[2] = gr32(p + 8u);
                d->viewport[3] = gr32(p + 12u);
                d->viewport_minz = grf32(p + 16u);
                d->viewport_maxz = grf32(p + 20u);
            }
            com_ret(c, 1u, 0u);
            return 1;
        }
        case 48u: {
            uint32_t p = com_arg(c, 0);
            if (p && guest_ok(p, 24u)) {
                gw32(p + 0u, d->viewport[0]);
                gw32(p + 4u, d->viewport[1]);
                gw32(p + 8u, d->viewport[2]);
                gw32(p + 12u, d->viewport[3]);
                gwf32(p + 16u, d->viewport_minz);
                gwf32(p + 20u, d->viewport_maxz);
            }
            com_ret(c, 1u, 0u);
            return 1;
        }
        /* 49 = SetMaterial, 50 = GetMaterial (0.15.6): the game passed a
         * D3DMATERIAL9 pointer at slot 49 and the missing-call path returned a
         * safe default. Keep the material and log it once. */
        case 49u: {
            uint32_t p = com_arg(c, 0);
            if (p && guest_ok(p, 68u)) {
                for (int i = 0; i < 17; i++) d->material[i] = grf32(p + (uint32_t)i * 4u);
                d->material_set = 1;
                if (!g_d3d9_material_logged) {
                    g_d3d9_material_logged = 1;
                    log_line("D3D9 SetMaterial(diffuse=%.3f,%.3f,%.3f,%.3f) -> ok\n",
                             d->material[0], d->material[1], d->material[2], d->material[3]);
                }
            }
            com_ret(c, 1u, 0u);
            return 1;
        }
        case 50u: {
            uint32_t p = com_arg(c, 0);
            if (p && guest_ok(p, 68u)) {
                for (int i = 0; i < 17; i++) gwf32(p + (uint32_t)i * 4u, d->material[i]);
            }
            com_ret(c, 1u, 0u);
            return 1;
        }
        case 51u: com_ret(c, 2u, 0u); return 1;  /* SetLight */
        case 52u: {                               /* GetLight */
            uint32_t out = com_arg(c, 1);
            if (out && guest_ok(out, 104u)) gzero(out, 104u);
            com_ret(c, 2u, 0u);
            return 1;
        }
        case 53u: com_ret(c, 2u, 0u); return 1;  /* LightEnable */
        case 54u: {                               /* GetLightEnable */
            uint32_t out = com_arg(c, 1);
            if (out) gw32(out, 0u);
            com_ret(c, 2u, 0u);
            return 1;
        }
        case 55u: com_ret(c, 2u, 0u); return 1;  /* SetClipPlane */
        case 56u: {                               /* GetClipPlane */
            uint32_t out = com_arg(c, 1);
            if (out && guest_ok(out, 16u)) gzero(out, 16u);
            com_ret(c, 2u, 0u);
            return 1;
        }
        case 57u: {
            uint32_t st = com_arg(c, 0), val = com_arg(c, 1);
            if (st < 512u) d->render_state[st] = val;
            com_ret(c, 2u, 0u);
            return 1;
        }
        case 58u: {
            uint32_t st = com_arg(c, 0), out = com_arg(c, 1);
            if (out) gw32(out, st < 512u ? d->render_state[st] : 0u);
            com_ret(c, 2u, 0u);
            return 1;
        }
        case 59u: { /* CreateStateBlock(Type, ppSB): start from the current device state */
            uint32_t btype = com_arg(c, 0);
            uint32_t out = com_arg(c, 1);
            D3D9StateBlock *sb = d3d9_sb_new(btype);
            uint32_t obj = sb ? sb->obj : 0u;
            if (sb) {
                d3d9_sb_capture(sb);
                g_d3d9_sb_created_count++;
                if (g_d3d9_sb_logs < 24) {
                    g_d3d9_sb_logs++;
                    log_line("D3D9 CreateStateBlock(type=%u) -> 0x%08X\n", btype, obj);
                }
            }
            if (out) gw32(out, obj);
            com_ret(c, 2u, obj ? 0u : 0x8007000Eu);
            return 1;
        }
        case 60u: { /* BeginStateBlock(): remember the state changes start from */
            if (!g_d3d9_sb_rec_base) g_d3d9_sb_rec_base = (D3D9StateSnapshot *)malloc(sizeof(D3D9StateSnapshot));
            if (g_d3d9_sb_rec_base) d3d9_sb_snapshot_save(g_d3d9_sb_rec_base);
            g_d3d9_sb_recording = 1;
            com_ret(c, 0u, 0u);
            return 1;
        }
        case 61u: { /* EndStateBlock(ppSB): block holds the fields changed since Begin */
            uint32_t out = com_arg(c, 0);
            D3D9StateBlock *sb = d3d9_sb_new(0u);
            uint32_t obj = sb ? sb->obj : 0u;
            if (sb) {
                if (!sb->snap) sb->snap = (D3D9StateSnapshot *)malloc(sizeof(D3D9StateSnapshot));
                if (sb->snap) {
                    d3d9_sb_snapshot_save(sb->snap);
                    sb->has_snap = 1;
                    if (g_d3d9_sb_recording && g_d3d9_sb_rec_base) {
                        sb->from_record = 1;
                        sb->changed = (uint8_t *)calloc((size_t)D3D9_SB_FIELD_COUNT, 1u);
                    }
                }
                if (sb->from_record && sb->changed) {
                    for (int f = 0; f < D3D9_SB_FIELD_COUNT; f++) {
                        const D3D9SbField *fd = &g_d3d9_sb_fields[f];
                        if (memcmp((const uint8_t *)sb->snap + fd->snap_off,
                                   (const uint8_t *)g_d3d9_sb_rec_base + fd->snap_off, fd->size) != 0)
                            sb->changed[f] = 1;
                    }
                }
                g_d3d9_sb_recording = 0;
                g_d3d9_sb_recorded_count++;
                if (g_d3d9_sb_logs < 24) {
                    g_d3d9_sb_logs++;
                    log_line("D3D9 EndStateBlock() -> 0x%08X recorded=%d\n", obj, sb->from_record);
                }
            }
            if (out) gw32(out, obj);
            com_ret(c, 1u, obj ? 0u : 0x8007000Eu);
            return 1;
        }
        case 62u: com_ret(c, 1u, 0u); return 1;  /* SetClipStatus */
        case 63u: {                               /* GetClipStatus */
            uint32_t out = com_arg(c, 0);
            if (out && guest_ok(out, 8u)) gzero(out, 8u);
            com_ret(c, 1u, 0u);
            return 1;
        }
        case 64u: {
            uint32_t st = com_arg(c, 0), out = com_arg(c, 1);
            uint32_t v = 0u;
            if (st < 16u) v = d->textures[st];
            else if (st >= 256u && st <= 260u) v = d->vs_textures[st - 256u];
            if (out) gw32(out, v);
            g_d3d9_gettex_calls++;
            if (g_d3d9_gettex_logs < 8) {
                g_d3d9_gettex_logs++;
                D3D9Texture *t = d3d9_tex_from_obj(v);
                log_line("D3D9 GetTexture stage=%u -> 0x%08X \"%s\" p=%d d=%u\n",
                         st, v, t && t->name[0] ? t->name : "-",
                         g_d3d9_present_count, g_d3d9_frame_draw_count);
            }
            com_ret(c, 2u, 0u);
            return 1;
        }
        case 65u: {
            uint32_t st = com_arg(c, 0), val = com_arg(c, 1);
            uint32_t old = 0u;
            if (st < 16u) { old = d->textures[st]; d->textures[st] = val; }
            else if (st >= 256u && st <= 260u) { old = d->vs_textures[st - 256u]; d->vs_textures[st - 256u] = val; }
            if (old != val && (st < 8u || (st >= 256u && st <= 260u)) &&
                (g_d3d9_tex_set_logs < 400 ||
                 (g_d3d9_present_count >= 23 && g_d3d9_present_count <= 25 && g_d3d9_tex_diag_logs < 1800))) {
                g_d3d9_tex_set_logs++;
                g_d3d9_tex_diag_logs++;
                D3D9Texture *nt = d3d9_tex_from_obj(val);
                D3D9Texture *ot = d3d9_tex_from_obj(old);
                log_line("D3D9 SetTexture stage=%u tex=0x%08X \"%s\" %ux%u%s (was 0x%08X \"%s\") p=%d d=%u\n",
                         st, val, nt && nt->name[0] ? nt->name : "-",
                         nt ? nt->width : 0u, nt ? nt->height : 0u,
                         (val && !nt) ? " missing" : "",
                         old, ot && ot->name[0] ? ot->name : "-",
                         g_d3d9_present_count, g_d3d9_frame_draw_count);
            }
            com_ret(c, 2u, 0u);
            return 1;
        }
        case 66u: {
            uint32_t st = com_arg(c, 0), ty = com_arg(c, 1), out = com_arg(c, 2);
            uint32_t v = (st < 8u && ty < 32u) ? d->tex_stage_state[st][ty] : 0u;
            if (out) gw32(out, v);
            g_d3d9_gettss_calls++;
            if (g_d3d9_gettss_logs < 8) {
                g_d3d9_gettss_logs++;
                log_line("D3D9 GetTextureStageState stage=%u type=%u -> 0x%X p=%d d=%u\n",
                         st, ty, v, g_d3d9_present_count, g_d3d9_frame_draw_count);
            }
            com_ret(c, 3u, 0u);
            return 1;
        }
        case 67u: {
            uint32_t st = com_arg(c, 0), ty = com_arg(c, 1), val = com_arg(c, 2);
            uint32_t old = (st < 8u && ty < 32u) ? d->tex_stage_state[st][ty] : 0xFFFFFFFFu;
            if (st < 8u && ty < 32u) d->tex_stage_state[st][ty] = val;
            if (st <= 2u && old != val && g_d3d9_tss_logs < 64) {
                g_d3d9_tss_logs++;
                log_line("D3D9 SetTextureStageState stage=%u type=%u val=0x%X\n", st, ty, val);
            }
            com_ret(c, 3u, 0u);
            return 1;
        }
        case 68u: {
            uint32_t st = com_arg(c, 0), ty = com_arg(c, 1), out = com_arg(c, 2);
            uint32_t v = 0u;
            if (st < 16u && ty < 16u) v = d->sampler_state[st][ty];
            else if (st >= 256u && st <= 260u && ty < 16u) v = d->vs_sampler_state[st - 256u][ty];
            if (out) gw32(out, v);
            com_ret(c, 3u, 0u);
            return 1;
        }
        case 69u: {
            uint32_t st = com_arg(c, 0), ty = com_arg(c, 1), val = com_arg(c, 2);
            if (st < 16u && ty < 16u) d->sampler_state[st][ty] = val;
            else if (st >= 256u && st <= 260u && ty < 16u) d->vs_sampler_state[st - 256u][ty] = val;
            com_ret(c, 3u, 0u);
            return 1;
        }
        case 70u: { uint32_t out = com_arg(c, 0); if (out) gw32(out, 1u); com_ret(c, 1u, 0u); return 1; }
        case 71u: com_ret(c, 2u, 0u); return 1;  /* SetPaletteEntries */
        case 72u: {                               /* GetPaletteEntries */
            uint32_t out = com_arg(c, 1);
            if (out && guest_ok(out, 1024u)) gzero(out, 1024u);
            com_ret(c, 2u, 0u);
            return 1;
        }
        case 73u: com_ret(c, 1u, 0u); return 1;  /* SetCurrentTexturePalette */
        case 74u: {                               /* GetCurrentTexturePalette */
            uint32_t out = com_arg(c, 0);
            if (out) gw32(out, 0u);
            com_ret(c, 1u, 0u);
            return 1;
        }
        case 75u: {                               /* SetScissorRect */
            uint32_t p = com_arg(c, 0);
            if (p && guest_ok(p, 16u)) {
                d->scissor[0] = (int32_t)gr32(p + 0u);
                d->scissor[1] = (int32_t)gr32(p + 4u);
                d->scissor[2] = (int32_t)gr32(p + 8u);
                d->scissor[3] = (int32_t)gr32(p + 12u);
                d->scissor_set = 1;
            }
            com_ret(c, 1u, 0u);
            return 1;
        }
        case 76u: {                               /* GetScissorRect */
            uint32_t out = com_arg(c, 0);
            if (out && guest_ok(out, 16u)) {
                gw32(out + 0u, (uint32_t)d->scissor[0]);
                gw32(out + 4u, (uint32_t)d->scissor[1]);
                gw32(out + 8u, (uint32_t)d->scissor[2]);
                gw32(out + 12u, (uint32_t)d->scissor[3]);
            }
            com_ret(c, 1u, 0u);
            return 1;
        }
        case 77u: com_ret(c, 1u, 0u); return 1;
        case 78u: com_ret(c, 0u, 0u); return 1;
        case 79u: com_ret(c, 1u, 0u); return 1;
        case 80u: com_ret(c, 0u, 0u); return 1;
        case 81u: {
            uint32_t prim = com_arg(c, 0), start = com_arg(c, 1), count = com_arg(c, 2);
            d3d9_emit_primitive(d, prim & 0x1Fu, count, start, 0, NULL, 0, 0u, 0u);
            com_ret(c, 3u, 0u);
            return 1;
        }
        case 82u: {
            uint32_t prim = com_arg(c, 0), base = com_arg(c, 1), start_idx = com_arg(c, 4), count = com_arg(c, 5);
            D3D9Buffer *ib = d3d9_ib_from_obj(d->ib_obj);
            D3D9IndexSource is;
            memset(&is, 0, sizeof(is));
            is.indexed = 1;
            is.ib_obj = d->ib_obj;
            if (ib) {
                is.ib_data_ptr = ib->data_ptr;
                is.ib_length = ib->length;
                is.index_format = (ib->fvf_or_format == 102u) ? 102u : 101u;
                is.ib_revision = ib->revision;
            }
            is.start_index = start_idx;
            is.base_vertex = (int32_t)base;
            d3d9_emit_primitive(d, prim & 0x1Fu, count, 0u, 1, &is, 0, 0u, 0u);
            com_ret(c, 6u, 0u);
            return 1;
        }
        case 83u: {
            uint32_t prim = com_arg(c, 0), count = com_arg(c, 1), data = com_arg(c, 2), stride = com_arg(c, 3);
            d3d9_emit_primitive(d, prim & 0x1Fu, count, 0u, 0, NULL, 1, data, stride);
            com_ret(c, 4u, 0u);
            return 1;
        }
        case 84u: {
            uint32_t prim = com_arg(c, 0), count = com_arg(c, 3), ip = com_arg(c, 4);
            uint32_t ifmt = com_arg(c, 5), vp = com_arg(c, 6), stride = com_arg(c, 7);
            D3D9IndexSource is;
            memset(&is, 0, sizeof(is));
            is.indexed = 1;
            is.up_index_base = ip;
            is.index_format = (ifmt == 102u) ? 102u : 101u;
            is.start_index = 0u;
            is.base_vertex = 0;
            d3d9_emit_primitive(d, prim & 0x1Fu, count, 0u, 1, &is, 1, vp, stride);
            com_ret(c, 8u, 0u);
            return 1;
        }
        case 85u: com_ret(c, 6u, 0u); return 1;  /* ProcessVertices */
        case 86u: {
            uint32_t pElems = com_arg(c, 0), out = com_arg(c, 1);
            int idx = -1;
            for (int i = 0; i < D3D9_MAX_VDECL; i++) if (!g_d3d9_vdecl[i].used) { idx = i; break; }
            uint32_t obj = 0u;
            if (idx >= 0) {
                D3D9VDecl *v = &g_d3d9_vdecl[idx];
                memset(v, 0, sizeof(*v));
                v->used = 1; v->refs = 1;
                for (int i = 0; i < 16; i++) {
                    uint32_t b = pElems + (uint32_t)i * 8u;
                    if (!guest_ok(b, 8u)) break;
                    uint16_t stream = rd16g(b + 0u);
                    if ((stream & 0xFFu) == 0xFFu) break;
                    v->elems[v->count].stream = (uint8_t)stream;
                    v->elems[v->count].offset = rd16g(b + 2u);
                    v->elems[v->count].type = gr8g(b + 4u);
                    v->elems[v->count].method = gr8g(b + 5u);
                    v->elems[v->count].usage = gr8g(b + 6u);
                    v->elems[v->count].usage_index = gr8g(b + 7u);
                    v->count++;
                }
                v->obj = D3D9_VDECL_BASE + (uint32_t)idx * D3D9_RES_STRIDE;
                d3d9_init_res_obj(v->obj, D3D9_TYPE_VDECL, (uint32_t)idx);
                obj = v->obj;
            }
            if (out) gw32(out, obj);
            com_ret(c, 2u, obj ? 0u : 0x8007000Eu);
            return 1;
        }
        case 87u: d->vdecl_obj = com_arg(c, 0); d->fvf = 0u; com_ret(c, 1u, 0u); return 1;
        case 88u: { uint32_t out = com_arg(c, 0); if (out) gw32(out, d->vdecl_obj); com_ret(c, 1u, 0u); return 1; }
        case 89u: d->fvf = com_arg(c, 0); d->vdecl_obj = 0u; com_ret(c, 1u, 0u); return 1;
        case 90u: { uint32_t out = com_arg(c, 0); if (out) gw32(out, d->fvf); com_ret(c, 1u, 0u); return 1; }
        case 91u: case 106u: {
            uint32_t tokptr = com_arg(c, 0), out = com_arg(c, 1);
            uint32_t count = d3d9_dev_read_token_count(tokptr);
            int is_vs = (slot == 91u);
            int maxn = is_vs ? D3D9_MAX_VS : D3D9_MAX_PS;
            int idx = -1;
            uint32_t obj = 0u;
            for (int i = 0; i < maxn; i++) {
                D3D9Shader *s = is_vs ? &g_d3d9_vs[i] : &g_d3d9_ps[i];
                if (!s->used) { idx = i; break; }
            }
            if (idx >= 0 && count > 0u) {
                D3D9Shader *s = is_vs ? &g_d3d9_vs[idx] : &g_d3d9_ps[idx];
                memset(s, 0, sizeof(*s));
                s->used = 1; s->refs = 1; s->token_count = count;
                uint32_t bytes = count * 4u;
                s->tokens_ptr = d3d9_guest_alloc(bytes);
                if (s->tokens_ptr && guest_ok(tokptr, bytes) && guest_ok(s->tokens_ptr, bytes)) {
                    memcpy(guest_base() + s->tokens_ptr, guest_base() + tokptr, bytes);
                    const uint32_t *toks = (const uint32_t *)(guest_base() + s->tokens_ptr);
                    if (is_vs)
                        d3d9_apply_shader_def_defaults(toks, count, d->vs_const_f, 256u,
                                                       &d->vs_const_serial);
                    else
                        d3d9_apply_shader_def_defaults(toks, count, d->ps_const_f, 224u,
                                                       &d->ps_const_serial);
                }
                s->obj = (is_vs ? D3D9_VS_BASE : D3D9_PS_BASE) + (uint32_t)idx * D3D9_RES_STRIDE;
                d3d9_init_res_obj(s->obj, is_vs ? D3D9_TYPE_VS : D3D9_TYPE_PS, (uint32_t)idx);
                obj = s->obj;
                static int vs_logs = 0, ps_logs = 0;
                if (is_vs && ++vs_logs <= 4) log_line("D3D9 CreateVertexShader(%u tokens) -> 0x%08X\n", count, obj);
                if (!is_vs && ++ps_logs <= 4) log_line("D3D9 CreatePixelShader(%u tokens) -> 0x%08X\n", count, obj);
            }
            if (out) gw32(out, obj);
            com_ret(c, 2u, obj ? 0u : 0x8007000Eu);
            return 1;
        }
        case 92u: {
            uint32_t old = d->vs_obj;
            d->vs_obj = com_arg(c, 0);
            if (old != d->vs_obj && g_d3d9_shader_set_logs < 32) {
                g_d3d9_shader_set_logs++;
                log_line("D3D9 SetVertexShader vs=0x%08X\n", d->vs_obj);
            }
            com_ret(c, 1u, 0u);
            return 1;
        }
        case 93u: { uint32_t out = com_arg(c, 0); if (out) gw32(out, d->vs_obj); com_ret(c, 1u, 0u); return 1; }
        case 94u: {
            uint32_t start = com_arg(c, 0), ptr = com_arg(c, 1), cnt = com_arg(c, 2);
            for (uint32_t i = 0u; i < cnt * 4u && (size_t)start * 4u + i < sizeof(d->vs_const_f) / sizeof(float); i++) {
                d->vs_const_f[start * 4u + i] = grf32(ptr + i * 4u);
            }
            d->vs_const_serial++;
            com_ret(c, 3u, 0u);
            return 1;
        }
        case 95u: {
            uint32_t start = com_arg(c, 0), out = com_arg(c, 1), cnt = com_arg(c, 2);
            for (uint32_t i = 0u; i < cnt * 4u; i++) {
                float v = 0.0f;
                if ((size_t)start * 4u + i < sizeof(d->vs_const_f) / sizeof(float)) v = d->vs_const_f[start * 4u + i];
                gwf32(out + i * 4u, v);
            }
            com_ret(c, 3u, 0u);
            return 1;
        }
        case 96u: {
            uint32_t start = com_arg(c, 0), ptr = com_arg(c, 1), cnt = com_arg(c, 2);
            for (uint32_t i = 0u; i < cnt && start + i < 16u; i++) {
                uint32_t b = (start + i) * 4u;
                for (uint32_t k = 0u; k < 4u; k++) d->vs_const_i[b + k] = (int32_t)gr32(ptr + (i * 4u + k) * 4u);
            }
            com_ret(c, 3u, 0u);
            return 1;
        }
        case 97u: {
            uint32_t start = com_arg(c, 0), out = com_arg(c, 1), cnt = com_arg(c, 2);
            for (uint32_t i = 0u; i < cnt && start + i < 16u; i++) {
                uint32_t b = (start + i) * 4u;
                for (uint32_t k = 0u; k < 4u; k++) gw32(out + (i * 4u + k) * 4u, (uint32_t)d->vs_const_i[b + k]);
            }
            com_ret(c, 3u, 0u);
            return 1;
        }
        case 98u: {
            uint32_t start = com_arg(c, 0), ptr = com_arg(c, 1), cnt = com_arg(c, 2);
            for (uint32_t i = 0u; i < cnt && start + i < 16u; i++) d->vs_const_b[start + i] = gr32(ptr + i * 4u) ? 1 : 0;
            com_ret(c, 3u, 0u);
            return 1;
        }
        case 99u: {
            uint32_t start = com_arg(c, 0), out = com_arg(c, 1), cnt = com_arg(c, 2);
            for (uint32_t i = 0u; i < cnt && start + i < 16u; i++) gw32(out + i * 4u, (uint32_t)d->vs_const_b[start + i]);
            com_ret(c, 3u, 0u);
            return 1;
        }
        case 100u: {
            uint32_t stream = com_arg(c, 0) & 15u;
            d->stream_vb[stream] = com_arg(c, 1);
            d->stream_offset[stream] = com_arg(c, 2);
            d->stream_stride[stream] = com_arg(c, 3);
            com_ret(c, 4u, 0u);
            return 1;
        }
        case 101u: {
            uint32_t stream = com_arg(c, 0) & 15u;
            uint32_t ppvb = com_arg(c, 1), poff = com_arg(c, 2), pstr = com_arg(c, 3);
            if (ppvb) gw32(ppvb, d->stream_vb[stream]);
            if (poff) gw32(poff, d->stream_offset[stream]);
            if (pstr) gw32(pstr, d->stream_stride[stream]);
            com_ret(c, 4u, 0u);
            return 1;
        }
        case 102u: com_ret(c, 2u, 0u); return 1;
        case 103u: {
            uint32_t out = com_arg(c, 1);
            if (out) gw32(out, 0u);
            com_ret(c, 2u, 0u);
            return 1;
        }
        case 104u: d->ib_obj = com_arg(c, 0); com_ret(c, 1u, 0u); return 1;
        case 105u: { uint32_t out = com_arg(c, 0); if (out) gw32(out, d->ib_obj); com_ret(c, 1u, 0u); return 1; }
        case 107u: {
            uint32_t old = d->ps_obj;
            d->ps_obj = com_arg(c, 0);
            if (old != d->ps_obj && g_d3d9_shader_set_logs < 32) {
                g_d3d9_shader_set_logs++;
                log_line("D3D9 SetPixelShader ps=0x%08X\n", d->ps_obj);
            }
            com_ret(c, 1u, 0u);
            return 1;
        }
        case 108u: { uint32_t out = com_arg(c, 0); if (out) gw32(out, d->ps_obj); com_ret(c, 1u, 0u); return 1; }
        case 109u: {
            uint32_t start = com_arg(c, 0), ptr = com_arg(c, 1), cnt = com_arg(c, 2);
            for (uint32_t i = 0u; i < cnt * 4u && (size_t)start * 4u + i < sizeof(d->ps_const_f) / sizeof(float); i++) {
                d->ps_const_f[start * 4u + i] = grf32(ptr + i * 4u);
            }
            d->ps_const_serial++;
            com_ret(c, 3u, 0u);
            return 1;
        }
        case 110u: {
            uint32_t start = com_arg(c, 0), out = com_arg(c, 1), cnt = com_arg(c, 2);
            for (uint32_t i = 0u; i < cnt * 4u; i++) {
                float v = 0.0f;
                if ((size_t)start * 4u + i < sizeof(d->ps_const_f) / sizeof(float)) v = d->ps_const_f[start * 4u + i];
                gwf32(out + i * 4u, v);
            }
            com_ret(c, 3u, 0u);
            return 1;
        }
        case 111u: {
            uint32_t start = com_arg(c, 0), ptr = com_arg(c, 1), cnt = com_arg(c, 2);
            for (uint32_t i = 0u; i < cnt && start + i < 16u; i++) {
                uint32_t b = (start + i) * 4u;
                for (uint32_t k = 0u; k < 4u; k++) d->ps_const_i[b + k] = (int32_t)gr32(ptr + (i * 4u + k) * 4u);
            }
            com_ret(c, 3u, 0u);
            return 1;
        }
        case 112u: {
            uint32_t start = com_arg(c, 0), out = com_arg(c, 1), cnt = com_arg(c, 2);
            for (uint32_t i = 0u; i < cnt && start + i < 16u; i++) {
                uint32_t b = (start + i) * 4u;
                for (uint32_t k = 0u; k < 4u; k++) gw32(out + (i * 4u + k) * 4u, (uint32_t)d->ps_const_i[b + k]);
            }
            com_ret(c, 3u, 0u);
            return 1;
        }
        case 113u: {
            uint32_t start = com_arg(c, 0), ptr = com_arg(c, 1), cnt = com_arg(c, 2);
            for (uint32_t i = 0u; i < cnt && start + i < 16u; i++) d->ps_const_b[start + i] = gr32(ptr + i * 4u) ? 1 : 0;
            com_ret(c, 3u, 0u);
            return 1;
        }
        case 114u: {
            uint32_t start = com_arg(c, 0), out = com_arg(c, 1), cnt = com_arg(c, 2);
            for (uint32_t i = 0u; i < cnt && start + i < 16u; i++) gw32(out + i * 4u, (uint32_t)d->ps_const_b[start + i]);
            com_ret(c, 3u, 0u);
            return 1;
        }
        case 115u: com_ret(c, 3u, 0u); return 1;  /* DrawRectPatch */
        case 116u: com_ret(c, 3u, 0u); return 1;  /* DrawTriPatch */
        case 117u: com_ret(c, 1u, 0u); return 1;  /* DeletePatch */
        case 118u: {
            uint32_t qtype = com_arg(c, 0), out = com_arg(c, 1);
            int idx = -1;
            for (int i = 0; i < D3D9_MAX_QUERY; i++) if (!g_d3d9_query[i].used) { idx = i; break; }
            uint32_t obj = 0u;
            if (idx >= 0) {
                g_d3d9_query[idx].used = 1;
                g_d3d9_query[idx].refs = 1;
                g_d3d9_query[idx].qtype = qtype;
                g_d3d9_query[idx].serial = ++g_d3d9_query_serial_seq;
                g_d3d9_query[idx].birth_serial = g_d3d9_query[idx].serial;
                g_d3d9_query[idx].result_serial = 0u;
                g_d3d9_query[idx].issued = 0u;
                g_d3d9_query[idx].issued_present = 0u;
                g_d3d9_query[idx].last_val = 0u;
                g_d3d9_query[idx].obj = D3D9_QUERY_BASE + (uint32_t)idx * D3D9_RES_STRIDE;
                d3d9_init_res_obj(g_d3d9_query[idx].obj, D3D9_TYPE_QUERY, (uint32_t)idx);
                obj = g_d3d9_query[idx].obj;
            } else {
                static int g_query_pool_full_logs = 0;
                if (g_query_pool_full_logs < 4) {
                    g_query_pool_full_logs++;
                    log_line("D3D9 CreateQuery: pool full (%d queries live)\n", D3D9_MAX_QUERY);
                }
            }
            if (out) gw32(out, obj);
            com_ret(c, 2u, obj ? 0u : 0x8007000Eu);
            return 1;
        }
        default: break;
    }
    if (slot < 119u) {
        d3d9_missing("IDirect3DDevice9", slot, c);
        uint32_t nargs = kD3d9DevNargs[slot];
        uint32_t ret = 0u;
        if (slot == 13u || slot == 14u || slot == 24u || slot == 25u) ret = 0x80004001u;
        com_ret(c, nargs, ret);
        return 1;
    }
    return 0;
}

static int d3d9_direct3d_dispatch(CpuState *c, uint32_t slot) {
    switch (slot) {
        case 0u: {
            uint32_t riid = com_arg(c, 0), ppv = com_arg(c, 1);
            if (ppv) gw32(ppv, D3D9_OBJ);
            log_line("D3D9 IDirect3D9::QueryInterface(riid=0x%08X) -> this 0x%08X\n", riid, D3D9_OBJ);
            com_ret(c, 2u, 0u);
            return 1;
        }
        case 1u: log_line("D3D9 IDirect3D9::AddRef -> 1\n"); com_ret(c, 0u, 1u); return 1;
        case 2u: log_line("D3D9 IDirect3D9::Release -> 1\n"); com_ret(c, 0u, 1u); return 1;
        case 3u: com_ret(c, 1u, 0u); return 1;
        case 4u: com_ret(c, 0u, 1u); return 1;
        case 5u: {
            uint32_t p = com_arg(c, 2);
            uint32_t adapter = com_arg(c, 0);
            if (p && guest_ok(p, 1100u)) {
                gzero(p, 1100u);
                /* 0.16.57: report a 2006 high-end GPU (GeForce 7600 GT, the
                 * same preset the browser port uses for PC2 High) so the game
                 * does not fall back to its lowest texture/shader quality tier
                 * when it reads GfxDevicePerfs.txt. */
                static const char drv[] = "nvd3d9wrap.dll";
                static const char desc[] = "NVIDIA GeForce 7600 GT";
                static const char devname[] = "\\\\.\\DISPLAY1";
                for (size_t i = 0u; i < sizeof(drv); i++) gw8(p + (uint32_t)i, (uint8_t)drv[i]);
                for (size_t i = 0u; i < sizeof(desc); i++) gw8(p + 512u + (uint32_t)i, (uint8_t)desc[i]);
                for (size_t i = 0u; i < sizeof(devname); i++) gw8(p + 1024u + (uint32_t)i, (uint8_t)devname[i]);
                gw32(p + 1056u, 0x0006000Eu); /* DriverVersion low */
                gw32(p + 1060u, 0x000A23F0u); /* DriverVersion high */
                gw32(p + 1064u, 0x10DEu);     /* VendorId NVIDIA */
                gw32(p + 1068u, 0x0391u);     /* DeviceId GeForce 7600 GT */
                gw32(p + 1072u, 0u);          /* SubSysId */
                gw32(p + 1076u, 1u);          /* Revision */
            }
            log_line("D3D9 IDirect3D9::GetAdapterIdentifier(adapter=%u) -> NVIDIA GeForce 7600 GT (PC2 High)\n", adapter);
            com_ret(c, 3u, 0u);
            return 1;
        }
        case 6u: {
            uint32_t adapter = com_arg(c, 0), fmt = com_arg(c, 1);
            uint32_t mw[32], mh[32];
            uint32_t n = d3d9_mode_list(mw, mh);
            log_line("D3D9 IDirect3D9::GetAdapterModeCount(adapter=%u, format=%u) -> %u (first %ux%u)\n",
                     adapter, fmt, n, mw[0], mh[0]);
            com_ret(c, 2u, n);
            return 1;
        }
        case 7u: {
            uint32_t adapter = com_arg(c, 0), fmt = com_arg(c, 1), mode = com_arg(c, 2), p = com_arg(c, 3);
            uint32_t mw[32], mh[32];
            uint32_t n = d3d9_mode_list(mw, mh);
            if (mode < n) {
                if (p && guest_ok(p, 16u)) {
                    gw32(p + 0u, mw[mode]);
                    gw32(p + 4u, mh[mode]);
                    gw32(p + 8u, 60u);
                    gw32(p + 12u, fmt ? fmt : 22u);
                }
                log_line("D3D9 IDirect3D9::EnumAdapterModes(adapter=%u, format=%u, mode=%u) -> %ux%u@60\n",
                         adapter, fmt, mode, mw[mode], mh[mode]);
                com_ret(c, 4u, 0u);
            } else {
                log_line("D3D9 IDirect3D9::EnumAdapterModes(adapter=%u, format=%u, mode=%u) -> 0x8876086C\n",
                         adapter, fmt, mode);
                com_ret(c, 4u, 0x8876086Cu);
            }
            return 1;
        }
        case 8u: {
            uint32_t adapter = com_arg(c, 0), p = com_arg(c, 1);
            if (p && guest_ok(p, 16u)) {
                gw32(p + 0u, g_d3d9_display_w); gw32(p + 4u, g_d3d9_display_h);
                gw32(p + 8u, 60u); gw32(p + 12u, 22u);
            }
            log_line("D3D9 IDirect3D9::GetAdapterDisplayMode(adapter=%u) -> %ux%u@60\n",
                     adapter, g_d3d9_display_w, g_d3d9_display_h);
            com_ret(c, 2u, 0u);
            return 1;
        }
        case 9u: {
            uint32_t adapter = com_arg(c, 0), devtype = com_arg(c, 1);
            log_line("D3D9 IDirect3D9::CheckDeviceType(adapter=%u, type=%u) -> ok\n", adapter, devtype);
            com_ret(c, 5u, 0u);
            return 1;
        }
        case 10u: {
            uint32_t adapter = com_arg(c, 0), devtype = com_arg(c, 1);
            uint32_t usage = com_arg(c, 3), rtype = com_arg(c, 4), fmt = com_arg(c, 5);
            uint32_t hr = 0u;
            /* 0.16.60: shadows and dynamic reflections are enabled now:
             * 8-bit RGBA render-target textures (2D and cube faces), D3D9
             * depth-stencil shadow-map textures (D24S8 / D24X8 / D16 on 2D
             * textures) and the D3DFMT_NULL depth-only colour target are
             * available. Volume textures, cube depth textures, float render
             * targets and vendor depth FourCCs stay unsupported. */
            int rgba8 = (fmt == 21u || fmt == 22u || fmt == 32u || fmt == 33u);
            if (rtype == 4u) hr = 0x8876086Au;
            else if (fmt == 0x5A544E49u || fmt == 0x36314644u ||
                     fmt == 0x34324644u || fmt == 0x5A574152u) hr = 0x8876086Au;
            else if (usage & 2u) {
                /* Depth-stencil formats are supported both for depth surfaces
                 * (D3DRTYPE_SURFACE, rtype 1) and 2D depth textures (rtype 3).
                 * The game probes both when it picks its viewport depth buffer
                 * and its shadow map texture. */
                int depth_ok = ((rtype == 1u || rtype == 3u) &&
                                d3d9_format_is_depth(fmt));
                if (!depth_ok) hr = 0x8876086Au;
            } else if (usage & 1u) {
                if (rtype == 5u) {
                    if (!rgba8) hr = 0x8876086Au;
                } else if (rtype == 3u) {
                    if (!rgba8 && fmt != 0x4C4C554Eu) hr = 0x8876086Au;
                } else if (fmt >= 111u && fmt <= 116u) {
                    hr = 0x8876086Au;
                }
            }
            if (!g_d3d9_probe_logs[0]++ || hr != 0u) {
                log_line("D3D9 IDirect3D9::CheckDeviceFormat(adapter=%u, format=%u, usage=%u, rtype=%u, check=%u) -> %s\n",
                         adapter, com_arg(c, 2), usage, rtype, fmt,
                         hr ? "not available" : "ok");
            }
            com_ret(c, 6u, hr);
            return 1;
        }
        case 11u: {
            uint32_t q = com_arg(c, 5);
            uint32_t ms = com_arg(c, 4);
            if (q) gw32(q, 1u);
            uint32_t hr = ms <= 1u ? 0u : 0x8876086Au;
            if (!g_d3d9_probe_logs[1]++) log_line("D3D9 IDirect3D9::CheckDeviceMultiSampleType(type=%u) -> %s\n",
                                                  ms, hr ? "not available" : "ok (quality levels 1)");
            com_ret(c, 6u, hr);
            return 1;
        }
        case 12u: if (!g_d3d9_probe_logs[2]++) log_line("D3D9 IDirect3D9::CheckDepthStencilMatch -> ok\n"); com_ret(c, 5u, 0u); return 1;
        case 13u: log_line("D3D9 IDirect3D9::CheckDeviceFormatConversion -> ok\n"); com_ret(c, 4u, 0u); return 1;
        case 14u: {
            uint32_t adapter = com_arg(c, 0), devtype = com_arg(c, 1), p = com_arg(c, 2);
            d3d9_fill_caps(p);
            log_line("D3D9 IDirect3D9::GetDeviceCaps(adapter=%u, type=%u) -> caps 0x%08X\n", adapter, devtype, p);
            com_ret(c, 3u, 0u);
            return 1;
        }
        case 15u: {
            uint32_t adapter = com_arg(c, 0);
            log_line("D3D9 IDirect3D9::GetAdapterMonitor(adapter=%u) -> 0x00010001\n", adapter);
            com_ret(c, 1u, 0x00010001u);
            return 1;
        }
        case 16u: d3d9_create_device_impl(c); return 1;
        default: break;
    }
    if (slot < 17u) {
        d3d9_missing("IDirect3D9", slot, c);
        com_ret(c, 1u, 0u);
        return 1;
    }
    return 0;
}

static int d3d9_dispatch_impl(CpuState *c, uint32_t this_ptr, uint32_t slot) {
    uint32_t type = gr32(this_ptr + 8u);
    if (this_ptr == D3D9_OBJ && type == 0u) return d3d9_direct3d_dispatch(c, slot);
    if (this_ptr == D3D9_DEV_OBJ && type == 1u) return d3d9_device_dispatch(c, slot);
    int r = d3d9_resource_dispatch(c, this_ptr, slot);
    if (r) return r;
    r = d3d9_extra_resource_dispatch(c, this_ptr, slot);
    if (r) return r;
    return 0;
}



static uint32_t d3d9_st_call(uint32_t this_ptr, uint32_t slot, const uint32_t *args, int nargs) {
    CpuState c;
    memset(&c, 0, sizeof(c));
    uint32_t esp = 0x00300000u;
    gw32(esp, HOST_RETURN_ADDR);
    gw32(esp + 4u, this_ptr);
    for (int i = 0; i < nargs && i < 16; i++) gw32(esp + 8u + (uint32_t)i * 4u, args ? args[i] : 0u);
    c.gpr[REG_ESP] = esp;
    if (!tmnf_d3d9_dispatch_hle(&c, (uint8_t)(0x80u + slot))) return 0xFFFFFFFFu;
    return c.gpr[REG_EAX];
}

static void d3d9_put_vertex_fvf(uint32_t addr, float x, float y, float z,
                                uint32_t d3dcolor, float u, float v) {
    gwf32(addr + 0u, x);
    gwf32(addr + 4u, y);
    gwf32(addr + 8u, z);
    gw32(addr + 12u, d3dcolor);
    gwf32(addr + 16u, u);
    gwf32(addr + 20u, v);
}

static int d3d9_pixel_close(const uint8_t *buf, uint32_t w, uint32_t x, uint32_t y,
                            int er, int eg, int eb, int ea) {
    if (!buf || x >= w) return 0;
    const uint8_t *p = buf + ((size_t)y * w + x) * 4u;
    int dr = (int)p[0] - er; if (dr < 0) dr = -dr;
    int dg = (int)p[1] - eg; if (dg < 0) dg = -dg;
    int db = (int)p[2] - eb; if (db < 0) db = -db;
    int da = (int)p[3] - ea; if (da < 0) da = -da;
    return dr <= 16 && dg <= 16 && db <= 16 && da <= 16;
}

static const uint8_t *d3d9_pixel_ptr(const uint8_t *buf, uint32_t w, uint32_t x, uint32_t y) {
    if (!buf) return NULL;
    return buf + ((size_t)y * w + x) * 4u;
}

int tmnf_d3d9_self_test(char *log, size_t log_cap) {
    if (log && log_cap > 0u) log[0] = '\0';
    uint8_t *saved_base = g_tmnf_guest_base;
    uint32_t saved_size = g_tmnf_guest_size;
    uint32_t saved_heap = tmnf_win32_heap_mark();
    uint8_t *temp = NULL;
    const uint32_t temp_size = 128u * 1024u * 1024u;
    temp = (uint8_t *)calloc(1u, temp_size);
    if (temp) {
        g_tmnf_guest_base = temp;
        g_tmnf_guest_size = temp_size;
        /* The game's startup run leaves the guest heap cursor wherever it
         * spent it (mapped .pak files, D3D9 surfaces). Start the temp memory
         * heap at WIN32_HEAP_START. */
        tmnf_win32_heap_rewind(0u);
    } else if (!g_tmnf_guest_base) {
        if (log) snprintf(log, log_cap, "D3D9 synthetic draw FAIL: no guest memory");
        return 0;
    }
    int pass = 0;
    uint32_t draws = 0u, tris = 0u;
    uint8_t p_center[4] = {0,0,0,0}, p_tri[4] = {0,0,0,0}, p_bg[4] = {0,0,0,0};
    int have_capture = 0;
    uint32_t cap_w = 0u;
    int material_ok = 0;
    const char *stage = "vtable";

    d3d9_init_if_needed();
    (void)tmnf_d3d9_direct3d_create9(0x20u);
    int vtable_ok = (gr32(D3D9_OBJ + 0u) == D3D9_VTABLE &&
                     gr32(D3D9_VTABLE + 0u) == D3D9_STUB_BASE &&
                     gr32(D3D9_DEV_OBJ + 0u) == D3D9_DEV_VTABLE &&
                     gr32(D3D9_DEV_VTABLE + 0u) == D3D9_DEV_STUB &&
                     guest_ok(D3D9_STUB_BASE, 4u) &&
                     guest_base()[D3D9_STUB_BASE + 0u] == 0x0Fu &&
                     guest_base()[D3D9_STUB_BASE + 1u] == 0x3Fu &&
                     guest_base()[D3D9_STUB_BASE + 2u] == 0x80u &&
                     guest_base()[D3D9_STUB_BASE + 3u] == 0xC3u) ? 1 : 0;

    uint32_t outDev = 0x00310000u, pp = 0x00311000u;
    uint32_t outVB = 0x00310010u, vbDataPtr = 0x00310020u;
    uint32_t outIB = 0x00310030u, ibDataPtr = 0x00310040u;
    uint32_t outTex = 0x00310050u, lockedRect = 0x00310060u;
    uint32_t viewportPtr = 0x00310200u;
    gzero(0x00310000u, 0x400u);
    gw32(pp + 0u, 64u);
    gw32(pp + 4u, 64u);
    uint32_t a[8];
    a[0] = 0u; a[1] = 1u; a[2] = 0u; a[3] = 0x40u; a[4] = pp; a[5] = outDev;
    stage = "CreateDevice";
    (void)d3d9_st_call(D3D9_OBJ, 16u, a, 6);
    uint32_t dev = gr32(outDev);
    if (dev != D3D9_DEV_OBJ) goto done;

    stage = "CreateVertexBuffer";
    a[0] = 7u * 24u; a[1] = 0u; a[2] = 0x142u; a[3] = 0u; a[4] = outVB; a[5] = 0u;
    (void)d3d9_st_call(dev, 26u, a, 6);
    uint32_t vb_obj = gr32(outVB);
    if (!vb_obj) goto done;
    stage = "VB Lock";
    a[0] = 0u; a[1] = 0u; a[2] = vbDataPtr; a[3] = 0u;
    (void)d3d9_st_call(vb_obj, 11u, a, 4);
    uint32_t vb_data = gr32(vbDataPtr);
    if (!vb_data) goto done;
    {
        uint32_t base = vb_data;
        d3d9_put_vertex_fvf(base + 0u * 24u, -0.9375f, 0.0f, 0.5f, 0xFFFF0000u, 0.0f, 0.0f);
        d3d9_put_vertex_fvf(base + 1u * 24u, -0.5625f, 0.375f, 0.5f, 0xFFFF0000u, 0.0f, 0.0f);
        d3d9_put_vertex_fvf(base + 2u * 24u, -0.5625f, -0.375f, 0.5f, 0xFFFF0000u, 0.0f, 0.0f);
        d3d9_put_vertex_fvf(base + 3u * 24u, -0.5f, 0.5f, 0.5f, 0xFFFFFFFFu, 0.0f, 0.0f);
        d3d9_put_vertex_fvf(base + 4u * 24u,  0.5f, 0.5f, 0.5f, 0xFFFFFFFFu, 1.0f, 0.0f);
        d3d9_put_vertex_fvf(base + 5u * 24u,  0.5f, -0.5f, 0.5f, 0xFFFFFFFFu, 1.0f, 1.0f);
        d3d9_put_vertex_fvf(base + 6u * 24u, -0.5f, -0.5f, 0.5f, 0xFFFFFFFFu, 0.0f, 1.0f);
    }
    (void)d3d9_st_call(vb_obj, 12u, NULL, 0);

    stage = "CreateIndexBuffer";
    a[0] = 12u; a[1] = 0u; a[2] = 101u; a[3] = 0u; a[4] = outIB; a[5] = 0u;
    (void)d3d9_st_call(dev, 27u, a, 6);
    uint32_t ib_obj = gr32(outIB);
    if (!ib_obj) goto done;
    stage = "IB Lock";
    a[0] = 0u; a[1] = 0u; a[2] = ibDataPtr; a[3] = 0u;
    (void)d3d9_st_call(ib_obj, 11u, a, 4);
    uint32_t ib_data = gr32(ibDataPtr);
    if (!ib_data) goto done;
    {
        static const uint16_t idx[6] = { 3u, 4u, 5u, 3u, 5u, 6u };
        for (int i = 0; i < 6; i++) gw16g(ib_data + (uint32_t)i * 2u, idx[i]);
    }
    (void)d3d9_st_call(ib_obj, 12u, NULL, 0);

    stage = "CreateTexture";
    a[0] = 8u; a[1] = 8u; a[2] = 1u; a[3] = 0u; a[4] = 21u; a[5] = 0u; a[6] = outTex; a[7] = 0u;
    (void)d3d9_st_call(dev, 23u, a, 8);
    uint32_t tex_obj = gr32(outTex);
    if (!tex_obj) goto done;
    stage = "Texture LockRect";
    a[0] = 0u; a[1] = lockedRect; a[2] = 0u; a[3] = 0u;
    (void)d3d9_st_call(tex_obj, 19u, a, 4);
    uint32_t tex_bits = gr32(lockedRect + 4u);
    if (!tex_bits) goto done;
    for (uint32_t i = 0u; i < 64u; i++) gw32(tex_bits + i * 4u, 0xFF00FF00u);
    a[0] = 0u;
    (void)d3d9_st_call(tex_obj, 20u, a, 1);

    /* 0.15.6: slot 49 (SetMaterial) and slot 50 (GetMaterial) are real calls;
     * earlier the game's SetMaterial hit the missing-call default. */
    {
        uint32_t matIn = 0x00310300u, matOut = 0x00310380u;
        gzero(matIn, 68u);
        gzero(matOut, 68u);
        gwf32(matIn + 0u, 0.25f); gwf32(matIn + 4u, 0.5f);
        gwf32(matIn + 8u, 0.75f); gwf32(matIn + 12u, 1.0f);
        uint32_t miss_before = g_d3d9_missing_total;
        a[0] = matIn;
        (void)d3d9_st_call(dev, 49u, a, 1);
        a[0] = matOut;
        (void)d3d9_st_call(dev, 50u, a, 1);
        material_ok = (g_d3d9_missing_total == miss_before &&
                       grf32(matOut + 0u) == 0.25f && grf32(matOut + 4u) == 0.5f &&
                       grf32(matOut + 8u) == 0.75f && grf32(matOut + 12u) == 1.0f) ? 1 : 0;
    }

    a[0] = 0u; a[1] = vb_obj; a[2] = 0u; a[3] = 24u;
    (void)d3d9_st_call(dev, 100u, a, 4);
    a[0] = 0x142u;
    (void)d3d9_st_call(dev, 89u, a, 1);
    a[0] = ib_obj;
    (void)d3d9_st_call(dev, 104u, a, 1);
    gw32(viewportPtr + 0u, 0u); gw32(viewportPtr + 4u, 0u);
    gw32(viewportPtr + 8u, 64u); gw32(viewportPtr + 12u, 64u);
    gwf32(viewportPtr + 16u, 0.0f); gwf32(viewportPtr + 20u, 1.0f);
    a[0] = viewportPtr; (void)d3d9_st_call(dev, 47u, a, 1);
    a[0] = 1u; a[1] = 0u; a[2] = 1u; a[3] = 0xFF0000FFu; a[4] = 0x3F800000u; a[5] = 0u;
    (void)d3d9_st_call(dev, 43u, a, 6);
    (void)d3d9_st_call(dev, 41u, NULL, 0);
    a[0] = 4u; a[1] = 0u; a[2] = 1u;
    (void)d3d9_st_call(dev, 81u, a, 3);
    a[0] = 0u; a[1] = tex_obj;
    (void)d3d9_st_call(dev, 65u, a, 2);
    a[0] = 0u; a[1] = 1u; a[2] = 3u; (void)d3d9_st_call(dev, 69u, a, 3);
    a[0] = 0u; a[1] = 2u; a[2] = 3u; (void)d3d9_st_call(dev, 69u, a, 3);
    a[0] = 0u; a[1] = 5u; a[2] = 2u; (void)d3d9_st_call(dev, 69u, a, 3);
    a[0] = 0u; a[1] = 6u; a[2] = 2u; (void)d3d9_st_call(dev, 69u, a, 3);
    a[0] = 4u; a[1] = 0u; a[2] = 0u; a[3] = 7u; a[4] = 0u; a[5] = 2u;
    (void)d3d9_st_call(dev, 82u, a, 6);
    (void)d3d9_st_call(dev, 42u, NULL, 0);
    draws = g_d3d9_frame_draw_count;
    g_d3d9_capture_next = 1;
    stage = "Present/capture";
    a[0] = 0u; a[1] = 0u; a[2] = 0u; a[3] = 0u;
    (void)d3d9_st_call(dev, 17u, a, 4);
    if (g_d3d9_capture && g_d3d9_capture_w >= 64u && g_d3d9_capture_h >= 64u) {
        have_capture = 1;
        cap_w = g_d3d9_capture_w;
        const uint8_t *pc = d3d9_pixel_ptr(g_d3d9_capture, cap_w, 32u, 32u);
        const uint8_t *pt = d3d9_pixel_ptr(g_d3d9_capture, cap_w, 6u, 32u);
        const uint8_t *pb = d3d9_pixel_ptr(g_d3d9_capture, cap_w, 56u, 56u);
        if (pc) memcpy(p_center, pc, 4u);
        if (pt) memcpy(p_tri, pt, 4u);
        if (pb) memcpy(p_bg, pb, 4u);
        int ok_c = d3d9_pixel_close(g_d3d9_capture, cap_w, 32u, 32u, 0, 255, 0, 255);
        int ok_t = d3d9_pixel_close(g_d3d9_capture, cap_w, 6u, 32u, 255, 0, 0, 255);
        int ok_b = d3d9_pixel_close(g_d3d9_capture, cap_w, 56u, 56u, 0, 0, 255, 255);
        tris = 0u;
        for (uint32_t i = 0u; i < draws && i < g_d3d9_metal_draw_cap; i++) {
            tris += g_d3d9_metal_draws[i].vertex_count / 3u;
        }
        pass = (draws >= 2u && tris >= 3u && ok_c && ok_t && ok_b && vtable_ok && material_ok) ? 1 : 0;
    }
done:
    if (log && log_cap > 0u) {
        if (have_capture) {
            snprintf(log, log_cap,
                     "D3D9 synthetic draw %s: centre(32,32)=(%u,%u,%u,%u) tri(6,32)=(%u,%u,%u,%u) bg(56,56)=(%u,%u,%u,%u) draws=%u triangles=%u vtable=%s material=%s",
                     pass ? "PASS" : "FAIL",
                     p_center[0], p_center[1], p_center[2], p_center[3],
                     p_tri[0], p_tri[1], p_tri[2], p_tri[3],
                     p_bg[0], p_bg[1], p_bg[2], p_bg[3], draws, tris,
                     vtable_ok ? "ok" : "bad", material_ok ? "ok" : "bad");
        } else {
            snprintf(log, log_cap,
                     "D3D9 synthetic draw FAIL at %s: no Metal readback (draws=%u, cap_w=%u, heap_before=0x%08X heap_now=0x%08X)",
                     stage, draws, cap_w, saved_heap, tmnf_win32_heap_mark());
        }
    }
    if (temp) {
        g_tmnf_guest_base = saved_base;
        g_tmnf_guest_size = saved_size;
        tmnf_win32_heap_rewind(saved_heap);
        free(temp);
    }
    return pass;
}

/* 0.15.9 follow-up: dispatch a D3D9 vtable slot with the real COM stack
 * layout ([esp]=ret, [esp+4]=this, [esp+8...]=args) and report eax/esp. */
static int d3d9_test_call(CpuState *c, uint32_t this_ptr, uint32_t slot,
                          const uint32_t *args, uint32_t nargs,
                          uint32_t *eax_out, uint32_t *esp_out) {
    const uint32_t e = 0x00100000u;
    gzero(e, 0x40u + nargs * 4u);
    gw32(e, 0x00001000u);
    gw32(e + 4u, this_ptr);
    for (uint32_t i = 0u; i < nargs; i++) gw32(e + 8u + i * 4u, args ? args[i] : 0u);
    memset(c, 0, sizeof(*c));
    c->gpr[REG_ESP] = e;
    int h = tmnf_d3d9_dispatch_hle(c, (uint8_t)(0x80u + slot));
    if (eax_out) *eax_out = c->gpr[REG_EAX];
    if (esp_out) *esp_out = c->gpr[REG_ESP];
    return h;
}

/* 0.15.9 (freemilk 10): every IDirect3DDevice9 call must pop exactly its
 * stdcall arguments and set its out pointers. CreateQuery (slot 118) takes
 * two args (type, ppQuery); the game's query pointer came back NULL once
 * the small query pool filled up (Release never freed a slot) and the game
 * called Issue on NULL at 0x0098B7E8. This self-test checks CreateQuery's
 * stack balance and out pointer, filling the pool + a proper failure
 * return, release/reuse, and the other device slots fixed in this step. */
int tmnf_d3d9_device_dispatch_self_test(char *log, size_t log_cap) {
    if (log && log_cap > 0u) log[0] = '\0';
    uint8_t *saved_base = g_tmnf_guest_base;
    uint32_t saved_size = g_tmnf_guest_size;
    uint32_t saved_heap = tmnf_win32_heap_mark();
    const uint32_t temp_size = 128u * 1024u * 1024u;
    uint8_t *temp = (uint8_t *)calloc(1u, temp_size);
    if (temp) {
        g_tmnf_guest_base = temp;
        g_tmnf_guest_size = temp_size;
        tmnf_win32_heap_rewind(0u);
    } else if (!g_tmnf_guest_base) {
        if (log && log_cap > 0u) snprintf(log, log_cap, "D3D9 device dispatch self-test FAIL: no guest memory");
        return 0;
    }
    (void)tmnf_d3d9_direct3d_create9(0x20u);

    const uint32_t e = 0x00100000u;
    CpuState c;
    uint32_t a[16];
    memset(a, 0, sizeof(a));
    uint32_t eax = 0u, esp = 0u;

    int query_ok = 0, pool_ok = 0, release_ok = 0, reuse_ok = 0, create_ok = 0;
    uint32_t made = 0u, fail_hr = 0u;
    int fail_null = 0;
    uint32_t *qptrs = (uint32_t *)malloc(sizeof(uint32_t) * D3D9_MAX_QUERY);

    /* CreateQuery(D3DQUERYTYPE_OCCLUSION, &out) with two arguments. */
    uint32_t out_q = 0x00310000u;
    gw32(out_q, 0xDEADBEEFu);
    a[0] = 9u; a[1] = out_q;
    int h = d3d9_test_call(&c, D3D9_DEV_OBJ, 118u, a, 2u, &eax, &esp);
    uint32_t qobj = gr32(out_q);
    if (h && eax == 0u && esp == e + 16u && qobj != 0u && guest_ok(qobj, 16u) &&
        gr32(qobj + 4u) == D3D9_MAGIC && gr32(qobj + 8u) == D3D9_TYPE_QUERY) {
        int listed = 0;
        for (int i = 0; i < D3D9_MAX_QUERY; i++) {
            if (g_d3d9_query[i].used && g_d3d9_query[i].obj == qobj && g_d3d9_query[i].qtype == 9u) { listed = 1; break; }
        }
        if (listed) {
            /* query->Issue(D3DISSUE_END): slot 6 takes one argument. */
            a[0] = 1u;
            int h2 = d3d9_test_call(&c, qobj, 6u, a, 1u, &eax, &esp);
            if (h2 && eax == 0u && esp == e + 12u) {
                /* Release the query: slot 2 takes no args and frees the slot. */
                int h3 = d3d9_test_call(&c, qobj, 2u, NULL, 0u, &eax, &esp);
                query_ok = (h3 && eax == 0u && esp == e + 8u) ? 1 : 0;
            }
        }
    }

    /* Fill the whole query pool: each creation must set *out and balance
     * esp; the next one must fail (not S_OK) and set *out to 0. */
    if (qptrs) {
        uint32_t out_pool = 0x00310010u;
        int all_ok = 1;
        for (uint32_t i = 0u; i < D3D9_MAX_QUERY; i++) {
            gw32(out_pool, 0xDEADBEEFu);
            a[0] = 9u; a[1] = out_pool;
            h = d3d9_test_call(&c, D3D9_DEV_OBJ, 118u, a, 2u, &eax, &esp);
            uint32_t Obj = gr32(out_pool);
            if (!h || eax != 0u || esp != e + 16u || Obj == 0u ||
                gr32(Obj + 8u) != D3D9_TYPE_QUERY) { all_ok = 0; break; }
            qptrs[made++] = Obj;
        }
        if (all_ok && made == D3D9_MAX_QUERY) {
            gw32(out_pool, 0xDEADBEEFu);
            a[0] = 9u; a[1] = out_pool;
            h = d3d9_test_call(&c, D3D9_DEV_OBJ, 118u, a, 2u, &eax, &esp);
            fail_hr = eax;
            fail_null = (gr32(out_pool) == 0u) ? 1 : 0;
            pool_ok = (h && eax != 0u && fail_null && esp == e + 16u) ? 1 : 0;
        }
        /* Release all queries, then one more CreateQuery must succeed. */
        release_ok = (made > 0u) ? 1 : 0;
        for (uint32_t i = 0u; i < made; i++) {
            h = d3d9_test_call(&c, qptrs[i], 2u, NULL, 0u, &eax, &esp);
            if (!h || eax != 0u || esp != e + 8u) { release_ok = 0; break; }
        }
        if (release_ok) {
            uint32_t out_reuse = 0x00310020u;
            gw32(out_reuse, 0u);
            a[0] = 8u; a[1] = out_reuse;
            h = d3d9_test_call(&c, D3D9_DEV_OBJ, 118u, a, 2u, &eax, &esp);
            uint32_t q2 = gr32(out_reuse);
            reuse_ok = (h && eax == 0u && esp == e + 16u && q2 != 0u &&
                        gr32(q2 + 8u) == D3D9_TYPE_QUERY) ? 1 : 0;
            if (reuse_ok) (void)d3d9_test_call(&c, q2, 2u, NULL, 0u, &eax, &esp);
        }
        free(qptrs);
    }

    /* Device slots fixed in this step: no out pointers here, only the exact
     * argument pop count and S_OK (ShowCursor returns its previous state). */
    static const struct { uint32_t slot, nargs, eax; } kSimpleSlots[] = {
        {10u, 3u, 0u}, {11u, 3u, 0u}, {12u, 1u, 1u}, {30u, 4u, 0u}, {31u, 2u, 0u},
        {32u, 2u, 0u}, {33u, 2u, 0u}, {34u, 5u, 0u}, {35u, 3u, 0u}, {51u, 2u, 0u},
        {53u, 2u, 0u}, {55u, 2u, 0u}, {62u, 1u, 0u}, {71u, 2u, 0u}, {73u, 1u, 0u},
        {75u, 1u, 0u}, {85u, 6u, 0u}, {115u, 3u, 0u}, {116u, 3u, 0u}, {117u, 1u, 0u},
    };
    int simple_ok = 1;
    for (size_t i = 0u; i < sizeof(kSimpleSlots) / sizeof(kSimpleSlots[0]); i++) {
        memset(a, 0, sizeof(a));
        h = d3d9_test_call(&c, D3D9_DEV_OBJ, kSimpleSlots[i].slot, a, kSimpleSlots[i].nargs, &eax, &esp);
        if (!h || eax != kSimpleSlots[i].eax ||
            esp != e + (2u + kSimpleSlots[i].nargs) * 4u) { simple_ok = 0; break; }
    }

    /* Out-parameter slots must write their output and pop exact args. */
    int outs_ok = 1;
    {
        uint32_t pLight = 0x00310100u, pEnable = 0x00310200u, pPlane = 0x00310300u;
        uint32_t pClip = 0x00310400u, pPal = 0x00310500u, pCurPal = 0x00310600u, pRect = 0x00310700u;
        gzero(pLight, 104u); gzero(pEnable, 8u); gzero(pPlane, 16u);
        gzero(pClip, 8u); gzero(pPal, 1024u); gzero(pCurPal, 4u); gzero(pRect, 16u);
        memset(a, 0xEE, sizeof(a));
        a[0] = 0u; a[1] = pLight;
        if (!d3d9_test_call(&c, D3D9_DEV_OBJ, 52u, a, 2u, &eax, &esp) || eax != 0u ||
            esp != e + 16u || gr32(pLight) != 0u || gr32(pLight + 100u) != 0u) outs_ok = 0;
        memset(a, 0, sizeof(a)); a[0] = 0u; a[1] = pEnable;
        if (!d3d9_test_call(&c, D3D9_DEV_OBJ, 54u, a, 2u, &eax, &esp) || eax != 0u ||
            esp != e + 16u || gr32(pEnable) != 0u) outs_ok = 0;
        memset(a, 0, sizeof(a)); a[0] = 0u; a[1] = pPlane;
        if (!d3d9_test_call(&c, D3D9_DEV_OBJ, 56u, a, 2u, &eax, &esp) || eax != 0u ||
            esp != e + 16u || gr32(pPlane) != 0u || gr32(pPlane + 12u) != 0u) outs_ok = 0;
        memset(a, 0, sizeof(a)); a[0] = pClip;
        if (!d3d9_test_call(&c, D3D9_DEV_OBJ, 63u, a, 1u, &eax, &esp) || eax != 0u ||
            esp != e + 12u || gr32(pClip) != 0u || gr32(pClip + 4u) != 0u) outs_ok = 0;
        memset(a, 0, sizeof(a)); a[0] = 0u; a[1] = pPal;
        if (!d3d9_test_call(&c, D3D9_DEV_OBJ, 72u, a, 2u, &eax, &esp) || eax != 0u ||
            esp != e + 16u || gr32(pPal) != 0u || gr32(pPal + 1020u) != 0u) outs_ok = 0;
        memset(a, 0, sizeof(a)); a[0] = pCurPal;
        if (!d3d9_test_call(&c, D3D9_DEV_OBJ, 74u, a, 1u, &eax, &esp) || eax != 0u ||
            esp != e + 12u || gr32(pCurPal) != 0u) outs_ok = 0;
        memset(a, 0, sizeof(a)); a[0] = pRect;
        if (!d3d9_test_call(&c, D3D9_DEV_OBJ, 76u, a, 1u, &eax, &esp) || eax != 0u ||
            esp != e + 12u || gr32(pRect) != 0u || gr32(pRect + 4u) != 0u ||
            gr32(pRect + 8u) != 800u || gr32(pRect + 12u) != 600u) outs_ok = 0;
    }

    /* Creation slots that fail (E_NOTIMPL) must still pop all args and zero
     * the out pointer; the ones that succeed must return a real object. */
    int creates_ok = 1;
    {
        uint32_t out = 0x00310800u;
        gw32(out, 0xDEADBEEFu); memset(a, 0, sizeof(a)); a[1] = out;
        if (!d3d9_test_call(&c, D3D9_DEV_OBJ, 13u, a, 2u, &eax, &esp) ||
            eax != 0x80004001u || esp != e + 16u || gr32(out) != 0u) creates_ok = 0;
        gw32(out, 0xDEADBEEFu); memset(a, 0, sizeof(a)); a[1] = out;
        if (!d3d9_test_call(&c, D3D9_DEV_OBJ, 14u, a, 2u, &eax, &esp) ||
            eax != 0x80004001u || esp != e + 16u || gr32(out) != 0u) creates_ok = 0;
        gw32(out, 0xDEADBEEFu); memset(a, 0, sizeof(a)); a[7] = out;
        if (!d3d9_test_call(&c, D3D9_DEV_OBJ, 24u, a, 9u, &eax, &esp) ||
            eax != 0x80004001u || esp != e + 44u || gr32(out) != 0u) creates_ok = 0;
        gw32(out, 0xDEADBEEFu); memset(a, 0, sizeof(a)); a[5] = out;
        if (!d3d9_test_call(&c, D3D9_DEV_OBJ, 25u, a, 7u, &eax, &esp) ||
            eax != 0u || esp != e + 36u || gr32(out) == 0u ||
            gr32(gr32(out) + 8u) != D3D9_TYPE_CUBE) creates_ok = 0;

        gw32(out, 0u); memset(a, 0, sizeof(a)); a[0] = 1u; a[1] = out;
        if (!d3d9_test_call(&c, D3D9_DEV_OBJ, 59u, a, 2u, &eax, &esp) ||
            eax != 0u || esp != e + 16u || gr32(out) == 0u ||
            gr32(gr32(out) + 8u) != D3D9_TYPE_STATEMB) creates_ok = 0;
        gw32(out, 0u); memset(a, 0, sizeof(a)); a[0] = out;
        if (!d3d9_test_call(&c, D3D9_DEV_OBJ, 61u, a, 1u, &eax, &esp) ||
            eax != 0u || esp != e + 12u || gr32(out) == 0u ||
            gr32(gr32(out) + 8u) != D3D9_TYPE_STATEMB) creates_ok = 0;

        uint32_t pElems = 0x00310A00u;
        gzero(pElems, 16u);
        gw8(pElems + 0u, 0xFFu);
        gw8(pElems + 4u, 17u);
        gw32(out, 0u); memset(a, 0, sizeof(a)); a[0] = pElems; a[1] = out;
        if (!d3d9_test_call(&c, D3D9_DEV_OBJ, 86u, a, 2u, &eax, &esp) ||
            eax != 0u || esp != e + 16u || gr32(out) == 0u ||
            gr32(gr32(out) + 8u) != D3D9_TYPE_VDECL) creates_ok = 0;

        gw32(out, 0u); memset(a, 0, sizeof(a));
        a[0] = 4u; a[1] = 4u; a[2] = 21u; a[6] = out;
        if (!d3d9_test_call(&c, D3D9_DEV_OBJ, 28u, a, 8u, &eax, &esp) ||
            eax != 0u || esp != e + 40u || gr32(out) == 0u ||
            gr32(gr32(out) + 8u) != D3D9_TYPE_SURF) creates_ok = 0;
        gw32(out, 0u); memset(a, 0, sizeof(a));
        a[0] = 4u; a[1] = 4u; a[2] = 75u; a[6] = out;
        if (!d3d9_test_call(&c, D3D9_DEV_OBJ, 29u, a, 8u, &eax, &esp) ||
            eax != 0u || esp != e + 40u || gr32(out) == 0u ||
            gr32(gr32(out) + 8u) != D3D9_TYPE_SURF) creates_ok = 0;
        gw32(out, 0u); memset(a, 0, sizeof(a));
        a[0] = 4u; a[1] = 4u; a[2] = 21u; a[4] = out;
        if (!d3d9_test_call(&c, D3D9_DEV_OBJ, 36u, a, 6u, &eax, &esp) ||
            eax != 0u || esp != e + 32u || gr32(out) == 0u ||
            gr32(gr32(out) + 8u) != D3D9_TYPE_SURF) creates_ok = 0;
    }

    create_ok = simple_ok && outs_ok && creates_ok;
    int pass = (query_ok && pool_ok && release_ok && reuse_ok && create_ok) ? 1 : 0;
    if (log && log_cap > 0u) {
        snprintf(log, log_cap,
                 "D3D9 device dispatch self-test %s: query_ok=%d pool_ok=%d made=%u fail_hr=0x%08X "
                 "fail_null=%d release_ok=%d reuse_ok=%d simple_ok=%d outs_ok=%d creates_ok=%d",
                 pass ? "PASS" : "FAIL", query_ok, pool_ok, made, fail_hr,
                 fail_null, release_ok, reuse_ok, simple_ok, outs_ok, creates_ok);
    }
    d3d9_reset_state();
    if (temp) {
        g_tmnf_guest_base = saved_base;
        g_tmnf_guest_size = saved_size;
        tmnf_win32_heap_rewind(saved_heap);
        free(temp);
    }
    return pass;
}

/* 0.16.7: shader-pipeline self-tests. Sets up a 64x64 D3D9 device, creates a
 * vs_2_0 vertex shader, draws a fullscreen triangle through DrawPrimitiveUP
 * and captures the Metal readback. The fixed-function path would show a
 * different pixel (red/blue), so a matching pixel proves the Metal vertex
 * shader pipeline drew the frame. */
static int d3d9_shader_test_case(int menu_case, char *log, size_t log_cap) {
    if (log && log_cap > 0u) log[0] = '\0';
    uint8_t *saved_base = g_tmnf_guest_base;
    uint32_t saved_size = g_tmnf_guest_size;
    uint32_t saved_heap = tmnf_win32_heap_mark();
    const uint32_t temp_size = 128u * 1024u * 1024u;
    uint8_t *temp = (uint8_t *)calloc(1u, temp_size);
    if (temp) {
        g_tmnf_guest_base = temp;
        g_tmnf_guest_size = temp_size;
        tmnf_win32_heap_rewind(0u);
    } else if (!g_tmnf_guest_base) {
        if (log && log_cap > 0u) snprintf(log, log_cap, "D3D9 shader self-test FAIL: no guest memory");
        return 0;
    }
    int pass = 0;
    int shader_ok = 0, hlsl_ok = 0, draw_ok = 0, pixel_ok = 0, bg_ok = 0;
    uint32_t shader_draws = 0u, shader_verts = 0u;
    uint8_t p_center[4] = {0,0,0,0}, p_bg[4] = {0,0,0,0};
    const char *stage = "init";
    d3d9_init_if_needed();
    (void)tmnf_d3d9_direct3d_create9(0x20u);
    uint32_t a[8];
    uint32_t outDev = 0x00310000u, pp = 0x00311000u;
    uint32_t outTex = 0x00310050u, lockedRect = 0x00310060u;
    uint32_t outVDecl = 0x00310010u, outShader = 0x00310020u;
    gzero(0x00310000u, 0x400u);
    gw32(pp + 0u, 64u);
    gw32(pp + 4u, 64u);
    memset(a, 0, sizeof(a));
    a[0] = 0u; a[1] = 1u; a[2] = 0u; a[3] = 0x40u; a[4] = pp; a[5] = outDev;
    stage = "CreateDevice";
    (void)d3d9_st_call(D3D9_OBJ, 16u, a, 6);
    uint32_t dev = gr32(outDev);
    if (dev != D3D9_DEV_OBJ) goto done;

    /* Pixel stage-0 texture: left column red, right column green. */
    stage = "CreateTexture0";
    memset(a, 0, sizeof(a));
    a[0] = 2u; a[1] = 2u; a[2] = 1u; a[3] = 0u; a[4] = 21u; a[5] = 0u; a[6] = outTex; a[7] = 0u;
    (void)d3d9_st_call(dev, 23u, a, 8);
    uint32_t tex0 = gr32(outTex);
    if (!tex0) goto done;
    memset(a, 0, sizeof(a));
    a[0] = 0u; a[1] = lockedRect; a[2] = 0u; a[3] = 0u;
    (void)d3d9_st_call(tex0, 19u, a, 4);
    uint32_t bits = gr32(lockedRect + 4u);
    if (!bits) goto done;
    gw32(bits + 0u, 0xFFFF0000u); gw32(bits + 4u, 0xFF00FF00u);
    gw32(bits + 8u, 0xFFFF0000u); gw32(bits + 12u, 0xFF00FF00u);
    a[0] = 0u; (void)d3d9_st_call(tex0, 20u, a, 1);

    /* Vertex sampler texture (stage 257 / s0): uniform (64,64,0,255). */
    stage = "CreateTextureVS";
    memset(a, 0, sizeof(a));
    a[0] = 2u; a[1] = 2u; a[2] = 1u; a[3] = 0u; a[4] = 21u; a[5] = 0u; a[6] = outTex; a[7] = 0u;
    (void)d3d9_st_call(dev, 23u, a, 8);
    uint32_t texv = gr32(outTex);
    if (!texv) goto done;
    memset(a, 0, sizeof(a));
    a[0] = 0u; a[1] = lockedRect; a[2] = 0u; a[3] = 0u;
    (void)d3d9_st_call(texv, 19u, a, 4);
    bits = gr32(lockedRect + 4u);
    if (!bits) goto done;
    for (uint32_t i = 0u; i < 4u; i++) gw32(bits + i * 4u, 0xFF404000u);
    a[0] = 0u; (void)d3d9_st_call(texv, 20u, a, 1);

    stage = "SetTexture";
    memset(a, 0, sizeof(a)); a[0] = 0u; a[1] = tex0; (void)d3d9_st_call(dev, 65u, a, 2);
    memset(a, 0, sizeof(a)); a[0] = 257u; a[1] = texv; (void)d3d9_st_call(dev, 65u, a, 2);
    /* Point sampling (1) and wrap addressing (1) on both stages. */
    static const struct { uint32_t stage, type, value; } kStates[] = {
        {0u, 1u, 1u}, {0u, 2u, 1u}, {0u, 5u, 1u}, {0u, 6u, 1u},
        {257u, 1u, 1u}, {257u, 2u, 1u}, {257u, 5u, 1u}, {257u, 6u, 1u},
    };
    for (size_t i = 0u; i < sizeof(kStates) / sizeof(kStates[0]); i++) {
        memset(a, 0, sizeof(a));
        a[0] = kStates[i].stage; a[1] = kStates[i].type; a[2] = kStates[i].value;
        (void)d3d9_st_call(dev, 69u, a, 3);
    }

    /* Declaration: POSITION FLOAT2 at 0, TEXCOORD0 FLOAT2 at 8, stride 16. */
    stage = "VertexDeclaration";
    uint32_t pe = 0x00320000u;
    gzero(pe, 24u);
    gw8(pe + 2u, 0u); gw8(pe + 4u, 1u); gw8(pe + 5u, 0u); gw8(pe + 6u, 0u); gw8(pe + 7u, 0u);
    gw8(pe + 10u, 8u); gw8(pe + 12u, 1u); gw8(pe + 13u, 0u); gw8(pe + 14u, 5u); gw8(pe + 15u, 0u);
    gw8(pe + 16u, 0xFFu); gw8(pe + 20u, 17u);
    memset(a, 0, sizeof(a)); a[0] = pe; a[1] = outVDecl;
    (void)d3d9_st_call(dev, 86u, a, 2);
    uint32_t vdecl = gr32(outVDecl);
    if (vdecl) {
        memset(a, 0, sizeof(a)); a[0] = vdecl;
        (void)d3d9_st_call(dev, 87u, a, 1);
    }

    stage = "Shader";
    static uint32_t host_tokens[8192];
    uint32_t ntok = 0u;
    char elog[256];
    elog[0] = '\0';
    int compile_ok = 0;
    if (menu_case) {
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
            "vs_2_0 VS_OUTPUT vsMain(VS_INPUT Input) {\n"
            "    VS_OUTPUT Out = (VS_OUTPUT)0;\n"
            "    float2 uv = tex2D(GbxSampler, Input.TexCoord.xy).xy;\n"
            "    Out.Position = float4(Input.Position.xy, 0, 1);\n"
            "    Out.TexCoord = uv + 0.5;\n"
            "    return Out;\n"
            "}\n";
        hlsl_ok = tmnf_d3dx_compile_hlsl_to_tokens(vs_src, (uint32_t)strlen(vs_src), "vsMain", "vs_2_0",
                                                   host_tokens, 8192u, &ntok, elog, sizeof(elog));
        compile_ok = hlsl_ok;
    } else {
        static const char vs_asm[] =
            "vs_2_0\n"
            "dcl_position v0\n"
            "dcl_texcoord0 v1\n"
            "mov oPos, v0\n"
            "mov oT0, v1\n";
        compile_ok = tmnf_d3dx_assemble_shader(vs_asm, (uint32_t)strlen(vs_asm),
                                               host_tokens, 8192u, &ntok, elog, sizeof(elog));
    }
    uint32_t tok_ptr = 0x00322000u;
    gw32(outShader, 0u);
    if (compile_ok && ntok > 0u) {
        if (!guest_ok(tok_ptr, ntok * 4u)) compile_ok = 0;
        for (uint32_t i = 0u; compile_ok && i < ntok; i++) gw32(tok_ptr + i * 4u, host_tokens[i]);
    }
    uint32_t vs_obj = 0u;
    if (compile_ok) {
        memset(a, 0, sizeof(a)); a[0] = tok_ptr; a[1] = outShader;
        (void)d3d9_st_call(dev, 91u, a, 2);
        vs_obj = gr32(outShader);
    }
    shader_ok = (vs_obj != 0u) ? 1 : 0;
    if (vs_obj) {
        memset(a, 0, sizeof(a)); a[0] = vs_obj;
        (void)d3d9_st_call(dev, 92u, a, 1);
    }

    if (!menu_case) {
        /* Move the world origin far off-screen: the fixed-function path would
         * transform this triangle away, while the vertex shader writes its
         * clip-space position directly. */
        stage = "WorldTransform";
        uint32_t mp = 0x00323000u;
        gzero(mp, 64u);
        gwf32(mp + 0u, 1.0f); gwf32(mp + 20u, 1.0f);
        gwf32(mp + 40u, 1.0f); gwf32(mp + 60u, 1.0f);
        gwf32(mp + 48u, 10.0f);
        memset(a, 0, sizeof(a)); a[0] = 256u; a[1] = mp;
        (void)d3d9_st_call(dev, 44u, a, 2);
    }

    stage = "VertexData";
    uint32_t vbuf = 0x00321000u;
    static const float verts[3][4] = {
        { -0.5f, -0.5f, 0.25f, 0.25f },
        {  0.5f, -0.5f, 0.25f, 0.25f },
        {  0.0f,  0.5f, 0.25f, 0.25f },
    };
    for (int v = 0; v < 3; v++) {
        for (int k = 0; k < 4; k++) gwf32(vbuf + (uint32_t)(v * 4 + k) * 4u, verts[v][k]);
    }
    uint32_t vp = 0x00310200u;
    gzero(vp, 24u);
    gw32(vp + 0u, 0u); gw32(vp + 4u, 0u);
    gw32(vp + 8u, 64u); gw32(vp + 12u, 64u);
    gwf32(vp + 16u, 0.0f); gwf32(vp + 20u, 1.0f);
    memset(a, 0, sizeof(a)); a[0] = vp; (void)d3d9_st_call(dev, 47u, a, 1);
    /* Keep the test triangle (counter-clockwise in clip space) visible. */
    memset(a, 0, sizeof(a)); a[0] = 22u; a[1] = 1u; (void)d3d9_st_call(dev, 57u, a, 2);
    memset(a, 0, sizeof(a));
    a[0] = 1u; a[1] = 0u; a[2] = 1u; a[3] = 0xFF0000FFu; a[4] = 1.0f; a[5] = 0u;
    (void)d3d9_st_call(dev, 43u, a, 6);
    (void)d3d9_st_call(dev, 41u, NULL, 0);
    stage = "DrawPrimitiveUP";
    memset(a, 0, sizeof(a));
    a[0] = 4u; a[1] = 1u; a[2] = vbuf; a[3] = 16u;
    (void)d3d9_st_call(dev, 83u, a, 4);
    (void)d3d9_st_call(dev, 42u, NULL, 0);
    stage = "Present";
    g_d3d9_capture_next = 1;
    memset(a, 0, sizeof(a));
    (void)d3d9_st_call(dev, 17u, a, 4);
    shader_draws = g_d3d9_shader_draw_calls_total;
    shader_verts = g_d3d9_shader_draw_vertices_total;
    if (g_d3d9_capture && g_d3d9_capture_w >= 64u && g_d3d9_capture_h >= 64u) {
        const uint8_t *pc = d3d9_pixel_ptr(g_d3d9_capture, g_d3d9_capture_w, 32u, 32u);
        const uint8_t *pb = d3d9_pixel_ptr(g_d3d9_capture, g_d3d9_capture_w, 56u, 56u);
        if (pc) memcpy(p_center, pc, 4u);
        if (pb) memcpy(p_bg, pb, 4u);
        if (menu_case) {
            pixel_ok = d3d9_pixel_close(g_d3d9_capture, g_d3d9_capture_w, 32u, 32u, 0, 255, 0, 255);
        } else {
            pixel_ok = d3d9_pixel_close(g_d3d9_capture, g_d3d9_capture_w, 32u, 32u, 255, 0, 0, 255);
        }
        bg_ok = d3d9_pixel_close(g_d3d9_capture, g_d3d9_capture_w, 56u, 56u, 0, 0, 255, 255);
        draw_ok = (shader_draws > 0u && shader_verts >= 3u) ? 1 : 0;
        pass = (shader_ok && draw_ok && pixel_ok && bg_ok) ? 1 : 0;
    }
done:
    if (log && log_cap > 0u) {
        snprintf(log, log_cap,
                 "D3D9 %s shader self-test %s: hlsl_ok=%d shader_ok=%d draw_ok=%d shader_path=%u "
                 "fixed_fallback=%d pixel_ok=%d bg_ok=%d center=(%u,%u,%u,%u) bg=(%u,%u,%u,%u) "
                 "shader_draws=%u shader_verts=%u stage=%s",
                 menu_case ? "menu" : "vs_2_0", pass ? "PASS" : "FAIL",
                 hlsl_ok, shader_ok, draw_ok, shader_draws, shader_draws == 0u ? 1 : 0,
                 pixel_ok, bg_ok, p_center[0], p_center[1], p_center[2], p_center[3],
                 p_bg[0], p_bg[1], p_bg[2], p_bg[3], shader_draws, shader_verts, stage);
    }
    d3d9_reset_state();
    if (temp) {
        g_tmnf_guest_base = saved_base;
        g_tmnf_guest_size = saved_size;
        tmnf_win32_heap_rewind(saved_heap);
        free(temp);
    }
    return pass;
}

int tmnf_d3d9_shader_self_test(char *log, size_t log_cap) {
    return d3d9_shader_test_case(0, log, log_cap);
}

int tmnf_d3d9_menu_shader_self_test(char *log, size_t log_cap) {
    return d3d9_shader_test_case(1, log, log_cap);
}

/* 0.16.18: self-test for the fullscreen background shader pattern the menu
 * uses: a vs_2_0 HLSL vertex shader computes TexCoord0 from the clip-space
 * position using texture-size and render-size constants, draws a fullscreen
 * quad with a null pixel shader, and the fixed-function pixel stage samples
 * stage 0 at the vertex shader's oT0 (uv) even though D3DTSS_TEXCOORDINDEX on
 * stage 0 says 1. */
int tmnf_d3d9_background_shader_self_test(char *log, size_t log_cap) {
    if (log && log_cap > 0u) log[0] = '\0';
    uint8_t *saved_base = g_tmnf_guest_base;
    uint32_t saved_size = g_tmnf_guest_size;
    uint32_t saved_heap = tmnf_win32_heap_mark();
    const uint32_t temp_size = 128u * 1024u * 1024u;
    uint8_t *temp = (uint8_t *)calloc(1u, temp_size);
    if (temp) {
        g_tmnf_guest_base = temp;
        g_tmnf_guest_size = temp_size;
        tmnf_win32_heap_rewind(0u);
    } else if (!g_tmnf_guest_base) {
        if (log && log_cap > 0u) snprintf(log, log_cap, "D3D9 background shader self-test FAIL: no guest memory");
        return 0;
    }
    int pass = 0;
    int hlsl_ok = 0, shader_ok = 0, draw_ok = 0, tci_ok = 0, left_ok = 0, right_ok = 0;
    uint8_t p_left[4] = {0,0,0,0}, p_right[4] = {0,0,0,0};
    char errmsg[220];
    errmsg[0] = '\0';
    const char *stage = "init";
    d3d9_init_if_needed();
    (void)tmnf_d3d9_direct3d_create9(0x20u);
    uint32_t a[8];
    uint32_t outDev = 0x00310000u, pp = 0x00311000u;
    uint32_t outTex = 0x00310050u, lockedRect = 0x00310060u;
    uint32_t outVDecl = 0x00310010u, outShader = 0x00310020u;
    gzero(0x00310000u, 0x400u);
    gw32(pp + 0u, 64u);
    gw32(pp + 4u, 64u);
    memset(a, 0, sizeof(a));
    a[0] = 0u; a[1] = 1u; a[2] = 0u; a[3] = 0x40u; a[4] = pp; a[5] = outDev;
    stage = "CreateDevice";
    (void)d3d9_st_call(D3D9_OBJ, 16u, a, 6);
    uint32_t dev = gr32(outDev);
    if (dev != D3D9_DEV_OBJ) goto done;

    /* Stage-0 texture: left half red, right half green. */
    stage = "CreateTexture";
    memset(a, 0, sizeof(a));
    a[0] = 64u; a[1] = 64u; a[2] = 1u; a[3] = 0u; a[4] = 21u; a[5] = 0u; a[6] = outTex; a[7] = 0u;
    (void)d3d9_st_call(dev, 23u, a, 8);
    uint32_t tex = gr32(outTex);
    if (!tex) goto done;
    memset(a, 0, sizeof(a));
    a[0] = 0u; a[1] = lockedRect; a[2] = 0u; a[3] = 0u;
    (void)d3d9_st_call(tex, 19u, a, 4);
    uint32_t bits = gr32(lockedRect + 4u);
    uint32_t pitch = gr32(lockedRect + 0u);
    if (!bits || pitch < 64u * 4u) goto done;
    for (uint32_t y = 0u; y < 64u; y++) {
        for (uint32_t x = 0u; x < 64u; x++) {
            gw32(bits + y * pitch + x * 4u, x < 32u ? 0xFFFF0000u : 0xFF00FF00u);
        }
    }
    a[0] = 0u;
    (void)d3d9_st_call(tex, 20u, a, 1);

    stage = "SetTexture";
    memset(a, 0, sizeof(a)); a[0] = 0u; a[1] = tex; (void)d3d9_st_call(dev, 65u, a, 2);
    static const struct { uint32_t type, value; } kSamp[] = {
        {1u, 1u}, {2u, 1u}, {5u, 1u}, {6u, 1u},
    };
    for (size_t i = 0u; i < sizeof(kSamp) / sizeof(kSamp[0]); i++) {
        memset(a, 0, sizeof(a));
        a[0] = 0u; a[1] = kSamp[i].type; a[2] = kSamp[i].value;
        (void)d3d9_st_call(dev, 69u, a, 3);
    }
    /* Stage 0 TSS TEXCOORDINDEX = 1; a vertex shader stage ignores it. */
    memset(a, 0, sizeof(a));
    a[0] = 0u; a[1] = 11u; a[2] = 1u;
    (void)d3d9_st_call(dev, 67u, a, 3);

    stage = "HLSL";
    static uint32_t host_tokens[8192];
    uint32_t ntok = 0u;
    char elog[256];
    elog[0] = '\0';
    static const char vs_src[] =
        "float4x4 GbxVisualPrCamera : register(c0);\n"
        "float4 GbxSampler_W_H_0x5_1 : register(c4);\n"
        "float4 GbxSamplerGetTexelSizeU : register(c5);\n"
        "float4 GbxSamplerGetTexelSizeV : register(c6);\n"
        "float4 GbxRasterRenderSize_Inv : register(c7);\n"
        "float4 GbxLocalDayTime : register(c8);\n"
        "struct VS_INPUT {\n"
        "    float4 Position : POSITION;\n"
        "};\n"
        "struct VS_OUTPUT {\n"
        "    float4 Position : POSITION;\n"
        "    float4 TexCoord0 : TEXCOORD0;\n"
        "    float4 TexCoord1 : TEXCOORD1;\n"
        "};\n"
        "vs_2_0 VS_OUTPUT vsMain(VS_INPUT v) {\n"
        "    VS_OUTPUT Output = (VS_OUTPUT)0;\n"
        "    Output.Position = float4(v.Position.xy, 0.5, 1.0);\n"
        "    float2 Tcm11 = v.Position.xy;\n"
        "    Tcm11.x *= GbxSampler_W_H_0x5_1.y * GbxSamplerGetTexelSizeU.x;\n"
        "    Tcm11.x *= GbxRasterRenderSize_Inv.x * GbxRasterRenderSize_Inv.w;\n"
        "    float2 Tc = 0.5 + 0.5 * Tcm11;\n"
        "    Output.TexCoord0 = float4(Tc, 0.0, 1.0);\n"
        "    Output.TexCoord1 = GbxLocalDayTime;\n"
        "    return Output;\n"
        "}\n";
    hlsl_ok = tmnf_d3dx_compile_hlsl_to_tokens(vs_src, (uint32_t)strlen(vs_src), "vsMain", "vs_2_0",
                                               host_tokens, 8192u, &ntok, elog, sizeof(elog));
    if (!hlsl_ok) {
        snprintf(errmsg, sizeof(errmsg), "%s", elog[0] ? elog : "hlsl error");
        goto done;
    }
    uint32_t tok_ptr = 0x00322000u;
    gw32(outShader, 0u);
    int tok_ok = guest_ok(tok_ptr, ntok * 4u) ? 1 : 0;
    for (uint32_t i = 0u; tok_ok && i < ntok; i++) gw32(tok_ptr + i * 4u, host_tokens[i]);
    uint32_t vs_obj = 0u;
    if (tok_ok) {
        memset(a, 0, sizeof(a)); a[0] = tok_ptr; a[1] = outShader;
        (void)d3d9_st_call(dev, 91u, a, 2);
        vs_obj = gr32(outShader);
    }
    shader_ok = vs_obj ? 1 : 0;
    if (vs_obj) {
        memset(a, 0, sizeof(a)); a[0] = vs_obj;
        (void)d3d9_st_call(dev, 92u, a, 1);
    }

    stage = "Constants";
    /* c4 = (128,64,0.5,1), c5 = (1/128,0,0,1), c6 = (0,1/64,0,1),
     * c7 = render size (64,64,1/64,1/64): Tc.x = 0.5 + 0.25 * pos.x. */
    static const float kConsts[16] = {
        128.0f, 64.0f, 0.5f, 1.0f,
        1.0f / 128.0f, 0.0f, 0.0f, 1.0f,
        0.0f, 1.0f / 64.0f, 0.0f, 1.0f,
        64.0f, 64.0f, 1.0f / 64.0f, 1.0f / 64.0f,
    };
    uint32_t cp = 0x00323000u;
    gzero(cp, 64u);
    for (uint32_t i = 0u; i < 16u; i++) gwf32(cp + i * 4u, kConsts[i]);
    memset(a, 0, sizeof(a)); a[0] = 4u; a[1] = cp; a[2] = 4u;
    (void)d3d9_st_call(dev, 94u, a, 3);
    gwf32(cp, 0.9f); gwf32(cp + 4u, 0.9f); gwf32(cp + 8u, 0.0f); gwf32(cp + 12u, 1.0f);
    memset(a, 0, sizeof(a)); a[0] = 8u; a[1] = cp; a[2] = 1u;
    (void)d3d9_st_call(dev, 94u, a, 3);

    stage = "VertexDeclaration";
    uint32_t pe = 0x00324000u;
    gzero(pe, 24u);
    gw8(pe + 2u, 0u); gw8(pe + 4u, 3u); gw8(pe + 5u, 0u); gw8(pe + 6u, 0u); gw8(pe + 7u, 0u);
    gw8(pe + 8u, 0xFFu); gw8(pe + 12u, 17u);
    memset(a, 0, sizeof(a)); a[0] = pe; a[1] = outVDecl;
    (void)d3d9_st_call(dev, 86u, a, 2);
    uint32_t vdecl = gr32(outVDecl);
    if (vdecl) {
        memset(a, 0, sizeof(a)); a[0] = vdecl;
        (void)d3d9_st_call(dev, 87u, a, 1);
    }

    stage = "VertexData";
    uint32_t vbuf = 0x00321000u;
    static const float verts[6][4] = {
        { -1.0f, -1.0f, 0.0f, 1.0f },
        {  1.0f, -1.0f, 0.0f, 1.0f },
        {  1.0f,  1.0f, 0.0f, 1.0f },
        { -1.0f, -1.0f, 0.0f, 1.0f },
        {  1.0f,  1.0f, 0.0f, 1.0f },
        { -1.0f,  1.0f, 0.0f, 1.0f },
    };
    for (int v = 0; v < 6; v++) {
        for (int k = 0; k < 4; k++) gwf32(vbuf + (uint32_t)(v * 4 + k) * 4u, verts[v][k]);
    }
    uint32_t vp = 0x00310200u;
    gzero(vp, 24u);
    gw32(vp + 0u, 0u); gw32(vp + 4u, 0u);
    gw32(vp + 8u, 64u); gw32(vp + 12u, 64u);
    gwf32(vp + 16u, 0.0f); gwf32(vp + 20u, 1.0f);
    memset(a, 0, sizeof(a)); a[0] = vp; (void)d3d9_st_call(dev, 47u, a, 1);
    memset(a, 0, sizeof(a)); a[0] = 22u; a[1] = 1u; (void)d3d9_st_call(dev, 57u, a, 2);
    memset(a, 0, sizeof(a));
    a[0] = 1u; a[1] = 0u; a[2] = 1u; a[3] = 0xFF0000FFu; a[4] = 1.0f; a[5] = 0u;
    (void)d3d9_st_call(dev, 43u, a, 6);
    (void)d3d9_st_call(dev, 41u, NULL, 0);
    stage = "DrawPrimitiveUP";
    memset(a, 0, sizeof(a));
    a[0] = 4u; a[1] = 2u; a[2] = vbuf; a[3] = 16u;
    (void)d3d9_st_call(dev, 83u, a, 4);
    (void)d3d9_st_call(dev, 42u, NULL, 0);
    stage = "Present";
    g_d3d9_capture_next = 1;
    memset(a, 0, sizeof(a));
    (void)d3d9_st_call(dev, 17u, a, 4);
    if (g_d3d9_capture && g_d3d9_capture_w >= 64u && g_d3d9_capture_h >= 64u) {
        const uint8_t *pl = d3d9_pixel_ptr(g_d3d9_capture, g_d3d9_capture_w, 16u, 32u);
        const uint8_t *pr = d3d9_pixel_ptr(g_d3d9_capture, g_d3d9_capture_w, 48u, 32u);
        if (pl) memcpy(p_left, pl, 4u);
        if (pr) memcpy(p_right, pr, 4u);
        left_ok = d3d9_pixel_close(g_d3d9_capture, g_d3d9_capture_w, 16u, 32u, 255, 0, 0, 255);
        right_ok = d3d9_pixel_close(g_d3d9_capture, g_d3d9_capture_w, 48u, 32u, 0, 255, 0, 255);
        draw_ok = (g_d3d9_shader_draw_calls_total > 0u) ? 1 : 0;
        tci_ok = (left_ok && right_ok) ? 1 : 0;
        pass = (hlsl_ok && shader_ok && draw_ok && tci_ok) ? 1 : 0;
    }
done:
    if (log && log_cap > 0u) {
        int n = snprintf(log, log_cap,
                 "D3D9 background shader self-test %s: hlsl_ok=%d shader_ok=%d draw_ok=%d tci_ok=%d "
                 "left_ok=%d right_ok=%d left=(%u,%u,%u,%u) right=(%u,%u,%u,%u) stage=%s",
                 pass ? "PASS" : "FAIL", hlsl_ok, shader_ok, draw_ok, tci_ok, left_ok, right_ok,
                 p_left[0], p_left[1], p_left[2], p_left[3],
                 p_right[0], p_right[1], p_right[2], p_right[3], stage);
        if (n > 0 && (size_t)n < log_cap && errmsg[0])
            snprintf(log + n, log_cap - (size_t)n, " hlsl_err=%s", errmsg);
    }
    d3d9_reset_state();
    if (temp) {
        g_tmnf_guest_base = saved_base;
        g_tmnf_guest_size = saved_size;
        tmnf_win32_heap_rewind(saved_heap);
        free(temp);
    }
    return pass;
}

/* 0.16.8: fixed-function pixel stage self-test. Verifies that the pixel stage
 * binds the texture and sampler of each active texture stage and applies the
 * D3D9 texture stage combiner + alpha test through the Metal fragment stage. */
static int d3d9_present_capture_center(uint32_t dev, uint8_t out[4]) {
    uint32_t a[4] = { 0u, 0u, 0u, 0u };
    g_d3d9_capture_next = 1;
    (void)d3d9_st_call(dev, 17u, a, 4);
    if (!g_d3d9_capture || g_d3d9_capture_w < 64u || g_d3d9_capture_h < 64u) return 0;
    const uint8_t *p = d3d9_pixel_ptr(g_d3d9_capture, g_d3d9_capture_w, 32u, 32u);
    if (!p) return 0;
    memcpy(out, p, 4u);
    return 1;
}

static int d3d9_draw_up_colour(uint32_t dev, uint32_t vbuf, uint32_t stride, uint32_t outColor) {
    uint32_t a[8];
    memset(a, 0, sizeof(a));
    a[0] = 1u; a[1] = 0u; a[2] = 1u; a[3] = outColor; a[4] = 0x3F800000u; a[5] = 0u;
    (void)d3d9_st_call(dev, 43u, a, 6);
    (void)d3d9_st_call(dev, 41u, NULL, 0);
    memset(a, 0, sizeof(a));
    a[0] = 4u; a[1] = 1u; a[2] = vbuf; a[3] = stride;
    (void)d3d9_st_call(dev, 83u, a, 4);
    (void)d3d9_st_call(dev, 42u, NULL, 0);
    return 1;
}

static int d3d9_fixed_pixel_test_once(uint32_t dev, uint32_t vbuf, uint32_t outColor) {
    return d3d9_draw_up_colour(dev, vbuf, 16u, outColor);
}

int tmnf_d3d9_fixed_pixel_self_test(char *log, size_t log_cap) {
    if (log && log_cap > 0u) log[0] = '\0';
    uint8_t *saved_base = g_tmnf_guest_base;
    uint32_t saved_size = g_tmnf_guest_size;
    uint32_t saved_heap = tmnf_win32_heap_mark();
    const uint32_t temp_size = 128u * 1024u * 1024u;
    uint8_t *temp = (uint8_t *)calloc(1u, temp_size);
    if (temp) {
        g_tmnf_guest_base = temp;
        g_tmnf_guest_size = temp_size;
        tmnf_win32_heap_rewind(0u);
    } else if (!g_tmnf_guest_base) {
        if (log && log_cap > 0u) snprintf(log, log_cap, "D3D9 fixed pixel self-test FAIL: no guest memory");
        return 0;
    }
    int pass = 0;
    int setup_ok = 0, tss_ok = 0, point_ok = 0, linear_ok = 0, alpha_ok = 0, stage0_ok = 0, fog_ok = 0;
    uint8_t p_combine[4] = {0,0,0,0}, p_point[4] = {0,0,0,0};
    uint8_t p_linear[4] = {0,0,0,0}, p_alpha[4] = {0,0,0,0}, p_stage0[4] = {0,0,0,0};
    uint8_t p_fog[4] = {0,0,0,0};
    const char *stage = "init";
    d3d9_init_if_needed();
    (void)tmnf_d3d9_direct3d_create9(0x20u);
    uint32_t a[8];
    uint32_t outDev = 0x00310000u, pp = 0x00311000u;
    uint32_t outTex = 0x00310050u, lockedRect = 0x00310060u;
    uint32_t outVDecl = 0x00310010u, outShader = 0x00310020u;
    gzero(0x00310000u, 0x400u);
    gw32(pp + 0u, 64u);
    gw32(pp + 4u, 64u);
    memset(a, 0, sizeof(a));
    a[0] = 0u; a[1] = 1u; a[2] = 0u; a[3] = 0x40u; a[4] = pp; a[5] = outDev;
    stage = "CreateDevice";
    (void)d3d9_st_call(D3D9_OBJ, 16u, a, 6);
    uint32_t dev = gr32(outDev);
    if (dev != D3D9_DEV_OBJ) goto done;

    /* Three 2x2 textures: solid red, solid green (for stage 1), and a
     * red/green split texture used to tell point from linear sampling. */
    uint32_t tex_obj[3] = { 0u, 0u, 0u };
    for (int ti = 0; ti < 3; ti++) {
        stage = (ti == 0) ? "CreateTexture0" : (ti == 1 ? "CreateTexture1" : "CreateTextureSplit");
        memset(a, 0, sizeof(a));
        a[0] = 2u; a[1] = 2u; a[2] = 1u; a[3] = 0u; a[4] = 21u; a[5] = 0u; a[6] = outTex; a[7] = 0u;
        (void)d3d9_st_call(dev, 23u, a, 8);
        tex_obj[ti] = gr32(outTex);
        if (!tex_obj[ti]) goto done;
        memset(a, 0, sizeof(a));
        a[0] = 0u; a[1] = lockedRect; a[2] = 0u; a[3] = 0u;
        (void)d3d9_st_call(tex_obj[ti], 19u, a, 4);
        uint32_t bits = gr32(lockedRect + 4u);
        if (!bits) goto done;
        uint32_t tl = (ti == 0) ? 0xFFFF0000u : (ti == 1 ? 0xFF00FF00u : 0xFFFF0000u);
        uint32_t tr = (ti == 0) ? 0xFFFF0000u : (ti == 1 ? 0xFF00FF00u : 0xFF00FF00u);
        gw32(bits + 0u, tl); gw32(bits + 4u, tr);
        gw32(bits + 8u, tl); gw32(bits + 12u, tr);
        a[0] = 0u; (void)d3d9_st_call(tex_obj[ti], 20u, a, 1);
    }

    stage = "VertexDeclaration";
    uint32_t pe = 0x00320000u;
    gzero(pe, 24u);
    gw8(pe + 2u, 0u); gw8(pe + 4u, 1u); gw8(pe + 5u, 0u); gw8(pe + 6u, 0u); gw8(pe + 7u, 0u);
    gw8(pe + 10u, 8u); gw8(pe + 12u, 1u); gw8(pe + 13u, 0u); gw8(pe + 14u, 5u); gw8(pe + 15u, 0u);
    gw8(pe + 16u, 0xFFu); gw8(pe + 20u, 17u);
    memset(a, 0, sizeof(a)); a[0] = pe; a[1] = outVDecl;
    (void)d3d9_st_call(dev, 86u, a, 2);
    uint32_t vdecl = gr32(outVDecl);
    if (vdecl) {
        memset(a, 0, sizeof(a)); a[0] = vdecl;
        (void)d3d9_st_call(dev, 87u, a, 1);
    }

    stage = "Shader";
    static uint32_t host_tokens[8192];
    uint32_t ntok = 0u;
    char elog[256];
    elog[0] = '\0';
    static const char vs_asm[] =
        "vs_2_0\n"
        "dcl_position v0\n"
        "dcl_texcoord0 v1\n"
        "def c0, 0.25, 0.0, 0.0, 0.0\n"
        "mov oPos, v0\n"
        "mov oT0, v1\n"
        "mov oFog, c0\n";
    int compile_ok = tmnf_d3dx_assemble_shader(vs_asm, (uint32_t)strlen(vs_asm),
                                               host_tokens, 8192u, &ntok, elog, sizeof(elog));
    uint32_t tok_ptr = 0x00322000u;
    gw32(outShader, 0u);
    if (compile_ok && ntok > 0u) {
        if (!guest_ok(tok_ptr, ntok * 4u)) compile_ok = 0;
        for (uint32_t i = 0u; compile_ok && i < ntok; i++) gw32(tok_ptr + i * 4u, host_tokens[i]);
    }
    uint32_t vs_obj = 0u;
    if (compile_ok) {
        memset(a, 0, sizeof(a)); a[0] = tok_ptr; a[1] = outShader;
        (void)d3d9_st_call(dev, 91u, a, 2);
        vs_obj = gr32(outShader);
    }
    if (vs_obj) {
        memset(a, 0, sizeof(a)); a[0] = vs_obj;
        (void)d3d9_st_call(dev, 92u, a, 1);
    }

    stage = "Textures";
    memset(a, 0, sizeof(a)); a[0] = 0u; a[1] = tex_obj[0]; (void)d3d9_st_call(dev, 65u, a, 2);
    memset(a, 0, sizeof(a)); a[0] = 1u; a[1] = tex_obj[1]; (void)d3d9_st_call(dev, 65u, a, 2);
    /* Point sampling and clamp addressing on stages 0 and 1. */
    for (uint32_t st = 0u; st < 2u; st++) {
        static const struct { uint32_t type, value; } kSamp[] = {
            { 1u, 3u }, { 2u, 3u }, { 5u, 1u }, { 6u, 1u },
        };
        for (size_t i = 0u; i < sizeof(kSamp) / sizeof(kSamp[0]); i++) {
            memset(a, 0, sizeof(a));
            a[0] = st; a[1] = kSamp[i].type; a[2] = kSamp[i].value;
            (void)d3d9_st_call(dev, 69u, a, 3);
        }
    }
    /* Stage 0 selects the texture; stage 1 adds its texture to the current
     * stage result: red + green = yellow. */
    static const struct { uint32_t st, type, value; } kTss[] = {
        { 0u, 1u, 2u }, { 0u, 2u, 2u }, { 0u, 4u, 2u }, { 0u, 5u, 2u },
        { 1u, 1u, 7u }, { 1u, 2u, 2u }, { 1u, 3u, 1u }, { 1u, 4u, 2u }, { 1u, 5u, 2u },
    };
    for (size_t i = 0u; i < sizeof(kTss) / sizeof(kTss[0]); i++) {
        memset(a, 0, sizeof(a));
        a[0] = kTss[i].st; a[1] = kTss[i].type; a[2] = kTss[i].value;
        (void)d3d9_st_call(dev, 67u, a, 3);
    }

    stage = "Geometry";
    uint32_t vbuf = 0x00321000u;
    static const float verts[3][4] = {
        { -0.5f, -0.5f, 0.25f, 0.25f },
        {  0.5f, -0.5f, 0.25f, 0.25f },
        {  0.0f,  0.5f, 0.25f, 0.25f },
    };
    for (int v = 0; v < 3; v++)
        for (int k = 0; k < 4; k++) gwf32(vbuf + (uint32_t)(v * 4 + k) * 4u, verts[v][k]);
    uint32_t vp = 0x00310200u;
    gzero(vp, 24u);
    gw32(vp + 0u, 0u); gw32(vp + 4u, 0u);
    gw32(vp + 8u, 64u); gw32(vp + 12u, 64u);
    gwf32(vp + 16u, 0.0f); gwf32(vp + 20u, 1.0f);
    memset(a, 0, sizeof(a)); a[0] = vp; (void)d3d9_st_call(dev, 47u, a, 1);
    /* Keep the test triangle (counter-clockwise in clip space) visible. */
    memset(a, 0, sizeof(a)); a[0] = 22u; a[1] = 1u; (void)d3d9_st_call(dev, 57u, a, 2);

    stage = "PresentCombine";
    d3d9_fixed_pixel_test_once(dev, vbuf, 0xFF0000FFu);
    setup_ok = (vs_obj != 0u) ? 1 : 0;
    if (!d3d9_present_capture_center(dev, p_combine)) goto done;
    tss_ok = d3d9_pixel_close(g_d3d9_capture, g_d3d9_capture_w, 32u, 32u, 255, 255, 0, 255);

    /* Single stage, split texture, point sampling: UV at the red/green seam
     * must pick exactly one texel (pure red or pure green). */
    stage = "TssSingle";
    memset(a, 0, sizeof(a)); a[0] = 0u; a[1] = 1u; a[2] = 2u; (void)d3d9_st_call(dev, 67u, a, 3);
    memset(a, 0, sizeof(a)); a[0] = 0u; a[1] = 2u; a[2] = 2u; (void)d3d9_st_call(dev, 67u, a, 3);
    memset(a, 0, sizeof(a)); a[0] = 1u; a[1] = 1u; a[2] = 1u; (void)d3d9_st_call(dev, 67u, a, 3);
    memset(a, 0, sizeof(a)); a[0] = 0u; a[1] = tex_obj[2]; (void)d3d9_st_call(dev, 65u, a, 2);
    for (int v = 0; v < 3; v++) { gwf32(vbuf + (uint32_t)(v * 4 + 2) * 4u, 0.5f); }
    stage = "PresentPoint";
    d3d9_fixed_pixel_test_once(dev, vbuf, 0xFF0000FFu);
    if (!d3d9_present_capture_center(dev, p_point)) goto done;
    point_ok = ((p_point[0] > 240u && p_point[1] < 16u && p_point[2] < 16u) ||
                (p_point[1] > 240u && p_point[0] < 16u && p_point[2] < 16u)) ? 1 : 0;

    /* Linear filtering at the same seam must blend red and green. */
    stage = "SamplerLinear";
    memset(a, 0, sizeof(a)); a[0] = 0u; a[1] = 5u; a[2] = 2u; (void)d3d9_st_call(dev, 69u, a, 3);
    memset(a, 0, sizeof(a)); a[0] = 0u; a[1] = 6u; a[2] = 2u; (void)d3d9_st_call(dev, 69u, a, 3);
    stage = "PresentLinear";
    d3d9_fixed_pixel_test_once(dev, vbuf, 0xFF0000FFu);
    if (!d3d9_present_capture_center(dev, p_linear)) goto done;
    linear_ok = (p_linear[0] > 60u && p_linear[1] > 60u &&
                 p_linear[0] < 196u && p_linear[1] < 196u && p_linear[2] < 16u) ? 1 : 0;

    /* Alpha test: texture alpha 100 with GREATER 128 discards, showing the
     * blue clear color; with LESS 128 it passes and shows red. */
    stage = "TextureAlpha";
    memset(a, 0, sizeof(a));
    a[0] = 2u; a[1] = 2u; a[2] = 1u; a[3] = 0u; a[4] = 21u; a[5] = 0u; a[6] = outTex; a[7] = 0u;
    (void)d3d9_st_call(dev, 23u, a, 8);
    uint32_t tex_alpha = gr32(outTex);
    if (!tex_alpha) goto done;
    memset(a, 0, sizeof(a));
    a[0] = 0u; a[1] = lockedRect; a[2] = 0u; a[3] = 0u;
    (void)d3d9_st_call(tex_alpha, 19u, a, 4);
    uint32_t abits = gr32(lockedRect + 4u);
    if (!abits) goto done;
    for (uint32_t i = 0u; i < 4u; i++) gw32(abits + i * 4u, 0x64FF0000u); /* red, alpha 100 */
    a[0] = 0u; (void)d3d9_st_call(tex_alpha, 20u, a, 1);
    memset(a, 0, sizeof(a)); a[0] = 0u; a[1] = tex_alpha; (void)d3d9_st_call(dev, 65u, a, 2);
    memset(a, 0, sizeof(a)); a[0] = 0u; a[1] = 1u; a[2] = 2u; (void)d3d9_st_call(dev, 67u, a, 3);
    memset(a, 0, sizeof(a)); a[0] = 0u; a[1] = 4u; a[2] = 2u; (void)d3d9_st_call(dev, 67u, a, 3);
    memset(a, 0, sizeof(a)); a[0] = 0u; a[1] = 5u; a[2] = 2u; (void)d3d9_st_call(dev, 67u, a, 3);
    memset(a, 0, sizeof(a)); a[0] = 15u; a[1] = 1u; (void)d3d9_st_call(dev, 57u, a, 2);
    memset(a, 0, sizeof(a)); a[0] = 24u; a[1] = 128u; (void)d3d9_st_call(dev, 57u, a, 2);
    memset(a, 0, sizeof(a)); a[0] = 25u; a[1] = 5u; (void)d3d9_st_call(dev, 57u, a, 2); /* GREATER */
    for (int v = 0; v < 3; v++) { gwf32(vbuf + (uint32_t)(v * 4 + 2) * 4u, 0.25f); }
    stage = "PresentAlphaTest";
    d3d9_fixed_pixel_test_once(dev, vbuf, 0xFF0000FFu);
    if (!d3d9_present_capture_center(dev, p_alpha)) goto done;
    alpha_ok = d3d9_pixel_close(g_d3d9_capture, g_d3d9_capture_w, 32u, 32u, 0, 0, 255, 255);
    memset(a, 0, sizeof(a)); a[0] = 25u; a[1] = 2u; (void)d3d9_st_call(dev, 57u, a, 2); /* LESS */
    d3d9_fixed_pixel_test_once(dev, vbuf, 0xFF0000FFu);
    uint8_t p_alpha2[4] = {0,0,0,0};
    if (!d3d9_present_capture_center(dev, p_alpha2)) goto done;
    alpha_ok = (alpha_ok && d3d9_pixel_close(g_d3d9_capture, g_d3d9_capture_w, 32u, 32u, 255, 0, 0, 100)) ? 1 : 0;

    /* 0.16.9: a fixed-function pixel draw must sample the texture bound at
     * stage 0 for that draw with its sampler (not a stale or higher stage
     * texture): bind the green texture at stage 0, select only stage 0's
     * texture texel (SELECTARG1 / TEXTURE), and require pure green even
     * though the vertex color is blue and the previous stage-0 texture was
     * red. */
    stage = "Stage0Texture";
    memset(a, 0, sizeof(a)); a[0] = 15u; a[1] = 0u; (void)d3d9_st_call(dev, 57u, a, 2);
    memset(a, 0, sizeof(a)); a[0] = 0u; a[1] = tex_obj[1]; (void)d3d9_st_call(dev, 65u, a, 2);
    memset(a, 0, sizeof(a)); a[0] = 0u; a[1] = 1u; a[2] = 2u; (void)d3d9_st_call(dev, 67u, a, 3);
    memset(a, 0, sizeof(a)); a[0] = 0u; a[1] = 2u; a[2] = 2u; (void)d3d9_st_call(dev, 67u, a, 3);
    memset(a, 0, sizeof(a)); a[0] = 0u; a[1] = 3u; a[2] = 1u; (void)d3d9_st_call(dev, 67u, a, 3);
    memset(a, 0, sizeof(a)); a[0] = 0u; a[1] = 4u; a[2] = 2u; (void)d3d9_st_call(dev, 67u, a, 3);
    memset(a, 0, sizeof(a)); a[0] = 0u; a[1] = 5u; a[2] = 2u; (void)d3d9_st_call(dev, 67u, a, 3);
    memset(a, 0, sizeof(a)); a[0] = 1u; a[1] = 1u; a[2] = 1u; (void)d3d9_st_call(dev, 67u, a, 3);
    memset(a, 0, sizeof(a)); a[0] = 1u; a[1] = 4u; a[2] = 1u; (void)d3d9_st_call(dev, 67u, a, 3);
    for (int v = 0; v < 3; v++) { gwf32(vbuf + (uint32_t)(v * 4 + 2) * 4u, 0.25f); }
    stage = "PresentStage0";
    d3d9_fixed_pixel_test_once(dev, vbuf, 0xFF0000FFu);
    if (!d3d9_present_capture_center(dev, p_stage0)) goto done;
    stage0_ok = d3d9_pixel_close(g_d3d9_capture, g_d3d9_capture_w, 32u, 32u, 0, 255, 0, 255) ? 1 : 0;

    /* 0.16.10: fog (D3DRS_FOGENABLE / FOGCOLOR / vertex shader oFog) mixes the
     * stage result with the fog color using the interpolated fog factor. */
    stage = "Fog";
    memset(a, 0, sizeof(a)); a[0] = 28u; a[1] = 1u; (void)d3d9_st_call(dev, 57u, a, 2);
    memset(a, 0, sizeof(a)); a[0] = 34u; a[1] = 0xFFFF0000u; (void)d3d9_st_call(dev, 57u, a, 2);
    d3d9_fixed_pixel_test_once(dev, vbuf, 0xFF0000FFu);
    if (!d3d9_present_capture_center(dev, p_fog)) goto done;
    fog_ok = (p_fog[0] >= 183u && p_fog[0] <= 199u && p_fog[1] >= 56u && p_fog[1] <= 72u &&
              p_fog[2] <= 16u && p_fog[3] >= 240u) ? 1 : 0;
    memset(a, 0, sizeof(a)); a[0] = 28u; a[1] = 0u; (void)d3d9_st_call(dev, 57u, a, 2);

    pass = (setup_ok && tss_ok && point_ok && linear_ok && alpha_ok && stage0_ok && fog_ok) ? 1 : 0;
done:
    if (log && log_cap > 0u) {
        snprintf(log, log_cap,
                 "D3D9 fixed pixel self-test %s: setup_ok=%d tss_ok=%d point_ok=%d linear_ok=%d alpha_ok=%d "
                 "stage0_ok=%d fog_ok=%d combine=(%u,%u,%u,%u) point=(%u,%u,%u,%u) linear=(%u,%u,%u,%u) "
                 "alpha=(%u,%u,%u,%u) stage0=(%u,%u,%u,%u) fog=(%u,%u,%u,%u) stage=%s",
                 pass ? "PASS" : "FAIL", setup_ok, tss_ok, point_ok, linear_ok, alpha_ok, stage0_ok, fog_ok,
                 p_combine[0], p_combine[1], p_combine[2], p_combine[3],
                 p_point[0], p_point[1], p_point[2], p_point[3],
                 p_linear[0], p_linear[1], p_linear[2], p_linear[3],
                 p_alpha[0], p_alpha[1], p_alpha[2], p_alpha[3],
                 p_stage0[0], p_stage0[1], p_stage0[2], p_stage0[3],
                 p_fog[0], p_fog[1], p_fog[2], p_fog[3], stage);
    }
    d3d9_reset_state();
    if (temp) {
        g_tmnf_guest_base = saved_base;
        g_tmnf_guest_size = saved_size;
        tmnf_win32_heap_rewind(saved_heap);
        free(temp);
    }
    return pass;
}


/* 0.16.9: texture slots are large enough for more than the old 64 texture
 * limit and Released textures are reclaimed after Present, so loading a new
 * menu background after the earlier screens works. */
int tmnf_d3d9_texture_pool_self_test(char *log, size_t log_cap) {
    if (log && log_cap > 0u) log[0] = '\0';
    uint8_t *saved_base = g_tmnf_guest_base;
    uint32_t saved_size = g_tmnf_guest_size;
    uint32_t saved_heap = tmnf_win32_heap_mark();
    const uint32_t temp_size = 128u * 1024u * 1024u;
    uint8_t *temp = (uint8_t *)calloc(1u, temp_size);
    if (temp) {
        g_tmnf_guest_base = temp;
        g_tmnf_guest_size = temp_size;
        tmnf_win32_heap_rewind(0u);
    } else if (!g_tmnf_guest_base) {
        if (log && log_cap > 0u) snprintf(log, log_cap, "D3D9 texture pool self-test FAIL: no guest memory");
        return 0;
    }
    int create1_ok = 0, release_ok = 0, sweep_ok = 0, create2_ok = 0, pass = 0;
    const char *stage = "init";
    d3d9_init_if_needed();
    (void)tmnf_d3d9_direct3d_create9(0x20u);
    uint32_t a[8];
    uint32_t outDev = 0x00318000u, pp = 0x00319000u, outTex = 0x00319050u;
    gzero(0x00318000u, 0x1000u);
    gw32(pp + 0u, 8u);
    gw32(pp + 4u, 8u);
    memset(a, 0, sizeof(a));
    a[0] = 0u; a[1] = 1u; a[2] = 0u; a[3] = 0x40u; a[4] = pp; a[5] = outDev;
    stage = "CreateDevice";
    (void)d3d9_st_call(D3D9_OBJ, 16u, a, 6);
    uint32_t dev = gr32(outDev);
    if (dev != D3D9_DEV_OBJ) goto done;
    enum { POOL_BATCH = 200 };
    uint32_t tex[POOL_BATCH];
    stage = "Batch1";
    create1_ok = 1;
    for (int i = 0; i < POOL_BATCH; i++) {
        tex[i] = 0u;
        memset(a, 0, sizeof(a));
        a[0] = 8u; a[1] = 8u; a[2] = 1u; a[3] = 0u; a[4] = 21u; a[5] = 0u; a[6] = outTex; a[7] = 0u;
        (void)d3d9_st_call(dev, 23u, a, 8);
        tex[i] = gr32(outTex);
        if (tex[i] == 0u) create1_ok = 0;
    }
    stage = "Release1";
    release_ok = create1_ok;
    for (int i = 0; i < POOL_BATCH; i++) {
        if (!tex[i]) continue;
        uint32_t refs = d3d9_st_call(tex[i], 2u, NULL, 0);
        if (refs != 0u) release_ok = 0;
    }
    stage = "PresentSweep";
    memset(a, 0, sizeof(a));
    (void)d3d9_st_call(dev, 17u, a, 4);
    int still_used = 0;
    for (int i = 0; i < D3D9_MAX_TEX; i++) if (g_d3d9_tex[i].used) still_used++;
    sweep_ok = (still_used == 0) ? 1 : 0;
    stage = "Batch2";
    create2_ok = 1;
    for (int i = 0; i < POOL_BATCH; i++) {
        tex[i] = 0u;
        memset(a, 0, sizeof(a));
        a[0] = 8u; a[1] = 8u; a[2] = 1u; a[3] = 0u; a[4] = 21u; a[5] = 0u; a[6] = outTex; a[7] = 0u;
        (void)d3d9_st_call(dev, 23u, a, 8);
        tex[i] = gr32(outTex);
        if (tex[i] == 0u) create2_ok = 0;
    }
    for (int i = 0; i < POOL_BATCH; i++) {
        if (tex[i]) (void)d3d9_st_call(tex[i], 2u, NULL, 0);
    }
    pass = (create1_ok && release_ok && sweep_ok && create2_ok) ? 1 : 0;
done:
    if (log && log_cap > 0u) {
        snprintf(log, log_cap,
                 "D3D9 texture pool self-test %s: create1_ok=%d release_ok=%d sweep_ok=%d "
                 "create2_ok=%d slots=%u batch=200 stage=%s",
                 pass ? "PASS" : "FAIL", create1_ok, release_ok, sweep_ok, create2_ok,
                 (unsigned)D3D9_MAX_TEX, stage);
    }
    d3d9_reset_state();
    if (temp) {
        g_tmnf_guest_base = saved_base;
        g_tmnf_guest_size = saved_size;
        tmnf_win32_heap_rewind(saved_heap);
        free(temp);
    }
    return pass;
}

/* 0.16.41: the menu keeps one vertex buffer per static geometry record and
 * builds the next screen before releasing the previous one. The pool holds
 * several screens' buffers, a Released buffer is reclaimed at once by the next
 * CreateVertexBuffer in the same frame, and a truly full pool reports
 * E_OUTOFMEMORY with a NULL out pointer. */
int tmnf_d3d9_buffer_pool_self_test(char *log, size_t log_cap) {
    if (log && log_cap > 0u) log[0] = '\0';
    uint8_t *saved_base = g_tmnf_guest_base;
    uint32_t saved_size = g_tmnf_guest_size;
    uint32_t saved_heap = tmnf_win32_heap_mark();
    const uint32_t temp_size = 128u * 1024u * 1024u;
    uint8_t *temp = (uint8_t *)calloc(1u, temp_size);
    if (temp) {
        g_tmnf_guest_base = temp;
        g_tmnf_guest_size = temp_size;
        tmnf_win32_heap_rewind(0u);
    } else if (!g_tmnf_guest_base) {
        if (log && log_cap > 0u) snprintf(log, log_cap, "D3D9 buffer pool self-test FAIL: no guest memory");
        return 0;
    }
    int create_ok = 0, full_ok = 0, reclaim_ok = 0, present_ok = 0, pass = 0;
    const char *stage = "init";
    d3d9_init_if_needed();
    (void)tmnf_d3d9_direct3d_create9(0x20u);
    uint32_t a[8];
    uint32_t outDev = 0x00318000u, pp = 0x00319000u, outBuf = 0x00319040u;
    gzero(0x00318000u, 0x1000u);
    gw32(pp + 0u, 8u);
    gw32(pp + 4u, 8u);
    memset(a, 0, sizeof(a));
    a[0] = 0u; a[1] = 1u; a[2] = 0u; a[3] = 0x40u; a[4] = pp; a[5] = outDev;
    stage = "CreateDevice";
    (void)d3d9_st_call(D3D9_OBJ, 16u, a, 6);
    uint32_t dev = gr32(outDev);
    if (dev != D3D9_DEV_OBJ) goto done;

    /* Fill the pool: every slot, then one more fails with E_OUTOFMEMORY. */
    stage = "CreateAll";
    create_ok = 1;
    for (int i = 0; i < D3D9_MAX_VB; i++) {
        gw32(outBuf, 0u);
        memset(a, 0, sizeof(a));
        a[0] = 64u; a[1] = 0u; a[2] = 0u; a[3] = 1u; a[4] = outBuf; a[5] = 0u;
        uint32_t hr = d3d9_st_call(dev, 26u, a, 6);
        if (hr != 0u || gr32(outBuf) == 0u) create_ok = 0;
    }
    stage = "PoolFull";
    gw32(outBuf, 0xDEADBEEFu);
    memset(a, 0, sizeof(a));
    a[0] = 64u; a[1] = 0u; a[2] = 0u; a[3] = 1u; a[4] = outBuf; a[5] = 0u;
    uint32_t full_hr = d3d9_st_call(dev, 26u, a, 6);
    full_ok = (full_hr == 0x8007000Eu && gr32(outBuf) == 0u) ? 1 : 0;

    /* Release them all and create the same batch again with no Present in
     * between: the next CreateVertexBuffer reclaims the retired slots. */
    stage = "Release1";
    for (int i = 0; i < D3D9_MAX_VB; i++) {
        (void)d3d9_st_call(D3D9_VB_BASE + (uint32_t)i * D3D9_RES_STRIDE, 2u, NULL, 0);
    }
    stage = "ReclaimSameFrame";
    reclaim_ok = 1;
    for (int i = 0; i < D3D9_MAX_VB; i++) {
        gw32(outBuf, 0u);
        memset(a, 0, sizeof(a));
        a[0] = 64u; a[1] = 0u; a[2] = 0u; a[3] = 1u; a[4] = outBuf; a[5] = 0u;
        uint32_t hr = d3d9_st_call(dev, 26u, a, 6);
        if (hr != 0u || gr32(outBuf) == 0u) reclaim_ok = 0;
    }
    stage = "PresentSweep";
    for (int i = 0; i < D3D9_MAX_VB; i++) {
        (void)d3d9_st_call(D3D9_VB_BASE + (uint32_t)i * D3D9_RES_STRIDE, 2u, NULL, 0);
    }
    memset(a, 0, sizeof(a));
    (void)d3d9_st_call(dev, 17u, a, 4);
    int still_used = 0;
    for (int i = 0; i < D3D9_MAX_VB; i++) if (g_d3d9_vb[i].used) still_used++;
    present_ok = (still_used == 0) ? 1 : 0;

    pass = (create_ok && full_ok && reclaim_ok && present_ok) ? 1 : 0;
done:
    if (log && log_cap > 0u) {
        snprintf(log, log_cap,
                 "D3D9 buffer pool self-test %s: create_ok=%d full_ok=%d reclaim_ok=%d present_ok=%d "
                 "slots=%u stage=%s",
                 pass ? "PASS" : "FAIL", create_ok, full_ok, reclaim_ok, present_ok,
                 (unsigned)D3D9_MAX_VB, stage);
    }
    d3d9_reset_state();
    if (temp) {
        g_tmnf_guest_base = saved_base;
        g_tmnf_guest_size = saved_size;
        tmnf_win32_heap_rewind(saved_heap);
        free(temp);
    }
    return pass;
}

/* 0.16.11: draw texture binding self-test. Loads the menu background through
 * D3DXLoadSurfaceFromMemory into a DXT5 texture (the path that used to write
 * uncompressed pixels into compressed texture data and overflow into the next
 * allocation), creates the font atlas right after it, and checks that each
 * fixed-function pixel draw samples the texture bound at stage 0 with that
 * draw's stage state. Also checks the texture names kept for the draw-state
 * change log. */
int tmnf_d3d9_draw_texture_self_test(char *log, size_t log_cap) {
    if (log && log_cap > 0u) log[0] = '\0';
    uint8_t *saved_base = g_tmnf_guest_base;
    uint32_t saved_size = g_tmnf_guest_size;
    uint32_t saved_heap = tmnf_win32_heap_mark();
    const uint32_t temp_size = 128u * 1024u * 1024u;
    uint8_t *temp = (uint8_t *)calloc(1u, temp_size);
    if (temp) {
        g_tmnf_guest_base = temp;
        g_tmnf_guest_size = temp_size;
        tmnf_win32_heap_rewind(0u);
    } else if (!g_tmnf_guest_base) {
        if (log && log_cap > 0u) snprintf(log, log_cap, "D3D9 draw texture self-test FAIL: no guest memory");
        return 0;
    }
    int setup_ok = 0, bg_ok = 0, font_ok = 0, tss_ok = 0, name_ok = 0, log_ok = 0, pass = 0;
    uint8_t p_bg[4] = {0,0,0,0}, p_font[4] = {0,0,0,0}, p_tss[4] = {0,0,0,0};
    const char *stage = "init";
    d3d9_init_if_needed();
    (void)tmnf_d3d9_direct3d_create9(0x20u);
    uint32_t a[16];
    uint32_t outDev = 0x00310000u, pp = 0x00311000u;
    uint32_t outTex = 0x00310050u, lockedRect = 0x00310060u;
    uint32_t outVDecl = 0x00310010u, outShader = 0x00310020u;
    uint32_t ppSurf = 0x00310080u;
    gzero(0x00310000u, 0x800u);
    gw32(pp + 0u, 64u);
    gw32(pp + 4u, 64u);
    memset(a, 0, sizeof(a));
    a[0] = 0u; a[1] = 1u; a[2] = 0u; a[3] = 0x40u; a[4] = pp; a[5] = outDev;
    stage = "CreateDevice";
    (void)d3d9_st_call(D3D9_OBJ, 16u, a, 6);
    uint32_t dev = gr32(outDev);
    if (dev != D3D9_DEV_OBJ) goto done;

    /* Background: 4x4 DXT5 texture loaded through D3DXLoadSurfaceFromMemory. */
    stage = "BackgroundTexture";
    memset(a, 0, sizeof(a));
    a[0] = 4u; a[1] = 4u; a[2] = 1u; a[3] = 0u; a[4] = 0x35545844u; a[5] = 0u; a[6] = outTex; a[7] = 0u;
    (void)d3d9_st_call(dev, 23u, a, 8);
    uint32_t tex_bg = gr32(outTex);
    if (!tex_bg) goto done;

    /* Font atlas created right after the 16-byte compressed background
     * buffer; an overflowing blit would overwrite its pixels. */
    stage = "FontTexture";
    memset(a, 0, sizeof(a));
    a[0] = 16u; a[1] = 16u; a[2] = 1u; a[3] = 0u; a[4] = 21u; a[5] = 0u; a[6] = outTex; a[7] = 0u;
    (void)d3d9_st_call(dev, 23u, a, 8);
    uint32_t tex_font = gr32(outTex);
    if (!tex_font) goto done;
    memset(a, 0, sizeof(a));
    a[0] = 0u; a[1] = lockedRect; a[2] = 0u; a[3] = 0u;
    (void)d3d9_st_call(tex_font, 19u, a, 4);
    uint32_t fbits = gr32(lockedRect + 4u);
    if (!fbits) goto done;
    for (uint32_t i = 0u; i < 16u * 16u; i++) gw32(fbits + i * 4u, 0xFFFF0000u); /* red BGRA */
    a[0] = 0u;
    (void)d3d9_st_call(tex_font, 20u, a, 1);

    stage = "BackgroundLoad";
    memset(a, 0, sizeof(a));
    a[0] = 0u; a[1] = ppSurf;
    (void)d3d9_st_call(tex_bg, 18u, a, 2);
    uint32_t surf_bg = gr32(ppSurf);
    if (!surf_bg) goto done;
    uint32_t src4x4 = 0x00321000u;
    for (uint32_t i = 0u; i < 16u; i++) gw32(src4x4 + i * 4u, 0xFF0000FFu); /* blue BGRA */
    char dlog[256];
    dlog[0] = '\0';
    uint32_t loadargs[10];
    memset(loadargs, 0, sizeof(loadargs));
    loadargs[0] = surf_bg; loadargs[3] = src4x4; loadargs[4] = 21u; loadargs[5] = 16u;
    uint32_t hr = tmnf_d3dx_guest_dispatch("D3DXLoadSurfaceFromMemory", loadargs, 10,
                                            0x00380000u, dlog, sizeof(dlog));
    if (hr != 0u) goto done;
    tmnf_d3d9_set_surface_name(surf_bg, "BackgroundLocalDayTime.tga");
    tmnf_d3d9_set_texture_name(tex_font, "United_00.dds");

    stage = "VertexDeclaration";
    uint32_t pe = 0x00320000u;
    gzero(pe, 24u);
    gw8(pe + 2u, 0u); gw8(pe + 4u, 1u); gw8(pe + 5u, 0u); gw8(pe + 6u, 0u); gw8(pe + 7u, 0u);
    gw8(pe + 10u, 8u); gw8(pe + 12u, 1u); gw8(pe + 13u, 0u); gw8(pe + 14u, 5u); gw8(pe + 15u, 0u);
    gw8(pe + 16u, 0xFFu); gw8(pe + 20u, 17u);
    memset(a, 0, sizeof(a)); a[0] = pe; a[1] = outVDecl;
    (void)d3d9_st_call(dev, 86u, a, 2);
    uint32_t vdecl = gr32(outVDecl);
    if (vdecl) {
        memset(a, 0, sizeof(a)); a[0] = vdecl;
        (void)d3d9_st_call(dev, 87u, a, 1);
    }

    stage = "Shader";
    static uint32_t host_tokens[8192];
    uint32_t ntok = 0u;
    char elog[256];
    elog[0] = '\0';
    static const char vs_asm[] =
        "vs_2_0\n"
        "dcl_position v0\n"
        "dcl_texcoord0 v1\n"
        "mov oPos, v0\n"
        "mov oT0, v1\n";
    int compile_ok = tmnf_d3dx_assemble_shader(vs_asm, (uint32_t)strlen(vs_asm),
                                               host_tokens, 8192u, &ntok, elog, sizeof(elog));
    uint32_t tok_ptr = 0x00322000u;
    gw32(outShader, 0u);
    if (!compile_ok || ntok == 0u || !guest_ok(tok_ptr, ntok * 4u)) goto done;
    for (uint32_t i = 0u; i < ntok; i++) gw32(tok_ptr + i * 4u, host_tokens[i]);
    memset(a, 0, sizeof(a)); a[0] = tok_ptr; a[1] = outShader;
    (void)d3d9_st_call(dev, 91u, a, 2);
    uint32_t vs_obj = gr32(outShader);
    if (!vs_obj) goto done;
    memset(a, 0, sizeof(a)); a[0] = vs_obj;
    (void)d3d9_st_call(dev, 92u, a, 1);
    setup_ok = 1;

    stage = "TextureState";
    for (uint32_t st = 0u; st < 2u; st++) {
        static const struct { uint32_t type, value; } kSamp[] = {
            { 1u, 3u }, { 2u, 3u }, { 5u, 1u }, { 6u, 1u },
        };
        for (size_t i = 0u; i < sizeof(kSamp) / sizeof(kSamp[0]); i++) {
            memset(a, 0, sizeof(a));
            a[0] = st; a[1] = kSamp[i].type; a[2] = kSamp[i].value;
            (void)d3d9_st_call(dev, 69u, a, 3);
        }
    }
    /* Stage 0 selects its texture; stage 1 disabled. */
    static const struct { uint32_t st, type, value; } kTss[] = {
        { 0u, 1u, 2u }, { 0u, 2u, 2u }, { 0u, 3u, 1u }, { 0u, 4u, 2u },
        { 0u, 5u, 2u }, { 0u, 6u, 1u }, { 1u, 1u, 1u }, { 1u, 4u, 1u },
    };
    for (size_t i = 0u; i < sizeof(kTss) / sizeof(kTss[0]); i++) {
        memset(a, 0, sizeof(a));
        a[0] = kTss[i].st; a[1] = kTss[i].type; a[2] = kTss[i].value;
        (void)d3d9_st_call(dev, 67u, a, 3);
    }

    stage = "Geometry";
    uint32_t vbuf = 0x00321000u;
    static const float verts[3][4] = {
        { -0.5f, -0.5f, 0.25f, 0.25f },
        {  0.5f, -0.5f, 0.25f, 0.25f },
        {  0.0f,  0.5f, 0.25f, 0.25f },
    };
    for (int v = 0; v < 3; v++)
        for (int k = 0; k < 4; k++) gwf32(vbuf + (uint32_t)(v * 4 + k) * 4u, verts[v][k]);
    uint32_t vp = 0x00310200u;
    gzero(vp, 24u);
    gw32(vp + 0u, 0u); gw32(vp + 4u, 0u);
    gw32(vp + 8u, 64u); gw32(vp + 12u, 64u);
    gwf32(vp + 16u, 0.0f); gwf32(vp + 20u, 1.0f);
    memset(a, 0, sizeof(a)); a[0] = vp; (void)d3d9_st_call(dev, 47u, a, 1);
    memset(a, 0, sizeof(a)); a[0] = 22u; a[1] = 1u; (void)d3d9_st_call(dev, 57u, a, 2);

    stage = "DrawBackground";
    memset(a, 0, sizeof(a)); a[0] = 0u; a[1] = tex_bg; (void)d3d9_st_call(dev, 65u, a, 2);
    d3d9_draw_up_colour(dev, vbuf, 16u, 0xFF000000u);
    if (!d3d9_present_capture_center(dev, p_bg)) goto done;
    bg_ok = d3d9_pixel_close(g_d3d9_capture, g_d3d9_capture_w, 32u, 32u, 0, 0, 255, 255) ? 1 : 0;

    stage = "DrawFontAtlas";
    memset(a, 0, sizeof(a)); a[0] = 0u; a[1] = tex_font; (void)d3d9_st_call(dev, 65u, a, 2);
    d3d9_draw_up_colour(dev, vbuf, 16u, 0xFF000000u);
    if (!d3d9_present_capture_center(dev, p_font)) goto done;
    font_ok = d3d9_pixel_close(g_d3d9_capture, g_d3d9_capture_w, 32u, 32u, 255, 0, 0, 255) ? 1 : 0;

    /* Stage state: SELECTARG1 with COLORARG1 = TEXTUREFACTOR (green) must
     * override the bound background texture. */
    stage = "DrawTss";
    memset(a, 0, sizeof(a)); a[0] = 60u; a[1] = 0xFF00FF00u; (void)d3d9_st_call(dev, 57u, a, 2);
    memset(a, 0, sizeof(a)); a[0] = 0u; a[1] = 2u; a[2] = 3u; (void)d3d9_st_call(dev, 67u, a, 3);
    memset(a, 0, sizeof(a)); a[0] = 0u; a[1] = tex_bg; (void)d3d9_st_call(dev, 65u, a, 2);
    d3d9_draw_up_colour(dev, vbuf, 16u, 0xFF000000u);
    if (!d3d9_present_capture_center(dev, p_tss)) goto done;
    tss_ok = d3d9_pixel_close(g_d3d9_capture, g_d3d9_capture_w, 32u, 32u, 0, 255, 0, 255) ? 1 : 0;

    {
        D3D9Texture *tbg = d3d9_tex_from_obj(tex_bg);
        D3D9Texture *tfont = d3d9_tex_from_obj(tex_font);
        name_ok = (tbg && strcmp(tbg->name, "BackgroundLocalDayTime.tga") == 0 &&
                   tfont && strcmp(tfont->name, "United_00.dds") == 0) ? 1 : 0;
        log_ok = (g_d3d9_draw_state_logs > 0) ? 1 : 0;
    }
    pass = (setup_ok && bg_ok && font_ok && tss_ok && name_ok && log_ok) ? 1 : 0;
done:
    if (log && log_cap > 0u) {
        snprintf(log, log_cap,
                 "D3D9 draw texture self-test %s: setup_ok=%d bg_ok=%d font_ok=%d tss_ok=%d "
                 "name_ok=%d log_ok=%d bg=(%u,%u,%u,%u) font=(%u,%u,%u,%u) tss=(%u,%u,%u,%u) stage=%s",
                 pass ? "PASS" : "FAIL", setup_ok, bg_ok, font_ok, tss_ok, name_ok, log_ok,
                 p_bg[0], p_bg[1], p_bg[2], p_bg[3],
                 p_font[0], p_font[1], p_font[2], p_font[3],
                 p_tss[0], p_tss[1], p_tss[2], p_tss[3], stage);
    }
    d3d9_reset_state();
    if (temp) {
        g_tmnf_guest_base = saved_base;
        g_tmnf_guest_size = saved_size;
        tmnf_win32_heap_rewind(saved_heap);
        free(temp);
    }
    return pass;
}

/* 0.16.12: D3DCAPS9 parity and multi-stage fixed pixel self-test. Checks
 * MaxTextureBlendStages/MaxSimultaneousTextures/TextureOpCaps, then binds three
 * textures (stages 0..2) with only stage 0's TSS set and requires the draw to
 * combine all three (white * gray * gray = 64). Also exercises the TSS and
 * per-draw log lines (checked by the XCTest log capture). */
int tmnf_d3d9_multistage_self_test(char *log, size_t log_cap) {
    if (log && log_cap > 0u) log[0] = '\0';
    uint8_t *saved_base = g_tmnf_guest_base;
    uint32_t saved_size = g_tmnf_guest_size;
    uint32_t saved_heap = tmnf_win32_heap_mark();
    const uint32_t temp_size = 128u * 1024u * 1024u;
    uint8_t *temp = (uint8_t *)calloc(1u, temp_size);
    if (temp) {
        g_tmnf_guest_base = temp;
        g_tmnf_guest_size = temp_size;
        tmnf_win32_heap_rewind(0u);
    } else if (!g_tmnf_guest_base) {
        if (log && log_cap > 0u) snprintf(log, log_cap, "D3D9 multistage self-test FAIL: no guest memory");
        return 0;
    }
    int setup_ok = 0, caps_ok = 0, stage_count_ok = 0, pixel_ok = 0, pass = 0;
    uint8_t p_center[4] = {0,0,0,0};
    const char *stage = "init";
    d3d9_init_if_needed();
    (void)tmnf_d3d9_direct3d_create9(0x20u);
    uint32_t a[16];
    uint32_t outDev = 0x00310000u, pp = 0x00311000u;
    uint32_t outTex = 0x00310050u, lockedRect = 0x00310060u;
    uint32_t outVDecl = 0x00310010u, outShader = 0x00310020u;
    uint32_t caps = 0x00330000u;
    gzero(0x00310000u, 0x800u);
    gzero(caps, 304u);
    gw32(pp + 0u, 64u);
    gw32(pp + 4u, 64u);
    memset(a, 0, sizeof(a));
    a[0] = 0u; a[1] = 1u; a[2] = 0u; a[3] = 0x40u; a[4] = pp; a[5] = outDev;
    stage = "CreateDevice";
    (void)d3d9_st_call(D3D9_OBJ, 16u, a, 6);
    uint32_t dev = gr32(outDev);
    if (dev != D3D9_DEV_OBJ) goto done;

    stage = "Caps";
    memset(a, 0, sizeof(a)); a[1] = 1u; a[2] = caps;
    (void)d3d9_st_call(D3D9_OBJ, 14u, a, 3);
    caps_ok = gr32(caps + 144u) == 0xBFFFu && gr32(caps + 148u) == 8u &&
              gr32(caps + 152u) == 8u;
    gzero(caps, 304u);
    memset(a, 0, sizeof(a)); a[0] = caps;
    (void)d3d9_st_call(dev, 7u, a, 1);
    caps_ok = caps_ok && gr32(caps) == 1u && gr32(caps + 196u) == 0xFFFE0200u &&
              gr32(caps + 204u) == 0xFFFF0200u && gr32(caps + 144u) == 0xBFFFu &&
              gr32(caps + 148u) == 8u && gr32(caps + 152u) == 8u;

    uint32_t tex[3] = { 0u, 0u, 0u };
    uint32_t fill[3] = { 0xFFFFFFFFu, 0xFF808080u, 0xFF808080u };
    for (int i = 0; i < 3; i++) {
        stage = "CreateTexture";
        memset(a, 0, sizeof(a));
        a[0] = 2u; a[1] = 2u; a[2] = 1u; a[3] = 0u; a[4] = 21u; a[5] = 0u; a[6] = outTex; a[7] = 0u;
        (void)d3d9_st_call(dev, 23u, a, 8);
        tex[i] = gr32(outTex);
        if (!tex[i]) goto done;
        memset(a, 0, sizeof(a));
        a[0] = 0u; a[1] = lockedRect; a[2] = 0u; a[3] = 0u;
        (void)d3d9_st_call(tex[i], 19u, a, 4);
        uint32_t bits = gr32(lockedRect + 4u);
        if (!bits) goto done;
        for (uint32_t k = 0u; k < 4u; k++) gw32(bits + k * 4u, fill[i]);
        a[0] = 0u; (void)d3d9_st_call(tex[i], 20u, a, 1);
    }

    stage = "VertexDeclaration";
    uint32_t pe = 0x00320000u;
    gzero(pe, 24u);
    gw8(pe + 2u, 0u); gw8(pe + 4u, 1u); gw8(pe + 5u, 0u); gw8(pe + 6u, 0u); gw8(pe + 7u, 0u);
    gw8(pe + 10u, 8u); gw8(pe + 12u, 1u); gw8(pe + 13u, 0u); gw8(pe + 14u, 5u); gw8(pe + 15u, 0u);
    gw8(pe + 16u, 0xFFu); gw8(pe + 20u, 17u);
    memset(a, 0, sizeof(a)); a[0] = pe; a[1] = outVDecl;
    (void)d3d9_st_call(dev, 86u, a, 2);
    uint32_t vdecl = gr32(outVDecl);
    if (vdecl) {
        memset(a, 0, sizeof(a)); a[0] = vdecl;
        (void)d3d9_st_call(dev, 87u, a, 1);
    }

    stage = "Shader";
    static uint32_t host_tokens[8192];
    uint32_t ntok = 0u;
    char elog[256];
    elog[0] = '\0';
    static const char vs_asm[] =
        "vs_2_0\n"
        "dcl_position v0\n"
        "dcl_texcoord0 v1\n"
        "mov oPos, v0\n"
        "mov oT0, v1\n";
    int compile_ok = tmnf_d3dx_assemble_shader(vs_asm, (uint32_t)strlen(vs_asm),
                                               host_tokens, 8192u, &ntok, elog, sizeof(elog));
    uint32_t tok_ptr = 0x00322000u;
    gw32(outShader, 0u);
    if (!compile_ok || ntok == 0u || !guest_ok(tok_ptr, ntok * 4u)) goto done;
    for (uint32_t i = 0u; i < ntok; i++) gw32(tok_ptr + i * 4u, host_tokens[i]);
    memset(a, 0, sizeof(a)); a[0] = tok_ptr; a[1] = outShader;
    (void)d3d9_st_call(dev, 91u, a, 2);
    uint32_t vs_obj = gr32(outShader);
    if (!vs_obj) goto done;
    memset(a, 0, sizeof(a)); a[0] = vs_obj;
    (void)d3d9_st_call(dev, 92u, a, 1);
    setup_ok = 1;

    stage = "TextureState";
    for (uint32_t st = 0u; st < 3u; st++) {
        static const struct { uint32_t type, value; } kSamp[] = {
            { 1u, 3u }, { 2u, 3u }, { 5u, 1u }, { 6u, 1u },
        };
        for (size_t i = 0u; i < sizeof(kSamp) / sizeof(kSamp[0]); i++) {
            memset(a, 0, sizeof(a));
            a[0] = st; a[1] = kSamp[i].type; a[2] = kSamp[i].value;
            (void)d3d9_st_call(dev, 69u, a, 3);
        }
    }
    /* Stage 0 TSS only: stages 1 and 2 rely on the bound-texture default. */
    memset(a, 0, sizeof(a)); a[0] = 0u; a[1] = 1u; a[2] = 2u; (void)d3d9_st_call(dev, 67u, a, 3);
    memset(a, 0, sizeof(a)); a[0] = 0u; a[1] = 2u; a[2] = 2u; (void)d3d9_st_call(dev, 67u, a, 3);
    memset(a, 0, sizeof(a)); a[0] = 0u; a[1] = 4u; a[2] = 2u; (void)d3d9_st_call(dev, 67u, a, 3);
    memset(a, 0, sizeof(a)); a[0] = 0u; a[1] = 5u; a[2] = 2u; (void)d3d9_st_call(dev, 67u, a, 3);
    for (uint32_t st = 0u; st < 3u; st++) {
        memset(a, 0, sizeof(a)); a[0] = st; a[1] = tex[st];
        (void)d3d9_st_call(dev, 65u, a, 2);
    }

    stage = "Geometry";
    uint32_t vbuf = 0x00321000u;
    static const float verts[3][4] = {
        { -0.5f, -0.5f, 0.25f, 0.25f },
        {  0.5f, -0.5f, 0.25f, 0.25f },
        {  0.0f,  0.5f, 0.25f, 0.25f },
    };
    for (int v = 0; v < 3; v++)
        for (int k = 0; k < 4; k++) gwf32(vbuf + (uint32_t)(v * 4 + k) * 4u, verts[v][k]);
    uint32_t vp = 0x00310200u;
    gzero(vp, 24u);
    gw32(vp + 0u, 0u); gw32(vp + 4u, 0u);
    gw32(vp + 8u, 64u); gw32(vp + 12u, 64u);
    gwf32(vp + 16u, 0.0f); gwf32(vp + 20u, 1.0f);
    memset(a, 0, sizeof(a)); a[0] = vp; (void)d3d9_st_call(dev, 47u, a, 1);
    memset(a, 0, sizeof(a)); a[0] = 22u; a[1] = 1u; (void)d3d9_st_call(dev, 57u, a, 2);

    stage = "Draw";
    d3d9_draw_up_colour(dev, vbuf, 16u, 0xFFFFFFFFu);
    {
        /* 0.16.59: the draw helper issues a Clear first, which is now stored as
         * a target-aware clear marker in the frame list, so look for the draw
         * itself rather than frame_draws[0]. */
        uint32_t stage_count_seen = 0u;
        int have_draw = 0;
        for (uint32_t i = 0u; i < g_d3d9_frame_draw_count; i++) {
            if (g_d3d9_frame_draws[i].is_clear) continue;
            stage_count_seen = g_d3d9_frame_draws[i].fixed_pixel.stage_count;
            have_draw = 1;
        }
        stage_count_ok = (have_draw && stage_count_seen == 3u) ? 1 : 0;
    }
    if (!d3d9_present_capture_center(dev, p_center)) goto done;
    pixel_ok = d3d9_pixel_close(g_d3d9_capture, g_d3d9_capture_w, 32u, 32u, 64, 64, 64, 255) ? 1 : 0;
    pass = (setup_ok && caps_ok && stage_count_ok && pixel_ok) ? 1 : 0;
done:
    if (log && log_cap > 0u) {
        snprintf(log, log_cap,
                 "D3D9 multistage self-test %s: setup_ok=%d caps_ok=%d stage_count_ok=%d "
                 "pixel_ok=%d center=(%u,%u,%u,%u) stage=%s",
                 pass ? "PASS" : "FAIL", setup_ok, caps_ok, stage_count_ok, pixel_ok,
                 p_center[0], p_center[1], p_center[2], p_center[3], stage);
    }
    d3d9_reset_state();
    if (temp) {
        g_tmnf_guest_base = saved_base;
        g_tmnf_guest_size = saved_size;
        tmnf_win32_heap_rewind(saved_heap);
        free(temp);
    }
    return pass;
}

/* 0.16.10: shader translation rules self-test. Assembles SM2 vertex and pixel
 * shaders and checks that the Metal translation maps texcoord sets, colour
 * outputs, fog output, sampler declarations, fog uniform and alpha test. */
int tmnf_d3d9_shader_translation_self_test(char *log, size_t log_cap) {
    if (log && log_cap > 0u) log[0] = '\0';
    static uint32_t toks[4096];
    uint32_t n = 0u;
    char elog[256];
    elog[0] = '\0';
    int ps_ok = 0, vs_ok = 0, sampler_ok = 0, fog_uniform_ok = 0, alpha_test_ok = 0;
    int uv1_ok = 0, ops_ok = 0, input_mask_ok = 0;
    int ps14_ok = 0, ps14_sampler_ok = 0, cube_ok = 0;
    const char *stage = "init";

    static const char ps_asm[] =
        "ps_2_0\n"
        "dcl_texcoord0 t0\n"
        "dcl_texcoord1 t1\n"
        "def c0, 0.5, 0.25, 0.75, 1.0\n"
        "texld r0, t1, s1\n"
        "lrp r1, c0, r0, c0\n"
        "dp2add r2, r0, c0, c0\n"
        "pow r3, r0, c0\n"
        "cmp r4, r0, c0, r0\n"
        "texkill r0\n"
        "mov oC0, r1\n";
    stage = "ps_assemble";
    if (!tmnf_d3dx_assemble_shader(ps_asm, (uint32_t)strlen(ps_asm), toks, 4096u, &n, elog, sizeof(elog))) {
        goto done;
    }
    TmnfShaderInfo pinfo;
    if (!tmnf_shader_analyze(toks, n, 1, &pinfo)) goto done;
    sampler_ok = ((pinfo.used_sampler_mask & (1u << 1)) != 0u) ? 1 : 0;
    static char msl[65536];
    char slog[512];
    slog[0] = '\0';
    stage = "ps_translate";
    if (!tmnf_translate_dx9_shader(toks, n, 1, msl, sizeof(msl), slog, sizeof(slog))) goto done;
    ps_ok = 1;
    fog_uniform_ok = (strstr(msl, "u_fogColor") != NULL && strstr(msl, "in.fog.x") != NULL) ? 1 : 0;
    alpha_test_ok = (strstr(msl, "u_alphaParams") != NULL && strstr(msl, "discard_fragment()") != NULL) ? 1 : 0;
    uv1_ok = (strstr(msl, "in.uv1") != NULL && strstr(msl, "u_samp1.sample(u_samp1_sampler") != NULL) ? 1 : 0;
    ops_ok = (strstr(msl, "mix(") != NULL && strstr(msl, "pow(") != NULL &&
              strstr(msl, "dot((") != NULL && strstr(msl, "?") != NULL) ? 1 : 0;

    /* 0.16.59: ps_1_4 texture addressing. texld samples the destination
     * register's stage using its source operand (tN or a temp with _dz), and
     * texcrd copies a texture coordinate into a temp register. Every sampled
     * stage must be declared in the Metal function signature. */
    static const char ps14_asm[] =
        "ps_1_4\n"
        "texld r0, t0\n"
        "texld r1, t1\n"
        "texcrd r2.xyz, t2\n"
        "mad r2.xy, r0, c0.x, r2\n"
        "texld r2, r2_dz\n"
        "lrp r0, r1.b, r2, r0\n"
        "mul r0, r0, v0\n";
    n = 0u;
    stage = "ps14_assemble";
    if (!tmnf_d3dx_assemble_shader(ps14_asm, (uint32_t)strlen(ps14_asm), toks, 4096u, &n,
                                   elog, sizeof(elog))) {
        goto done;
    }
    TmnfShaderInfo p14info;
    if (!tmnf_shader_analyze(toks, n, 1, &p14info)) goto done;
    ps14_sampler_ok = ((p14info.used_sampler_mask & 0x7u) == 0x7u) ? 1 : 0;
    msl[0] = '\0';
    slog[0] = '\0';
    stage = "ps14_translate";
    if (!tmnf_translate_dx9_shader(toks, n, 1, msl, sizeof(msl), slog, sizeof(slog))) goto done;
    ps14_ok = (strstr(msl, "texture2d<float> u_samp1") != NULL &&
               strstr(msl, "texture2d<float> u_samp2") != NULL &&
               strstr(msl, "r2.x = (t2).x;") != NULL &&
               strstr(msl, "u_samp2.sample(u_samp2_sampler, (((r2)") != NULL &&
               strstr(msl, "unimpl dx9 op 63") == NULL &&
               strstr(msl, "in.color") != NULL) ? 1 : 0;

    /* 0.16.64: ps_1_1 cube-sampler stage. SM1 shaders have no dcl_cube
     * token, so the bound stage texture decides the sampler type; the cube
     * variant must declare texturecube and sample xyz. */
    static const char ps11_cube_asm[] =
        "ps_1_1\n"
        "tex t0\n"
        "tex t1\n"
        "mul r0, t0, t1\n";
    n = 0u;
    stage = "ps11_cube_assemble";
    if (!tmnf_d3dx_assemble_shader(ps11_cube_asm, (uint32_t)strlen(ps11_cube_asm),
                                   toks, 4096u, &n, elog, sizeof(elog))) {
        goto done;
    }
    msl[0] = '\0';
    slog[0] = '\0';
    stage = "ps11_cube_translate";
    if (!tmnf_translate_dx9_shader_masks(toks, n, 1, 0u, 1u << 1, msl, sizeof(msl),
                                         slog, sizeof(slog))) goto done;
    cube_ok = (strstr(msl, "texture2d<float> u_samp0") != NULL &&
               strstr(msl, "u_samp0.sample(u_samp0_sampler, (in.uv).xy)") != NULL &&
               strstr(msl, "texturecube<float> u_samp1") != NULL &&
               strstr(msl, "u_samp1.sample(u_samp1_sampler, (in.uv1).xyz)") != NULL) ? 1 : 0;

    static const char vs_asm[] =
        "vs_2_0\n"
        "dcl_position v0\n"
        "dcl_texcoord0 v1\n"
        "def c0, 1.0, 0.0, 0.0, 1.0\n"
        "mov oPos, v0\n"
        "mov oT1, v1\n"
        "mov oD1, c0\n"
        "mov oFog, c0\n";
    n = 0u;
    stage = "vs_assemble";
    if (!tmnf_d3dx_assemble_shader(vs_asm, (uint32_t)strlen(vs_asm), toks, 4096u, &n, elog, sizeof(elog))) {
        goto done;
    }
    TmnfShaderInfo vinfo;
    if (!tmnf_shader_analyze(toks, n, 0, &vinfo)) goto done;
    input_mask_ok = ((vinfo.used_input_mask & 0x3u) == 0x3u) ? 1 : 0;
    msl[0] = '\0';
    slog[0] = '\0';
    stage = "vs_translate";
    if (!tmnf_translate_dx9_shader(toks, n, 0, msl, sizeof(msl), slog, sizeof(slog))) goto done;
    vs_ok = (strstr(msl, "out.uv1") != NULL && strstr(msl, "out.color1") != NULL &&
             strstr(msl, "out.fog.x") != NULL && strstr(msl, "in.v1") != NULL &&
             strstr(msl, "out.position") != NULL) ? 1 : 0;

done:
    int pass = (ps_ok && vs_ok && sampler_ok && fog_uniform_ok && alpha_test_ok &&
                uv1_ok && ops_ok && input_mask_ok && ps14_ok && ps14_sampler_ok &&
                cube_ok) ? 1 : 0;
    if (log && log_cap > 0u) {
        snprintf(log, log_cap,
                 "D3D9 shader translation self-test %s: ps_ok=%d vs_ok=%d sampler_ok=%d "
                 "fog_uniform_ok=%d alpha_test_ok=%d uv1_ok=%d ops_ok=%d input_mask_ok=%d "
                 "ps14_ok=%d ps14_sampler_ok=%d cube_ok=%d stage=%s",
                 pass ? "PASS" : "FAIL", ps_ok, vs_ok, sampler_ok, fog_uniform_ok,
                 alpha_test_ok, uv1_ok, ops_ok, input_mask_ok, ps14_ok, ps14_sampler_ok,
                 cube_ok, stage);
    }
    return pass;
}

/* 0.16.10: pixel shader draw self-test. Exercises the translated pixel stage:
 * format 32 (A8B8G8R8) decoding, texcoord set 1 sampling, fog mixing from
 * FOGENABLE/FOGCOLOR/oFog, and alpha-test discard injected into the translated
 * pixel shader. */
int tmnf_d3d9_pixel_shader_self_test(char *log, size_t log_cap) {
    if (log && log_cap > 0u) log[0] = '\0';
    uint8_t *saved_base = g_tmnf_guest_base;
    uint32_t saved_size = g_tmnf_guest_size;
    uint32_t saved_heap = tmnf_win32_heap_mark();
    const uint32_t temp_size = 128u * 1024u * 1024u;
    uint8_t *temp = (uint8_t *)calloc(1u, temp_size);
    if (temp) {
        g_tmnf_guest_base = temp;
        g_tmnf_guest_size = temp_size;
        tmnf_win32_heap_rewind(0u);
    } else if (!g_tmnf_guest_base) {
        if (log && log_cap > 0u) snprintf(log, log_cap, "D3D9 pixel shader self-test FAIL: no guest memory");
        return 0;
    }
    int pass = 0;
    int setup_ok = 0, uv1_ok = 0, fog_ok = 0, discard_ok = 0, alpha_pass_ok = 0;
    int hybrid_ok = 0, hybrid_path_ok = 0;
    uint8_t p_uv1[4] = {0,0,0,0}, p_fog[4] = {0,0,0,0}, p_discard[4] = {0,0,0,0}, p_pass[4] = {0,0,0,0};
    uint8_t p_hybrid[4] = {0,0,0,0};
    const char *stage = "init";
    d3d9_init_if_needed();
    (void)tmnf_d3d9_direct3d_create9(0x20u);
    uint32_t a[8];
    uint32_t outDev = 0x00310000u, pp = 0x00311000u;
    uint32_t outTex = 0x00310050u, lockedRect = 0x00310060u;
    uint32_t outVDecl = 0x00310010u, outShader = 0x00310020u;
    uint32_t psBase = 0x00310024u;
    gzero(0x00310000u, 0x400u);
    gw32(pp + 0u, 64u);
    gw32(pp + 4u, 64u);
    memset(a, 0, sizeof(a));
    a[0] = 0u; a[1] = 0u; a[2] = 0u; a[3] = 0x40u; a[4] = pp; a[5] = outDev;
    stage = "CreateDevice";
    (void)d3d9_st_call(D3D9_OBJ, 16u, a, 6);
    uint32_t dev = gr32(outDev);
    if (dev != D3D9_DEV_OBJ) goto done;

    /* 2x2 D3DFMT_A8B8G8R8 texture (format 32): left red, right blue in RGBA
     * byte order, so a byte-swapped decode would sample the wrong side. */
    stage = "CreateTexture";
    memset(a, 0, sizeof(a));
    a[0] = 2u; a[1] = 2u; a[2] = 1u; a[3] = 0u; a[4] = 32u; a[5] = 0u; a[6] = outTex; a[7] = 0u;
    (void)d3d9_st_call(dev, 23u, a, 8);
    uint32_t tex = gr32(outTex);
    if (!tex) goto done;
    memset(a, 0, sizeof(a));
    a[0] = 0u; a[1] = lockedRect; a[2] = 0u; a[3] = 0u;
    (void)d3d9_st_call(tex, 19u, a, 4);
    uint32_t bits = gr32(lockedRect + 4u);
    if (!bits) goto done;
    for (uint32_t row = 0u; row < 2u; row++) {
        gw8(bits + row * 8u + 0u, 255u); gw8(bits + row * 8u + 1u, 0u);
        gw8(bits + row * 8u + 2u, 0u); gw8(bits + row * 8u + 3u, 255u);
        gw8(bits + row * 8u + 4u, 0u); gw8(bits + row * 8u + 5u, 0u);
        gw8(bits + row * 8u + 6u, 255u); gw8(bits + row * 8u + 7u, 255u);
    }
    a[0] = 0u; (void)d3d9_st_call(tex, 20u, a, 1);

    stage = "TextureState";
    memset(a, 0, sizeof(a)); a[0] = 0u; a[1] = tex; (void)d3d9_st_call(dev, 65u, a, 2);
    static const struct { uint32_t type, value; } kSamp[] = {
        { 1u, 3u }, { 2u, 3u }, { 5u, 1u }, { 6u, 1u },
    };
    for (size_t i = 0u; i < sizeof(kSamp) / sizeof(kSamp[0]); i++) {
        memset(a, 0, sizeof(a));
        a[0] = 0u; a[1] = kSamp[i].type; a[2] = kSamp[i].value;
        (void)d3d9_st_call(dev, 69u, a, 3);
    }

    /* Declaration: POSITION float2 at 0, TEXCOORD0 float2 at 8, TEXCOORD1
     * float2 at 16, stride 24. */
    stage = "VertexDeclaration";
    uint32_t pe = 0x00320000u;
    gzero(pe, 32u);
    gw8(pe + 2u, 0u); gw8(pe + 4u, 1u); gw8(pe + 5u, 0u); gw8(pe + 6u, 0u); gw8(pe + 7u, 0u);
    gw8(pe + 10u, 8u); gw8(pe + 12u, 1u); gw8(pe + 13u, 0u); gw8(pe + 14u, 5u); gw8(pe + 15u, 0u);
    gw8(pe + 18u, 16u); gw8(pe + 20u, 1u); gw8(pe + 21u, 0u); gw8(pe + 22u, 5u); gw8(pe + 23u, 1u);
    gw8(pe + 24u, 0xFFu); gw8(pe + 25u, 0u); gw8(pe + 28u, 17u);
    memset(a, 0, sizeof(a)); a[0] = pe; a[1] = outVDecl;
    (void)d3d9_st_call(dev, 86u, a, 2);
    uint32_t vdecl = gr32(outVDecl);
    if (!vdecl) goto done;
    memset(a, 0, sizeof(a)); a[0] = vdecl;
    (void)d3d9_st_call(dev, 87u, a, 1);

    stage = "VS";
    static uint32_t host_tokens[8192];
    uint32_t ntok = 0u;
    char elog[256];
    elog[0] = '\0';
    static const char vs_asm[] =
        "vs_2_0\n"
        "dcl_position v0\n"
        "dcl_texcoord0 v1\n"
        "dcl_texcoord1 v2\n"
        "def c0, 0.25, 0.0, 0.0, 0.0\n"
        "mov oPos, v0\n"
        "mov oT0, v1\n"
        "mov oT1, v2\n"
        "mov oFog, c0\n";
    if (!tmnf_d3dx_assemble_shader(vs_asm, (uint32_t)strlen(vs_asm), host_tokens, 8192u, &ntok, elog, sizeof(elog))) {
        goto done;
    }
    uint32_t tok_ptr = 0x00322000u;
    gw32(outShader, 0u);
    if (ntok == 0u || !guest_ok(tok_ptr, ntok * 4u)) goto done;
    for (uint32_t i = 0u; i < ntok; i++) gw32(tok_ptr + i * 4u, host_tokens[i]);
    memset(a, 0, sizeof(a)); a[0] = tok_ptr; a[1] = outShader;
    (void)d3d9_st_call(dev, 91u, a, 2);
    uint32_t vs_obj = gr32(outShader);
    if (!vs_obj) goto done;
    memset(a, 0, sizeof(a)); a[0] = vs_obj;
    (void)d3d9_st_call(dev, 92u, a, 1);

    static const char ps_sample_asm[] =
        "ps_2_0\n"
        "dcl_texcoord1 t1\n"
        "texld r0, t1, s0\n"
        "mov oC0, r0\n";
    ntok = 0u;
    elog[0] = '\0';
    gw32(psBase, 0u);
    if (!tmnf_d3dx_assemble_shader(ps_sample_asm, (uint32_t)strlen(ps_sample_asm),
                                   host_tokens, 8192u, &ntok, elog, sizeof(elog))) goto done;
    if (ntok == 0u) goto done;
    for (uint32_t i = 0u; i < ntok; i++) gw32(tok_ptr + i * 4u, host_tokens[i]);
    memset(a, 0, sizeof(a)); a[0] = tok_ptr; a[1] = psBase;
    (void)d3d9_st_call(dev, 106u, a, 2);
    uint32_t ps_sample = gr32(psBase);
    if (!ps_sample) goto done;

    static const char ps_alpha_asm[] =
        "ps_2_0\n"
        "mov r0, c0\n"
        "mov oC0, r0\n";
    ntok = 0u;
    elog[0] = '\0';
    gw32(psBase + 4u, 0u);
    if (!tmnf_d3dx_assemble_shader(ps_alpha_asm, (uint32_t)strlen(ps_alpha_asm),
                                   host_tokens, 8192u, &ntok, elog, sizeof(elog))) goto done;
    if (ntok == 0u) goto done;
    for (uint32_t i = 0u; i < ntok; i++) gw32(tok_ptr + i * 4u, host_tokens[i]);
    memset(a, 0, sizeof(a)); a[0] = tok_ptr; a[1] = psBase + 4u;
    (void)d3d9_st_call(dev, 106u, a, 2);
    uint32_t ps_alpha = gr32(psBase + 4u);
    if (!ps_alpha) goto done;

    uint32_t cptr = 0x00324000u;
    gwf32(cptr + 0u, 1.0f); gwf32(cptr + 4u, 0.0f);
    gwf32(cptr + 8u, 0.0f); gwf32(cptr + 12u, 0.25f);
    memset(a, 0, sizeof(a)); a[0] = 0u; a[1] = cptr; a[2] = 1u;
    (void)d3d9_st_call(dev, 109u, a, 3);

    uint32_t vbuf = 0x00321000u;
    static const float verts[3][6] = {
        { -0.5f, -0.5f, 0.25f, 0.25f, 0.75f, 0.75f },
        {  0.5f, -0.5f, 0.25f, 0.25f, 0.75f, 0.75f },
        {  0.0f,  0.5f, 0.25f, 0.25f, 0.75f, 0.75f },
    };
    for (int v = 0; v < 3; v++)
        for (int k = 0; k < 6; k++) gwf32(vbuf + (uint32_t)(v * 6 + k) * 4u, verts[v][k]);
    uint32_t vp = 0x00310200u;
    gzero(vp, 24u);
    gw32(vp + 0u, 0u); gw32(vp + 4u, 0u);
    gw32(vp + 8u, 64u); gw32(vp + 12u, 64u);
    gwf32(vp + 16u, 0.0f); gwf32(vp + 20u, 1.0f);
    memset(a, 0, sizeof(a)); a[0] = vp; (void)d3d9_st_call(dev, 47u, a, 1);
    /* Keep the test triangle (counter-clockwise in clip space) visible. */
    memset(a, 0, sizeof(a)); a[0] = 22u; a[1] = 1u; (void)d3d9_st_call(dev, 57u, a, 2);

    stage = "DrawSample";
    memset(a, 0, sizeof(a)); a[0] = ps_sample; (void)d3d9_st_call(dev, 107u, a, 1);
    memset(a, 0, sizeof(a)); a[0] = 15u; a[1] = 0u; (void)d3d9_st_call(dev, 57u, a, 2);
    memset(a, 0, sizeof(a)); a[0] = 28u; a[1] = 0u; (void)d3d9_st_call(dev, 57u, a, 2);
    d3d9_draw_up_colour(dev, vbuf, 24u, 0xFF000000u);
    setup_ok = 1;
    if (!d3d9_present_capture_center(dev, p_uv1)) goto done;
    uv1_ok = d3d9_pixel_close(g_d3d9_capture, g_d3d9_capture_w, 32u, 32u, 0, 0, 255, 255) ? 1 : 0;

    stage = "DrawFog";
    memset(a, 0, sizeof(a)); a[0] = 28u; a[1] = 1u; (void)d3d9_st_call(dev, 57u, a, 2);
    memset(a, 0, sizeof(a)); a[0] = 34u; a[1] = 0xFFFF0000u; (void)d3d9_st_call(dev, 57u, a, 2);
    d3d9_draw_up_colour(dev, vbuf, 24u, 0xFF000000u);
    if (!d3d9_present_capture_center(dev, p_fog)) goto done;
    fog_ok = (p_fog[0] >= 183u && p_fog[0] <= 199u && p_fog[1] <= 16u &&
              p_fog[2] >= 56u && p_fog[2] <= 72u && p_fog[3] >= 240u) ? 1 : 0;
    memset(a, 0, sizeof(a)); a[0] = 28u; a[1] = 0u; (void)d3d9_st_call(dev, 57u, a, 2);

    stage = "DrawAlphaDiscard";
    memset(a, 0, sizeof(a)); a[0] = ps_alpha; (void)d3d9_st_call(dev, 107u, a, 1);
    memset(a, 0, sizeof(a)); a[0] = 15u; a[1] = 1u; (void)d3d9_st_call(dev, 57u, a, 2);
    memset(a, 0, sizeof(a)); a[0] = 24u; a[1] = 128u; (void)d3d9_st_call(dev, 57u, a, 2);
    memset(a, 0, sizeof(a)); a[0] = 25u; a[1] = 5u; (void)d3d9_st_call(dev, 57u, a, 2);
    d3d9_draw_up_colour(dev, vbuf, 24u, 0xFF000000u);
    if (!d3d9_present_capture_center(dev, p_discard)) goto done;
    discard_ok = d3d9_pixel_close(g_d3d9_capture, g_d3d9_capture_w, 32u, 32u, 0, 0, 0, 255) ? 1 : 0;

    stage = "DrawAlphaPass";
    memset(a, 0, sizeof(a)); a[0] = 25u; a[1] = 2u; (void)d3d9_st_call(dev, 57u, a, 2);
    d3d9_draw_up_colour(dev, vbuf, 24u, 0xFF000000u);
    if (!d3d9_present_capture_center(dev, p_pass)) goto done;
    alpha_pass_ok = (p_pass[0] >= 240u && p_pass[1] <= 16u && p_pass[2] <= 16u &&
                     p_pass[3] >= 56u && p_pass[3] <= 72u) ? 1 : 0;

    /* 0.16.66: D3D9 pixel shader with fixed-function vertex processing
     * (D3DVS_NULL). The SM1 shader swaps red and blue so the draw proves the
     * translated pixel shader ran over the fixed-function vertex data (the
     * fixed-function pixel stage would leave the texture red). */
    stage = "DrawFixedVertexPS";
    static const char ps_hybrid_asm[] =
        "ps_1_1\n"
        "tex t0\n"
        "mov r0, t0.bgra\n";
    ntok = 0u;
    elog[0] = '\0';
    uint32_t outHybrid = psBase + 8u;
    gw32(outHybrid, 0u);
    if (!tmnf_d3dx_assemble_shader(ps_hybrid_asm, (uint32_t)strlen(ps_hybrid_asm),
                                   host_tokens, 8192u, &ntok, elog, sizeof(elog))) goto done;
    if (ntok == 0u) goto done;
    for (uint32_t i = 0u; i < ntok; i++) gw32(tok_ptr + i * 4u, host_tokens[i]);
    memset(a, 0, sizeof(a)); a[0] = tok_ptr; a[1] = outHybrid;
    (void)d3d9_st_call(dev, 106u, a, 2);
    uint32_t ps_hybrid = gr32(outHybrid);
    if (!ps_hybrid) goto done;
    memset(a, 0, sizeof(a)); a[0] = 0u; (void)d3d9_st_call(dev, 92u, a, 1); /* SetVertexShader(NULL) */
    memset(a, 0, sizeof(a)); a[0] = ps_hybrid; (void)d3d9_st_call(dev, 107u, a, 1);
    memset(a, 0, sizeof(a)); a[0] = 0u; a[1] = tex; (void)d3d9_st_call(dev, 65u, a, 2);
    memset(a, 0, sizeof(a)); a[0] = 15u; a[1] = 0u; (void)d3d9_st_call(dev, 57u, a, 2);
    memset(a, 0, sizeof(a)); a[0] = 28u; a[1] = 0u; (void)d3d9_st_call(dev, 57u, a, 2);
    d3d9_draw_up_colour(dev, vbuf, 24u, 0xFF000000u);
    for (uint32_t i = 0u; i < g_d3d9_frame_draw_count; i++) {
        D3D9FrameDraw *fd = &g_d3d9_frame_draws[i];
        if (fd->is_clear) continue;
        if (fd->use_shader && fd->shader_fixed_vs && fd->shader_ps_msl) hybrid_path_ok = 1;
    }
    if (!d3d9_present_capture_center(dev, p_hybrid)) goto done;
    hybrid_ok = d3d9_pixel_close(g_d3d9_capture, g_d3d9_capture_w, 32u, 32u, 0, 0, 255, 255) ? 1 : 0;

    pass = (setup_ok && uv1_ok && fog_ok && discard_ok && alpha_pass_ok &&
            hybrid_ok && hybrid_path_ok) ? 1 : 0;
done:
    if (log && log_cap > 0u) {
        snprintf(log, log_cap,
                 "D3D9 pixel shader self-test %s: setup_ok=%d uv1_ok=%d fog_ok=%d discard_ok=%d "
                 "alpha_pass_ok=%d hybrid_ok=%d hybrid_path_ok=%d uv1=(%u,%u,%u,%u) fog=(%u,%u,%u,%u) "
                 "discard=(%u,%u,%u,%u) pass=(%u,%u,%u,%u) hybrid=(%u,%u,%u,%u) stage=%s",
                 pass ? "PASS" : "FAIL", setup_ok, uv1_ok, fog_ok, discard_ok, alpha_pass_ok,
                 hybrid_ok, hybrid_path_ok,
                 p_uv1[0], p_uv1[1], p_uv1[2], p_uv1[3],
                 p_fog[0], p_fog[1], p_fog[2], p_fog[3],
                 p_discard[0], p_discard[1], p_discard[2], p_discard[3],
                 p_pass[0], p_pass[1], p_pass[2], p_pass[3],
                 p_hybrid[0], p_hybrid[1], p_hybrid[2], p_hybrid[3], stage);
    }
    d3d9_reset_state();
    if (temp) {
        g_tmnf_guest_base = saved_base;
        g_tmnf_guest_size = saved_size;
        tmnf_win32_heap_rewind(saved_heap);
        free(temp);
    }
    return pass;
}

/* 0.16.14: every texture mip level has its own guest storage and pitch.
 * Writes level 0 red, level 1 green and level 2 blue into an 8x8 texture and
 * checks that the smaller levels do not overwrite level 0: LockRect returns
 * distinct pointers and per-level pitch, GetLevelDesc/GetSurfaceLevel report
 * the level size, and a draw sampling the texture reads the red level 0. */
int tmnf_d3d9_texture_levels_self_test(char *log, size_t log_cap) {
    if (log && log_cap > 0u) log[0] = '\0';
    uint8_t *saved_base = g_tmnf_guest_base;
    uint32_t saved_size = g_tmnf_guest_size;
    uint32_t saved_heap = tmnf_win32_heap_mark();
    const uint32_t temp_size = 128u * 1024u * 1024u;
    uint8_t *temp = (uint8_t *)calloc(1u, temp_size);
    if (temp) {
        g_tmnf_guest_base = temp;
        g_tmnf_guest_size = temp_size;
        tmnf_win32_heap_rewind(0u);
    } else if (!g_tmnf_guest_base) {
        if (log && log_cap > 0u) snprintf(log, log_cap, "D3D9 texture levels self-test FAIL: no guest memory");
        return 0;
    }
    int setup_ok = 0, count_ok = 0, ptrs_ok = 0, pitches_ok = 0;
    int desc_ok = 0, surface_ok = 0, pixel_ok = 0, pass = 0;
    uint8_t p_center[4] = {0,0,0,0};
    const char *stage = "init";
    d3d9_init_if_needed();
    (void)tmnf_d3d9_direct3d_create9(0x20u);
    uint32_t a[16];
    uint32_t outDev = 0x00310000u, pp = 0x00311000u;
    uint32_t outTex = 0x00310050u, lockedRect = 0x00310060u;
    uint32_t outVDecl = 0x00310010u, outShader = 0x00310020u;
    uint32_t desc = 0x00310080u, ppSurf = 0x00310090u;
    gzero(0x00310000u, 0x800u);
    gw32(pp + 0u, 64u);
    gw32(pp + 4u, 64u);
    memset(a, 0, sizeof(a));
    a[0] = 0u; a[1] = 1u; a[2] = 0u; a[3] = 0x40u; a[4] = pp; a[5] = outDev;
    stage = "CreateDevice";
    (void)d3d9_st_call(D3D9_OBJ, 16u, a, 6);
    uint32_t dev = gr32(outDev);
    if (dev != D3D9_DEV_OBJ) goto done;

    stage = "CreateTexture";
    memset(a, 0, sizeof(a));
    a[0] = 8u; a[1] = 8u; a[2] = 3u; a[3] = 0u; a[4] = 21u; a[5] = 0u; a[6] = outTex; a[7] = 0u;
    (void)d3d9_st_call(dev, 23u, a, 8);
    uint32_t tex = gr32(outTex);
    if (!tex) goto done;

    count_ok = (d3d9_tex_from_obj(tex) && d3d9_tex_from_obj(tex)->levels == 3u) ? 1 : 0;

    stage = "LockLevels";
    uint32_t ptrs[3] = { 0u, 0u, 0u };
    uint32_t pitches[3] = { 0u, 0u, 0u };
    static const uint32_t fills[3] = { 0xFFFF0000u, 0xFF00FF00u, 0xFF0000FFu };
    for (uint32_t lvl = 0u; lvl < 3u; lvl++) {
        memset(a, 0, sizeof(a));
        a[0] = lvl; a[1] = lockedRect; a[2] = 0u; a[3] = 0u;
        uint32_t hr = d3d9_st_call(tex, 19u, a, 4);
        uint32_t ptr = gr32(lockedRect + 4u);
        uint32_t pitch = gr32(lockedRect + 0u);
        ptrs[lvl] = ptr;
        pitches[lvl] = pitch;
        if (hr != 0u || !ptr) goto done;
        uint32_t lw = 8u >> lvl, lh = 8u >> lvl;
        for (uint32_t y = 0u; y < lh; y++)
            for (uint32_t x = 0u; x < lw; x++)
                gw32(ptr + y * pitch + x * 4u, fills[lvl]);
        memset(a, 0, sizeof(a)); a[0] = lvl;
        (void)d3d9_st_call(tex, 20u, a, 1);
    }
    ptrs_ok = (ptrs[0] && ptrs[1] && ptrs[2] &&
               ptrs[0] != ptrs[1] && ptrs[1] != ptrs[2] && ptrs[0] != ptrs[2]) ? 1 : 0;
    pitches_ok = (pitches[0] == 32u && pitches[1] == 16u && pitches[2] == 8u) ? 1 : 0;

    stage = "LevelDesc";
    gzero(desc, 32u);
    memset(a, 0, sizeof(a)); a[0] = 1u; a[1] = desc;
    (void)d3d9_st_call(tex, 17u, a, 2);
    desc_ok = (gr32(desc + 24u) == 4u && gr32(desc + 28u) == 4u) ? 1 : 0;

    stage = "SurfaceLevel";
    gw32(ppSurf, 0u);
    memset(a, 0, sizeof(a)); a[0] = 1u; a[1] = ppSurf;
    (void)d3d9_st_call(tex, 18u, a, 2);
    uint32_t surf = gr32(ppSurf);
    if (surf) {
        gzero(desc, 32u);
        memset(a, 0, sizeof(a)); a[0] = desc;
        (void)d3d9_st_call(surf, 12u, a, 1);
        surface_ok = (gr32(desc + 24u) == 4u && gr32(desc + 28u) == 4u) ? 1 : 0;
        memset(a, 0, sizeof(a));
        (void)d3d9_st_call(surf, 2u, a, 0);
    }

    stage = "VertexDeclaration";
    uint32_t pe = 0x00320000u;
    gzero(pe, 24u);
    gw8(pe + 2u, 0u); gw8(pe + 4u, 1u); gw8(pe + 5u, 0u); gw8(pe + 6u, 0u); gw8(pe + 7u, 0u);
    gw8(pe + 10u, 8u); gw8(pe + 12u, 1u); gw8(pe + 13u, 0u); gw8(pe + 14u, 5u); gw8(pe + 15u, 0u);
    gw8(pe + 16u, 0xFFu); gw8(pe + 20u, 17u);
    memset(a, 0, sizeof(a)); a[0] = pe; a[1] = outVDecl;
    (void)d3d9_st_call(dev, 86u, a, 2);
    uint32_t vdecl = gr32(outVDecl);
    if (!vdecl) goto done;
    memset(a, 0, sizeof(a)); a[0] = vdecl;
    (void)d3d9_st_call(dev, 87u, a, 1);

    stage = "Shader";
    static uint32_t host_tokens[8192];
    uint32_t ntok = 0u;
    char elog[256];
    elog[0] = '\0';
    static const char vs_asm[] =
        "vs_2_0\n"
        "dcl_position v0\n"
        "dcl_texcoord0 v1\n"
        "mov oPos, v0\n"
        "mov oT0, v1\n";
    if (!tmnf_d3dx_assemble_shader(vs_asm, (uint32_t)strlen(vs_asm),
                                   host_tokens, 8192u, &ntok, elog, sizeof(elog)) ||
        ntok == 0u)
        goto done;
    uint32_t tok_ptr = 0x00322000u;
    if (!guest_ok(tok_ptr, ntok * 4u)) goto done;
    for (uint32_t i = 0u; i < ntok; i++) gw32(tok_ptr + i * 4u, host_tokens[i]);
    gw32(outShader, 0u);
    memset(a, 0, sizeof(a)); a[0] = tok_ptr; a[1] = outShader;
    (void)d3d9_st_call(dev, 91u, a, 2);
    uint32_t vs_obj = gr32(outShader);
    if (!vs_obj) goto done;
    memset(a, 0, sizeof(a)); a[0] = vs_obj;
    (void)d3d9_st_call(dev, 92u, a, 1);
    setup_ok = 1;

    stage = "TextureState";
    for (uint32_t st = 0u; st < 2u; st++) {
        static const struct { uint32_t type, value; } kSamp[] = {
            { 1u, 3u }, { 2u, 3u }, { 5u, 1u }, { 6u, 1u },
        };
        for (size_t i = 0u; i < sizeof(kSamp) / sizeof(kSamp[0]); i++) {
            memset(a, 0, sizeof(a));
            a[0] = st; a[1] = kSamp[i].type; a[2] = kSamp[i].value;
            (void)d3d9_st_call(dev, 69u, a, 3);
        }
    }
    static const struct { uint32_t st, type, value; } kTss[] = {
        { 0u, 1u, 2u }, { 0u, 2u, 2u }, { 0u, 3u, 1u }, { 0u, 4u, 2u },
        { 0u, 5u, 2u }, { 0u, 6u, 1u }, { 1u, 1u, 1u }, { 1u, 4u, 1u },
    };
    for (size_t i = 0u; i < sizeof(kTss) / sizeof(kTss[0]); i++) {
        memset(a, 0, sizeof(a));
        a[0] = kTss[i].st; a[1] = kTss[i].type; a[2] = kTss[i].value;
        (void)d3d9_st_call(dev, 67u, a, 3);
    }

    stage = "Geometry";
    uint32_t vbuf = 0x00321000u;
    static const float verts[3][4] = {
        { -0.5f, -0.5f, 0.25f, 0.25f },
        {  0.5f, -0.5f, 0.25f, 0.25f },
        {  0.0f,  0.5f, 0.25f, 0.25f },
    };
    for (int v = 0; v < 3; v++)
        for (int k = 0; k < 4; k++) gwf32(vbuf + (uint32_t)(v * 4 + k) * 4u, verts[v][k]);
    uint32_t vp = 0x00310200u;
    gzero(vp, 24u);
    gw32(vp + 0u, 0u); gw32(vp + 4u, 0u);
    gw32(vp + 8u, 64u); gw32(vp + 12u, 64u);
    gwf32(vp + 16u, 0.0f); gwf32(vp + 20u, 1.0f);
    memset(a, 0, sizeof(a)); a[0] = vp; (void)d3d9_st_call(dev, 47u, a, 1);
    memset(a, 0, sizeof(a)); a[0] = 22u; a[1] = 1u; (void)d3d9_st_call(dev, 57u, a, 2);

    stage = "Draw";
    memset(a, 0, sizeof(a)); a[0] = 0u; a[1] = tex; (void)d3d9_st_call(dev, 65u, a, 2);
    d3d9_draw_up_colour(dev, vbuf, 16u, 0xFF000000u);
    if (!d3d9_present_capture_center(dev, p_center)) goto done;
    pixel_ok = d3d9_pixel_close(g_d3d9_capture, g_d3d9_capture_w, 32u, 32u, 255, 0, 0, 255) ? 1 : 0;
    pass = (setup_ok && count_ok && ptrs_ok && pitches_ok && desc_ok && surface_ok && pixel_ok) ? 1 : 0;
done:
    if (log && log_cap > 0u) {
        snprintf(log, log_cap,
                 "D3D9 texture levels self-test %s: setup_ok=%d count_ok=%d ptrs_ok=%d "
                 "pitches_ok=%d desc_ok=%d surface_ok=%d pixel_ok=%d center=(%u,%u,%u,%u) stage=%s",
                 pass ? "PASS" : "FAIL", setup_ok, count_ok, ptrs_ok, pitches_ok,
                 desc_ok, surface_ok, pixel_ok,
                 p_center[0], p_center[1], p_center[2], p_center[3], stage);
    }
    d3d9_reset_state();
    if (temp) {
        g_tmnf_guest_base = saved_base;
        g_tmnf_guest_size = saved_size;
        tmnf_win32_heap_rewind(saved_heap);
        free(temp);
    }
    return pass;
}

/* 0.16.15: fixed-function texture coordinate generation self-test. Draws with
 * a two-stream vertex declaration (position + texcoord in stream 0, normal in
 * stream 1), D3DTSS_TCI camera-space normal / reflection vector, a COUNT2
 * texture transform matrix and a 2x2 colour texture. The generated and
 * transformed coordinates must sample the texel the matrix selects, not the
 * vertex's own TEXCOORD0. */
int tmnf_d3d9_texgen_self_test(char *log, size_t log_cap) {
    if (log && log_cap > 0u) log[0] = '\0';
    uint8_t *saved_base = g_tmnf_guest_base;
    uint32_t saved_size = g_tmnf_guest_size;
    uint32_t saved_heap = tmnf_win32_heap_mark();
    const uint32_t temp_size = 128u * 1024u * 1024u;
    uint8_t *temp = (uint8_t *)calloc(1u, temp_size);
    if (temp) {
        g_tmnf_guest_base = temp;
        g_tmnf_guest_size = temp_size;
        tmnf_win32_heap_rewind(0u);
    } else if (!g_tmnf_guest_base) {
        if (log && log_cap > 0u) snprintf(log, log_cap, "D3D9 texgen self-test FAIL: no guest memory");
        return 0;
    }
    int pass = 0;
    int setup_ok = 0, stream_ok = 0, normal_ok = 0, reflection_ok = 0;
    uint8_t p_normal[4] = {0,0,0,0}, p_refl[4] = {0,0,0,0};
    const char *stage = "init";
    d3d9_init_if_needed();
    (void)tmnf_d3d9_direct3d_create9(0x20u);
    uint32_t a[10];
    uint32_t outDev = 0x00310000u, pp = 0x00311000u;
    uint32_t outTex = 0x00310050u, lockedRect = 0x00310060u;
    uint32_t outVDecl = 0x00310010u, outVB = 0x00310030u, lockPtr = 0x00310070u;
    gzero(0x00310000u, 0x800u);
    gw32(pp + 0u, 64u);
    gw32(pp + 4u, 64u);
    memset(a, 0, sizeof(a));
    a[0] = 0u; a[1] = 1u; a[2] = 0u; a[3] = 0x40u; a[4] = pp; a[5] = outDev;
    stage = "CreateDevice";
    (void)d3d9_st_call(D3D9_OBJ, 16u, a, 6);
    uint32_t dev = gr32(outDev);
    if (dev != D3D9_DEV_OBJ) goto done;

    stage = "Texture";
    memset(a, 0, sizeof(a));
    a[0] = 2u; a[1] = 2u; a[2] = 1u; a[3] = 0u; a[4] = 21u; a[5] = 0u; a[6] = outTex; a[7] = 0u;
    (void)d3d9_st_call(dev, 23u, a, 8);
    uint32_t tex = gr32(outTex);
    if (!tex) goto done;
    memset(a, 0, sizeof(a));
    a[0] = 0u; a[1] = lockedRect; a[2] = 0u; a[3] = 0u;
    (void)d3d9_st_call(tex, 19u, a, 4);
    uint32_t tbits = gr32(lockedRect + 4u);
    if (!tbits) goto done;
    gw32(tbits + 0u, 0xFFFF0000u);  /* (0,0) red */
    gw32(tbits + 4u, 0xFF00FF00u);  /* (1,0) green */
    gw32(tbits + 8u, 0xFF0000FFu);  /* (0,1) blue */
    gw32(tbits + 12u, 0xFFFFFFFFu); /* (1,1) white */
    a[0] = 0u; (void)d3d9_st_call(tex, 20u, a, 1);

    stage = "VertexBuffers";
    uint32_t vb_tex_a = 0u, vb_tex_b = 0u, vb_norm = 0u;
    {
        static const float kPos[3][3] = {
            { -1.0f, -1.0f, 0.0f }, { 3.0f, -1.0f, 0.0f }, { -1.0f, 3.0f, 0.0f },
        };
        for (int which = 0; which < 2; which++) {
            uint32_t outv = 0x00310020u + (uint32_t)which * 4u;
            memset(a, 0, sizeof(a));
            a[0] = 60u; a[1] = 0u; a[2] = 0u; a[3] = 0u; a[4] = outv; a[5] = 0u;
            (void)d3d9_st_call(dev, 26u, a, 6);
            uint32_t vb = gr32(outv);
            if (!vb) goto done;
            memset(a, 0, sizeof(a));
            a[0] = 0u; a[1] = 0u; a[2] = lockPtr; a[3] = 0u;
            (void)d3d9_st_call(vb, 11u, a, 4);
            uint32_t bits = gr32(lockPtr);
            if (!bits) goto done;
            for (int v = 0; v < 3; v++) {
                uint32_t dst = bits + (uint32_t)v * 20u;
                gwf32(dst + 0u, kPos[v][0]); gwf32(dst + 4u, kPos[v][1]); gwf32(dst + 8u, kPos[v][2]);
                gwf32(dst + 12u, which == 0 ? 0.25f : 0.75f);
                gwf32(dst + 16u, which == 0 ? 0.25f : 0.75f);
            }
            (void)d3d9_st_call(vb, 12u, NULL, 0);
            if (which == 0) vb_tex_a = vb; else vb_tex_b = vb;
        }
        memset(a, 0, sizeof(a));
        a[0] = 36u; a[1] = 0u; a[2] = 0u; a[3] = 0u; a[4] = outVB; a[5] = 0u;
        (void)d3d9_st_call(dev, 26u, a, 6);
        vb_norm = gr32(outVB);
        if (!vb_norm) goto done;
        memset(a, 0, sizeof(a));
        a[0] = 0u; a[1] = 0u; a[2] = lockPtr; a[3] = 0u;
        (void)d3d9_st_call(vb_norm, 11u, a, 4);
        uint32_t nbits = gr32(lockPtr);
        if (!nbits) goto done;
        for (int v = 0; v < 3; v++) {
            uint32_t dst = nbits + (uint32_t)v * 12u;
            gwf32(dst + 0u, 0.0f); gwf32(dst + 4u, 0.0f); gwf32(dst + 8u, 1.0f);
        }
        (void)d3d9_st_call(vb_norm, 12u, NULL, 0);
    }

    stage = "VertexDeclaration";
    uint32_t pe = 0x00320000u;
    gzero(pe, 40u);
    /* elem0: stream 0, offset 0, FLOAT3, POSITION0 */
    gw8(pe + 0u, 0u); gw8(pe + 2u, 0u); gw8(pe + 4u, 2u); gw8(pe + 6u, 0u); gw8(pe + 7u, 0u);
    /* elem1: stream 0, offset 12, FLOAT2, TEXCOORD0 */
    gw8(pe + 8u, 0u); gw8(pe + 10u, 12u); gw8(pe + 12u, 1u); gw8(pe + 14u, 5u); gw8(pe + 15u, 0u);
    /* elem2: stream 1, offset 0, FLOAT3, NORMAL0 */
    gw8(pe + 16u, 1u); gw8(pe + 18u, 0u); gw8(pe + 20u, 2u); gw8(pe + 22u, 3u); gw8(pe + 23u, 0u);
    gw8(pe + 24u, 0xFFu);
    memset(a, 0, sizeof(a)); a[0] = pe; a[1] = outVDecl;
    (void)d3d9_st_call(dev, 86u, a, 2);
    uint32_t vdecl = gr32(outVDecl);
    if (!vdecl) goto done;
    memset(a, 0, sizeof(a)); a[0] = vdecl;
    (void)d3d9_st_call(dev, 87u, a, 1);

    stage = "States";
    memset(a, 0, sizeof(a)); a[0] = 0u; a[1] = tex; (void)d3d9_st_call(dev, 65u, a, 2);
    {
        static const struct { uint32_t type, value; } kSamp[] = {
            { 1u, 3u }, { 2u, 3u }, { 5u, 1u }, { 6u, 1u }, { 7u, 1u },
        };
        for (size_t i = 0u; i < sizeof(kSamp) / sizeof(kSamp[0]); i++) {
            memset(a, 0, sizeof(a));
            a[0] = 0u; a[1] = kSamp[i].type; a[2] = kSamp[i].value;
            (void)d3d9_st_call(dev, 69u, a, 3);
        }
    }
    {
        static const struct { uint32_t type, value; } kTss[] = {
            { 1u, 2u }, { 2u, 2u }, { 4u, 2u }, { 5u, 2u }, { 24u, 2u },
        };
        for (size_t i = 0u; i < sizeof(kTss) / sizeof(kTss[0]); i++) {
            memset(a, 0, sizeof(a));
            a[0] = 0u; a[1] = kTss[i].type; a[2] = kTss[i].value;
            (void)d3d9_st_call(dev, 67u, a, 3);
        }
    }
    memset(a, 0, sizeof(a)); a[0] = 22u; a[1] = 1u; (void)d3d9_st_call(dev, 57u, a, 2);
    uint32_t vp = 0x00310200u;
    gzero(vp, 24u);
    gw32(vp + 0u, 0u); gw32(vp + 4u, 0u);
    gw32(vp + 8u, 64u); gw32(vp + 12u, 64u);
    gwf32(vp + 16u, 0.0f); gwf32(vp + 20u, 1.0f);
    memset(a, 0, sizeof(a)); a[0] = vp; (void)d3d9_st_call(dev, 47u, a, 1);

    uint32_t mat_ptr = 0x00310300u;
    stage = "DrawNormalTexGen";
    gzero(mat_ptr, 64u);
    gwf32(mat_ptr + 0u, 1.0f); gwf32(mat_ptr + 20u, 1.0f);
    gwf32(mat_ptr + 40u, 1.0f); gwf32(mat_ptr + 60u, 1.0f);
    gwf32(mat_ptr + 48u, 0.75f); gwf32(mat_ptr + 52u, 0.75f);
    memset(a, 0, sizeof(a)); a[0] = 16u; a[1] = mat_ptr; (void)d3d9_st_call(dev, 44u, a, 2);
    memset(a, 0, sizeof(a)); a[0] = 0u; a[1] = 11u; a[2] = 0x10000u; (void)d3d9_st_call(dev, 67u, a, 3);
    memset(a, 0, sizeof(a)); a[0] = 0u; a[1] = 24u; a[2] = 2u; (void)d3d9_st_call(dev, 67u, a, 3);
    memset(a, 0, sizeof(a)); a[0] = 0u; a[1] = vb_tex_a; a[2] = 0u; a[3] = 20u; (void)d3d9_st_call(dev, 100u, a, 4);
    memset(a, 0, sizeof(a)); a[0] = 1u; a[1] = vb_norm; a[2] = 0u; a[3] = 12u; (void)d3d9_st_call(dev, 100u, a, 4);
    memset(a, 0, sizeof(a));
    a[0] = 1u; a[1] = 0u; a[2] = 1u; a[3] = 0xFF000000u; a[4] = 0x3F800000u; a[5] = 0u;
    (void)d3d9_st_call(dev, 43u, a, 6);
    (void)d3d9_st_call(dev, 41u, NULL, 0);
    memset(a, 0, sizeof(a)); a[0] = 4u; a[1] = 0u; a[2] = 1u;
    (void)d3d9_st_call(dev, 81u, a, 3);
    (void)d3d9_st_call(dev, 42u, NULL, 0);
    if (!d3d9_present_capture_center(dev, p_normal)) goto done;
    normal_ok = d3d9_pixel_close(g_d3d9_capture, g_d3d9_capture_w, 32u, 32u, 255, 255, 255, 255) ? 1 : 0;

    stage = "DrawReflectionTexGen";
    gzero(mat_ptr, 64u);
    gwf32(mat_ptr + 48u, 0.25f); gwf32(mat_ptr + 52u, 0.25f); gwf32(mat_ptr + 60u, 1.0f);
    memset(a, 0, sizeof(a)); a[0] = 16u; a[1] = mat_ptr; (void)d3d9_st_call(dev, 44u, a, 2);
    memset(a, 0, sizeof(a)); a[0] = 0u; a[1] = 11u; a[2] = 0x30000u; (void)d3d9_st_call(dev, 67u, a, 3);
    memset(a, 0, sizeof(a)); a[0] = 0u; a[1] = vb_tex_b; a[2] = 0u; a[3] = 20u; (void)d3d9_st_call(dev, 100u, a, 4);
    memset(a, 0, sizeof(a));
    a[0] = 1u; a[1] = 0u; a[2] = 1u; a[3] = 0xFF000000u; a[4] = 0x3F800000u; a[5] = 0u;
    (void)d3d9_st_call(dev, 43u, a, 6);
    (void)d3d9_st_call(dev, 41u, NULL, 0);
    memset(a, 0, sizeof(a)); a[0] = 4u; a[1] = 0u; a[2] = 1u;
    (void)d3d9_st_call(dev, 81u, a, 3);
    (void)d3d9_st_call(dev, 42u, NULL, 0);
    if (!d3d9_present_capture_center(dev, p_refl)) goto done;
    reflection_ok = d3d9_pixel_close(g_d3d9_capture, g_d3d9_capture_w, 32u, 32u, 255, 0, 0, 255) ? 1 : 0;

    setup_ok = 1;
    stream_ok = 1;
    pass = (setup_ok && stream_ok && normal_ok && reflection_ok) ? 1 : 0;
done:
    if (log && log_cap > 0u) {
        snprintf(log, log_cap,
                 "D3D9 texgen self-test %s: setup_ok=%d stream_ok=%d normal_ok=%d reflection_ok=%d "
                 "normal=(%u,%u,%u,%u) refl=(%u,%u,%u,%u) stage=%s",
                 pass ? "PASS" : "FAIL", setup_ok, stream_ok, normal_ok, reflection_ok,
                 p_normal[0], p_normal[1], p_normal[2], p_normal[3],
                 p_refl[0], p_refl[1], p_refl[2], p_refl[3], stage);
    }
    d3d9_reset_state();
    if (temp) {
        g_tmnf_guest_base = saved_base;
        g_tmnf_guest_size = saved_size;
        tmnf_win32_heap_rewind(saved_heap);
        free(temp);
    }
    return pass;
}



/* 0.16.16: a D3D9 Clear in the middle of a frame must clear the render target,
 * not the collected draw list. Draws a red full-screen triangle with depth
 * write on, clears depth mid-frame, then draws a blue triangle at z=0.5 in the
 * upper right. The red draw must stay (center pixel red) and the blue draw must
 * pass the cleared depth test (upper-right pixel blue). */
int tmnf_d3d9_midframe_clear_self_test(char *log, size_t log_cap) {
    if (log && log_cap > 0u) log[0] = '\0';
    uint8_t *saved_base = g_tmnf_guest_base;
    uint32_t saved_size = g_tmnf_guest_size;
    uint32_t saved_heap = tmnf_win32_heap_mark();
    const uint32_t temp_size = 128u * 1024u * 1024u;
    uint8_t *temp = (uint8_t *)calloc(1u, temp_size);
    if (temp) {
        g_tmnf_guest_base = temp;
        g_tmnf_guest_size = temp_size;
        tmnf_win32_heap_rewind(0u);
    } else if (!g_tmnf_guest_base) {
        if (log && log_cap > 0u) snprintf(log, log_cap, "D3D9 midframe clear self-test FAIL: no guest memory");
        return 0;
    }
    int pass = 0, setup_ok = 0, kept_ok = 0, depth_ok = 0;
    uint8_t p_center[4] = {0,0,0,0}, p_corner[4] = {0,0,0,0};
    const char *stage = "init";
    d3d9_init_if_needed();
    (void)tmnf_d3d9_direct3d_create9(0x20u);
    uint32_t a[8];
    uint32_t outDev = 0x00310000u, pp = 0x00311000u;
    gzero(0x00310000u, 0x400u);
    gw32(pp + 0u, 64u);
    gw32(pp + 4u, 64u);
    memset(a, 0, sizeof(a));
    a[0] = 0u; a[1] = 1u; a[2] = 0u; a[3] = 0x40u; a[4] = pp; a[5] = outDev;
    stage = "CreateDevice";
    (void)d3d9_st_call(D3D9_OBJ, 16u, a, 6);
    uint32_t dev = gr32(outDev);
    if (dev != D3D9_DEV_OBJ) goto done;

    stage = "States";
    memset(a, 0, sizeof(a)); a[0] = 0x042u; (void)d3d9_st_call(dev, 89u, a, 1); /* SetFVF XYZ|DIFFUSE */
    memset(a, 0, sizeof(a)); a[0] = 22u; a[1] = 1u; (void)d3d9_st_call(dev, 57u, a, 2);   /* CULLNONE */
    memset(a, 0, sizeof(a)); a[0] = 7u; a[1] = 1u; (void)d3d9_st_call(dev, 57u, a, 2);    /* ZENABLE */
    memset(a, 0, sizeof(a)); a[0] = 14u; a[1] = 1u; (void)d3d9_st_call(dev, 57u, a, 2);   /* ZWRITE */
    memset(a, 0, sizeof(a)); a[0] = 23u; a[1] = 4u; (void)d3d9_st_call(dev, 57u, a, 2);   /* ZFUNC LESSEQUAL */
    memset(a, 0, sizeof(a)); a[0] = 27u; a[1] = 0u; (void)d3d9_st_call(dev, 57u, a, 2);   /* blend off */
    memset(a, 0, sizeof(a)); a[0] = 168u; a[1] = 0xFu; (void)d3d9_st_call(dev, 57u, a, 2); /* color write */

    uint32_t vbuf = 0x00321000u;
    static const float red_full[3][4] = {
        { -1.0f, -1.0f, 0.0f, 0.0f }, { 3.0f, -1.0f, 0.0f, 0.0f }, { -1.0f, 3.0f, 0.0f, 0.0f },
    };
    static const float blue_tri[3][4] = {
        { 0.2f, 0.2f, 0.5f, 0.0f }, { 0.9f, 0.2f, 0.5f, 0.0f }, { 0.55f, 0.9f, 0.5f, 0.0f },
    };
    for (int v = 0; v < 3; v++) {
        gwf32(vbuf + (uint32_t)v * 16u + 0u, red_full[v][0]);
        gwf32(vbuf + (uint32_t)v * 16u + 4u, red_full[v][1]);
        gwf32(vbuf + (uint32_t)v * 16u + 8u, red_full[v][2]);
        gw32(vbuf + (uint32_t)v * 16u + 12u, 0xFFFF0000u);
    }
    uint32_t vbuf2 = 0x00321100u;
    for (int v = 0; v < 3; v++) {
        gwf32(vbuf2 + (uint32_t)v * 16u + 0u, blue_tri[v][0]);
        gwf32(vbuf2 + (uint32_t)v * 16u + 4u, blue_tri[v][1]);
        gwf32(vbuf2 + (uint32_t)v * 16u + 8u, blue_tri[v][2]);
        gw32(vbuf2 + (uint32_t)v * 16u + 12u, 0xFF0000FFu);
    }
    stage = "FrameStartClear";
    memset(a, 0, sizeof(a));
    a[0] = 0u; a[1] = 0u; a[2] = 3u; a[3] = 0xFF000000u; a[4] = 0x3F800000u; a[5] = 0u;
    (void)d3d9_st_call(dev, 43u, a, 6);
    (void)d3d9_st_call(dev, 41u, NULL, 0);
    stage = "DrawRed";
    memset(a, 0, sizeof(a));
    a[0] = 4u; a[1] = 1u; a[2] = vbuf; a[3] = 16u;
    (void)d3d9_st_call(dev, 83u, a, 4);
    stage = "MidFrameDepthClear";
    memset(a, 0, sizeof(a));
    a[0] = 0u; a[1] = 0u; a[2] = 2u; a[3] = 0xFF000000u; a[4] = 0x3F800000u; a[5] = 0u;
    (void)d3d9_st_call(dev, 43u, a, 6);
    stage = "DrawBlue";
    memset(a, 0, sizeof(a));
    a[0] = 4u; a[1] = 1u; a[2] = vbuf2; a[3] = 16u;
    (void)d3d9_st_call(dev, 83u, a, 4);
    (void)d3d9_st_call(dev, 42u, NULL, 0);
    setup_ok = 1;
    stage = "Present";
    if (!d3d9_present_capture_center(dev, p_center)) goto done;
    kept_ok = d3d9_pixel_close(g_d3d9_capture, g_d3d9_capture_w, 32u, 32u, 255, 0, 0, 255) ? 1 : 0;
    {
        const uint8_t *p = d3d9_pixel_ptr(g_d3d9_capture, g_d3d9_capture_w, 49u, 22u);
        if (p) memcpy(p_corner, p, 4u);
    }
    depth_ok = d3d9_pixel_close(g_d3d9_capture, g_d3d9_capture_w, 49u, 22u, 0, 0, 255, 255) ? 1 : 0;
    pass = (setup_ok && kept_ok && depth_ok) ? 1 : 0;
done:
    if (log && log_cap > 0u) {
        snprintf(log, log_cap,
                 "D3D9 midframe clear self-test %s: setup_ok=%d kept_ok=%d depth_ok=%d "
                 "center=(%u,%u,%u,%u) corner=(%u,%u,%u,%u) stage=%s",
                 pass ? "PASS" : "FAIL", setup_ok, kept_ok, depth_ok,
                 p_center[0], p_center[1], p_center[2], p_center[3],
                 p_corner[0], p_corner[1], p_corner[2], p_corner[3], stage);
    }
    d3d9_reset_state();
    if (temp) {
        g_tmnf_guest_base = saved_base;
        g_tmnf_guest_size = saved_size;
        tmnf_win32_heap_rewind(saved_heap);
        free(temp);
    }
    return pass;
}


/* 0.16.20: IDirect3DStateBlock9 self-test. The menu saves the 3D scene state
 * with CreateStateBlock/Capture and restores it after the UI pass with Apply,
 * and records blocks with BeginStateBlock/EndStateBlock. Checks that Capture
 * + Apply restores the stage-0 texture, render state and texture stage state
 * (the next draw samples the saved texture, not the one bound in between),
 * that a recorded block applies the fields changed while recording, and that
 * a PIXELSTATE block restores pixel state but leaves the viewport. */
int tmnf_d3d9_stateblock_self_test(char *log, size_t log_cap) {
    if (log && log_cap > 0u) log[0] = '\0';
    uint8_t *saved_base = g_tmnf_guest_base;
    uint32_t saved_size = g_tmnf_guest_size;
    uint32_t saved_heap = tmnf_win32_heap_mark();
    const uint32_t temp_size = 128u * 1024u * 1024u;
    uint8_t *temp = (uint8_t *)calloc(1u, temp_size);
    if (temp) {
        g_tmnf_guest_base = temp;
        g_tmnf_guest_size = temp_size;
        tmnf_win32_heap_rewind(0u);
    } else if (!g_tmnf_guest_base) {
        if (log && log_cap > 0u) snprintf(log, log_cap, "D3D9 state block self-test FAIL: no guest memory");
        return 0;
    }
    int pass = 0;
    int setup_ok = 0, capture_api_ok = 0, capture_draw_ok = 0;
    int record_api_ok = 0, record_draw_ok = 0, pixel_ok = 0, reuse_ok = 0;
    uint8_t p_capture[4] = {0,0,0,0}, p_record[4] = {0,0,0,0};
    const char *stage = "init";
    d3d9_init_if_needed();
    (void)tmnf_d3d9_direct3d_create9(0x20u);
    uint32_t a[8];
    uint32_t outDev = 0x00310000u, pp = 0x00311000u;
    uint32_t outTex = 0x00310050u, lockedRect = 0x00310060u;
    uint32_t outVDecl = 0x00310010u, outShader = 0x00310020u;
    uint32_t outSB = 0x00310030u, outSB2 = 0x00310038u, outSB3 = 0x00310040u;
    uint32_t outVal = 0x00310070u;
    gzero(0x00310000u, 0x400u);
    gw32(pp + 0u, 64u);
    gw32(pp + 4u, 64u);
    memset(a, 0, sizeof(a));
    a[0] = 0u; a[1] = 1u; a[2] = 0u; a[3] = 0x40u; a[4] = pp; a[5] = outDev;
    stage = "CreateDevice";
    (void)d3d9_st_call(D3D9_OBJ, 16u, a, 6);
    uint32_t dev = gr32(outDev);
    if (dev != D3D9_DEV_OBJ) goto done;

    /* Two solid 2x2 textures: A red, B green. */
    uint32_t tex[2] = { 0u, 0u };
    for (int ti = 0; ti < 2; ti++) {
        stage = (ti == 0) ? "CreateTextureA" : "CreateTextureB";
        memset(a, 0, sizeof(a));
        a[0] = 2u; a[1] = 2u; a[2] = 1u; a[3] = 0u; a[4] = 21u; a[5] = 0u; a[6] = outTex; a[7] = 0u;
        (void)d3d9_st_call(dev, 23u, a, 8);
        tex[ti] = gr32(outTex);
        if (!tex[ti]) goto done;
        memset(a, 0, sizeof(a));
        a[0] = 0u; a[1] = lockedRect; a[2] = 0u; a[3] = 0u;
        (void)d3d9_st_call(tex[ti], 19u, a, 4);
        uint32_t bits = gr32(lockedRect + 4u);
        if (!bits) goto done;
        uint32_t px = (ti == 0) ? 0xFFFF0000u : 0xFF00FF00u;
        for (uint32_t i = 0u; i < 4u; i++) gw32(bits + i * 4u, px);
        a[0] = 0u; (void)d3d9_st_call(tex[ti], 20u, a, 1);
    }

    stage = "VertexDeclaration";
    uint32_t pe = 0x00320000u;
    gzero(pe, 24u);
    gw8(pe + 2u, 0u); gw8(pe + 4u, 1u); gw8(pe + 5u, 0u); gw8(pe + 6u, 0u); gw8(pe + 7u, 0u);
    gw8(pe + 10u, 8u); gw8(pe + 12u, 1u); gw8(pe + 13u, 0u); gw8(pe + 14u, 5u); gw8(pe + 15u, 0u);
    gw8(pe + 16u, 0xFFu); gw8(pe + 20u, 17u);
    memset(a, 0, sizeof(a)); a[0] = pe; a[1] = outVDecl;
    (void)d3d9_st_call(dev, 86u, a, 2);
    uint32_t vdecl = gr32(outVDecl);
    if (vdecl) {
        memset(a, 0, sizeof(a)); a[0] = vdecl;
        (void)d3d9_st_call(dev, 87u, a, 1);
    }

    stage = "Shader";
    static uint32_t host_tokens[8192];
    uint32_t ntok = 0u;
    char elog[256];
    elog[0] = '\0';
    static const char vs_asm[] =
        "vs_2_0\n"
        "dcl_position v0\n"
        "dcl_texcoord0 v1\n"
        "mov oPos, v0\n"
        "mov oT0, v1\n";
    int compile_ok = tmnf_d3dx_assemble_shader(vs_asm, (uint32_t)strlen(vs_asm),
                                               host_tokens, 8192u, &ntok, elog, sizeof(elog));
    uint32_t tok_ptr = 0x00322000u;
    gw32(outShader, 0u);
    if (compile_ok && ntok > 0u) {
        if (!guest_ok(tok_ptr, ntok * 4u)) compile_ok = 0;
        for (uint32_t i = 0u; compile_ok && i < ntok; i++) gw32(tok_ptr + i * 4u, host_tokens[i]);
    }
    uint32_t vs_obj = 0u;
    if (compile_ok) {
        memset(a, 0, sizeof(a)); a[0] = tok_ptr; a[1] = outShader;
        (void)d3d9_st_call(dev, 91u, a, 2);
        vs_obj = gr32(outShader);
    }
    if (vs_obj) {
        memset(a, 0, sizeof(a)); a[0] = vs_obj;
        (void)d3d9_st_call(dev, 92u, a, 1);
    }

    /* Stage 0 selects its texture straight (SELECTARG1 / TEXTURE). */
    memset(a, 0, sizeof(a)); a[0] = 0u; a[1] = tex[0]; (void)d3d9_st_call(dev, 65u, a, 2);
    static const struct { uint32_t type, value; } kTss[] = {
        { 1u, 2u }, { 2u, 2u }, { 4u, 2u }, { 5u, 2u }, { 11u, 0u },
    };
    for (size_t i = 0u; i < sizeof(kTss) / sizeof(kTss[0]); i++) {
        memset(a, 0, sizeof(a));
        a[0] = 0u; a[1] = kTss[i].type; a[2] = kTss[i].value;
        (void)d3d9_st_call(dev, 67u, a, 3);
    }

    stage = "Geometry";
    uint32_t vbuf = 0x00321000u;
    static const float verts[3][4] = {
        { -0.5f, -0.5f, 0.25f, 0.25f },
        {  0.5f, -0.5f, 0.25f, 0.25f },
        {  0.0f,  0.5f, 0.25f, 0.25f },
    };
    for (int v = 0; v < 3; v++)
        for (int k = 0; k < 4; k++) gwf32(vbuf + (uint32_t)(v * 4 + k) * 4u, verts[v][k]);
    uint32_t vp = 0x00310200u;
    gzero(vp, 24u);
    gw32(vp + 0u, 0u); gw32(vp + 4u, 0u);
    gw32(vp + 8u, 64u); gw32(vp + 12u, 64u);
    gwf32(vp + 16u, 0.0f); gwf32(vp + 20u, 1.0f);
    memset(a, 0, sizeof(a)); a[0] = vp; (void)d3d9_st_call(dev, 47u, a, 1);
    memset(a, 0, sizeof(a)); a[0] = 22u; a[1] = 1u; (void)d3d9_st_call(dev, 57u, a, 2);
    memset(a, 0, sizeof(a)); a[0] = 7u; a[1] = 1u; (void)d3d9_st_call(dev, 57u, a, 2);
    setup_ok = (vs_obj != 0u && vdecl != 0u) ? 1 : 0;

    /* A: CreateStateBlock(ALL) + Capture, change texture/render/TSS state, Apply. */
    stage = "CaptureBlock";
    memset(a, 0, sizeof(a)); a[0] = 0u; a[1] = outSB;
    (void)d3d9_st_call(dev, 59u, a, 2);
    uint32_t sb1 = gr32(outSB);
    if (!sb1) goto done;
    (void)d3d9_st_call(sb1, 4u, NULL, 0); /* Capture */
    memset(a, 0, sizeof(a)); a[0] = 0u; a[1] = tex[1]; (void)d3d9_st_call(dev, 65u, a, 2);
    memset(a, 0, sizeof(a)); a[0] = 7u; a[1] = 0u; (void)d3d9_st_call(dev, 57u, a, 2);
    memset(a, 0, sizeof(a)); a[0] = 0u; a[1] = 1u; a[2] = 1u; (void)d3d9_st_call(dev, 67u, a, 3);
    stage = "ApplyBlock";
    (void)d3d9_st_call(sb1, 5u, NULL, 0); /* Apply */
    memset(a, 0, sizeof(a)); a[0] = 0u; a[1] = outVal;
    (void)d3d9_st_call(dev, 64u, a, 2);
    uint32_t got_tex = gr32(outVal);
    memset(a, 0, sizeof(a)); a[0] = 7u; a[1] = outVal;
    (void)d3d9_st_call(dev, 58u, a, 2);
    uint32_t got_rs = gr32(outVal);
    memset(a, 0, sizeof(a)); a[0] = 0u; a[1] = 1u; a[2] = outVal;
    (void)d3d9_st_call(dev, 66u, a, 3);
    uint32_t got_tss = gr32(outVal);
    capture_api_ok = (got_tex == tex[0] && got_rs == 1u && got_tss == 2u) ? 1 : 0;

    stage = "PresentCapture";
    d3d9_fixed_pixel_test_once(dev, vbuf, 0xFF0000FFu);
    if (!d3d9_present_capture_center(dev, p_capture)) goto done;
    capture_draw_ok = d3d9_pixel_close(g_d3d9_capture, g_d3d9_capture_w, 32u, 32u, 255, 0, 0, 255) ? 1 : 0;

    /* B: BeginStateBlock, bind green, EndStateBlock, bind red, Apply: the
     * recorded block puts green back because only the texture changed in it. */
    stage = "RecordBlock";
    (void)d3d9_st_call(dev, 60u, NULL, 0); /* BeginStateBlock */
    memset(a, 0, sizeof(a)); a[0] = 0u; a[1] = tex[1]; (void)d3d9_st_call(dev, 65u, a, 2);
    memset(a, 0, sizeof(a)); a[0] = outSB2;
    (void)d3d9_st_call(dev, 61u, a, 1); /* EndStateBlock(ppSB) */
    uint32_t sb2 = gr32(outSB2);
    if (!sb2) goto done;
    memset(a, 0, sizeof(a)); a[0] = 0u; a[1] = tex[0]; (void)d3d9_st_call(dev, 65u, a, 2);
    (void)d3d9_st_call(sb2, 5u, NULL, 0); /* Apply */
    memset(a, 0, sizeof(a)); a[0] = 0u; a[1] = outVal;
    (void)d3d9_st_call(dev, 64u, a, 2);
    got_tex = gr32(outVal);
    record_api_ok = (got_tex == tex[1]) ? 1 : 0;

    stage = "PresentRecord";
    d3d9_fixed_pixel_test_once(dev, vbuf, 0xFF0000FFu);
    if (!d3d9_present_capture_center(dev, p_record)) goto done;
    record_draw_ok = d3d9_pixel_close(g_d3d9_capture, g_d3d9_capture_w, 32u, 32u, 0, 255, 0, 255) ? 1 : 0;

    /* C: PIXELSTATE block restores the texture but leaves the viewport (a
     * vertex state). */
    stage = "PixelStateBlock";
    memset(a, 0, sizeof(a)); a[0] = 0u; a[1] = tex[0]; (void)d3d9_st_call(dev, 65u, a, 2);
    memset(a, 0, sizeof(a)); a[0] = 1u; a[1] = outSB3;
    (void)d3d9_st_call(dev, 59u, a, 2);
    uint32_t sb3 = gr32(outSB3);
    if (!sb3) goto done;
    memset(a, 0, sizeof(a)); a[0] = 0u; a[1] = tex[1]; (void)d3d9_st_call(dev, 65u, a, 2);
    gw32(vp + 8u, 32u); gw32(vp + 12u, 32u);
    memset(a, 0, sizeof(a)); a[0] = vp; (void)d3d9_st_call(dev, 47u, a, 1);
    (void)d3d9_st_call(sb3, 5u, NULL, 0); /* Apply */
    memset(a, 0, sizeof(a)); a[0] = 0u; a[1] = outVal;
    (void)d3d9_st_call(dev, 64u, a, 2);
    uint32_t got_tex3 = gr32(outVal);
    memset(a, 0, sizeof(a)); a[0] = vp; (void)d3d9_st_call(dev, 48u, a, 1);
    uint32_t got_vp_w = gr32(vp + 8u);
    pixel_ok = (got_tex3 == tex[0] && got_vp_w == 32u) ? 1 : 0;

    /* Release the blocks and create a new one in a freed slot. */
    stage = "ReleaseBlocks";
    (void)d3d9_st_call(sb1, 2u, NULL, 0);
    (void)d3d9_st_call(sb2, 2u, NULL, 0);
    (void)d3d9_st_call(sb3, 2u, NULL, 0);
    memset(a, 0, sizeof(a)); a[0] = 0u; a[1] = outSB;
    (void)d3d9_st_call(dev, 59u, a, 2);
    uint32_t sb4 = gr32(outSB);
    reuse_ok = (sb4 != 0u) ? 1 : 0;
    if (sb4) (void)d3d9_st_call(sb4, 2u, NULL, 0);

    pass = (setup_ok && capture_api_ok && capture_draw_ok && record_api_ok &&
            record_draw_ok && pixel_ok && reuse_ok) ? 1 : 0;
done:
    if (log && log_cap > 0u) {
        snprintf(log, log_cap,
                 "D3D9 state block self-test %s: setup_ok=%d capture_api_ok=%d capture_draw_ok=%d "
                 "record_api_ok=%d record_draw_ok=%d pixel_ok=%d reuse_ok=%d "
                 "capture=(%u,%u,%u,%u) record=(%u,%u,%u,%u) stage=%s",
                 pass ? "PASS" : "FAIL", setup_ok, capture_api_ok, capture_draw_ok,
                 record_api_ok, record_draw_ok, pixel_ok, reuse_ok,
                 p_capture[0], p_capture[1], p_capture[2], p_capture[3],
                 p_record[0], p_record[1], p_record[2], p_record[3], stage);
    }
    d3d9_reset_state();
    if (temp) {
        g_tmnf_guest_base = saved_base;
        g_tmnf_guest_size = saved_size;
        tmnf_win32_heap_rewind(saved_heap);
        free(temp);
    }
    return pass;
}

/* 0.16.57: graphics quality self-tests. */

static void d3d9_test_put_xyz_color(uint32_t base, const float v[3][3], uint32_t color) {
    for (int i = 0; i < 3; i++) {
        gwf32(base + (uint32_t)i * 16u + 0u, v[i][0]);
        gwf32(base + (uint32_t)i * 16u + 4u, v[i][1]);
        gwf32(base + (uint32_t)i * 16u + 8u, v[i][2]);
        gw32(base + (uint32_t)i * 16u + 12u, color);
    }
}

static int d3d9_test_contains(const uint8_t *buf, size_t len, const char *needle) {
    size_t n = strlen(needle);
    if (!buf || n == 0u || n > len) return 0;
    for (size_t i = 0u; i + n <= len; i++) {
        if (memcmp(buf + i, needle, n) == 0) return 1;
    }
    return 0;
}

/* Checks the display mode, the high-tier GPU adapter identifier, the display
 * mode list the game enumerates, the expanded D3DCAPS9 quality caps, the
 * rejection of unsupported offscreen depth/float targets, and anisotropic
 * sampler state packing (D3DSAMP_MAXANISOTROPY -> TMNF sampler aniso bits). */
int tmnf_d3d9_graphics_self_test(char *log, size_t log_cap) {
    if (log && log_cap > 0u) log[0] = '\0';
    uint8_t *saved_base = g_tmnf_guest_base;
    uint32_t saved_size = g_tmnf_guest_size;
    uint32_t saved_heap = tmnf_win32_heap_mark();
    uint32_t saved_dw = tmnf_d3d9_display_width();
    uint32_t saved_dh = tmnf_d3d9_display_height();
    const uint32_t temp_size = 128u * 1024u * 1024u;
    uint8_t *temp = (uint8_t *)calloc(1u, temp_size);
    if (temp) {
        g_tmnf_guest_base = temp;
        g_tmnf_guest_size = temp_size;
        tmnf_win32_heap_rewind(0u);
    } else if (!g_tmnf_guest_base) {
        if (log && log_cap > 0u) snprintf(log, log_cap, "D3D9 graphics self-test FAIL: no guest memory");
        return 0;
    }
    int display_ok = 0, adapter_ok = 0, modes_ok = 0, caps_ok = 0, format_ok = 0, aniso_ok = 0;
    int cube_ok = 0;
    const char *stage = "display";
    d3d9_init_if_needed();
    tmnf_d3d9_set_display_mode(1280u, 590u);
    display_ok = (tmnf_d3d9_display_width() == 1280u && tmnf_d3d9_display_height() == 590u) ? 1 : 0;
    if (display_ok) {
        gzero(0x00310000u, 0x400u);
        uint32_t a[8];
        uint32_t outDev = 0x00310000u, pp = 0x00311000u;
        uint32_t ident = 0x00330000u, mode = 0x00331000u, dm = 0x00331020u;
        uint32_t caps = 0x00332000u;
        gzero(ident, 1100u);
        gzero(mode, 16u);
        gzero(dm, 16u);
        gzero(caps, 304u);
        memset(a, 0, sizeof(a));
        a[0] = 0u; a[1] = 0u; a[2] = ident;
        stage = "GetAdapterIdentifier";
        (void)d3d9_st_call(D3D9_OBJ, 5u, a, 3);
        adapter_ok = (gr32(ident + 1064u) == 0x10DEu && gr32(ident + 1068u) == 0x0391u &&
                      d3d9_test_contains(guest_base() + ident + 512u, 512u, "NVIDIA GeForce 7600 GT")) ? 1 : 0;

        stage = "Modes";
        memset(a, 0, sizeof(a)); a[0] = 0u; a[1] = 22u;
        uint32_t count = d3d9_st_call(D3D9_OBJ, 6u, a, 2);
        modes_ok = 0;
        if (count > 1u) {
            memset(a, 0, sizeof(a)); a[0] = 0u; a[1] = 22u; a[2] = 0u; a[3] = mode;
            uint32_t hr0 = d3d9_st_call(D3D9_OBJ, 7u, a, 4);
            uint32_t w0 = gr32(mode + 0u), h0 = gr32(mode + 4u);
            gzero(mode, 16u);
            memset(a, 0, sizeof(a)); a[0] = 0u; a[1] = 22u; a[2] = 1u; a[3] = mode;
            (void)d3d9_st_call(D3D9_OBJ, 7u, a, 4);
            uint32_t w1 = gr32(mode + 0u), h1 = gr32(mode + 4u);
            modes_ok = (hr0 == 0u && w0 == 1280u && h0 == 590u && w1 > 0u && h1 > 0u &&
                        !(w1 == w0 && h1 == h0)) ? 1 : 0;
            memset(a, 0, sizeof(a)); a[0] = 0u; a[1] = dm;
            (void)d3d9_st_call(D3D9_OBJ, 8u, a, 2);
            modes_ok = modes_ok && gr32(dm + 0u) == 1280u && gr32(dm + 4u) == 590u;
        }
        stage = "CreateDevice";
        gw32(pp + 0u, 64u);
        gw32(pp + 4u, 64u);
        memset(a, 0, sizeof(a));
        a[0] = 0u; a[1] = 1u; a[2] = 0u; a[3] = 0x40u; a[4] = pp; a[5] = outDev;
        (void)d3d9_st_call(D3D9_OBJ, 16u, a, 6);
        uint32_t dev = gr32(outDev);
        if (dev == D3D9_DEV_OBJ) {
            stage = "Caps";
            memset(a, 0, sizeof(a)); a[0] = caps;
            (void)d3d9_st_call(dev, 7u, a, 1);
            caps_ok = (gr32(caps + 0u) == 1u &&
                       gr32(caps + 64u) == 0x03030700u &&
                       gr32(caps + 108u) == 16u &&
                       (gr32(caps + 60u) & 0x4000u) != 0u &&
                       (gr32(caps + 60u) & 0x800u) != 0u &&
                       (gr32(caps + 60u) & 0x10000u) != 0u &&
                       gr32(caps + 136u) == 0xFFu &&
                       (gr32(caps + 36u) & 0x06000000u) == 0x06000000u &&
                       gr32(caps + 144u) == 0xBFFFu &&
                       gr32(caps + 148u) == 8u && gr32(caps + 152u) == 8u &&
                       gr32(caps + 196u) == 0xFFFE0200u &&
                       gr32(caps + 204u) == 0xFFFF0200u &&
                       gr32(caps + 264u) == 0x1Fu) ? 1 : 0;

            stage = "CheckDeviceFormat";
            memset(a, 0, sizeof(a));
            a[0] = 0u; a[1] = 1u; a[2] = 22u; a[3] = 2u; a[4] = 3u; a[5] = 75u;
            uint32_t hr_ds = d3d9_st_call(D3D9_OBJ, 10u, a, 6);
            memset(a, 0, sizeof(a));
            a[0] = 0u; a[1] = 1u; a[2] = 22u; a[3] = 2u; a[4] = 1u; a[5] = 75u;
            uint32_t hr_ds_surface = d3d9_st_call(D3D9_OBJ, 10u, a, 6);
            memset(a, 0, sizeof(a));
            a[0] = 0u; a[1] = 1u; a[2] = 22u; a[3] = 0u; a[4] = 3u; a[5] = 21u;
            uint32_t hr_tex = d3d9_st_call(D3D9_OBJ, 10u, a, 6);
            memset(a, 0, sizeof(a));
            a[0] = 0u; a[1] = 1u; a[2] = 22u; a[3] = 1u; a[4] = 3u; a[5] = 21u;
            uint32_t hr_rt = d3d9_st_call(D3D9_OBJ, 10u, a, 6);
            memset(a, 0, sizeof(a));
            a[0] = 0u; a[1] = 1u; a[2] = 22u; a[3] = 1u; a[4] = 5u; a[5] = 21u;
            uint32_t hr_cube_rt = d3d9_st_call(D3D9_OBJ, 10u, a, 6);
            memset(a, 0, sizeof(a));
            a[0] = 0u; a[1] = 1u; a[2] = 22u; a[3] = 1u; a[4] = 3u; a[5] = 0x4C4C554Eu;
            uint32_t hr_null = d3d9_st_call(D3D9_OBJ, 10u, a, 6);
            /* 0.16.60: 2D and cube colour render targets, D3DFMT_NULL
             * depth-only targets and D24S8 depth-texture shadow maps are
             * available; volume textures and vendor depth FourCCs still are
             * not. */
            format_ok = (hr_ds == 0u && hr_ds_surface == 0u && hr_tex == 0u && hr_rt == 0u &&
                         hr_cube_rt == 0u && hr_null == 0u) ? 1 : 0;

            stage = "SamplerAniso";
            memset(a, 0, sizeof(a)); a[0] = 0u; a[1] = 5u; a[2] = 3u; (void)d3d9_st_call(dev, 69u, a, 3);
            memset(a, 0, sizeof(a)); a[0] = 0u; a[1] = 6u; a[2] = 3u; (void)d3d9_st_call(dev, 69u, a, 3);
            memset(a, 0, sizeof(a)); a[0] = 0u; a[1] = 10u; a[2] = 8u; (void)d3d9_st_call(dev, 69u, a, 3);
            uint32_t packed = d3d9_pack_sampler_state(g_d3d9_dev.sampler_state[0]);
            aniso_ok = (TMNF_SAMPLER_ANISO(packed) == 8u &&
                        TMNF_SAMPLER_MAG(packed) == 3u &&
                        TMNF_SAMPLER_MIN(packed) == 3u) ? 1 : 0;

            stage = "CubeTexture";
            uint32_t outCube = 0x00310100u, cubeDesc = 0x00310110u;
            uint32_t outCubeSurf = 0x00310140u, cubeLocked = 0x00310150u;
            gzero(0x00310100u, 0x80u);
            gzero(cubeDesc, 32u);
            memset(a, 0, sizeof(a));
            a[0] = 4u; a[1] = 2u; a[2] = 0u; a[3] = 21u; a[4] = 0u; a[5] = outCube; a[6] = 0u;
            uint32_t hr_cube = d3d9_st_call(dev, 25u, a, 7);
            uint32_t cube = gr32(outCube);
            cube_ok = (hr_cube == 0u && cube != 0u) ? 1 : 0;
            if (cube_ok) {
                memset(a, 0, sizeof(a)); a[0] = 1u; a[1] = cubeDesc;
                uint32_t hr_desc = d3d9_st_call(cube, 17u, a, 2);
                cube_ok = (hr_desc == 0u && gr32(cubeDesc) == 21u &&
                           gr32(cubeDesc + 4u) == 5u &&
                           gr32(cubeDesc + 24u) == 2u && gr32(cubeDesc + 28u) == 2u) ? 1 : 0;
            }
            if (cube_ok) {
                memset(a, 0, sizeof(a)); a[0] = 2u; a[1] = 1u; a[2] = outCubeSurf;
                uint32_t hr_surf = d3d9_st_call(cube, 18u, a, 3);
                uint32_t cube_surf = gr32(outCubeSurf);
                uint32_t cf = 99u, cl = 99u;
                cube_ok = (hr_surf == 0u && cube_surf != 0u &&
                           tmnf_d3d9_get_surface_cube_info(cube_surf, &cf, &cl) &&
                           cf == 2u && cl == 1u) ? 1 : 0;
                if (cube_surf) {
                    memset(a, 0, sizeof(a)); a[0] = cube_surf;
                    (void)d3d9_st_call(cube_surf, 2u, a, 0);
                }
            }
            if (cube_ok) {
                memset(a, 0, sizeof(a));
                a[0] = 3u; a[1] = 0u; a[2] = cubeLocked; a[3] = 0u; a[4] = 0u;
                uint32_t hr_lock = d3d9_st_call(cube, 19u, a, 5);
                uint32_t ptr = gr32(cubeLocked + 4u);
                uint32_t pitch = gr32(cubeLocked);
                cube_ok = (hr_lock == 0u && ptr != 0u && pitch == 16u) ? 1 : 0;
                if (ptr && pitch >= 16u) {
                    for (uint32_t y = 0u; y < 4u; y++)
                        for (uint32_t x = 0u; x < 4u; x++)
                            gw32(ptr + y * pitch + x * 4u, 0xFF806040u);
                }
                if (ptr) {
                    memset(a, 0, sizeof(a)); a[0] = 3u; a[1] = 0u;
                    (void)d3d9_st_call(cube, 20u, a, 2);
                }
                D3D9Texture *cube_tex = d3d9_tex_from_obj(cube);
                if (cube_ok && cube_tex && cube_tex->cube) {
                    uint8_t *crgba = d3d9_cube_rgba_ensure(cube_tex);
                    size_t off = (size_t)3u * 4u * 4u * 4u;
                    cube_ok = (crgba && crgba[off + 0u] == 0x80u &&
                               crgba[off + 1u] == 0x60u &&
                               crgba[off + 2u] == 0x40u) ? 1 : 0;
                } else {
                    cube_ok = 0;
                }
            }
            if (cube) {
                memset(a, 0, sizeof(a));
                (void)d3d9_st_call(cube, 2u, a, 0);
            }
        }
    }
    int pass = (display_ok && adapter_ok && modes_ok && caps_ok && format_ok && aniso_ok && cube_ok) ? 1 : 0;
    if (log && log_cap > 0u) {
        snprintf(log, log_cap,
                 "D3D9 graphics self-test %s: display_ok=%d adapter_ok=%d modes_ok=%d caps_ok=%d "
                 "format_ok=%d aniso_ok=%d cube_ok=%d mode=%ux%u stage=%s",
                 pass ? "PASS" : "FAIL", display_ok, adapter_ok, modes_ok, caps_ok,
                 format_ok, aniso_ok, cube_ok,
                 tmnf_d3d9_display_width(), tmnf_d3d9_display_height(), stage);
    }
    d3d9_reset_state();
    tmnf_d3d9_set_display_mode(saved_dw, saved_dh);
    d3d9_reset_state();
    if (temp) {
        g_tmnf_guest_base = saved_base;
        g_tmnf_guest_size = saved_size;
        tmnf_win32_heap_rewind(saved_heap);
        free(temp);
    }
    return pass;
}

/* 0.16.57: real occlusion queries. A red occluder covers the screen at z=0.3.
 * Query 1 draws a full-screen triangle in front of it (z=0.1) and must count
 * samples; query 2 draws one behind it (z=0.8) and must report 0, which is
 * what hides lens flares placed behind walls. */
int tmnf_d3d9_occlusion_self_test(char *log, size_t log_cap) {
    if (log && log_cap > 0u) log[0] = '\0';
    uint8_t *saved_base = g_tmnf_guest_base;
    uint32_t saved_size = g_tmnf_guest_size;
    uint32_t saved_heap = tmnf_win32_heap_mark();
    const uint32_t temp_size = 128u * 1024u * 1024u;
    uint8_t *temp = (uint8_t *)calloc(1u, temp_size);
    if (temp) {
        g_tmnf_guest_base = temp;
        g_tmnf_guest_size = temp_size;
        tmnf_win32_heap_rewind(0u);
    } else if (!g_tmnf_guest_base) {
        if (log && log_cap > 0u) snprintf(log, log_cap, "D3D9 occlusion self-test FAIL: no guest memory");
        return 0;
    }
    int setup_ok = 0, visible_ok = 0, hidden_ok = 0, point_ok = 0, pending_ok = 0;
    int flush_ok = 0, lost_ok = 0;
    uint32_t visible_count = 0u, hidden_count = 0u, point_visible_count = 0u, point_hidden_count = 0u;
    uint32_t pending_hr = 0xFFFFFFFFu, flush_hr = 0xFFFFFFFFu, lost_hr = 0xFFFFFFFFu;
    uint8_t p_center[4] = {0,0,0,0};
    const char *stage = "init";
    d3d9_init_if_needed();
    (void)tmnf_d3d9_direct3d_create9(0x20u);
    uint32_t a[8];
    uint32_t outDev = 0x00310000u, pp = 0x00311000u, outQ1 = 0x00310010u, outQ2 = 0x00310014u;
    uint32_t outQ3 = 0x00310018u, outQ4 = 0x0031001cu;
    uint32_t qval = 0x00310020u;
    gzero(0x00310000u, 0x400u);
    gw32(pp + 0u, 64u);
    gw32(pp + 4u, 64u);
    memset(a, 0, sizeof(a));
    a[0] = 0u; a[1] = 1u; a[2] = 0u; a[3] = 0x40u; a[4] = pp; a[5] = outDev;
    stage = "CreateDevice";
    (void)d3d9_st_call(D3D9_OBJ, 16u, a, 6);
    uint32_t dev = gr32(outDev);
    if (dev != D3D9_DEV_OBJ) goto done;

    stage = "States";
    memset(a, 0, sizeof(a)); a[0] = 0x042u; (void)d3d9_st_call(dev, 89u, a, 1); /* FVF XYZ|DIFFUSE */
    memset(a, 0, sizeof(a)); a[0] = 22u; a[1] = 1u; (void)d3d9_st_call(dev, 57u, a, 2);   /* CULLNONE */
    memset(a, 0, sizeof(a)); a[0] = 7u; a[1] = 1u; (void)d3d9_st_call(dev, 57u, a, 2);    /* ZENABLE */
    memset(a, 0, sizeof(a)); a[0] = 14u; a[1] = 1u; (void)d3d9_st_call(dev, 57u, a, 2);   /* ZWRITE */
    memset(a, 0, sizeof(a)); a[0] = 23u; a[1] = 4u; (void)d3d9_st_call(dev, 57u, a, 2);   /* ZFUNC LESSEQUAL */
    memset(a, 0, sizeof(a)); a[0] = 27u; a[1] = 0u; (void)d3d9_st_call(dev, 57u, a, 2);   /* blend off */
    memset(a, 0, sizeof(a)); a[0] = 168u; a[1] = 0xFu; (void)d3d9_st_call(dev, 57u, a, 2); /* color write */

    stage = "Queries";
    memset(a, 0, sizeof(a)); a[0] = 9u; a[1] = outQ1; (void)d3d9_st_call(dev, 118u, a, 2);
    memset(a, 0, sizeof(a)); a[0] = 9u; a[1] = outQ2; (void)d3d9_st_call(dev, 118u, a, 2);
    memset(a, 0, sizeof(a)); a[0] = 9u; a[1] = outQ3; (void)d3d9_st_call(dev, 118u, a, 2);
    memset(a, 0, sizeof(a)); a[0] = 9u; a[1] = outQ4; (void)d3d9_st_call(dev, 118u, a, 2);
    uint32_t q1 = gr32(outQ1), q2 = gr32(outQ2), q3 = gr32(outQ3), q4 = gr32(outQ4);
    if (!q1 || !q2 || !q3 || !q4) goto done;

    uint32_t vbuf_front = 0x00321000u, vbuf_behind = 0x00321100u, vbuf_occ = 0x00321200u;
    uint32_t vbuf_pt_front = 0x00321300u, vbuf_pt_behind = 0x00321340u;
    static const float full_front[3][3] = { { -1.0f, -1.0f, 0.1f }, { 3.0f, -1.0f, 0.1f }, { -1.0f, 3.0f, 0.1f } };
    static const float full_behind[3][3] = { { -1.0f, -1.0f, 0.8f }, { 3.0f, -1.0f, 0.8f }, { -1.0f, 3.0f, 0.8f } };
    static const float full_occ[3][3] = { { -1.0f, -1.0f, 0.3f }, { 3.0f, -1.0f, 0.3f }, { -1.0f, 3.0f, 0.3f } };
    d3d9_test_put_xyz_color(vbuf_front, full_front, 0xFFFF0000u);
    d3d9_test_put_xyz_color(vbuf_behind, full_behind, 0xFF0000FFu);
    d3d9_test_put_xyz_color(vbuf_occ, full_occ, 0xFFFF0000u);
    gwf32(vbuf_pt_front + 0u, 0.0f); gwf32(vbuf_pt_front + 4u, 0.0f); gwf32(vbuf_pt_front + 8u, 0.1f);
    gw32(vbuf_pt_front + 12u, 0xFFFF0000u);
    gwf32(vbuf_pt_behind + 0u, 0.0f); gwf32(vbuf_pt_behind + 4u, 0.0f); gwf32(vbuf_pt_behind + 8u, 0.8f);
    gw32(vbuf_pt_behind + 12u, 0xFF0000FFu);

    stage = "Occluder";
    memset(a, 0, sizeof(a));
    a[0] = 0u; a[1] = 0u; a[2] = 3u; a[3] = 0xFF000000u; a[4] = 0x3F800000u; a[5] = 0u;
    (void)d3d9_st_call(dev, 43u, a, 6);
    (void)d3d9_st_call(dev, 41u, NULL, 0);
    memset(a, 0, sizeof(a));
    a[0] = 4u; a[1] = 1u; a[2] = vbuf_occ; a[3] = 16u;
    (void)d3d9_st_call(dev, 83u, a, 4);
    memset(a, 0, sizeof(a)); a[0] = 14u; a[1] = 0u; (void)d3d9_st_call(dev, 57u, a, 2); /* ZWRITE off */
    memset(a, 0, sizeof(a)); a[0] = 168u; a[1] = 0u; (void)d3d9_st_call(dev, 57u, a, 2); /* color write off */

    stage = "QueryVisible";
    memset(a, 0, sizeof(a)); a[0] = 2u; (void)d3d9_st_call(q1, 6u, a, 1); /* BEGIN */
    memset(a, 0, sizeof(a)); a[0] = 4u; a[1] = 1u; a[2] = vbuf_front; a[3] = 16u;
    (void)d3d9_st_call(dev, 83u, a, 4);
    memset(a, 0, sizeof(a)); a[0] = 1u; (void)d3d9_st_call(q1, 6u, a, 1); /* END */

    stage = "QueryHidden";
    memset(a, 0, sizeof(a)); a[0] = 2u; (void)d3d9_st_call(q2, 6u, a, 1); /* BEGIN */
    memset(a, 0, sizeof(a)); a[0] = 4u; a[1] = 1u; a[2] = vbuf_behind; a[3] = 16u;
    (void)d3d9_st_call(dev, 83u, a, 4);
    memset(a, 0, sizeof(a)); a[0] = 1u; (void)d3d9_st_call(q2, 6u, a, 1); /* END */

    stage = "QueryPointVisible";
    memset(a, 0, sizeof(a)); a[0] = 2u; (void)d3d9_st_call(q3, 6u, a, 1); /* BEGIN */
    memset(a, 0, sizeof(a)); a[0] = 1u; a[1] = 1u; a[2] = vbuf_pt_front; a[3] = 16u;
    (void)d3d9_st_call(dev, 83u, a, 4); /* D3DPT_POINTLIST: fixed-function flare probe */
    memset(a, 0, sizeof(a)); a[0] = 1u; (void)d3d9_st_call(q3, 6u, a, 1); /* END */

    stage = "QueryPointHidden";
    memset(a, 0, sizeof(a)); a[0] = 2u; (void)d3d9_st_call(q4, 6u, a, 1); /* BEGIN */
    memset(a, 0, sizeof(a)); a[0] = 1u; a[1] = 1u; a[2] = vbuf_pt_behind; a[3] = 16u;
    (void)d3d9_st_call(dev, 83u, a, 4);
    memset(a, 0, sizeof(a)); a[0] = 1u; (void)d3d9_st_call(q4, 6u, a, 1); /* END */

    memset(a, 0, sizeof(a)); a[0] = 168u; a[1] = 0xFu; (void)d3d9_st_call(dev, 57u, a, 2);
    (void)d3d9_st_call(dev, 42u, NULL, 0);
    setup_ok = 1;

    stage = "QueryPending";
    memset(a, 0, sizeof(a)); a[0] = qval; a[1] = 4u; a[2] = 0u;
    pending_hr = d3d9_st_call(q1, 7u, a, 3);
    pending_ok = (pending_hr == 1u) ? 1 : 0;
    stage = "QueryFlushCurrentFrame";
    memset(a, 0, sizeof(a)); a[0] = qval; a[1] = 4u; a[2] = 1u;
    flush_hr = d3d9_st_call(q1, 7u, a, 3);
    flush_ok = (flush_hr == 0u) ? 1 : 0;

    stage = "Present";
    if (!d3d9_present_capture_center(dev, p_center)) goto done;
    tmnf_metal_wait_idle();
    d3d9_collect_occlusion_results();
    memset(a, 0, sizeof(a)); a[0] = qval; a[1] = 4u; a[2] = 0u;
    (void)d3d9_st_call(q1, 7u, a, 3);
    visible_count = gr32(qval);
    memset(a, 0, sizeof(a)); a[0] = qval; a[1] = 4u; a[2] = 0u;
    (void)d3d9_st_call(q2, 7u, a, 3);
    hidden_count = gr32(qval);
    memset(a, 0, sizeof(a)); a[0] = qval; a[1] = 4u; a[2] = 0u;
    (void)d3d9_st_call(q3, 7u, a, 3);
    point_visible_count = gr32(qval);
    memset(a, 0, sizeof(a)); a[0] = qval; a[1] = 4u; a[2] = 0u;
    (void)d3d9_st_call(q4, 7u, a, 3);
    point_hidden_count = gr32(qval);
    visible_ok = visible_count > 0u ? 1 : 0;
    hidden_ok = hidden_count == 0u ? 1 : 0;
    point_ok = (point_visible_count > 0u && point_hidden_count == 0u) ? 1 : 0;

    /* 0.16.62: a query whose frame was never submitted (dropped or past the
     * frame query limit) must resolve a blocking flush with S_OK instead of
     * spinning forever. */
    stage = "QueryLost";
    uint32_t outQ5 = 0x00310024u, qval2 = 0x00310028u;
    memset(a, 0, sizeof(a)); a[0] = 9u; a[1] = outQ5; (void)d3d9_st_call(dev, 118u, a, 2);
    uint32_t q5 = gr32(outQ5);
    if (q5) {
        memset(a, 0, sizeof(a)); a[0] = 2u; (void)d3d9_st_call(q5, 6u, a, 1);
        memset(a, 0, sizeof(a)); a[0] = 1u; (void)d3d9_st_call(q5, 6u, a, 1);
        d3d9_clear_frame();
        uint32_t saved_present = (uint32_t)g_d3d9_present_count;
        g_d3d9_present_count++;
        memset(a, 0, sizeof(a)); a[0] = qval2; a[1] = 4u; a[2] = 1u;
        lost_hr = d3d9_st_call(q5, 7u, a, 3);
        g_d3d9_present_count = (int)saved_present;
        lost_ok = (lost_hr == 0u) ? 1 : 0;
    }

done:
    int pass = (setup_ok && visible_ok && hidden_ok && point_ok && pending_ok &&
                flush_ok && lost_ok) ? 1 : 0;
    if (log && log_cap > 0u) {
        snprintf(log, log_cap,
                 "D3D9 occlusion self-test %s: setup_ok=%d visible_ok=%d hidden_ok=%d point_ok=%d "
                 "pending_ok=%d flush_ok=%d lost_ok=%d pending_hr=0x%08X flush_hr=0x%08X "
                 "lost_hr=0x%08X visible=%u hidden=%u point_visible=%u "
                 "point_hidden=%u center=(%u,%u,%u,%u) stage=%s",
                 pass ? "PASS" : "FAIL", setup_ok, visible_ok, hidden_ok, point_ok,
                 pending_ok, flush_ok, lost_ok, pending_hr, flush_hr, lost_hr,
                 visible_count, hidden_count, point_visible_count, point_hidden_count,
                 p_center[0], p_center[1], p_center[2], p_center[3], stage);
    }
    d3d9_reset_state();
    if (temp) {
        g_tmnf_guest_base = saved_base;
        g_tmnf_guest_size = saved_size;
        tmnf_win32_heap_rewind(saved_heap);
        free(temp);
    }
    return pass;
}

/* 0.16.57: depth bias and stencil state.
 * A) a coplanar blue triangle with a negative D3DRS_DEPTHBIAS must pass over
 *    the red triangle drawn first at the same z (decal without z-fighting);
 * B) a stencil write on the left half of the screen (color writes off) makes a
 *    green triangle with STENCILFUNC EQUAL/REF 1 cover only that half. */
int tmnf_d3d9_graphics_state_self_test(char *log, size_t log_cap) {
    if (log && log_cap > 0u) log[0] = '\0';
    uint8_t *saved_base = g_tmnf_guest_base;
    uint32_t saved_size = g_tmnf_guest_size;
    uint32_t saved_heap = tmnf_win32_heap_mark();
    const uint32_t temp_size = 128u * 1024u * 1024u;
    uint8_t *temp = (uint8_t *)calloc(1u, temp_size);
    if (temp) {
        g_tmnf_guest_base = temp;
        g_tmnf_guest_size = temp_size;
        tmnf_win32_heap_rewind(0u);
    } else if (!g_tmnf_guest_base) {
        if (log && log_cap > 0u) snprintf(log, log_cap, "D3D9 graphics state self-test FAIL: no guest memory");
        return 0;
    }
    int setup_ok = 0, bias_ok = 0, stencil_ok = 0;
    uint8_t p_bias[4] = {0,0,0,0}, p_center[4] = {0,0,0,0}, p_left[4] = {0,0,0,0}, p_right[4] = {0,0,0,0};
    const char *stage = "init";
    d3d9_init_if_needed();
    (void)tmnf_d3d9_direct3d_create9(0x20u);
    uint32_t a[8];
    uint32_t outDev = 0x00310000u, pp = 0x00311000u;
    gzero(0x00310000u, 0x400u);
    gw32(pp + 0u, 64u);
    gw32(pp + 4u, 64u);
    memset(a, 0, sizeof(a));
    a[0] = 0u; a[1] = 1u; a[2] = 0u; a[3] = 0x40u; a[4] = pp; a[5] = outDev;
    stage = "CreateDevice";
    (void)d3d9_st_call(D3D9_OBJ, 16u, a, 6);
    uint32_t dev = gr32(outDev);
    if (dev != D3D9_DEV_OBJ) goto done;

    stage = "States";
    memset(a, 0, sizeof(a)); a[0] = 0x042u; (void)d3d9_st_call(dev, 89u, a, 1); /* FVF XYZ|DIFFUSE */
    memset(a, 0, sizeof(a)); a[0] = 22u; a[1] = 1u; (void)d3d9_st_call(dev, 57u, a, 2);   /* CULLNONE */
    memset(a, 0, sizeof(a)); a[0] = 7u; a[1] = 1u; (void)d3d9_st_call(dev, 57u, a, 2);    /* ZENABLE */
    memset(a, 0, sizeof(a)); a[0] = 14u; a[1] = 1u; (void)d3d9_st_call(dev, 57u, a, 2);   /* ZWRITE */
    memset(a, 0, sizeof(a)); a[0] = 23u; a[1] = 4u; (void)d3d9_st_call(dev, 57u, a, 2);   /* ZFUNC LESSEQUAL */
    memset(a, 0, sizeof(a)); a[0] = 27u; a[1] = 0u; (void)d3d9_st_call(dev, 57u, a, 2);   /* blend off */
    memset(a, 0, sizeof(a)); a[0] = 168u; a[1] = 0xFu; (void)d3d9_st_call(dev, 57u, a, 2); /* color write */
    memset(a, 0, sizeof(a)); a[0] = 52u; a[1] = 0u; (void)d3d9_st_call(dev, 57u, a, 2);   /* stencil off */

    uint32_t vbuf_red = 0x00321000u, vbuf_blue = 0x00321100u;
    static const float full_tri[3][3] = { { -1.0f, -1.0f, 0.5f }, { 3.0f, -1.0f, 0.5f }, { -1.0f, 3.0f, 0.5f } };
    d3d9_test_put_xyz_color(vbuf_red, full_tri, 0xFFFF0000u);
    d3d9_test_put_xyz_color(vbuf_blue, full_tri, 0xFF0000FFu);

    /* A: depth bias decal over a coplanar surface. */
    stage = "DepthBias";
    memset(a, 0, sizeof(a));
    a[0] = 0u; a[1] = 0u; a[2] = 3u; a[3] = 0xFF000000u; a[4] = 0x3F800000u; a[5] = 0u;
    (void)d3d9_st_call(dev, 43u, a, 6);
    (void)d3d9_st_call(dev, 41u, NULL, 0);
    memset(a, 0, sizeof(a)); a[0] = 4u; a[1] = 1u; a[2] = vbuf_red; a[3] = 16u;
    (void)d3d9_st_call(dev, 83u, a, 4);
    memset(a, 0, sizeof(a)); a[0] = 14u; a[1] = 0u; (void)d3d9_st_call(dev, 57u, a, 2); /* ZWRITE off */
    float neg = -0.001f;
    uint32_t neg_bits = 0u;
    memcpy(&neg_bits, &neg, 4u);
    memset(a, 0, sizeof(a)); a[0] = 195u; a[1] = neg_bits; (void)d3d9_st_call(dev, 57u, a, 2);
    memset(a, 0, sizeof(a)); a[0] = 4u; a[1] = 1u; a[2] = vbuf_blue; a[3] = 16u;
    (void)d3d9_st_call(dev, 83u, a, 4);
    memset(a, 0, sizeof(a)); a[0] = 195u; a[1] = 0u; (void)d3d9_st_call(dev, 57u, a, 2);
    (void)d3d9_st_call(dev, 42u, NULL, 0);
    setup_ok = 1;
    stage = "PresentBias";
    if (!d3d9_present_capture_center(dev, p_bias)) goto done;
    bias_ok = d3d9_pixel_close(g_d3d9_capture, g_d3d9_capture_w, 32u, 32u, 0, 0, 255, 255) ? 1 : 0;

    /* B: stencil mask restricts the green draw to the left half. */
    stage = "StencilMask";
    memset(a, 0, sizeof(a)); a[0] = 14u; a[1] = 0u; (void)d3d9_st_call(dev, 57u, a, 2); /* ZWRITE off */
    memset(a, 0, sizeof(a)); a[0] = 168u; a[1] = 0u; (void)d3d9_st_call(dev, 57u, a, 2); /* color write off */
    memset(a, 0, sizeof(a)); a[0] = 52u; a[1] = 1u; (void)d3d9_st_call(dev, 57u, a, 2); /* stencil on */
    memset(a, 0, sizeof(a)); a[0] = 56u; a[1] = 8u; (void)d3d9_st_call(dev, 57u, a, 2); /* ALWAYS */
    memset(a, 0, sizeof(a)); a[0] = 57u; a[1] = 1u; (void)d3d9_st_call(dev, 57u, a, 2); /* ref 1 */
    memset(a, 0, sizeof(a)); a[0] = 58u; a[1] = 0xFFu; (void)d3d9_st_call(dev, 57u, a, 2);
    memset(a, 0, sizeof(a)); a[0] = 59u; a[1] = 0xFFu; (void)d3d9_st_call(dev, 57u, a, 2);
    memset(a, 0, sizeof(a)); a[0] = 55u; a[1] = 3u; (void)d3d9_st_call(dev, 57u, a, 2); /* REPLACE */
    uint32_t vbuf_left = 0x00321200u;
    static const float left_tris[6][3] = {
        { -1.0f, -1.0f, 0.2f }, { 0.0f, -1.0f, 0.2f }, { -1.0f, 1.0f, 0.2f },
        { -1.0f, 1.0f, 0.2f }, { 0.0f, 1.0f, 0.2f }, { 0.0f, -1.0f, 0.2f },
    };
    for (int i = 0; i < 6; i++) {
        gwf32(vbuf_left + (uint32_t)i * 16u + 0u, left_tris[i][0]);
        gwf32(vbuf_left + (uint32_t)i * 16u + 4u, left_tris[i][1]);
        gwf32(vbuf_left + (uint32_t)i * 16u + 8u, left_tris[i][2]);
        gw32(vbuf_left + (uint32_t)i * 16u + 12u, 0xFFFFFFFFu);
    }
    memset(a, 0, sizeof(a));
    a[0] = 0u; a[1] = 0u; a[2] = 7u; a[3] = 0xFF000000u; a[4] = 0x3F800000u; a[5] = 0u;
    (void)d3d9_st_call(dev, 43u, a, 6); /* mid-frame clear color+depth+stencil */
    (void)d3d9_st_call(dev, 41u, NULL, 0);
    memset(a, 0, sizeof(a)); a[0] = 4u; a[1] = 2u; a[2] = vbuf_left; a[3] = 16u;
    (void)d3d9_st_call(dev, 83u, a, 4);
    memset(a, 0, sizeof(a)); a[0] = 168u; a[1] = 0xFu; (void)d3d9_st_call(dev, 57u, a, 2);
    memset(a, 0, sizeof(a)); a[0] = 56u; a[1] = 3u; (void)d3d9_st_call(dev, 57u, a, 2); /* EQUAL */
    memset(a, 0, sizeof(a)); a[0] = 55u; a[1] = 1u; (void)d3d9_st_call(dev, 57u, a, 2); /* KEEP */
    uint32_t vbuf_green = 0x00321300u;
    d3d9_test_put_xyz_color(vbuf_green, full_tri, 0xFF00FF00u);
    memset(a, 0, sizeof(a)); a[0] = 4u; a[1] = 1u; a[2] = vbuf_green; a[3] = 16u;
    (void)d3d9_st_call(dev, 83u, a, 4);
    (void)d3d9_st_call(dev, 42u, NULL, 0);
    stage = "PresentStencil";
    if (!d3d9_present_capture_center(dev, p_center)) goto done;
    {
        const uint8_t *pl = d3d9_pixel_ptr(g_d3d9_capture, g_d3d9_capture_w, 16u, 32u);
        const uint8_t *pr = d3d9_pixel_ptr(g_d3d9_capture, g_d3d9_capture_w, 48u, 32u);
        if (pl) memcpy(p_left, pl, 4u);
        if (pr) memcpy(p_right, pr, 4u);
    }
    stencil_ok = (d3d9_pixel_close(g_d3d9_capture, g_d3d9_capture_w, 16u, 32u, 0, 255, 0, 255) &&
                  d3d9_pixel_close(g_d3d9_capture, g_d3d9_capture_w, 48u, 32u, 0, 0, 0, 255)) ? 1 : 0;

done:
    int pass = (setup_ok && bias_ok && stencil_ok) ? 1 : 0;
    if (log && log_cap > 0u) {
        snprintf(log, log_cap,
                 "D3D9 graphics state self-test %s: setup_ok=%d bias_ok=%d stencil_ok=%d "
                 "bias=(%u,%u,%u,%u) left=(%u,%u,%u,%u) right=(%u,%u,%u,%u) stage=%s",
                 pass ? "PASS" : "FAIL", setup_ok, bias_ok, stencil_ok,
                 p_bias[0], p_bias[1], p_bias[2], p_bias[3],
                 p_left[0], p_left[1], p_left[2], p_left[3],
                 p_right[0], p_right[1], p_right[2], p_right[3], stage);
    }
    d3d9_reset_state();
    if (temp) {
        g_tmnf_guest_base = saved_base;
        g_tmnf_guest_size = saved_size;
        tmnf_win32_heap_rewind(saved_heap);
        free(temp);
    }
    return pass;
}
