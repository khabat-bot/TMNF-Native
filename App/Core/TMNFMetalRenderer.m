#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <QuartzCore/CAMetalLayer.h>

#include "TMNFMetalRenderer.h"
#include "TMNFShader.h"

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
