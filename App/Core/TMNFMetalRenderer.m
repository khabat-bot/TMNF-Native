#import <Foundation/Foundation.h>
#import <CoreGraphics/CoreGraphics.h>
#import <Metal/Metal.h>
#import <MetalKit/MetalKit.h>
#import <QuartzCore/CAMetalLayer.h>

#include "TMNFMetalRenderer.h"
#include "TMNFShader.h"
#include "TMNFD3D9.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

static char g_metal_log[8192];
static TmnfRenderTestResult g_result;

static void metal_log(const char *fmt, ...) {
    size_t used = strlen(g_metal_log);
    if (used >= sizeof(g_metal_log) - 1u) return;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(g_metal_log + used, sizeof(g_metal_log) - used, fmt, ap);
    va_end(ap);
}

/* Hand-built SM2 bytecode for a textured triangle:
 * VS: dcl_position v0; dcl_texcoord0 v1; mov oPos, v0; mov oT0, v1; end
 * PS: dcl_texcoord0 t0; texld r0, t0, s0; mov oC0, r0; end
 * Source register swizzle bits are 0xE4 (identity). */
static const uint32_t kVsTokens[] = {
    0xFFFE0200u,
    0x0200001Fu, 0x00000000u, 0x10000000u,
    0x0200001Fu, 0x00000005u, 0x10000001u,
    0x02000001u, 0x40000000u, 0x10E40000u,
    0x02000001u, 0x60000000u, 0x10E40001u,
    0x0000FFFFu
};
static const uint32_t kPsTokens[] = {
    0xFFFF0200u,
    0x0200001Fu, 0x00000005u, 0x30000000u,
    0x03000042u, 0x00000000u, 0x30E40000u, 0x20E40800u,
    0x02000001u, 0x00000800u, 0x00E40000u,
    0x0000FFFFu
};

typedef struct {
    float pos[4];
    float uv[4];
} TestVertex;

const TmnfRenderTestResult *tmnf_metal_self_test_run(void) {
    memset(&g_result, 0, sizeof(g_result));
    g_metal_log[0] = '\0';
    g_result.width = 16;
    g_result.height = 16;
    g_result.expected_r = 0u;
    g_result.expected_g = 255u;
    g_result.expected_b = 0u;
    g_result.expected_a = 255u;

    id<MTLDevice> device = MTLCreateSystemDefaultDevice();
    if (!device) {
        metal_log("Metal FAIL: no system default device\n");
        return &g_result;
    }
    metal_log("Metal device: %s\n", [[device name] UTF8String]);

    char vs_msl[4096];
    char ps_msl[4096];
    char shader_log[1024] = "";
    if (!tmnf_translate_dx9_shader(kVsTokens,
                                   (uint32_t)(sizeof(kVsTokens) / sizeof(kVsTokens[0])),
                                   0, vs_msl, sizeof(vs_msl), shader_log, sizeof(shader_log))) {
        metal_log("Metal shader FAIL: %s\n", shader_log);
        return &g_result;
    }
    metal_log("Vertex shader: %s", shader_log);
    shader_log[0] = '\0';
    if (!tmnf_translate_dx9_shader(kPsTokens,
                                   (uint32_t)(sizeof(kPsTokens) / sizeof(kPsTokens[0])),
                                   1, ps_msl, sizeof(ps_msl), shader_log, sizeof(shader_log))) {
        metal_log("Metal shader FAIL: %s\n", shader_log);
        return &g_result;
    }
    metal_log("Pixel shader: %s", shader_log);

    NSError *error = nil;
    NSString *vsSource = [NSString stringWithUTF8String:vs_msl];
    NSString *psSource = [NSString stringWithUTF8String:ps_msl];
    id<MTLLibrary> vsLib = [device newLibraryWithSource:vsSource options:nil error:&error];
    if (!vsLib) {
        metal_log("Metal compile FAIL (VS): %s\n", error ? [[error localizedDescription] UTF8String] : "unknown");
        return &g_result;
    }
    error = nil;
    id<MTLLibrary> psLib = [device newLibraryWithSource:psSource options:nil error:&error];
    if (!psLib) {
        metal_log("Metal compile FAIL (PS): %s\n", error ? [[error localizedDescription] UTF8String] : "unknown");
        return &g_result;
    }
    id<MTLFunction> vsFn = [vsLib newFunctionWithName:@"tmnf_vertex"];
    id<MTLFunction> psFn = [psLib newFunctionWithName:@"tmnf_fragment"];
    if (!vsFn || !psFn) {
        metal_log("Metal FAIL: shader function missing\n");
        return &g_result;
    }
    g_result.shader_ok = 1;

    MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
    vd.attributes[0].format = MTLVertexFormatFloat4;
    vd.attributes[0].offset = 0;
    vd.attributes[0].bufferIndex = 0;
    vd.attributes[1].format = MTLVertexFormatFloat4;
    vd.attributes[1].offset = 16;
    vd.attributes[1].bufferIndex = 0;
    vd.layouts[0].stride = 32;
    vd.layouts[0].stepFunction = MTLVertexStepFunctionPerVertex;

    MTLRenderPipelineDescriptor *pdesc = [[MTLRenderPipelineDescriptor alloc] init];
    pdesc.vertexFunction = vsFn;
    pdesc.fragmentFunction = psFn;
    pdesc.vertexDescriptor = vd;
    pdesc.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
    pdesc.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
    id<MTLRenderPipelineState> pipeline = [device newRenderPipelineStateWithDescriptor:pdesc error:&error];
    if (!pipeline) {
        metal_log("Metal pipeline FAIL: %s\n", error ? [[error localizedDescription] UTF8String] : "unknown");
        return &g_result;
    }
    g_result.pipeline_ok = 1;

    MTLTextureDescriptor *srcDesc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                       width:2 height:2 mipmapped:NO];
    srcDesc.usage = MTLTextureUsageShaderRead;
    srcDesc.storageMode = MTLStorageModeShared;
    id<MTLTexture> srcTex = [device newTextureWithDescriptor:srcDesc];
    if (!srcTex) {
        metal_log("Metal FAIL: source texture\n");
        return &g_result;
    }
    uint8_t texBytes[2 * 2 * 4];
    for (int i = 0; i < 4; i++) {
        texBytes[i * 4 + 0] = 0;
        texBytes[i * 4 + 1] = 255;
        texBytes[i * 4 + 2] = 0;
        texBytes[i * 4 + 3] = 255;
    }
    [srcTex replaceRegion:MTLRegionMake2D(0, 0, 2, 2) mipmapLevel:0 withBytes:texBytes bytesPerRow:8];

    MTLTextureDescriptor *rtDesc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                      width:16 height:16 mipmapped:NO];
    rtDesc.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    rtDesc.storageMode = MTLStorageModePrivate;
    id<MTLTexture> rtTex = [device newTextureWithDescriptor:rtDesc];
    if (!rtTex) {
        metal_log("Metal FAIL: render target texture\n");
        return &g_result;
    }
    MTLTextureDescriptor *depthDesc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float
                                                                                         width:16 height:16 mipmapped:NO];
    depthDesc.usage = MTLTextureUsageRenderTarget;
    depthDesc.storageMode = MTLStorageModePrivate;
    id<MTLTexture> depthTex = [device newTextureWithDescriptor:depthDesc];
    if (!depthTex) {
        metal_log("Metal FAIL: depth texture\n");
        return &g_result;
    }

    TestVertex verts[3] = {
        { { -1.0f, -1.0f, 0.0f, 1.0f }, { 0.0f, 1.0f, 0.0f, 1.0f } },
        { {  3.0f, -1.0f, 0.0f, 1.0f }, { 2.0f, 1.0f, 0.0f, 1.0f } },
        { { -1.0f,  3.0f, 0.0f, 1.0f }, { 0.0f, -1.0f, 0.0f, 1.0f } },
    };
    id<MTLBuffer> vb = [device newBufferWithBytes:verts length:sizeof(verts) options:MTLResourceStorageModeShared];
    if (!vb) {
        metal_log("Metal FAIL: vertex buffer\n");
        return &g_result;
    }

    MTLSamplerDescriptor *sd = [[MTLSamplerDescriptor alloc] init];
    sd.minFilter = MTLSamplerMinMagFilterLinear;
    sd.magFilter = MTLSamplerMinMagFilterLinear;
    sd.sAddressMode = MTLSamplerAddressModeClampToEdge;
    sd.tAddressMode = MTLSamplerAddressModeClampToEdge;
    id<MTLSamplerState> sampler = [device newSamplerStateWithDescriptor:sd];

    id<MTLCommandQueue> queue = [device newCommandQueue];
    if (!queue || !sampler) {
        metal_log("Metal FAIL: command queue or sampler\n");
        return &g_result;
    }
    id<MTLCommandBuffer> cmd = [queue commandBuffer];

    MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
    rp.colorAttachments[0].texture = rtTex;
    rp.colorAttachments[0].loadAction = MTLLoadActionClear;
    rp.colorAttachments[0].storeAction = MTLStoreActionStore;
    rp.colorAttachments[0].clearColor = MTLClearColorMake(0.0, 0.0, 0.0, 1.0);
    rp.depthAttachment.texture = depthTex;
    rp.depthAttachment.loadAction = MTLLoadActionClear;
    rp.depthAttachment.storeAction = MTLStoreActionDontCare;
    rp.depthAttachment.clearDepth = 1.0;

    id<MTLRenderCommandEncoder> enc = [cmd renderCommandEncoderWithDescriptor:rp];
    if (!enc) {
        metal_log("Metal FAIL: render encoder\n");
        return &g_result;
    }
    [enc setRenderPipelineState:pipeline];
    [enc setVertexBuffer:vb offset:0 atIndex:0];
    [enc setFragmentTexture:srcTex atIndex:0];
    [enc setFragmentSamplerState:sampler atIndex:0];
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [enc endEncoding];

    id<MTLBuffer> readback = [device newBufferWithLength:16 * 16 * 4 options:MTLResourceStorageModeShared];
    if (!readback) {
        metal_log("Metal FAIL: readback buffer\n");
        return &g_result;
    }
    id<MTLBlitCommandEncoder> blit = [cmd blitCommandEncoder];
    [blit copyFromTexture:rtTex
             sourceSlice:0
             sourceLevel:0
            sourceOrigin:MTLOriginMake(0, 0, 0)
              sourceSize:MTLSizeMake(16, 16, 1)
                toBuffer:readback
       destinationOffset:0
  destinationBytesPerRow:16 * 4
destinationBytesPerImage:16 * 16 * 4];
    [blit endEncoding];

    [cmd commit];
    [cmd waitUntilCompleted];
    if (cmd.error) {
        metal_log("Metal command buffer FAIL: %s\n", [[cmd.error localizedDescription] UTF8String]);
        return &g_result;
    }

    const uint8_t *pixels = (const uint8_t *)readback.contents;
    const uint8_t *center = pixels + (8 * 16 + 8) * 4;
    g_result.center_r = center[0];
    g_result.center_g = center[1];
    g_result.center_b = center[2];
    g_result.center_a = center[3];
    g_result.draw_ok = 1;
    g_result.passed = (g_result.shader_ok && g_result.pipeline_ok && g_result.draw_ok &&
                       g_result.center_r <= 5u && g_result.center_g >= 250u &&
                       g_result.center_b <= 5u && g_result.center_a >= 250u) ? 1 : 0;
    metal_log("Synthetic textured triangle %s: center RGBA=(%u,%u,%u,%u) expected=(%u,%u,%u,%u)\n",
              g_result.passed ? "PASS" : "FAIL",
              g_result.center_r, g_result.center_g, g_result.center_b, g_result.center_a,
              g_result.expected_r, g_result.expected_g, g_result.expected_b, g_result.expected_a);
    char d3d9_test_log[512];
    int d3d9_test_ok = tmnf_d3d9_self_test(d3d9_test_log, sizeof(d3d9_test_log));
    if (d3d9_test_log[0]) metal_log("%s\n", d3d9_test_log);
    if (!d3d9_test_ok) g_result.passed = 0;
    return &g_result;
}

const char *tmnf_metal_last_log(void) {
    return g_metal_log;
}

static char g_present_log[512];
static int g_present_count = 0;

int tmnf_metal_present_frame(void) {
    id<MTLDevice> device = MTLCreateSystemDefaultDevice();
    if (!device) {
        snprintf(g_present_log, sizeof(g_present_log), "Metal Present FAIL: no system default device");
        return 0;
    }
    id<MTLCommandQueue> queue = [device newCommandQueue];
    if (!queue) {
        snprintf(g_present_log, sizeof(g_present_log), "Metal Present FAIL: no command queue");
        return 0;
    }
    MTLTextureDescriptor *desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                    width:800 height:600 mipmapped:NO];
    desc.usage = MTLTextureUsageRenderTarget;
    desc.storageMode = MTLStorageModePrivate;
    id<MTLTexture> target = [device newTextureWithDescriptor:desc];
    if (!target) {
        snprintf(g_present_log, sizeof(g_present_log), "Metal Present FAIL: no render target");
        return 0;
    }
    id<MTLCommandBuffer> cmd = [queue commandBuffer];
    MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
    rp.colorAttachments[0].texture = target;
    rp.colorAttachments[0].loadAction = MTLLoadActionClear;
    rp.colorAttachments[0].storeAction = MTLStoreActionStore;
    rp.colorAttachments[0].clearColor = MTLClearColorMake(0.02, 0.03, 0.05, 1.0);
    id<MTLRenderCommandEncoder> enc = [cmd renderCommandEncoderWithDescriptor:rp];
    if (!enc) {
        snprintf(g_present_log, sizeof(g_present_log), "Metal Present FAIL: no render encoder");
        return 0;
    }
    [enc endEncoding];
    [cmd commit];
    [cmd waitUntilCompleted];
    g_present_count++;
    if (cmd.error) {
        snprintf(g_present_log, sizeof(g_present_log), "Metal Present FAIL: %s",
                 [[cmd.error localizedDescription] UTF8String]);
        return 0;
    }
    snprintf(g_present_log, sizeof(g_present_log),
             "Metal Present: frame %d committed 800x600 render pass (BGRA8, GPU ok)",
             g_present_count);
    return 1;
}

const char *tmnf_metal_present_log(void) {
    return g_present_log;
}

static id<MTLDevice> g_scene_device = nil;
static id<MTLCommandQueue> g_scene_queue = nil;
static id<MTLLibrary> g_scene_library = nil;
static id<MTLFunction> g_scene_vs = nil;
static id<MTLFunction> g_scene_ps = nil;
static MTLVertexDescriptor *g_scene_vd = nil;
static NSMutableDictionary *g_scene_pipelines = nil;
static NSMutableDictionary *g_shader_pipelines = nil;
static id<MTLFunction> g_shader_fixed_ps = nil;
static id<MTLTexture> g_scene_white = nil;

/* 0.16.5: latest rendered game scene, kept for the app's MTKView draw. */
static NSLock *g_scene_latest_lock = nil;
static id<MTLTexture> g_scene_latest = nil;
static uint32_t g_scene_latest_width = 0u;
static uint32_t g_scene_latest_height = 0u;

static NSLock *scene_latest_lock(void) {
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        g_scene_latest_lock = [[NSLock alloc] init];
    });
    return g_scene_latest_lock;
}

int tmnf_metal_has_latest(void) {
    NSLock *lock = scene_latest_lock();
    [lock lock];
    int has = g_scene_latest != nil ? 1 : 0;
    [lock unlock];
    return has;
}

void tmnf_metal_clear_latest(void) {
    NSLock *lock = scene_latest_lock();
    [lock lock];
    g_scene_latest = nil;
    g_scene_latest_width = 0u;
    g_scene_latest_height = 0u;
    [lock unlock];
}

static void scene_log(char *log, size_t cap, const char *fmt, ...) {
    if (!log || cap == 0u) return;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(log, cap, fmt, ap);
    va_end(ap);
}

static int scene_init(char *log, size_t cap) {
    if (g_scene_device && g_scene_queue && g_scene_vs && g_scene_ps && g_scene_vd && g_scene_white &&
        g_shader_fixed_ps && g_shader_pipelines) return 1;
    g_scene_device = MTLCreateSystemDefaultDevice();
    if (!g_scene_device) { scene_log(log, cap, "Metal scene FAIL: no device"); return 0; }
    g_scene_queue = [g_scene_device newCommandQueue];
    if (!g_scene_queue) { scene_log(log, cap, "Metal scene FAIL: no command queue"); return 0; }
    NSString *src =
        @"#include <metal_stdlib>\n"
        "using namespace metal;\n"
        "struct VIn { float4 pos [[attribute(0)]]; float2 uv [[attribute(1)]]; float4 color [[attribute(2)]]; };\n"
        "struct VOut { float4 position [[position]]; float4 uv; float4 uv1; float4 uv2; float4 uv3; float4 color; float4 fog; float4 pts; };\n"
        "vertex VOut tmnf_scene_vertex(const device VIn *verts [[buffer(0)]], uint vid [[vertex_id]]) {\n"
        "  VOut o;\n"
        "  o.position = verts[vid].pos;\n"
        "  o.uv = float4(verts[vid].uv, 0.0, 1.0);\n"
        "  o.uv1 = float4(0.0); o.uv2 = float4(0.0); o.uv3 = float4(0.0);\n"
        "  o.color = verts[vid].color;\n"
        "  o.fog = float4(1.0);\n"
        "  o.pts = float4(0.0);\n"
        "  return o;\n"
        "}\n";
    NSError *error = nil;
    g_scene_library = [g_scene_device newLibraryWithSource:src options:nil error:&error];
    if (!g_scene_library) {
        scene_log(log, cap, "Metal scene FAIL: shader compile: %s", error ? [[error localizedDescription] UTF8String] : "unknown");
        return 0;
    }
    g_scene_vs = [g_scene_library newFunctionWithName:@"tmnf_scene_vertex"];
    if (!g_scene_vs) { scene_log(log, cap, "Metal scene FAIL: shader functions missing"); return 0; }
    g_scene_vd = [MTLVertexDescriptor vertexDescriptor];
    g_scene_vd.attributes[0].format = MTLVertexFormatFloat4;
    g_scene_vd.attributes[0].offset = 0;
    g_scene_vd.attributes[0].bufferIndex = 0;
    g_scene_vd.attributes[1].format = MTLVertexFormatFloat2;
    g_scene_vd.attributes[1].offset = 16;
    g_scene_vd.attributes[1].bufferIndex = 0;
    g_scene_vd.attributes[2].format = MTLVertexFormatFloat4;
    g_scene_vd.attributes[2].offset = 32;
    g_scene_vd.attributes[2].bufferIndex = 0;
    g_scene_vd.layouts[0].stride = sizeof(TmnfMetalVertex);
    g_scene_vd.layouts[0].stepFunction = MTLVertexStepFunctionPerVertex;
    MTLTextureDescriptor *wd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:1 height:1 mipmapped:NO];
    wd.usage = MTLTextureUsageShaderRead;
    wd.storageMode = MTLStorageModeShared;
    g_scene_white = [g_scene_device newTextureWithDescriptor:wd];
    if (!g_scene_white) { scene_log(log, cap, "Metal scene FAIL: white texture"); return 0; }
    uint8_t white[4] = { 255, 255, 255, 255 };
    [g_scene_white replaceRegion:MTLRegionMake2D(0, 0, 1, 1) mipmapLevel:0 withBytes:white bytesPerRow:4];
    NSString *fixedFragSrc =
        @"#include <metal_stdlib>\n"
        "using namespace metal;\n"
        "struct TmnfFragmentIn {\n"
        "  float4 position [[position]]; float4 uv; float4 uv1; float4 uv2; float4 uv3;\n"
        "  float4 color; float4 fog; float4 pts;\n"
        "};\n"
        "struct TmnfFixedStage {\n"
        "  uint hasTex; uint colorOp; uint colorArg1; uint colorArg2;\n"
        "  uint alphaOp; uint alphaArg1; uint alphaArg2; uint tci;\n"
        "};\n"
        "struct TmnfFixedPixel {\n"
        "  float4 textureFactor; float alphaRef; uint stageCount; uint alphaTest; uint alphaFunc;\n"
        "  TmnfFixedStage stages[4];\n"
        "};\n"
        "static float4 ffp_arg(uint arg, float4 vcol, float4 cur, float4 tex, float4 tf, uint hasTex) {\n"
        "  uint base = arg & 0xFu;\n"
        "  float4 e;\n"
        "  if (base == 0u) e = vcol;\n"
        "  else if (base == 1u) e = cur;\n"
        "  else if (base == 2u) e = (hasTex != 0u) ? tex : float4(1.0);\n"
        "  else if (base == 3u) e = tf;\n"
        "  else e = vcol;\n"
        "  if ((arg & 0x20u) != 0u) e = float4(e.a);\n"
        "  if ((arg & 0x10u) != 0u) e = float4(1.0) - e;\n"
        "  return e;\n"
        "}\n"
        "static float3 ffp_color_op(uint op, float3 a1, float3 a2, float vcolA, float texA, float tfA, float curA) {\n"
        "  float3 z = float3(0.0); float3 o = float3(1.0);\n"
        "  if (op == 2u) return a1;\n"
        "  if (op == 3u) return a2;\n"
        "  if (op == 5u) return clamp(a1 * a2 * 2.0, z, o);\n"
        "  if (op == 6u) return clamp(a1 * a2 * 4.0, z, o);\n"
        "  if (op == 7u) return clamp(a1 + a2, z, o);\n"
        "  if (op == 8u) return clamp(a1 + a2 - 0.5, z, o);\n"
        "  if (op == 9u) return clamp((a1 + a2 - 0.5) * 2.0, z, o);\n"
        "  if (op == 10u) return max(a1 - a2, z);\n"
        "  if (op == 11u) return clamp(a1 + a2 - a1 * a2, z, o);\n"
        "  if (op == 12u) return mix(a2, a1, float3(vcolA));\n"
        "  if (op == 13u) return mix(a2, a1, float3(texA));\n"
        "  if (op == 14u) return mix(a2, a1, float3(tfA));\n"
        "  if (op == 16u) return mix(a2, a1, float3(curA));\n"
        "  return a1 * a2;\n"
        "}\n"
        "static float ffp_alpha_op(uint op, float a1, float a2, float vcolA, float texA, float tfA, float curA) {\n"
        "  if (op == 2u) return a1;\n"
        "  if (op == 3u) return a2;\n"
        "  if (op == 4u) return a1 * a2;\n"
        "  if (op == 5u) return clamp(a1 * a2 * 2.0, 0.0, 1.0);\n"
        "  if (op == 6u) return clamp(a1 * a2 * 4.0, 0.0, 1.0);\n"
        "  if (op == 7u) return clamp(a1 + a2, 0.0, 1.0);\n"
        "  if (op == 8u) return clamp(a1 + a2 - 0.5, 0.0, 1.0);\n"
        "  if (op == 9u) return clamp((a1 + a2 - 0.5) * 2.0, 0.0, 1.0);\n"
        "  if (op == 10u) return max(a1 - a2, 0.0);\n"
        "  if (op == 11u) return clamp(a1 + a2 - a1 * a2, 0.0, 1.0);\n"
        "  if (op == 12u) return mix(a2, a1, vcolA);\n"
        "  if (op == 13u) return mix(a2, a1, texA);\n"
        "  if (op == 14u) return mix(a2, a1, tfA);\n"
        "  if (op == 16u) return mix(a2, a1, curA);\n"
        "  return curA;\n"
        "}\n"
        "fragment float4 tmnf_shader_fragment(TmnfFragmentIn in [[stage_in]],\n"
        "  texture2d<float> t0 [[texture(0)]], sampler s0 [[sampler(0)]],\n"
        "  texture2d<float> t1 [[texture(1)]], sampler s1 [[sampler(1)]],\n"
        "  texture2d<float> t2 [[texture(2)]], sampler s2 [[sampler(2)]],\n"
        "  texture2d<float> t3 [[texture(3)]], sampler s3 [[sampler(3)]],\n"
        "  constant TmnfFixedPixel &u [[buffer(0)]]) {\n"
        "  float4 cur = in.color;\n"
        "  uint count = u.stageCount;\n"
        "  if (count > 4u) count = 4u;\n"
        "  for (uint i = 0u; i < count; i++) {\n"
        "    TmnfFixedStage st = u.stages[i];\n"
        "    if (st.colorOp == 1u) break;\n"
        "    float4 tex = float4(1.0);\n"
        "    if (st.hasTex != 0u) {\n"
        "      float2 uv = (st.tci == 1u) ? in.uv1.xy : ((st.tci == 2u) ? in.uv2.xy : ((st.tci == 3u) ? in.uv3.xy : in.uv.xy));\n"
        "      if (i == 0u) tex = t0.sample(s0, uv);\n"
        "      else if (i == 1u) tex = t1.sample(s1, uv);\n"
        "      else if (i == 2u) tex = t2.sample(s2, uv);\n"
        "      else tex = t3.sample(s3, uv);\n"
        "    }\n"
        "    float4 c1 = ffp_arg(st.colorArg1, in.color, cur, tex, u.textureFactor, st.hasTex);\n"
        "    float4 c2 = ffp_arg(st.colorArg2, in.color, cur, tex, u.textureFactor, st.hasTex);\n"
        "    float3 rgb = ffp_color_op(st.colorOp, c1.rgb, c2.rgb, in.color.a, tex.a, u.textureFactor.a, cur.a);\n"
        "    if (st.alphaOp != 1u) {\n"
        "      float4 a1 = ffp_arg(st.alphaArg1, in.color, cur, tex, u.textureFactor, st.hasTex);\n"
        "      float4 a2 = ffp_arg(st.alphaArg2, in.color, cur, tex, u.textureFactor, st.hasTex);\n"
        "      float alpha = ffp_alpha_op(st.alphaOp, a1.a, a2.a, in.color.a, tex.a, u.textureFactor.a, cur.a);\n"
        "      cur = float4(rgb, alpha);\n"
        "    } else {\n"
        "      cur = float4(rgb, cur.a);\n"
        "    }\n"
        "  }\n"
        "  if (u.alphaTest != 0u) {\n"
        "    float a = cur.a;\n"
        "    bool pass = true;\n"
        "    if (u.alphaFunc == 1u) pass = false;\n"
        "    else if (u.alphaFunc == 2u) pass = a < u.alphaRef;\n"
        "    else if (u.alphaFunc == 3u) pass = abs(a - u.alphaRef) < 0.004;\n"
        "    else if (u.alphaFunc == 4u) pass = a <= u.alphaRef;\n"
        "    else if (u.alphaFunc == 5u) pass = a > u.alphaRef;\n"
        "    else if (u.alphaFunc == 6u) pass = abs(a - u.alphaRef) >= 0.004;\n"
        "    else if (u.alphaFunc == 7u) pass = a >= u.alphaRef;\n"
        "    if (!pass) discard_fragment();\n"
        "  }\n"
        "  return cur;\n"
        "}\n";
    error = nil;
    id<MTLLibrary> fixedLib = [g_scene_device newLibraryWithSource:fixedFragSrc options:nil error:&error];
    if (!fixedLib) {
        scene_log(log, cap, "Metal scene FAIL: fixed shader compile: %s",
                  error ? [[error localizedDescription] UTF8String] : "unknown");
        return 0;
    }
    g_shader_fixed_ps = [fixedLib newFunctionWithName:@"tmnf_shader_fragment"];
    if (!g_shader_fixed_ps) {
        scene_log(log, cap, "Metal scene FAIL: fixed shader function missing");
        return 0;
    }
    g_scene_ps = g_shader_fixed_ps;
    g_scene_pipelines = [NSMutableDictionary dictionary];
    g_shader_pipelines = [NSMutableDictionary dictionary];
    return 1;
}

static MTLBlendFactor scene_blend_factor(uint32_t f);
static void scene_apply_blend(MTLRenderPipelineDescriptor *pd, uint32_t blend_state) {
    if (!(blend_state & TMNF_BLEND_ENABLE)) return;
    MTLRenderPipelineColorAttachmentDescriptor *ca = pd.colorAttachments[0];
    ca.blendingEnabled = YES;
    ca.sourceRGBBlendFactor = scene_blend_factor((blend_state >> TMNF_BLEND_SRC_SHIFT) & 0xFu);
    ca.destinationRGBBlendFactor = scene_blend_factor((blend_state >> TMNF_BLEND_DST_SHIFT) & 0xFu);
    ca.sourceAlphaBlendFactor = scene_blend_factor((blend_state >> TMNF_BLEND_SRCALPHA_SHIFT) & 0xFu);
    ca.destinationAlphaBlendFactor = scene_blend_factor((blend_state >> TMNF_BLEND_DSTALPHA_SHIFT) & 0xFu);
    ca.rgbBlendOperation = MTLBlendOperationAdd;
    ca.alphaBlendOperation = MTLBlendOperationAdd;
}

static MTLBlendFactor scene_blend_factor(uint32_t f) {
    switch (f) {
        case 1u: return MTLBlendFactorZero;
        case 2u: return MTLBlendFactorOne;
        case 3u: return MTLBlendFactorSourceColor;
        case 4u: return MTLBlendFactorOneMinusSourceColor;
        case 5u: return MTLBlendFactorSourceAlpha;
        case 6u: return MTLBlendFactorOneMinusSourceAlpha;
        case 7u: return MTLBlendFactorDestinationAlpha;
        case 8u: return MTLBlendFactorOneMinusDestinationAlpha;
        case 9u: return MTLBlendFactorDestinationColor;
        case 10u: return MTLBlendFactorOneMinusDestinationColor;
        case 11u: return MTLBlendFactorSourceAlphaSaturated;
        case 14u: return MTLBlendFactorBlendColor;
        case 15u: return MTLBlendFactorOneMinusBlendColor;
        default: return MTLBlendFactorOne;
    }
}

static id<MTLRenderPipelineState> scene_pipeline(uint32_t blend_state, char *log, size_t cap) {
    NSNumber *key = @(blend_state);
    id<MTLRenderPipelineState> pipe = g_scene_pipelines[key];
    if (pipe) return pipe;
    MTLRenderPipelineDescriptor *pd = [[MTLRenderPipelineDescriptor alloc] init];
    pd.vertexFunction = g_scene_vs;
    pd.fragmentFunction = g_scene_ps;
    pd.vertexDescriptor = g_scene_vd;
    pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
    scene_apply_blend(pd, blend_state);
    NSError *error = nil;
    pipe = [g_scene_device newRenderPipelineStateWithDescriptor:pd error:&error];
    if (!pipe) {
        scene_log(log, cap, "Metal scene FAIL: pipeline: %s", error ? [[error localizedDescription] UTF8String] : "unknown");
        return nil;
    }
    g_scene_pipelines[key] = pipe;
    return pipe;
}

static MTLSamplerAddressMode scene_address_mode(uint32_t m) {
    switch (m) {
        case 1u: return MTLSamplerAddressModeRepeat;
        case 2u: return MTLSamplerAddressModeMirrorRepeat;
        case 3u: return MTLSamplerAddressModeClampToEdge;
        case 4u: return MTLSamplerAddressModeClampToBorderColor;
        case 5u: return MTLSamplerAddressModeMirrorClampToEdge;
        default: return MTLSamplerAddressModeRepeat;
    }
}

static id<MTLTexture> scene_shader_texture(const TmnfMetalShaderTexture *st) {
    if (!st || !st->rgba || st->width == 0u || st->height == 0u) return nil;
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                   width:st->width
                                                                                  height:st->height
                                                                               mipmapped:NO];
    td.usage = MTLTextureUsageShaderRead;
    td.storageMode = MTLStorageModeShared;
    id<MTLTexture> t = [g_scene_device newTextureWithDescriptor:td];
    if (!t) return nil;
    [t replaceRegion:MTLRegionMake2D(0, 0, st->width, st->height)
         mipmapLevel:0
           withBytes:st->rgba
         bytesPerRow:st->width * 4u];
    return t;
}

static id<MTLSamplerState> scene_shader_sampler(uint32_t packed) {
    MTLSamplerDescriptor *sd = [[MTLSamplerDescriptor alloc] init];
    sd.magFilter = TMNF_SAMPLER_MAG(packed) >= 2u ? MTLSamplerMinMagFilterLinear : MTLSamplerMinMagFilterNearest;
    sd.minFilter = TMNF_SAMPLER_MIN(packed) >= 2u ? MTLSamplerMinMagFilterLinear : MTLSamplerMinMagFilterNearest;
    sd.mipFilter = MTLSamplerMipFilterNotMipmapped;
    sd.sAddressMode = scene_address_mode(TMNF_SAMPLER_ADDRU(packed));
    sd.tAddressMode = scene_address_mode(TMNF_SAMPLER_ADDRV(packed));
    return [g_scene_device newSamplerStateWithDescriptor:sd];
}

static int scene_shader_pipeline(const TmnfMetalShaderPipeline *sp, uint32_t blend_state,
                                 id<MTLRenderPipelineState> *out_pipe, int *out_fixed,
                                 char *log, size_t cap) {
    if (!sp || !sp->vertex_msl || sp->input_count == 0u || sp->input_count > 16u) return 0;
    NSString *vsSrc = [NSString stringWithUTF8String:sp->vertex_msl];
    NSString *fsSrc = (sp->fragment_msl && sp->fragment_msl[0])
        ? [NSString stringWithUTF8String:sp->fragment_msl] : @"";
    if (!vsSrc) return 0;
    NSMutableString *layout = [NSMutableString string];
    for (uint32_t i = 0u; i < sp->input_count; i++) {
        [layout appendFormat:@"%u,", sp->input_regs[i]];
    }
    NSString *key = [NSString stringWithFormat:@"%lu|%lu|%u|%@|%lu",
                     (unsigned long)vsSrc.hash, (unsigned long)fsSrc.hash,
                     blend_state, layout, (unsigned long)fsSrc.length];
    NSArray *cached = g_shader_pipelines[key];
    if (cached && cached.count == 2) {
        *out_pipe = cached[0];
        *out_fixed = [cached[1] intValue];
        return 1;
    }
    NSError *error = nil;
    id<MTLLibrary> vlib = [g_scene_device newLibraryWithSource:vsSrc options:nil error:&error];
    if (!vlib) {
        scene_log(log, cap, "Metal shader FAIL (VS compile): %s",
                  error ? [[error localizedDescription] UTF8String] : "unknown");
        return 0;
    }
    id<MTLFunction> vfn = [vlib newFunctionWithName:@"tmnf_vertex"];
    if (!vfn) {
        scene_log(log, cap, "Metal shader FAIL: vertex function missing");
        return 0;
    }
    int fixed_fragment = 1;
    id<MTLFunction> ffn = g_shader_fixed_ps;
    if (fsSrc.length > 0u) {
        error = nil;
        id<MTLLibrary> flib = [g_scene_device newLibraryWithSource:fsSrc options:nil error:&error];
        if (flib) {
            id<MTLFunction> ps = [flib newFunctionWithName:@"tmnf_fragment"];
            if (ps) {
                ffn = ps;
                fixed_fragment = 0;
            }
        }
        if (fixed_fragment) {
            scene_log(log, cap, "Metal shader note: pixel shader compile failed (%s), using fixed pixel stage",
                      error ? [[error localizedDescription] UTF8String] : "function missing");
        }
    }
    MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
    for (uint32_t i = 0u; i < sp->input_count; i++) {
        uint32_t reg = sp->input_regs[i];
        if (reg >= 31u) continue;
        vd.attributes[reg].format = MTLVertexFormatFloat4;
        vd.attributes[reg].offset = (NSUInteger)i * 16u;
        vd.attributes[reg].bufferIndex = 0;
    }
    vd.layouts[0].stride = (NSUInteger)sp->input_count * 16u;
    vd.layouts[0].stepFunction = MTLVertexStepFunctionPerVertex;
    MTLRenderPipelineDescriptor *pd = [[MTLRenderPipelineDescriptor alloc] init];
    pd.vertexFunction = vfn;
    pd.fragmentFunction = ffn;
    pd.vertexDescriptor = vd;
    pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
    scene_apply_blend(pd, blend_state);
    error = nil;
    id<MTLRenderPipelineState> pipe = [g_scene_device newRenderPipelineStateWithDescriptor:pd error:&error];
    if (!pipe && fixed_fragment == 0) {
        scene_log(log, cap, "Metal shader note: pixel shader pipeline failed (%s), using fixed pixel stage",
                  error ? [[error localizedDescription] UTF8String] : "unknown");
        pd.fragmentFunction = g_shader_fixed_ps;
        error = nil;
        pipe = [g_scene_device newRenderPipelineStateWithDescriptor:pd error:&error];
        if (pipe) fixed_fragment = 1;
    }
    if (!pipe) {
        scene_log(log, cap, "Metal shader FAIL: pipeline: %s",
                  error ? [[error localizedDescription] UTF8String] : "unknown");
        return 0;
    }
    g_shader_pipelines[key] = @[pipe, @(fixed_fragment)];
    *out_pipe = pipe;
    *out_fixed = fixed_fragment;
    return 1;
}

static void scene_bind_fixed_pixel(id<MTLRenderCommandEncoder> enc,
                                   const TmnfMetalFixedPixel *fp,
                                   const TmnfMetalShaderTexture *textures) {
    for (uint32_t i = 0u; i < TMNF_FIXED_MAX_STAGES; i++) {
        id<MTLTexture> tex = scene_shader_texture(&textures[i]);
        if (!tex) tex = g_scene_white;
        [enc setFragmentTexture:tex atIndex:i];
        uint32_t state = textures[i].sampler_state;
        if (state == 0u) state = TMNF_SAMPLER_PACK(1u, 1u, 2u, 1u);
        id<MTLSamplerState> samp = scene_shader_sampler(state);
        if (samp) [enc setFragmentSamplerState:samp atIndex:i];
    }
    [enc setFragmentBytes:fp length:sizeof(*fp) atIndex:0];
}

static int scene_render_shader_draw(id<MTLRenderCommandEncoder> enc, const TmnfMetalDrawCall *dc,
                                    uint32_t scene_w, uint32_t scene_h,
                                    char *log, size_t cap) {
    const TmnfMetalShaderPipeline *sp = dc->shader;
    if (!sp || !sp->vertex_msl || !sp->vertices || sp->vertex_count < 3u) return 0;
    id<MTLRenderPipelineState> pipe = nil;
    int fixed_fragment = 1;
    if (!scene_shader_pipeline(sp, dc->blend_state, &pipe, &fixed_fragment, log, cap)) return 0;
    size_t vbytes = (size_t)sp->vertex_count * (size_t)sp->input_count * 16u;
    if (vbytes == 0u) return 0;
    id<MTLBuffer> vb = [g_scene_device newBufferWithBytes:sp->vertices
                                                    length:vbytes
                                                   options:MTLResourceStorageModeShared];
    if (!vb) {
        scene_log(log, cap, "Metal shader FAIL: vertex buffer");
        return 0;
    }
    [enc setVertexBuffer:vb offset:0 atIndex:0];
    static float zero_consts[256 * 4];
    if (sp->vs_constants && sp->vs_constant_count > 0u) {
        uint32_t cnt = sp->vs_constant_count > 256u ? 256u : sp->vs_constant_count;
        [enc setVertexBytes:sp->vs_constants length:(NSUInteger)cnt * 16u atIndex:1];
    } else {
        [enc setVertexBytes:zero_consts length:sizeof(zero_consts) atIndex:1];
    }
    for (uint32_t i = 0u; i < 4u; i++) {
        if (!(sp->vertex_sampler_mask & (1u << i))) continue;
        id<MTLTexture> tex = scene_shader_texture(&sp->vertex_textures[i]);
        if (!tex) tex = g_scene_white;
        id<MTLSamplerState> samp = scene_shader_sampler(sp->vertex_textures[i].sampler_state);
        if (samp) [enc setVertexSamplerState:samp atIndex:i];
        [enc setVertexTexture:tex atIndex:i];
    }
    [enc setRenderPipelineState:pipe];
    float vx = dc->viewport[0], vy = dc->viewport[1], vw = dc->viewport[2], vh = dc->viewport[3];
    if (vw <= 0.0f) vw = (float)scene_w;
    if (vh <= 0.0f) vh = (float)scene_h;
    MTLViewport vp = { vx, vy, vw, vh, 0.0, 1.0 };
    [enc setViewport:vp];
    if (fixed_fragment) {
        scene_bind_fixed_pixel(enc, &sp->fixed_pixel, sp->fragment_textures);
    } else {
        for (uint32_t i = 0u; i < 16u; i++) {
            if (!(sp->fragment_sampler_mask & (1u << i))) continue;
            id<MTLTexture> tex = scene_shader_texture(&sp->fragment_textures[i]);
            if (!tex) tex = g_scene_white;
            [enc setFragmentTexture:tex atIndex:i];
            id<MTLSamplerState> samp = scene_shader_sampler(sp->fragment_textures[i].sampler_state);
            if (samp) [enc setFragmentSamplerState:samp atIndex:i];
        }
        if (sp->ps_constants && sp->ps_constant_count > 0u) {
            uint32_t cnt = sp->ps_constant_count > 224u ? 224u : sp->ps_constant_count;
            [enc setFragmentBytes:sp->ps_constants length:(NSUInteger)cnt * 16u atIndex:2];
        } else {
            [enc setFragmentBytes:zero_consts length:224u * 16u atIndex:2];
        }
    }
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:sp->vertex_count];
    return 1;
}

int tmnf_metal_render_scene(const TmnfMetalScene *scene, uint8_t *readback_rgba,
                            size_t readback_cap, char *log, size_t log_cap) {
    if (log && log_cap > 0u) log[0] = '\0';
    if (!scene || scene->width == 0u || scene->height == 0u) {
        scene_log(log, log_cap, "Metal scene FAIL: bad size");
        return 0;
    }
    if (!scene_init(log, log_cap)) return 0;
    MTLTextureDescriptor *desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                    width:scene->width
                                                                                   height:scene->height
                                                                                mipmapped:NO];
    desc.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    desc.storageMode = MTLStorageModePrivate;
    id<MTLTexture> target = [g_scene_device newTextureWithDescriptor:desc];
    if (!target) { scene_log(log, log_cap, "Metal scene FAIL: render target"); return 0; }
    id<MTLCommandBuffer> cmd = [g_scene_queue commandBuffer];
    MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
    rp.colorAttachments[0].texture = target;
    rp.colorAttachments[0].loadAction = MTLLoadActionClear;
    rp.colorAttachments[0].storeAction = MTLStoreActionStore;
    rp.colorAttachments[0].clearColor = MTLClearColorMake(scene->clear_color[0], scene->clear_color[1],
                                                         scene->clear_color[2], scene->clear_color[3]);
    id<MTLRenderCommandEncoder> enc = [cmd renderCommandEncoderWithDescriptor:rp];
    if (!enc) { scene_log(log, log_cap, "Metal scene FAIL: encoder"); return 0; }
    uint32_t triangles = 0u;
    for (uint32_t i = 0u; i < scene->draw_count; i++) {
        const TmnfMetalDrawCall *dc = &scene->draws[i];
        if (dc->shader) {
            if (dc->shader->vertex_count < 3u) continue;
            if (!scene_render_shader_draw(enc, dc, scene->width, scene->height, log, log_cap)) {
                [enc endEncoding];
                return 0;
            }
            triangles += dc->shader->vertex_count / 3u;
            continue;
        }
        if (!dc->vertices || dc->vertex_count < 3u) continue;
        id<MTLBuffer> vb = [g_scene_device newBufferWithBytes:dc->vertices
                                                       length:(NSUInteger)dc->vertex_count * sizeof(TmnfMetalVertex)
                                                      options:MTLResourceStorageModeShared];
        if (!vb) { scene_log(log, log_cap, "Metal scene FAIL: vertex buffer"); [enc endEncoding]; return 0; }
        [enc setVertexBuffer:vb offset:0 atIndex:0];
        scene_bind_fixed_pixel(enc, &dc->fixed_pixel, dc->fixed_textures);
        id<MTLRenderPipelineState> pipe = scene_pipeline(dc->blend_state, log, log_cap);
        if (!pipe) { [enc endEncoding]; return 0; }
        [enc setRenderPipelineState:pipe];
        float vx = dc->viewport[0], vy = dc->viewport[1], vw = dc->viewport[2], vh = dc->viewport[3];
        if (vw <= 0.0f) vw = (float)scene->width;
        if (vh <= 0.0f) vh = (float)scene->height;
        MTLViewport vp = { vx, vy, vw, vh, 0.0, 1.0 };
        [enc setViewport:vp];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:dc->vertex_count];
        triangles += dc->vertex_count / 3u;
    }
    [enc endEncoding];
    id<MTLBuffer> rb = nil;
    size_t need = (size_t)scene->width * (size_t)scene->height * 4u;
    if (readback_rgba && readback_cap >= need) {
        rb = [g_scene_device newBufferWithLength:need options:MTLResourceStorageModeShared];
        if (!rb) { scene_log(log, log_cap, "Metal scene FAIL: readback buffer"); return 0; }
        id<MTLBlitCommandEncoder> blit = [cmd blitCommandEncoder];
        [blit copyFromTexture:target
                  sourceSlice:0
                  sourceLevel:0
                 sourceOrigin:MTLOriginMake(0, 0, 0)
                   sourceSize:MTLSizeMake(scene->width, scene->height, 1)
                     toBuffer:rb
            destinationOffset:0
       destinationBytesPerRow:(NSUInteger)scene->width * 4u
     destinationBytesPerImage:need];
        [blit endEncoding];
    }
    [cmd commit];
    [cmd waitUntilCompleted];
    if (cmd.error) {
        scene_log(log, log_cap, "Metal scene FAIL: command buffer: %s",
                  [[cmd.error localizedDescription] UTF8String]);
        return 0;
    }
    if (rb) memcpy(readback_rgba, rb.contents, need);
    NSLock *latest_lock = scene_latest_lock();
    [latest_lock lock];
    g_scene_latest = target;
    g_scene_latest_width = scene->width;
    g_scene_latest_height = scene->height;
    [latest_lock unlock];
    scene_log(log, log_cap, "Metal scene %ux%u: draws=%u triangles=%u%s",
              scene->width, scene->height, scene->draw_count, triangles,
              rb ? " (readback ok)" : "");
    return 1;
}

/* Fullscreen present pass: samples the latest RGBA8 game scene into the
 * MTKView's BGRA8 drawable, aspect fit with dark bars. */
static id<MTLDevice> g_present_device = nil;
static id<MTLCommandQueue> g_present_queue = nil;
static id<MTLRenderPipelineState> g_present_pipeline = nil;
static id<MTLSamplerState> g_present_sampler = nil;
static MTLPixelFormat g_present_format = MTLPixelFormatInvalid;

static int present_init(id<MTLDevice> device, MTLPixelFormat format, char *log, size_t cap) {
    if (!device) {
        scene_log(log, cap, "Metal present FAIL: no device");
        return 0;
    }
    if (g_present_device == device && g_present_pipeline && g_present_sampler &&
        g_present_queue && g_present_format == format) {
        return 1;
    }
    g_present_device = device;
    g_present_queue = [device newCommandQueue];
    if (!g_present_queue) {
        scene_log(log, cap, "Metal present FAIL: no command queue");
        return 0;
    }
    NSString *src =
        @"#include <metal_stdlib>\n"
        "using namespace metal;\n"
        "struct POut { float4 pos [[position]]; float2 uv; };\n"
        "vertex POut tmnf_present_vertex(uint vid [[vertex_id]]) {\n"
        "  float2 p = float2(vid == 1u ? 3.0 : -1.0, vid == 2u ? -3.0 : 1.0);\n"
        "  POut o; o.pos = float4(p, 0.0, 1.0);\n"
        "  o.uv = float2(p.x * 0.5 + 0.5, 0.5 - p.y * 0.5);\n"
        "  return o;\n"
        "}\n"
        "fragment float4 tmnf_present_fragment(POut in [[stage_in]], texture2d<float> tex [[texture(0)]], sampler samp [[sampler(0)]]) {\n"
        "  return tex.sample(samp, in.uv);\n"
        "}\n";
    NSError *error = nil;
    id<MTLLibrary> lib = [device newLibraryWithSource:src options:nil error:&error];
    if (!lib) {
        scene_log(log, cap, "Metal present FAIL: shader compile: %s",
                  error ? [[error localizedDescription] UTF8String] : "unknown");
        return 0;
    }
    id<MTLFunction> vs = [lib newFunctionWithName:@"tmnf_present_vertex"];
    id<MTLFunction> ps = [lib newFunctionWithName:@"tmnf_present_fragment"];
    if (!vs || !ps) {
        scene_log(log, cap, "Metal present FAIL: shader functions missing");
        return 0;
    }
    MTLRenderPipelineDescriptor *pd = [[MTLRenderPipelineDescriptor alloc] init];
    pd.vertexFunction = vs;
    pd.fragmentFunction = ps;
    pd.colorAttachments[0].pixelFormat = format;
    g_present_pipeline = [device newRenderPipelineStateWithDescriptor:pd error:&error];
    if (!g_present_pipeline) {
        scene_log(log, cap, "Metal present FAIL: pipeline: %s",
                  error ? [[error localizedDescription] UTF8String] : "unknown");
        return 0;
    }
    MTLSamplerDescriptor *sd = [[MTLSamplerDescriptor alloc] init];
    sd.magFilter = MTLSamplerMinMagFilterLinear;
    sd.minFilter = MTLSamplerMinMagFilterLinear;
    sd.mipFilter = MTLSamplerMipFilterNotMipmapped;
    sd.sAddressMode = MTLSamplerAddressModeClampToEdge;
    sd.tAddressMode = MTLSamplerAddressModeClampToEdge;
    g_present_sampler = [device newSamplerStateWithDescriptor:sd];
    if (!g_present_sampler) {
        scene_log(log, cap, "Metal present FAIL: sampler");
        return 0;
    }
    g_present_format = format;
    return 1;
}

int tmnf_metal_present_latest_to_view(void *mtk_view, char *log, size_t log_cap) {
    if (log && log_cap > 0u) log[0] = '\0';
    if (!mtk_view) return 0;
    MTKView *view = (__bridge MTKView *)mtk_view;
    NSLock *lock = scene_latest_lock();
    [lock lock];
    id<MTLTexture> tex = g_scene_latest;
    uint32_t tex_w = g_scene_latest_width;
    uint32_t tex_h = g_scene_latest_height;
    [lock unlock];
    if (!tex) return 0;
    id<MTLDevice> device = view.device ?: MTLCreateSystemDefaultDevice();
    if (!present_init(device, view.colorPixelFormat, log, log_cap)) return -1;
    MTLRenderPassDescriptor *pass = view.currentRenderPassDescriptor;
    id<CAMetalDrawable> drawable = view.currentDrawable;
    if (!pass || !drawable) return 0;
    id<MTLCommandBuffer> cmd = [g_present_queue commandBuffer];
    if (!cmd) return 0;
    id<MTLRenderCommandEncoder> enc = [cmd renderCommandEncoderWithDescriptor:pass];
    if (!enc) return 0;
    CGSize ds = view.drawableSize;
    double dw = (double)ds.width, dh = (double)ds.height;
    if (dw > 0.0 && dh > 0.0 && tex_w > 0u && tex_h > 0u) {
        double tex_aspect = (double)tex_w / (double)tex_h;
        double view_aspect = dw / dh;
        double vp_w = dw, vp_h = dh, vp_x = 0.0, vp_y = 0.0;
        if (view_aspect > tex_aspect) {
            vp_w = dh * tex_aspect;
            vp_x = (dw - vp_w) * 0.5;
        } else {
            vp_h = dw / tex_aspect;
            vp_y = (dh - vp_h) * 0.5;
        }
        MTLViewport vp = { vp_x, vp_y, vp_w, vp_h, 0.0, 1.0 };
        [enc setViewport:vp];
    }
    [enc setRenderPipelineState:g_present_pipeline];
    [enc setFragmentTexture:tex atIndex:0];
    [enc setFragmentSamplerState:g_present_sampler atIndex:0];
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [enc endEncoding];
    [cmd presentDrawable:drawable];
    [cmd commit];
    return 1;
}
