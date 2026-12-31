#import <Foundation/Foundation.h>
#import <CoreFoundation/CoreFoundation.h>
#import <CoreGraphics/CoreGraphics.h>
#import <Metal/Metal.h>
#import <MetalKit/MetalKit.h>
#import <QuartzCore/CAMetalLayer.h>

#include "TMNFMetalRenderer.h"
#include "TMNFShader.h"
#include "TMNFD3D9.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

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
/* Same pixel shader with texldp (projective shadow-map lookup). */
static const uint32_t kPsProjTokens[] = {
    0xFFFF0200u,
    0x0200001Fu, 0x00000005u, 0x30000000u,
    0x03010042u, 0x00000000u, 0x30E40000u, 0x20E40800u,
    0x02000001u, 0x00000800u, 0x00E40000u,
    0x0000FFFFu
};

typedef struct {
    float pos[4];
    float uv[4];
} TestVertex;

/* 0.16.60: validates the shadow-map and dynamic-reflection Metal paths on the
 * simulator and device: rendering depth into a sampleable depth texture,
 * sampling it with hardware sample_compare (less-equal, like D3D9 tex2Dproj),
 * and attaching a cube-map face as a render target. */
static int scene_metal_shadow_test(id<MTLDevice> device) {
    if (!device) return 0;
    static const char *src =
        "#include <metal_stdlib>\n"
        "using namespace metal;\n"
        "struct SVOut { float4 pos [[position]]; };\n"
        "vertex SVOut tmnf_shadow_vs(uint vid [[vertex_id]]) {\n"
        "    float2 p = float2(vid == 1u ? 3.0 : -1.0, vid == 2u ? 3.0 : -1.0);\n"
        "    SVOut o; o.pos = float4(p, 0.5, 1.0); return o;\n"
        "}\n"
        "fragment float4 tmnf_shadow_ps() { return float4(0.0, 0.0, 1.0, 1.0); }\n"
        "struct ScanOut { float4 pos [[position]]; };\n"
        "vertex ScanOut tmnf_scan_vs(uint vid [[vertex_id]]) {\n"
        "    float2 p = float2(vid == 1u ? 3.0 : -1.0, vid == 2u ? 3.0 : -1.0);\n"
        "    ScanOut o; o.pos = float4(p, 0.0, 1.0); return o;\n"
        "}\n"
        "fragment float4 tmnf_scan_ps(depth2d<float> d [[texture(0)]], sampler s [[sampler(0)]], "
        "constant float &refz [[buffer(0)]]) {\n"
        "    return float4(d.sample_compare(s, float2(0.5, 0.5), clamp(refz, 0.0, 1.0)));\n"
        "}\n";
    NSError *error = nil;
    id<MTLLibrary> lib = [device newLibraryWithSource:[NSString stringWithUTF8String:src]
                                              options:nil
                                                error:&error];
    if (!lib) {
        metal_log("Metal shadow test FAIL: shader compile: %s\n",
                  error ? [[error localizedDescription] UTF8String] : "unknown");
        return 0;
    }
    id<MTLFunction> svs = [lib newFunctionWithName:@"tmnf_shadow_vs"];
    id<MTLFunction> sps = [lib newFunctionWithName:@"tmnf_shadow_ps"];
    id<MTLFunction> cvs = [lib newFunctionWithName:@"tmnf_scan_vs"];
    id<MTLFunction> cps = [lib newFunctionWithName:@"tmnf_scan_ps"];
    if (!svs || !sps || !cvs || !cps) {
        metal_log("Metal shadow test FAIL: shader function missing\n");
        return 0;
    }
    id<MTLCommandQueue> queue = [device newCommandQueue];
    if (!queue) {
        metal_log("Metal shadow test FAIL: command queue\n");
        return 0;
    }
    MTLTextureDescriptor *dmDesc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float_Stencil8
                                                                                       width:16
                                                                                      height:16
                                                                                   mipmapped:NO];
    dmDesc.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    dmDesc.storageMode = MTLStorageModePrivate;
    id<MTLTexture> dmTex = [device newTextureWithDescriptor:dmDesc];
    MTLTextureDescriptor *colDesc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                      width:16
                                                                                     height:16
                                                                                  mipmapped:NO];
    colDesc.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    colDesc.storageMode = MTLStorageModePrivate;
    id<MTLTexture> shadowColor = [device newTextureWithDescriptor:colDesc];
    id<MTLTexture> outTrue = [device newTextureWithDescriptor:colDesc];
    id<MTLTexture> outFalse = [device newTextureWithDescriptor:colDesc];
    if (!dmTex || !shadowColor || !outTrue || !outFalse) {
        metal_log("Metal shadow test FAIL: render target/depth textures\n");
        return 0;
    }
    MTLRenderPipelineDescriptor *spd = [[MTLRenderPipelineDescriptor alloc] init];
    spd.vertexFunction = svs;
    spd.fragmentFunction = sps;
    spd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
    spd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
    spd.stencilAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
    error = nil;
    id<MTLRenderPipelineState> shadowPipe = [device newRenderPipelineStateWithDescriptor:spd error:&error];
    if (!shadowPipe) {
        metal_log("Metal shadow test FAIL: depth pipeline: %s\n",
                  error ? [[error localizedDescription] UTF8String] : "unknown");
        return 0;
    }
    MTLRenderPipelineDescriptor *cpd = [[MTLRenderPipelineDescriptor alloc] init];
    cpd.vertexFunction = cvs;
    cpd.fragmentFunction = cps;
    cpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
    error = nil;
    id<MTLRenderPipelineState> scanPipe = [device newRenderPipelineStateWithDescriptor:cpd error:&error];
    if (!scanPipe) {
        metal_log("Metal shadow test FAIL: compare pipeline: %s\n",
                  error ? [[error localizedDescription] UTF8String] : "unknown");
        return 0;
    }
    MTLDepthStencilDescriptor *dsd = [[MTLDepthStencilDescriptor alloc] init];
    dsd.depthCompareFunction = MTLCompareFunctionLessEqual;
    dsd.depthWriteEnabled = YES;
    id<MTLDepthStencilState> dss = [device newDepthStencilStateWithDescriptor:dsd];
    MTLSamplerDescriptor *sd = [[MTLSamplerDescriptor alloc] init];
    sd.minFilter = MTLSamplerMinMagFilterNearest;
    sd.magFilter = MTLSamplerMinMagFilterNearest;
    sd.sAddressMode = MTLSamplerAddressModeClampToEdge;
    sd.tAddressMode = MTLSamplerAddressModeClampToEdge;
    sd.compareFunction = MTLCompareFunctionLessEqual;
    id<MTLSamplerState> shadowSamp = [device newSamplerStateWithDescriptor:sd];
    id<MTLBuffer> rb = [device newBufferWithLength:16 * 16 * 4 * 2 options:MTLResourceStorageModeShared];
    if (!dss || !shadowSamp || !rb) {
        metal_log("Metal shadow test FAIL: depth state/sampler/readback\n");
        return 0;
    }
    id<MTLCommandBuffer> cmd = [queue commandBuffer];
    MTLRenderPassDescriptor *rp1 = [MTLRenderPassDescriptor renderPassDescriptor];
    rp1.colorAttachments[0].texture = shadowColor;
    rp1.colorAttachments[0].loadAction = MTLLoadActionClear;
    rp1.colorAttachments[0].storeAction = MTLStoreActionDontCare;
    rp1.colorAttachments[0].clearColor = MTLClearColorMake(0.0, 0.0, 0.0, 1.0);
    rp1.depthAttachment.texture = dmTex;
    rp1.depthAttachment.loadAction = MTLLoadActionClear;
    rp1.depthAttachment.storeAction = MTLStoreActionStore;
    rp1.depthAttachment.clearDepth = 1.0;
    rp1.stencilAttachment.texture = dmTex;
    rp1.stencilAttachment.loadAction = MTLLoadActionClear;
    rp1.stencilAttachment.storeAction = MTLStoreActionStore;
    rp1.stencilAttachment.clearStencil = 0;
    id<MTLRenderCommandEncoder> e1 = [cmd renderCommandEncoderWithDescriptor:rp1];
    if (!e1) {
        metal_log("Metal shadow test FAIL: depth encoder\n");
        return 0;
    }
    [e1 setRenderPipelineState:shadowPipe];
    [e1 setDepthStencilState:dss];
    [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [e1 endEncoding];
    float refs[2] = { 0.4f, 0.6f };
    for (int i = 0; i < 2; i++) {
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = (i == 0) ? outTrue : outFalse;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.0, 0.0, 0.0, 1.0);
        id<MTLRenderCommandEncoder> e = [cmd renderCommandEncoderWithDescriptor:rp];
        if (!e) {
            metal_log("Metal shadow test FAIL: compare encoder\n");
            return 0;
        }
        [e setRenderPipelineState:scanPipe];
        [e setFragmentTexture:dmTex atIndex:0];
        [e setFragmentSamplerState:shadowSamp atIndex:0];
        [e setFragmentBytes:&refs[i] length:sizeof(float) atIndex:0];
        [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [e endEncoding];
    }
    id<MTLBlitCommandEncoder> blit = [cmd blitCommandEncoder];
    [blit copyFromTexture:outTrue
              sourceSlice:0
              sourceLevel:0
             sourceOrigin:MTLOriginMake(0, 0, 0)
               sourceSize:MTLSizeMake(16, 16, 1)
                 toBuffer:rb
        destinationOffset:0
   destinationBytesPerRow:16 * 4
 destinationBytesPerImage:16 * 16 * 4];
    [blit copyFromTexture:outFalse
              sourceSlice:0
              sourceLevel:0
             sourceOrigin:MTLOriginMake(0, 0, 0)
               sourceSize:MTLSizeMake(16, 16, 1)
                 toBuffer:rb
        destinationOffset:16 * 16 * 4
   destinationBytesPerRow:16 * 4
 destinationBytesPerImage:16 * 16 * 4];
    [blit endEncoding];
    [cmd commit];
    [cmd waitUntilCompleted];
    if (cmd.error) {
        metal_log("Metal shadow test FAIL: command buffer: %s\n",
                  [[cmd.error localizedDescription] UTF8String]);
        return 0;
    }
    const uint8_t *p = (const uint8_t *)rb.contents;
    uint8_t trueVal = p[(8 * 16 + 8) * 4];
    uint8_t falseVal = p[16 * 16 * 4 + (8 * 16 + 8) * 4];
    int depth_ok = (trueVal >= 250u && falseVal <= 5u) ? 1 : 0;

    MTLTextureDescriptor *cubeDesc = [[MTLTextureDescriptor alloc] init];
    cubeDesc.textureType = MTLTextureTypeCube;
    cubeDesc.pixelFormat = MTLPixelFormatRGBA8Unorm;
    cubeDesc.width = 4;
    cubeDesc.height = 4;
    cubeDesc.mipmapLevelCount = 1;
    cubeDesc.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    cubeDesc.storageMode = MTLStorageModePrivate;
    id<MTLTexture> cubeTex = [device newTextureWithDescriptor:cubeDesc];
    id<MTLBuffer> cubeRb = [device newBufferWithLength:4 * 4 * 4 * 2 options:MTLResourceStorageModeShared];
    if (!cubeTex || !cubeRb) {
        metal_log("Metal shadow test FAIL: cube render target textures\n");
        return 0;
    }
    id<MTLCommandBuffer> ccmd = [queue commandBuffer];
    for (int i = 0; i < 2; i++) {
        MTLRenderPassDescriptor *crp = [MTLRenderPassDescriptor renderPassDescriptor];
        crp.colorAttachments[0].texture = cubeTex;
        crp.colorAttachments[0].slice = (i == 0) ? 2u : 5u;
        crp.colorAttachments[0].loadAction = MTLLoadActionClear;
        crp.colorAttachments[0].storeAction = MTLStoreActionStore;
        crp.colorAttachments[0].clearColor = (i == 0) ? MTLClearColorMake(0.0, 1.0, 0.0, 1.0)
                                                       : MTLClearColorMake(1.0, 0.0, 1.0, 1.0);
        id<MTLRenderCommandEncoder> ce = [ccmd renderCommandEncoderWithDescriptor:crp];
        if (!ce) {
            metal_log("Metal shadow test FAIL: cube encoder\n");
            return 0;
        }
        [ce endEncoding];
    }
    id<MTLBlitCommandEncoder> cblit = [ccmd blitCommandEncoder];
    [cblit copyFromTexture:cubeTex
              sourceSlice:2
              sourceLevel:0
             sourceOrigin:MTLOriginMake(0, 0, 0)
               sourceSize:MTLSizeMake(4, 4, 1)
                 toBuffer:cubeRb
        destinationOffset:0
   destinationBytesPerRow:4 * 4
 destinationBytesPerImage:4 * 4 * 4];
    [cblit copyFromTexture:cubeTex
              sourceSlice:5
              sourceLevel:0
             sourceOrigin:MTLOriginMake(0, 0, 0)
               sourceSize:MTLSizeMake(4, 4, 1)
                 toBuffer:cubeRb
        destinationOffset:4 * 4 * 4
   destinationBytesPerRow:4 * 4
 destinationBytesPerImage:4 * 4 * 4];
    [cblit endEncoding];
    [ccmd commit];
    [ccmd waitUntilCompleted];
    if (ccmd.error) {
        metal_log("Metal shadow test FAIL: cube command buffer: %s\n",
                  [[ccmd.error localizedDescription] UTF8String]);
        return 0;
    }
    const uint8_t *cp = (const uint8_t *)cubeRb.contents;
    const uint8_t *f2 = cp + (2 * 4 + 2) * 4;
    const uint8_t *f5 = cp + 4 * 4 * 4 + (2 * 4 + 2) * 4;
    int cube_ok = (f2[0] <= 5u && f2[1] >= 250u && f2[2] <= 5u &&
                   f5[0] >= 250u && f5[1] <= 5u && f5[2] >= 250u) ? 1 : 0;
    metal_log("Metal shadow/reflection test %s: depth_compare=(%u,%u) cube_face2=(%u,%u,%u,%u) "
              "cube_face5=(%u,%u,%u,%u)\n",
              (depth_ok && cube_ok) ? "PASS" : "FAIL", trueVal, falseVal,
              f2[0], f2[1], f2[2], f2[3], f5[0], f5[1], f5[2], f5[3]);
    return (depth_ok && cube_ok) ? 1 : 0;
}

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
    pdesc.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
    id<MTLRenderPipelineState> pipeline = [device newRenderPipelineStateWithDescriptor:pdesc error:&error];
    if (!pipeline) {
        metal_log("Metal pipeline FAIL: %s\n", error ? [[error localizedDescription] UTF8String] : "unknown");
        return &g_result;
    }
    g_result.pipeline_ok = 1;

    /* 0.16.60: the shadow-map depth-sampler variant of the pixel shader must
     * compile to a valid Metal pipeline too. */
    char depth_msl[16384];
    char depth_log[512];
    if (!tmnf_translate_dx9_shader_depth(kPsProjTokens,
                                         (uint32_t)(sizeof(kPsProjTokens) / sizeof(kPsProjTokens[0])),
                                         1, 1u, depth_msl, sizeof(depth_msl),
                                         depth_log, sizeof(depth_log))) {
        metal_log("Metal depth shader FAIL: %s\n", depth_log);
        return &g_result;
    }
    NSError *depthError = nil;
    NSString *depthSource = [NSString stringWithUTF8String:depth_msl];
    id<MTLLibrary> depthLib = depthSource
        ? [device newLibraryWithSource:depthSource options:nil error:&depthError]
        : nil;
    id<MTLFunction> depthFn = depthLib ? [depthLib newFunctionWithName:@"tmnf_fragment"] : nil;
    if (!depthFn) {
        metal_log("Metal depth shader FAIL: %s\n",
                  depthError ? [[depthError localizedDescription] UTF8String] : "missing function");
        return &g_result;
    }
    MTLRenderPipelineDescriptor *depthPd = [[MTLRenderPipelineDescriptor alloc] init];
    depthPd.vertexFunction = vsFn;
    depthPd.fragmentFunction = depthFn;
    depthPd.vertexDescriptor = vd;
    depthPd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
    depthPd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
    depthError = nil;
    id<MTLRenderPipelineState> depthPipe = [device newRenderPipelineStateWithDescriptor:depthPd
                                                                                  error:&depthError];
    if (!depthPipe) {
        metal_log("Metal depth shader pipeline FAIL: %s\n",
                  depthError ? [[depthError localizedDescription] UTF8String] : "unknown");
        return &g_result;
    }
    metal_log("Metal depth shader variant PASS: depth2d sample_compare pipeline compiled\n");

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
    MTLTextureDescriptor *depthDesc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float_Stencil8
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
    rp.stencilAttachment.texture = depthTex;
    rp.stencilAttachment.loadAction = MTLLoadActionClear;
    rp.stencilAttachment.storeAction = MTLStoreActionDontCare;
    rp.stencilAttachment.clearStencil = 0;

    id<MTLRenderCommandEncoder> enc = [cmd renderCommandEncoderWithDescriptor:rp];
    if (!enc) {
        metal_log("Metal FAIL: render encoder\n");
        return &g_result;
    }
    float test_pc[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
    float test_fog[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
    float test_alpha[4] = { 0.0f, 0.0f, 8.0f, 0.0f };
    [enc setRenderPipelineState:pipeline];
    [enc setVertexBuffer:vb offset:0 atIndex:0];
    [enc setFragmentTexture:srcTex atIndex:0];
    [enc setFragmentSamplerState:sampler atIndex:0];
    [enc setFragmentBytes:test_pc length:sizeof(test_pc) atIndex:2];
    [enc setFragmentBytes:test_fog length:sizeof(test_fog) atIndex:3];
    [enc setFragmentBytes:test_alpha length:sizeof(test_alpha) atIndex:4];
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
    if (!scene_metal_shadow_test(device)) g_result.passed = 0;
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
static id<MTLFunction> g_shader_fixed_ps = nil;
static id<MTLTexture> g_scene_white = nil;
static id<MTLTexture> g_scene_white_cube = nil;
static int g_scene_ready = 0;

/* 0.16.44: per-frame Metal overhead was dominated by Objective-C allocations
 * and dropped caches: every draw made a new vertex buffer (hundreds per
 * frame, tens of MB), every texture bind made a new sampler state, and the
 * texture cache cleared once it held 128 textures (re-uploading the race
 * scenery's textures). These fixed C caches are lock-free lookups on the
 * render thread and keep the retained Metal objects until replaced. */
#define SCENE_TEXTURE_CACHE_SETS 512u
#define SCENE_TEXTURE_CACHE_WAYS 4u
typedef struct {
    const uint8_t *rgba;
    uint32_t width, height, revision, levels, is_cube;
    uint32_t last_use;
    void *texture;
} SceneTextureCacheEntry;
static SceneTextureCacheEntry g_scene_texture_cache[SCENE_TEXTURE_CACHE_SETS][SCENE_TEXTURE_CACHE_WAYS];
static uint32_t g_scene_texture_cache_clock = 0u;

/* 0.16.60: set-associative LRU pipeline cache (256 sets x 4 ways = 1024
 * entries). The old 256-entry linear cache replaced entries round-robin, so a
 * race frame with more shader/state combinations recompiled Metal pipelines
 * every frame (tens of milliseconds in the frame-rate log). */
#define SCENE_SHADER_PIPE_SETS 256u
#define SCENE_SHADER_PIPE_WAYS 4u
typedef struct {
    uint8_t valid;
    uint32_t state_key;
    uint32_t input_count;
    uint32_t input_regs[16];
    uint32_t fixed_vertex;
    uint64_t vs_hash;
    uint64_t fs_hash;
    uint32_t last_use;
    void *pipeline;
    int fixed_fragment;
} SceneShaderPipeCacheEntry;
static SceneShaderPipeCacheEntry g_shader_pipe_cache[SCENE_SHADER_PIPE_SETS][SCENE_SHADER_PIPE_WAYS];
static uint32_t g_shader_pipe_cache_clock = 0u;

/* 0.16.77: compiled MSL libraries/functions, keyed by the source hash, so a
 * shader used with several blend/depth pipeline states is compiled once
 * instead of once per state combination. */
#define SCENE_SHADER_LIB_SLOTS 64u
typedef struct {
    uint8_t valid;
    uint64_t key;
    void *library;
    void *function;
} SceneShaderLibEntry;
static SceneShaderLibEntry g_shader_lib_cache[SCENE_SHADER_LIB_SLOTS];

#define SCENE_TARGET_SLOTS 4u
static id<MTLBuffer> g_scene_frame_vb[SCENE_TARGET_SLOTS];
static size_t g_scene_frame_vb_cap[SCENE_TARGET_SLOTS];
static id<MTLCommandBuffer> g_scene_frame_cmd[SCENE_TARGET_SLOTS];
static uint32_t g_scene_frame_next = 0u;
static uint64_t g_scene_render_us_total = 0u;
/* 0.16.60: breakdown of slow scene renders (GPU slot wait, Metal pipeline
 * compilation and texture uploads) for the frame-rate log. */
static uint64_t g_scene_wait_us_total = 0u;
static uint64_t g_scene_pipe_us_total = 0u;
static uint64_t g_scene_upload_us_total = 0u;
static uint32_t g_scene_new_pipe_count = 0u;
/* 0.16.47: updated on the main thread by tmnf_metal_present_latest_to_view. */
static uint64_t g_metal_view_present_us_total = 0u;

static uint64_t scene_now_us(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0u;
    return (uint64_t)ts.tv_sec * 1000000ULL + (uint64_t)ts.tv_nsec / 1000ULL;
}

/* 0.16.45: cumulative microseconds spent in tmnf_metal_render_scene (scene
 * packing, draw encoding and the GPU wait), for the frame-rate log. */
uint64_t tmnf_metal_render_us_total(void) {
    return g_scene_render_us_total;
}

void tmnf_metal_scene_breakdown(uint64_t *wait_us, uint64_t *new_pipe_us,
                                uint64_t *upload_us, uint32_t *new_pipes) {
    if (wait_us) *wait_us = g_scene_wait_us_total;
    if (new_pipe_us) *new_pipe_us = g_scene_pipe_us_total;
    if (upload_us) *upload_us = g_scene_upload_us_total;
    if (new_pipes) *new_pipes = g_scene_new_pipe_count;
}

/* 0.16.47: cumulative microseconds spent presenting the latest scene into the
 * MTKView drawable (main thread; includes any drawable wait). */
uint64_t tmnf_metal_view_present_us_total(void) {
    return __atomic_load_n(&g_metal_view_present_us_total, __ATOMIC_RELAXED);
}

/* 0.16.45: fixed-function pipelines, depth states, samplers and the render
 * target are cached in plain C arrays too, so a 400-draw race frame does no
 * NSNumber boxing or dictionary lookups per draw and allocates no render
 * target and depth textures per frame. The four target slots keep the frame
 * on screen safe from being overwritten while the main thread presents it. */
#define SCENE_FIXED_PIPE_SLOTS 512u
typedef struct {
    uint32_t key;
    uint8_t valid;
    void *pipeline;
} SceneFixedPipeEntry;
static SceneFixedPipeEntry g_scene_fixed_pipes[SCENE_FIXED_PIPE_SLOTS];

/* 0.16.57: D3D9 depth/stencil state cache. The key includes the stencil test
 * fields as well as depth test/write/func, so the encoder can switch between
 * stencilled and plain draws without recreating the state. */
#define SCENE_DEPTH_STATE_SLOTS 256u
typedef struct {
    uint8_t valid;
    uint32_t depth_test, depth_write, depth_func;
    uint32_t stencil_enable, stencil_func, stencil_mask, stencil_write_mask;
    uint32_t stencil_fail, stencil_zfail, stencil_pass;
    void *state;
} SceneDepthStateEntry;
static SceneDepthStateEntry g_depth_state_cache[SCENE_DEPTH_STATE_SLOTS];

#define SCENE_SAMPLER_SLOTS 128u
typedef struct {
    uint64_t key;
    uint8_t valid;
    void *sampler;
} SceneSamplerEntry;
static SceneSamplerEntry g_sampler_cache[SCENE_SAMPLER_SLOTS];

/* 0.16.57: occlusion query visibility results. Every draw that belongs to a
 * query gets its own 8-byte visibility slot (the draw index in the scene), and
 * the counts are summed per query when the command buffer completes. */
/* 0.16.62: raise the per-frame query limits: a track can have more than 256
 * lens-flare probes in a frame, and queries past the limit never received a
 * result (GetData then waited forever). */
#define SCENE_VIS_MAX_DRAWS 4096u
#define SCENE_OCC_MAX 4096u
#define SCENE_OCC_RESULT_QUEUE 8192u
typedef struct {
    uint32_t w, h;
    void *color;
    void *depth;
    void *visibility;          /* MTLBuffer, shared storage, 8 bytes per draw */
    uint32_t vis_cap;
    uint32_t vis_pending;
    uint32_t vis_draws;
    uint32_t occ_count;
    uint32_t occ_objs[SCENE_OCC_MAX];
    uint32_t occ_serials[SCENE_OCC_MAX];
    uint16_t vis_draw_query[SCENE_VIS_MAX_DRAWS]; /* 1-based query slot, 0 none */
} SceneTargetSlot;
static SceneTargetSlot g_scene_targets[SCENE_TARGET_SLOTS];

typedef struct {
    uint32_t query, serial, count;
} SceneOccResult;
static SceneOccResult g_occ_results[SCENE_OCC_RESULT_QUEUE];
static uint32_t g_occ_result_head = 0u;
static uint32_t g_occ_result_tail = 0u;

static void scene_release_cached_object(void *ptr) {
    if (ptr) CFRelease((CFTypeRef)ptr);
}

static uint64_t scene_shader_lib_key(uint64_t hash, int is_vertex) {
    return hash ^ (is_vertex ? 0x5653000000000000ULL : 0x4653000000000000ULL);
}
static uint32_t scene_shader_lib_slot(uint64_t key) {
    return (uint32_t)((key * 11400714819323198485ULL) >> 58) & (SCENE_SHADER_LIB_SLOTS - 1u);
}
static int scene_shader_lib_get(uint64_t key, id<MTLLibrary> *out_lib, id<MTLFunction> *out_fn) {
    SceneShaderLibEntry *e = &g_shader_lib_cache[scene_shader_lib_slot(key)];
    if (!e->valid || e->key != key || !e->library || !e->function) return 0;
    if (out_lib) *out_lib = (__bridge id<MTLLibrary>)e->library;
    if (out_fn) *out_fn = (__bridge id<MTLFunction>)e->function;
    return 1;
}
static void scene_shader_lib_put(uint64_t key, id<MTLLibrary> lib, id<MTLFunction> fn) {
    if (!lib || !fn) return;
    SceneShaderLibEntry *e = &g_shader_lib_cache[scene_shader_lib_slot(key)];
    if (e->valid) {
        scene_release_cached_object(e->library);
        scene_release_cached_object(e->function);
    }
    e->valid = 1u;
    e->key = key;
    e->library = (__bridge_retained void *)lib;
    e->function = (__bridge_retained void *)fn;
}
static void scene_shader_lib_cache_clear(void) {
    for (uint32_t i = 0u; i < SCENE_SHADER_LIB_SLOTS; i++) {
        if (g_shader_lib_cache[i].valid) {
            scene_release_cached_object(g_shader_lib_cache[i].library);
            scene_release_cached_object(g_shader_lib_cache[i].function);
        }
    }
    memset(g_shader_lib_cache, 0, sizeof(g_shader_lib_cache));
}

/* 0.16.59: persistent off-screen render targets keyed by the D3D9 object id.
 * 0.16.60: entries also cover cube-map render targets (dynamic reflections)
 * and depth-stencil textures (shadow maps). A color entry owns its default
 * depth buffer; a depth entry owns a sampleable depth texture shared by the
 * render pass and the shadow-map pixel shader. */
#define SCENE_RT_CACHE_SLOTS 96u
#define SCENE_RT_COLOR2D 0u
#define SCENE_RT_CUBE    1u
#define SCENE_RT_DEPTH   2u
typedef struct {
    uint32_t obj;
    uint32_t kind;
    uint32_t w, h;
    uint32_t last_use;
    void *color;
    void *depth;
} SceneRTCacheEntry;
static SceneRTCacheEntry g_scene_rt_cache[SCENE_RT_CACHE_SLOTS];
static uint32_t g_scene_rt_clock = 0u;

static int scene_rt_get(uint32_t obj, uint32_t w, uint32_t h, uint32_t kind,
                        id<MTLTexture> *out_color, id<MTLTexture> *out_depth, int create) {
    if (obj == 0u || w == 0u || h == 0u) return 0;
    SceneRTCacheEntry *free_entry = NULL, *oldest = NULL, *found = NULL;
    for (uint32_t i = 0u; i < SCENE_RT_CACHE_SLOTS; i++) {
        SceneRTCacheEntry *e = &g_scene_rt_cache[i];
        if (e->obj == obj && (e->color || e->depth)) { found = e; break; }
        if (!e->color && !e->depth && !free_entry) free_entry = e;
        if ((e->color || e->depth) && (!oldest || e->last_use < oldest->last_use)) oldest = e;
    }
    if (found) {
        if (found->kind == kind && found->w == w && found->h == h) {
            found->last_use = ++g_scene_rt_clock;
            if (out_color) *out_color = found->color ? (__bridge id<MTLTexture>)found->color : nil;
            if (out_depth) *out_depth = found->depth ? (__bridge id<MTLTexture>)found->depth : nil;
            return 1;
        }
        if (!create) return 0;
        if (found->color) { scene_release_cached_object(found->color); found->color = NULL; }
        if (found->depth) { scene_release_cached_object(found->depth); found->depth = NULL; }
        found->obj = 0u; found->w = found->h = 0u;
    }
    if (!create) return 0;
    SceneRTCacheEntry *e = found ? found : (free_entry ? free_entry : oldest);
    if (!e) return 0;
    if (e->color) { scene_release_cached_object(e->color); e->color = NULL; }
    if (e->depth) { scene_release_cached_object(e->depth); e->depth = NULL; }
    e->obj = 0u; e->kind = 0u; e->w = e->h = 0u;
    id<MTLTexture> color = nil;
    if (kind == SCENE_RT_CUBE) {
        uint32_t edge = w < h ? w : h;
        MTLTextureDescriptor *cd = [[MTLTextureDescriptor alloc] init];
        cd.textureType = MTLTextureTypeCube;
        cd.pixelFormat = MTLPixelFormatRGBA8Unorm;
        cd.width = edge;
        cd.height = edge;
        cd.mipmapLevelCount = 1;
        cd.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        cd.storageMode = MTLStorageModePrivate;
        color = [g_scene_device newTextureWithDescriptor:cd];
        if (!color) return 0;
        w = h = edge;
    } else if (kind == SCENE_RT_COLOR2D) {
        MTLTextureDescriptor *desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                        width:w
                                                                                       height:h
                                                                                    mipmapped:NO];
        desc.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        desc.storageMode = MTLStorageModePrivate;
        color = [g_scene_device newTextureWithDescriptor:desc];
        if (!color) return 0;
    }
    id<MTLTexture> depth = nil;
    if (kind != SCENE_RT_DEPTH) {
        MTLTextureDescriptor *depthDesc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float_Stencil8
                                                                                             width:w
                                                                                            height:h
                                                                                         mipmapped:NO];
        depthDesc.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        depthDesc.storageMode = MTLStorageModePrivate;
        depth = [g_scene_device newTextureWithDescriptor:depthDesc];
        if (!depth) { color = nil; return 0; }
    } else {
        MTLTextureDescriptor *depthDesc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float_Stencil8
                                                                                             width:w
                                                                                            height:h
                                                                                         mipmapped:NO];
        depthDesc.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        depthDesc.storageMode = MTLStorageModePrivate;
        depth = [g_scene_device newTextureWithDescriptor:depthDesc];
        if (!depth) return 0;
    }
    e->obj = obj;
    e->kind = kind;
    e->w = w;
    e->h = h;
    if (color) e->color = (__bridge_retained void *)color;
    e->depth = (__bridge_retained void *)depth;
    e->last_use = ++g_scene_rt_clock;
    if (out_color) *out_color = color;
    if (out_depth) *out_depth = depth;
    return 1;
}

/* 0.16.57: occlusion query result queue helpers. */
static void scene_push_occ_result(uint32_t query, uint32_t serial, uint32_t count) {
    uint32_t used = g_occ_result_head - g_occ_result_tail;
    if (used >= SCENE_OCC_RESULT_QUEUE) g_occ_result_tail = g_occ_result_head - (SCENE_OCC_RESULT_QUEUE - 1u);
    SceneOccResult *r = &g_occ_results[g_occ_result_head % SCENE_OCC_RESULT_QUEUE];
    r->query = query;
    r->serial = serial;
    r->count = count;
    g_occ_result_head++;
}

/* Takes the visibility results of one frame slot once its command buffer has
 * finished. Returns 1 and fills out when results were pending and ready. */
static int scene_take_slot_occlusion(uint32_t slot, SceneOccResult *out, uint32_t max,
                                     uint32_t *out_count) {
    if (slot >= SCENE_TARGET_SLOTS || !out_count) return 0;
    *out_count = 0u;
    SceneTargetSlot *ts = &g_scene_targets[slot];
    if (!ts->vis_pending) return 0;
    id<MTLCommandBuffer> cmd = g_scene_frame_cmd[slot];
    if (cmd && cmd.status != MTLCommandBufferStatusCompleted && cmd.status != MTLCommandBufferStatusError)
        return 0;
    if (cmd && cmd.status == MTLCommandBufferStatusError) {
        ts->vis_pending = 0u;
        ts->vis_draws = 0u;
        ts->occ_count = 0u;
        return 0;
    }
    uint32_t qcount = ts->occ_count > SCENE_OCC_MAX ? SCENE_OCC_MAX : ts->occ_count;
    static uint64_t totals[SCENE_OCC_MAX];
    for (uint32_t q = 0u; q < qcount; q++) totals[q] = 0u;
    id<MTLBuffer> vis = (__bridge id<MTLBuffer>)ts->visibility;
    if (vis && ts->vis_draws > 0u && qcount > 0u) {
        const uint64_t *vals = (const uint64_t *)vis.contents;
        uint32_t draws = ts->vis_draws > SCENE_VIS_MAX_DRAWS ? SCENE_VIS_MAX_DRAWS : ts->vis_draws;
        for (uint32_t i = 0u; i < draws; i++) {
            uint32_t q = ts->vis_draw_query[i];
            if (q >= 1u && q <= qcount) totals[q - 1u] += vals[i];
        }
    }
    uint32_t n = 0u;
    for (uint32_t q = 0u; q < qcount; q++) {
        if (!out || n >= max) {
            scene_push_occ_result(ts->occ_objs[q], ts->occ_serials[q],
                                  totals[q] > 0xFFFFFFFFULL ? 0xFFFFFFFFu : (uint32_t)totals[q]);
            continue;
        }
        out[n].query = ts->occ_objs[q];
        out[n].serial = ts->occ_serials[q];
        out[n].count = totals[q] > 0xFFFFFFFFULL ? 0xFFFFFFFFu : (uint32_t)totals[q];
        n++;
    }
    ts->vis_pending = 0u;
    ts->vis_draws = 0u;
    ts->occ_count = 0u;
    *out_count = n;
    return 1;
}

int tmnf_metal_collect_occlusion_results(uint32_t *queries, uint32_t *serials,
                                         uint32_t *counts, uint32_t max_results,
                                         uint32_t *out_count) {
    if (out_count) *out_count = 0u;
    if (!queries || !serials || !counts || max_results == 0u) return 0;
    uint32_t n = 0u;
    for (;;) {
        while (g_occ_result_tail != g_occ_result_head && n < max_results) {
            SceneOccResult *r = &g_occ_results[g_occ_result_tail % SCENE_OCC_RESULT_QUEUE];
            queries[n] = r->query;
            serials[n] = r->serial;
            counts[n] = r->count;
            n++;
            g_occ_result_tail++;
        }
        if (n >= max_results) break;
        int drained = 0;
        for (uint32_t slot = 0u; slot < SCENE_TARGET_SLOTS; slot++) {
            uint32_t got = 0u;
            if (scene_take_slot_occlusion(slot, NULL, 0u, &got)) { drained = 1; break; }
        }
        if (!drained) break;
    }
    if (out_count) *out_count = n;
    return n > 0u ? 1 : 0;
}

/* 0.16.62: reports whether an occlusion query issued at or after `serial` is
 * still held by a frame command buffer that has not finished. With wait
 * nonzero, waits for that command buffer and drains its results into the
 * result queue first. Returns 1 only when the result is still in flight. */
int tmnf_metal_occlusion_query_pending(uint32_t query_obj, uint32_t serial, int wait) {
    int pending = 0;
    for (uint32_t slot = 0u; slot < SCENE_TARGET_SLOTS; slot++) {
        SceneTargetSlot *ts = &g_scene_targets[slot];
        if (!ts->vis_pending) continue;
        uint32_t qcount = ts->occ_count > SCENE_OCC_MAX ? SCENE_OCC_MAX : ts->occ_count;
        int matches = 0;
        for (uint32_t q = 0u; q < qcount; q++) {
            if (ts->occ_objs[q] == query_obj && ts->occ_serials[q] >= serial) {
                matches = 1;
                break;
            }
        }
        if (!matches) continue;
        id<MTLCommandBuffer> cmd = g_scene_frame_cmd[slot];
        int live = cmd && cmd.status != MTLCommandBufferStatusCompleted &&
                   cmd.status != MTLCommandBufferStatusError;
        if (!live) {
            uint32_t got = 0u;
            (void)scene_take_slot_occlusion(slot, NULL, 0u, &got);
            continue;
        }
        if (wait) {
            [cmd waitUntilCompleted];
            uint32_t got = 0u;
            (void)scene_take_slot_occlusion(slot, NULL, 0u, &got);
        } else {
            pending = 1;
        }
    }
    return pending;
}

void tmnf_metal_wait_idle(void) {
    for (uint32_t slot = 0u; slot < SCENE_TARGET_SLOTS; slot++) {
        id<MTLCommandBuffer> cmd = g_scene_frame_cmd[slot];
        if (cmd && cmd.status != MTLCommandBufferStatusCompleted && cmd.status != MTLCommandBufferStatusError)
            [cmd waitUntilCompleted];
    }
}

/* 0.16.5: latest rendered game scene, kept for the app's MTKView draw. */
static NSLock *g_scene_latest_lock = nil;
static id<MTLTexture> g_scene_latest = nil;
static uint32_t g_scene_latest_width = 0u;
static uint32_t g_scene_latest_height = 0u;
static uint64_t g_scene_latest_serial = 0u;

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
    g_scene_latest_serial += 1u;
    [lock unlock];
}

uint64_t tmnf_metal_latest_serial(void) {
    NSLock *lock = scene_latest_lock();
    [lock lock];
    uint64_t serial = g_scene_latest ? g_scene_latest_serial : 0u;
    [lock unlock];
    return serial;
}

static void scene_log(char *log, size_t cap, const char *fmt, ...) {
    if (!log || cap == 0u) return;
    size_t used = strlen(log);
    if (used >= cap - 1u) return;
    if (used > 0u) {
        if (used + 3u >= cap) return;
        memcpy(log + used, " | ", 3u);
        used += 3u;
        log[used] = '\0';
    }
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(log + used, cap - used, fmt, ap);
    va_end(ap);
}

static int scene_init(char *log, size_t cap) {
    if (g_scene_ready && g_scene_device && g_scene_queue && g_scene_vs && g_scene_ps && g_scene_vd &&
        g_scene_white && g_shader_fixed_ps) return 1;
    g_scene_device = MTLCreateSystemDefaultDevice();
    if (!g_scene_device) { scene_log(log, cap, "Metal scene FAIL: no device"); return 0; }
    g_scene_queue = [g_scene_device newCommandQueue];
    if (!g_scene_queue) { scene_log(log, cap, "Metal scene FAIL: no command queue"); return 0; }
    NSString *src =
        @"#include <metal_stdlib>\n"
        "using namespace metal;\n"
        "struct VIn { float4 pos [[attribute(0)]]; float4 uv0 [[attribute(1)]]; float4 uv1 [[attribute(2)]]; float4 uv2 [[attribute(3)]]; float4 uv3 [[attribute(4)]]; float4 color [[attribute(5)]]; float4 color1 [[attribute(6)]]; };\n"
        "struct VOut { float4 position [[position]]; float4 uv; float4 uv1; float4 uv2; float4 uv3; float4 uv4; float4 uv5; float4 uv6; float4 uv7; float4 color; float4 color1; float4 fog; float4 pts; };\n"
        "vertex VOut tmnf_scene_vertex(const device VIn *verts [[buffer(0)]], uint vid [[vertex_id]]) {\n"
        "  VOut o;\n"
        "  o.position = verts[vid].pos;\n"
        "  o.uv = verts[vid].uv0;\n"
        "  o.uv1 = verts[vid].uv1; o.uv2 = verts[vid].uv2; o.uv3 = verts[vid].uv3;\n"
        "  o.uv4 = float4(0.0); o.uv5 = float4(0.0); o.uv6 = float4(0.0); o.uv7 = float4(0.0);\n"
        "  o.color = verts[vid].color;\n"
        "  o.color1 = verts[vid].color1;\n"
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
    for (int a = 0; a < 4; a++) {
        g_scene_vd.attributes[1 + a].format = MTLVertexFormatFloat4;
        g_scene_vd.attributes[1 + a].offset = 16 + (NSUInteger)a * 16;
        g_scene_vd.attributes[1 + a].bufferIndex = 0;
    }
    g_scene_vd.attributes[5].format = MTLVertexFormatFloat4;
    g_scene_vd.attributes[5].offset = 80;
    g_scene_vd.attributes[5].bufferIndex = 0;
    g_scene_vd.attributes[6].format = MTLVertexFormatFloat4;
    g_scene_vd.attributes[6].offset = 96;
    g_scene_vd.attributes[6].bufferIndex = 0;
    g_scene_vd.layouts[0].stride = sizeof(TmnfMetalVertex);
    g_scene_vd.layouts[0].stepFunction = MTLVertexStepFunctionPerVertex;
    MTLTextureDescriptor *wd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:1 height:1 mipmapped:NO];
    wd.usage = MTLTextureUsageShaderRead;
    wd.storageMode = MTLStorageModeShared;
    g_scene_white = [g_scene_device newTextureWithDescriptor:wd];
    if (!g_scene_white) { scene_log(log, cap, "Metal scene FAIL: white texture"); return 0; }
    uint8_t white[4] = { 255, 255, 255, 255 };
    [g_scene_white replaceRegion:MTLRegionMake2D(0, 0, 1, 1) mipmapLevel:0 withBytes:white bytesPerRow:4];
    MTLTextureDescriptor *wcd = [[MTLTextureDescriptor alloc] init];
    wcd.textureType = MTLTextureTypeCube;
    wcd.pixelFormat = MTLPixelFormatRGBA8Unorm;
    wcd.width = 1; wcd.height = 1; wcd.mipmapLevelCount = 1;
    wcd.usage = MTLTextureUsageShaderRead;
    wcd.storageMode = MTLStorageModeShared;
    g_scene_white_cube = [g_scene_device newTextureWithDescriptor:wcd];
    if (!g_scene_white_cube) { scene_log(log, cap, "Metal scene FAIL: white cube texture"); return 0; }
    for (uint32_t f = 0u; f < 6u; f++) {
        [g_scene_white_cube replaceRegion:MTLRegionMake2D(0, 0, 1, 1)
                              mipmapLevel:0
                                    slice:f
                                withBytes:white
                              bytesPerRow:4u
                            bytesPerImage:4u];
    }
    NSString *fixedFragSrc =
        @"#include <metal_stdlib>\n"
        "using namespace metal;\n"
        "struct TmnfFragmentIn {\n"
        "  float4 position [[position]]; float4 uv; float4 uv1; float4 uv2; float4 uv3;\n"
        "  float4 uv4; float4 uv5; float4 uv6; float4 uv7;\n"
        "  float4 color; float4 color1; float4 fog; float4 pts;\n"
        "};\n"
        "struct TmnfFixedStage {\n"
        "  uint hasTex; uint colorOp; uint colorArg1; uint colorArg2;\n"
        "  uint alphaOp; uint alphaArg1; uint alphaArg2; uint tci; uint projected; uint isCube;\n"
        "};\n"
        "struct TmnfFixedPixel {\n"
        "  float4 textureFactor; float alphaRef; uint stageCount; uint alphaTest; uint alphaFunc;\n"
        "  TmnfFixedStage stages[4];\n"
        "  float4 fogColor;\n"
        "};\n"
        "static float4 ffp_arg(uint arg, float4 vcol, float4 vcol1, float4 cur, float4 tex, float4 tf, uint hasTex) {\n"
        "  uint base = arg & 0xFu;\n"
        "  float4 e = cur;\n"
        "  if (base == 0u) e = vcol;\n"
        "  else if (base == 1u) e = cur;\n"
        "  else if (base == 2u) e = (hasTex != 0u) ? tex : float4(1.0);\n"
        "  else if (base == 3u) e = tf;\n"
        "  else if (base == 4u) e = vcol1;\n"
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
        "  texturecube<float> c0 [[texture(4)]],\n"
        "  texturecube<float> c1 [[texture(5)]],\n"
        "  texturecube<float> c2 [[texture(6)]],\n"
        "  texturecube<float> c3 [[texture(7)]],\n"
        "  constant TmnfFixedPixel &u [[buffer(0)]]) {\n"
        "  float4 cur = in.color;\n"
        "  uint count = u.stageCount;\n"
        "  if (count > 4u) count = 4u;\n"
        "  for (uint i = 0u; i < count; i++) {\n"
        "    TmnfFixedStage st = u.stages[i];\n"
        "    if (st.colorOp == 1u) break;\n"
        "    float4 tex = float4(1.0);\n"
        "    if (st.hasTex != 0u) {\n"
        "      float4 tc = in.uv;\n"
        "      if (st.tci == 1u) tc = in.uv1;\n"
        "      else if (st.tci == 2u) tc = in.uv2;\n"
        "      else if (st.tci == 3u) tc = in.uv3;\n"
        "      else if (st.tci == 4u) tc = in.uv4;\n"
        "      else if (st.tci == 5u) tc = in.uv5;\n"
        "      else if (st.tci == 6u) tc = in.uv6;\n"
        "      else if (st.tci == 7u) tc = in.uv7;\n"
        "      if (st.isCube != 0u) {\n"
        "        float3 dir = tc.xyz;\n"
        "        if (st.projected != 0u) dir = tc.xyz / (tc.w == 0.0 ? 1.0 : tc.w);\n"
        "        if (i == 0u) tex = c0.sample(s0, dir);\n"
        "        else if (i == 1u) tex = c1.sample(s1, dir);\n"
        "        else if (i == 2u) tex = c2.sample(s2, dir);\n"
        "        else tex = c3.sample(s3, dir);\n"
        "      } else {\n"
        "        float2 uv = tc.xy;\n"
        "        if (st.projected != 0u) uv = tc.xy / (tc.w == 0.0 ? 1.0 : tc.w);\n"
        "        if (i == 0u) tex = t0.sample(s0, uv);\n"
        "        else if (i == 1u) tex = t1.sample(s1, uv);\n"
        "        else if (i == 2u) tex = t2.sample(s2, uv);\n"
        "        else tex = t3.sample(s3, uv);\n"
        "      }\n"
        "    }\n"
        "    float4 c1 = ffp_arg(st.colorArg1, in.color, in.color1, cur, tex, u.textureFactor, st.hasTex);\n"
        "    float4 c2 = ffp_arg(st.colorArg2, in.color, in.color1, cur, tex, u.textureFactor, st.hasTex);\n"
        "    float3 rgb = ffp_color_op(st.colorOp, c1.rgb, c2.rgb, in.color.a, tex.a, u.textureFactor.a, cur.a);\n"
        "    if (st.alphaOp != 1u) {\n"
        "      float4 a1 = ffp_arg(st.alphaArg1, in.color, in.color1, cur, tex, u.textureFactor, st.hasTex);\n"
        "      float4 a2 = ffp_arg(st.alphaArg2, in.color, in.color1, cur, tex, u.textureFactor, st.hasTex);\n"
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
        "  if (u.fogColor.a > 0.5) {\n"
        "    cur.rgb = mix(u.fogColor.rgb, cur.rgb, float3(clamp(in.fog.x, 0.0, 1.0)));\n"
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
    memset(g_scene_fixed_pipes, 0, sizeof(g_scene_fixed_pipes));
    memset(g_depth_state_cache, 0, sizeof(g_depth_state_cache));
    memset(g_sampler_cache, 0, sizeof(g_sampler_cache));
    memset(g_scene_targets, 0, sizeof(g_scene_targets));
    for (uint32_t i = 0u; i < SCENE_TARGET_SLOTS; i++) {
        g_scene_frame_vb[i] = nil;
        g_scene_frame_vb_cap[i] = 0u;
        g_scene_frame_cmd[i] = nil;
    }
    g_scene_frame_next = 0u;
    memset(g_scene_texture_cache, 0, sizeof(g_scene_texture_cache));
    g_scene_texture_cache_clock = 0u;
    memset(g_shader_pipe_cache, 0, sizeof(g_shader_pipe_cache));
    g_shader_pipe_cache_clock = 0u;
    scene_shader_lib_cache_clear();
    g_scene_ready = 1;
    return 1;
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

static MTLBlendOperation scene_blend_op(uint32_t op) {
    switch (op) {
        case 2u: return MTLBlendOperationSubtract;
        case 3u: return MTLBlendOperationReverseSubtract;
        case 4u: return MTLBlendOperationMin;
        case 5u: return MTLBlendOperationMax;
        default: return MTLBlendOperationAdd;
    }
}

static MTLCompareFunction scene_compare_func(uint32_t f) {
    switch (f) {
        case 1u: return MTLCompareFunctionNever;
        case 2u: return MTLCompareFunctionLess;
        case 3u: return MTLCompareFunctionEqual;
        case 4u: return MTLCompareFunctionLessEqual;
        case 5u: return MTLCompareFunctionGreater;
        case 6u: return MTLCompareFunctionNotEqual;
        case 7u: return MTLCompareFunctionGreaterEqual;
        case 8u: return MTLCompareFunctionAlways;
        default: return MTLCompareFunctionLessEqual;
    }
}

static uint32_t scene_draw_state_key(const TmnfMetalDrawCall *dc) {
    uint32_t k = dc->blend_state & 0x1FFFFu;
    k ^= (dc->blend_op_rgb & 7u) << 17;
    k ^= (dc->blend_op_alpha & 7u) << 20;
    k ^= (dc->color_write_mask & 0xFu) << 23;
    k ^= (dc->blend_factor & 0xFu) << 27;
    return k;
}

static void scene_apply_pipeline_state(MTLRenderPipelineDescriptor *pd,
                                       const TmnfMetalDrawCall *dc) {
    pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
    pd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
    MTLRenderPipelineColorAttachmentDescriptor *ca = pd.colorAttachments[0];
    uint32_t bs = dc->blend_state;
    if (bs & TMNF_BLEND_ENABLE) {
        ca.blendingEnabled = YES;
        ca.sourceRGBBlendFactor = scene_blend_factor((bs >> TMNF_BLEND_SRC_SHIFT) & 0xFu);
        ca.destinationRGBBlendFactor = scene_blend_factor((bs >> TMNF_BLEND_DST_SHIFT) & 0xFu);
        ca.sourceAlphaBlendFactor = scene_blend_factor((bs >> TMNF_BLEND_SRCALPHA_SHIFT) & 0xFu);
        ca.destinationAlphaBlendFactor = scene_blend_factor((bs >> TMNF_BLEND_DSTALPHA_SHIFT) & 0xFu);
        ca.rgbBlendOperation = scene_blend_op(dc->blend_op_rgb ? dc->blend_op_rgb : 1u);
        ca.alphaBlendOperation = scene_blend_op(dc->blend_op_alpha ? dc->blend_op_alpha : (dc->blend_op_rgb ? dc->blend_op_rgb : 1u));
    }
    uint32_t m = dc->color_write_mask & 0xFu;
    MTLColorWriteMask wm = MTLColorWriteMaskNone;
    if (m & 1u) wm |= MTLColorWriteMaskRed;
    if (m & 2u) wm |= MTLColorWriteMaskGreen;
    if (m & 4u) wm |= MTLColorWriteMaskBlue;
    if (m & 8u) wm |= MTLColorWriteMaskAlpha;
    ca.writeMask = wm;
}

static id<MTLRenderPipelineState> scene_pipeline(const TmnfMetalDrawCall *dc, char *log, size_t cap) {
    uint32_t key = scene_draw_state_key(dc);
    uint32_t slot = (key * 2654435761u) >> 23;
    SceneFixedPipeEntry *ce = &g_scene_fixed_pipes[slot % SCENE_FIXED_PIPE_SLOTS];
    if (ce->valid && ce->key == key && ce->pipeline)
        return (__bridge id<MTLRenderPipelineState>)ce->pipeline;
    uint64_t pipe_started = scene_now_us();
    MTLRenderPipelineDescriptor *pd = [[MTLRenderPipelineDescriptor alloc] init];
    pd.vertexFunction = g_scene_vs;
    pd.fragmentFunction = g_scene_ps;
    pd.vertexDescriptor = g_scene_vd;
    scene_apply_pipeline_state(pd, dc);
    NSError *error = nil;
    id<MTLRenderPipelineState> pipe = [g_scene_device newRenderPipelineStateWithDescriptor:pd error:&error];
    if (!pipe) {
        scene_log(log, cap, "Metal scene FAIL: pipeline: %s", error ? [[error localizedDescription] UTF8String] : "unknown");
        return nil;
    }
    uint64_t pipe_ended = scene_now_us();
    if (pipe_ended >= pipe_started) g_scene_pipe_us_total += pipe_ended - pipe_started;
    g_scene_new_pipe_count++;
    if (ce->valid && ce->pipeline) scene_release_cached_object(ce->pipeline);
    ce->valid = 1u;
    ce->key = key;
    ce->pipeline = (__bridge_retained void *)pipe;
    return pipe;
}

static MTLSamplerAddressMode scene_address_mode(uint32_t m) {
    switch (m) {
        case 1u: return MTLSamplerAddressModeRepeat;
        case 2u: return MTLSamplerAddressModeMirrorRepeat;
        case 3u: return MTLSamplerAddressModeClampToEdge;
        case 4u: return MTLSamplerAddressModeClampToEdge;
        case 5u: return MTLSamplerAddressModeMirrorClampToEdge;
        default: return MTLSamplerAddressModeRepeat;
    }
}

static uint32_t scene_texture_level_count(const TmnfMetalShaderTexture *st) {
    if (!st) return 0u;
    if (st->rt_obj) return (st->width > 0u && st->height > 0u) ? 1u : 0u;
    if (!st->rgba || st->width == 0u || st->height == 0u) return 0u;
    if (st->is_cube) return st->width == st->height ? 1u : 0u;
    if (st->mip_levels <= 1u) return 1u;
    uint32_t mip = TMNF_SAMPLER_MIP(st->sampler_state);
    uint32_t maxdim = st->width > st->height ? st->width : st->height;
    if (mip == 0u || maxdim <= 1u || maxdim > 4096u) return 1u;
    uint32_t levels = 1u;
    uint32_t m = maxdim;
    while (m > 1u) { m >>= 1; levels++; }
    if (st->mip_levels > 0u && levels > st->mip_levels) levels = st->mip_levels;
    return levels;
}

/* CPU box-filter fallback for mip generation (used only when the blit
 * encoder is unavailable). The normal path builds the mip chain on the GPU. */
static int scene_generate_mips_cpu(id<MTLTexture> t, const uint8_t *rgba,
                                   uint32_t width, uint32_t height, uint32_t levels) {
    uint8_t *prev = (uint8_t *)malloc((size_t)width * height * 4u);
    if (!prev) return 0;
    memcpy(prev, rgba, (size_t)width * height * 4u);
    uint32_t sw = width, sh = height;
    int ok = 1;
    for (uint32_t lvl = 1u; lvl < levels; lvl++) {
        uint32_t dw = sw > 1u ? (sw >> 1) : 1u;
        uint32_t dh = sh > 1u ? (sh >> 1) : 1u;
        uint8_t *next = (uint8_t *)malloc((size_t)dw * dh * 4u);
        if (!next) { ok = 0; break; }
        for (uint32_t y = 0u; y < dh; y++) {
            uint32_t sy0 = y * 2u < sh ? y * 2u : sh - 1u;
            uint32_t sy1 = (sy0 + 1u) < sh ? (sy0 + 1u) : sy0;
            for (uint32_t x = 0u; x < dw; x++) {
                uint32_t sx0 = x * 2u < sw ? x * 2u : sw - 1u;
                uint32_t sx1 = (sx0 + 1u) < sw ? (sx0 + 1u) : sx0;
                const uint8_t *p00 = prev + ((size_t)sy0 * sw + sx0) * 4u;
                const uint8_t *p10 = prev + ((size_t)sy0 * sw + sx1) * 4u;
                const uint8_t *p01 = prev + ((size_t)sy1 * sw + sx0) * 4u;
                const uint8_t *p11 = prev + ((size_t)sy1 * sw + sx1) * 4u;
                uint8_t *d = next + ((size_t)y * dw + x) * 4u;
                for (int k = 0; k < 4; k++)
                    d[k] = (uint8_t)((p00[k] + p10[k] + p01[k] + p11[k] + 2) >> 2);
            }
        }
        [t replaceRegion:MTLRegionMake2D(0, 0, dw, dh)
             mipmapLevel:lvl
               withBytes:next
             bytesPerRow:dw * 4u];
        free(prev);
        prev = next;
        sw = dw; sh = dh;
    }
    free(prev);
    return ok;
}

/* 0.16.10: builds the GPU texture once per (pixels, size, revision) and keeps
 * a full mip chain when the sampler asks for mip filtering, matching the
 * browser renderer's texture upload and generateMipmap behaviour. */
static id<MTLTexture> scene_shader_texture(const TmnfMetalShaderTexture *st) {
    if (!st) return nil;
    if (st->rt_obj) {
        id<MTLTexture> tex = nil;
        if (st->is_depth) {
            if (scene_rt_get(st->rt_obj, st->width, st->height, SCENE_RT_DEPTH,
                             NULL, &tex, 1)) return tex;
            return nil;
        }
        if (st->is_cube) {
            if (scene_rt_get(st->rt_obj, st->width, st->height, SCENE_RT_CUBE,
                             &tex, NULL, 1)) return tex;
            return nil;
        }
        if (scene_rt_get(st->rt_obj, st->width, st->height, SCENE_RT_COLOR2D,
                         &tex, NULL, 1)) return tex;
        return nil;
    }
    if (!st->rgba || st->width == 0u || st->height == 0u) return nil;
    uint32_t levels = scene_texture_level_count(st);
    uint64_t total = 0u;
    uint32_t tw = st->width, th = st->height;
    for (uint32_t l = 0u; l < levels; l++) {
        total += (uint64_t)tw * (uint64_t)th * 4u;
        if (tw > 1u) tw >>= 1;
        if (th > 1u) th >>= 1;
    }
    if (total > 96ULL * 1024ULL * 1024ULL) {
        levels = 1u;
        total = (uint64_t)st->width * (uint64_t)st->height * 4u;
    }
    if (st->is_cube) total *= 6u;
    if (total > 0u) {
        uint32_t cube_flag = st->is_cube ? 1u : 0u;
        uint64_t hash = ((uint64_t)(uintptr_t)st->rgba >> 4) ^
                        ((uint64_t)st->revision * 2654435761ULL) ^
                        ((uint64_t)st->width << 17) ^ ((uint64_t)st->height << 3) ^ levels ^
                        ((uint64_t)cube_flag << 29);
        uint32_t set = (uint32_t)(hash & (SCENE_TEXTURE_CACHE_SETS - 1u));
        uint32_t use_clock = ++g_scene_texture_cache_clock;
        SceneTextureCacheEntry *ce = NULL;
        SceneTextureCacheEntry *oldest = NULL;
        for (uint32_t way = 0u; way < SCENE_TEXTURE_CACHE_WAYS; way++) {
            SceneTextureCacheEntry *cand = &g_scene_texture_cache[set][way];
            if (cand->texture && cand->rgba == st->rgba && cand->width == st->width &&
                cand->height == st->height && cand->revision == st->revision &&
                cand->levels == levels && cand->is_cube == cube_flag) {
                cand->last_use = use_clock;
                return (__bridge id<MTLTexture>)cand->texture;
            }
            if (!cand->texture && !ce) ce = cand;
            if (cand->texture && (!oldest || cand->last_use < oldest->last_use)) oldest = cand;
        }
        if (!ce) ce = oldest ? oldest : &g_scene_texture_cache[set][0];
        uint64_t upload_started = scene_now_us();
        if (st->is_cube) {
            if (st->width != st->height) return nil;
            MTLTextureDescriptor *cd = [[MTLTextureDescriptor alloc] init];
            cd.textureType = MTLTextureTypeCube;
            cd.pixelFormat = MTLPixelFormatRGBA8Unorm;
            cd.width = st->width;
            cd.height = st->height;
            cd.mipmapLevelCount = 1;
            cd.usage = MTLTextureUsageShaderRead;
            cd.storageMode = MTLStorageModeShared;
            id<MTLTexture> ct = [g_scene_device newTextureWithDescriptor:cd];
            if (!ct) return nil;
            size_t face_bytes = (size_t)st->width * (size_t)st->height * 4u;
            for (uint32_t f = 0u; f < 6u; f++) {
                [ct replaceRegion:MTLRegionMake2D(0, 0, st->width, st->height)
                      mipmapLevel:0
                            slice:f
                        withBytes:st->rgba + (size_t)f * face_bytes
                      bytesPerRow:st->width * 4u
                    bytesPerImage:face_bytes];
            }
            if (ce->texture) scene_release_cached_object(ce->texture);
            ce->rgba = st->rgba;
            ce->width = st->width;
            ce->height = st->height;
            ce->revision = st->revision;
            ce->levels = levels;
            ce->is_cube = 1u;
            ce->last_use = use_clock;
            ce->texture = (__bridge_retained void *)ct;
            uint64_t upload_ended = scene_now_us();
            if (upload_ended >= upload_started) g_scene_upload_us_total += upload_ended - upload_started;
            return ct;
        }
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                       width:st->width
                                                                                      height:st->height
                                                                                   mipmapped:(levels > 1u ? YES : NO)];
        td.usage = MTLTextureUsageShaderRead |
                   (levels > 1u ? MTLTextureUsageRenderTarget : 0);
        td.mipmapLevelCount = levels;
        td.storageMode = MTLStorageModeShared;
        id<MTLTexture> t = [g_scene_device newTextureWithDescriptor:td];
        if (!t) return nil;
        if (levels <= 1u) {
            [t replaceRegion:MTLRegionMake2D(0, 0, st->width, st->height)
                 mipmapLevel:0
                   withBytes:st->rgba
                 bytesPerRow:st->width * 4u];
        } else {
            /* 0.16.77: upload level 0 and let the GPU blit encoder build the
             * mip chain (the CPU box-filter loop was a map-load hot spot). */
            [t replaceRegion:MTLRegionMake2D(0, 0, st->width, st->height)
                 mipmapLevel:0
                   withBytes:st->rgba
                 bytesPerRow:st->width * 4u];
            int gpu_mips = 0;
            if (g_scene_queue) {
                id<MTLCommandBuffer> mipcmd = [g_scene_queue commandBuffer];
                if (mipcmd) {
                    id<MTLBlitCommandEncoder> blit = [mipcmd blitCommandEncoder];
                    if (blit) {
                        [blit generateMipmapsForTexture:t];
                        [blit endEncoding];
                        [mipcmd commit];
                        gpu_mips = 1;
                    }
                }
            }
            if (!gpu_mips &&
                !scene_generate_mips_cpu(t, st->rgba, st->width, st->height, levels))
                return nil;
        }
        if (ce->texture) scene_release_cached_object(ce->texture);
        ce->rgba = st->rgba;
        ce->width = st->width;
        ce->height = st->height;
        ce->revision = st->revision;
        ce->levels = levels;
        ce->is_cube = 0u;
        ce->last_use = use_clock;
        ce->texture = (__bridge_retained void *)t;
        uint64_t upload_ended = scene_now_us();
        if (upload_ended >= upload_started) g_scene_upload_us_total += upload_ended - upload_started;
        return t;
    }
    return nil;
}

static id<MTLSamplerState> scene_shader_sampler(uint32_t packed, int has_mips, int is_depth) {
    uint64_t cacheKey = (uint64_t)packed | ((uint64_t)(has_mips ? 1u : 0u) << 32) |
                        ((uint64_t)(is_depth ? 1u : 0u) << 33);
    uint32_t slot = (uint32_t)((cacheKey * 11400714819323198485ULL) >> 57);
    SceneSamplerEntry *ce = &g_sampler_cache[slot];
    if (ce->valid && ce->key == cacheKey) return (__bridge id<MTLSamplerState>)ce->sampler;
    MTLSamplerDescriptor *sd = [[MTLSamplerDescriptor alloc] init];
    uint32_t magRaw = TMNF_SAMPLER_MAG(packed);
    uint32_t minRaw = TMNF_SAMPLER_MIN(packed);
    uint32_t mipRaw = TMNF_SAMPLER_MIP(packed);
    sd.magFilter = (magRaw == 1u) ? MTLSamplerMinMagFilterNearest : MTLSamplerMinMagFilterLinear;
    sd.minFilter = (minRaw == 1u) ? MTLSamplerMinMagFilterNearest : MTLSamplerMinMagFilterLinear;
    /* 0.16.57: anisotropic filtering up to 16x (the game's D3DSAMP_MAXANISOTROPY
     * when set, 16x for smooth filtering otherwise when either filter is linear;
     * nearest-filtered textures keep 1x). Slanted road and wall textures stay
     * sharp instead of collapsing to the lowest mip level. */
    uint32_t aniso = TMNF_SAMPLER_ANISO(packed);
    if (is_depth) aniso = 1u;
    else if (magRaw == 1u || minRaw == 1u) aniso = 1u;
    else if (aniso <= 1u) aniso = 16u;
    if (aniso < 1u) aniso = 1u;
    if (aniso > 16u) aniso = 16u;
    sd.maxAnisotropy = aniso;
    if (is_depth) {
        /* 0.16.60: hardware shadow-map compare (D3D9 tex2Dproj on a D24S8
         * texture returns the depth test result). */
        sd.compareFunction = MTLCompareFunctionLessEqual;
        sd.mipFilter = MTLSamplerMipFilterNotMipmapped;
    } else if (has_mips && mipRaw != 0u) {
        sd.mipFilter = (mipRaw == 1u) ? MTLSamplerMipFilterNearest : MTLSamplerMipFilterLinear;
    } else {
        sd.mipFilter = MTLSamplerMipFilterNotMipmapped;
    }
    sd.sAddressMode = scene_address_mode(TMNF_SAMPLER_ADDRU(packed));
    sd.tAddressMode = scene_address_mode(TMNF_SAMPLER_ADDRV(packed));
    id<MTLSamplerState> samp = [g_scene_device newSamplerStateWithDescriptor:sd];
    if (samp) {
        if (ce->valid && ce->sampler) scene_release_cached_object(ce->sampler);
        ce->valid = 1u;
        ce->key = cacheKey;
        ce->sampler = (__bridge_retained void *)samp;
    }
    return samp;
}

static MTLStencilOperation scene_stencil_op(uint32_t op) {
    switch (op) {
        case 2u: return MTLStencilOperationZero;
        case 3u: return MTLStencilOperationReplace;
        case 4u: return MTLStencilOperationIncrementClamp;
        case 5u: return MTLStencilOperationDecrementClamp;
        case 6u: return MTLStencilOperationInvert;
        case 7u: return MTLStencilOperationIncrementWrap;
        case 8u: return MTLStencilOperationDecrementWrap;
        default: return MTLStencilOperationKeep;
    }
}

static id<MTLDepthStencilState> scene_depth_state(const TmnfMetalDrawCall *dc) {
    uint32_t dtest = dc->depth_test ? 1u : 0u;
    uint32_t dwrite = (dc->depth_test && dc->depth_write) ? 1u : 0u;
    uint32_t dfunc = dc->depth_func ? (dc->depth_func & 0xFu) : 4u;
    uint32_t sen = dc->stencil_enable ? 1u : 0u;
    uint32_t sfunc = dc->stencil_func ? (dc->stencil_func & 0xFu) : 8u;
    uint32_t smask = dc->stencil_mask ? dc->stencil_mask : 0xFFFFFFFFu;
    uint32_t swmask = dc->stencil_write_mask ? dc->stencil_write_mask : 0xFFFFFFFFu;
    uint32_t sfail = dc->stencil_fail ? dc->stencil_fail : 1u;
    uint32_t szfail = dc->stencil_zfail ? dc->stencil_zfail : 1u;
    uint32_t spass = dc->stencil_pass ? dc->stencil_pass : 1u;
    uint32_t hash = dtest | (dwrite << 1) | (dfunc << 2) | (sen << 6) | (sfunc << 7) |
                    ((smask & 0xFFu) << 11) | ((swmask & 0xFFu) << 19);
    hash ^= (sfail & 0xFu) * 2654435761u;
    hash ^= (szfail & 0xFu) * 2246822519u;
    hash ^= (spass & 0xFu) * 3266489917u;
    uint32_t slot = (hash ^ (hash >> 13)) & (SCENE_DEPTH_STATE_SLOTS - 1u);
    SceneDepthStateEntry *ce = &g_depth_state_cache[slot];
    if (ce->valid && ce->state &&
        ce->depth_test == dtest && ce->depth_write == dwrite && ce->depth_func == dfunc &&
        ce->stencil_enable == sen && ce->stencil_func == sfunc &&
        ce->stencil_mask == smask && ce->stencil_write_mask == swmask &&
        ce->stencil_fail == sfail && ce->stencil_zfail == szfail && ce->stencil_pass == spass) {
        return (__bridge id<MTLDepthStencilState>)ce->state;
    }
    MTLDepthStencilDescriptor *dd = [[MTLDepthStencilDescriptor alloc] init];
    if (dtest) {
        dd.depthCompareFunction = scene_compare_func(dfunc);
        dd.depthWriteEnabled = dwrite ? YES : NO;
    } else {
        dd.depthCompareFunction = MTLCompareFunctionAlways;
        dd.depthWriteEnabled = NO;
    }
    MTLStencilDescriptor *sd = [[MTLStencilDescriptor alloc] init];
    if (sen) {
        sd.stencilCompareFunction = scene_compare_func(sfunc);
        sd.stencilFailureOperation = scene_stencil_op(sfail);
        sd.depthFailureOperation = scene_stencil_op(szfail);
        sd.depthStencilPassOperation = scene_stencil_op(spass);
        sd.readMask = smask & 0xFFu;
        sd.writeMask = swmask & 0xFFu;
    } else {
        sd.stencilCompareFunction = MTLCompareFunctionAlways;
        sd.stencilFailureOperation = MTLStencilOperationKeep;
        sd.depthFailureOperation = MTLStencilOperationKeep;
        sd.depthStencilPassOperation = MTLStencilOperationKeep;
        sd.readMask = 0u;
        sd.writeMask = 0u;
    }
    dd.frontFaceStencil = sd;
    dd.backFaceStencil = sd;
    id<MTLDepthStencilState> ds = [g_scene_device newDepthStencilStateWithDescriptor:dd];
    if (!ds) return nil;
    if (ce->state) scene_release_cached_object(ce->state);
    ce->valid = 1u;
    ce->depth_test = dtest;
    ce->depth_write = dwrite;
    ce->depth_func = dfunc;
    ce->stencil_enable = sen;
    ce->stencil_func = sfunc;
    ce->stencil_mask = smask;
    ce->stencil_write_mask = swmask;
    ce->stencil_fail = sfail;
    ce->stencil_zfail = szfail;
    ce->stencil_pass = spass;
    ce->state = (__bridge_retained void *)ds;
    return ds;
}

/* 0.16.77: per-encoder cache of the state already set on the current
 * MTLRenderCommandEncoder. A race frame has hundreds of draws that mostly
 * repeat depth/cull/viewport/scissor/blend/texture state, so comparing these
 * plain C fields avoids thousands of redundant Objective-C Metal calls. */
typedef struct {
    int state_valid;
    void *pipeline;
    void *depth_state;
    uint32_t stencil_ref;
    int stencil_ref_set;
    float depth_bias;
    float slope_bias;
    uint32_t cull_mode;
    MTLViewport viewport;
    MTLScissorRect scissor;
    uint32_t blend_color;
    int blend_color_set;
    void *ftex[16];
    void *fsamp[16];
    void *vtex[4];
    void *vsamp[4];
    TmnfMetalFixedPixel fixed_pixel;
    int fixed_pixel_valid;
    const void *vs_consts;
    uint32_t vs_const_len;
    const void *ps_consts;
    uint32_t ps_const_len;
    float fog[4];
    float alpha[4];
    int fog_valid;
    int alpha_valid;
} SceneEncoderCache;

static void scene_set_pipeline_cached(id<MTLRenderCommandEncoder> enc,
                                      SceneEncoderCache *cache,
                                      id<MTLRenderPipelineState> pipe) {
    void *p = (__bridge void *)pipe;
    if (cache->pipeline == p) return;
    [enc setRenderPipelineState:pipe];
    cache->pipeline = p;
}
static void scene_apply_encoder_state(id<MTLRenderCommandEncoder> enc,
                                      const TmnfMetalDrawCall *dc,
                                      uint32_t scene_w, uint32_t scene_h,
                                      SceneEncoderCache *cache) {
    id<MTLDepthStencilState> ds = scene_depth_state(dc);
    if (ds) {
        void *dp = (__bridge void *)ds;
        if (cache->depth_state != dp) {
            [enc setDepthStencilState:ds];
            cache->depth_state = dp;
        }
    }
    if (dc->stencil_enable) {
        uint32_t ref = dc->stencil_ref & 0xFFu;
        if (!cache->state_valid || !cache->stencil_ref_set || cache->stencil_ref != ref) {
            [enc setStencilReferenceValue:ref];
            cache->stencil_ref = ref;
            cache->stencil_ref_set = 1;
        }
    }
    /* 0.16.57: D3D9 depth bias (D3DRS_DEPTHBIAS in depth-range units) mapped
     * to Metal's minimum-resolvable-difference units. */
    float db = dc->depth_bias;
    if (db != 0.0f) db *= 16777215.0f;
    float ss = dc->slope_depth_bias;
    if (!cache->state_valid || cache->depth_bias != db || cache->slope_bias != ss) {
        [enc setDepthBias:db slopeScale:ss clamp:0.0f];
        cache->depth_bias = db;
        cache->slope_bias = ss;
    }
    uint32_t cull = dc->cull_mode ? dc->cull_mode : 3u;
    uint32_t culln = (cull == 1u) ? 0u : (cull == 2u ? 1u : 2u);
    if (!cache->state_valid) [enc setFrontFacingWinding:MTLWindingClockwise];
    if (!cache->state_valid || cache->cull_mode != culln) {
        if (culln == 0u) [enc setCullMode:MTLCullModeNone];
        else if (culln == 1u) [enc setCullMode:MTLCullModeFront];
        else [enc setCullMode:MTLCullModeBack];
        cache->cull_mode = culln;
    }
    float vx = dc->viewport[0], vy = dc->viewport[1], vw = dc->viewport[2], vh = dc->viewport[3];
    if (vw <= 0.0f) vw = (float)scene_w;
    if (vh <= 0.0f) vh = (float)scene_h;
    MTLViewport vp = { vx, vy, vw, vh, 0.0, 1.0 };
    if (!cache->state_valid ||
        cache->viewport.originX != vp.originX || cache->viewport.originY != vp.originY ||
        cache->viewport.width != vp.width || cache->viewport.height != vp.height) {
        [enc setViewport:vp];
        cache->viewport = vp;
    }
    MTLScissorRect sc;
    if (dc->scissor_enable) {
        float l = dc->scissor[0], t = dc->scissor[1], r = dc->scissor[2], b = dc->scissor[3];
        if (l < 0.0f) l = 0.0f;
        if (t < 0.0f) t = 0.0f;
        if (r > (float)scene_w) r = (float)scene_w;
        if (b > (float)scene_h) b = (float)scene_h;
        if (r < l) r = l;
        if (b < t) b = t;
        sc.x = (NSUInteger)l;
        sc.y = (NSUInteger)t;
        sc.width = (NSUInteger)(r - l);
        sc.height = (NSUInteger)(b - t);
    } else {
        sc.x = 0u; sc.y = 0u; sc.width = scene_w; sc.height = scene_h;
    }
    if (!cache->state_valid ||
        cache->scissor.x != sc.x || cache->scissor.y != sc.y ||
        cache->scissor.width != sc.width || cache->scissor.height != sc.height) {
        [enc setScissorRect:sc];
        cache->scissor = sc;
    }
    uint32_t bs = dc->blend_state;
    if (bs & TMNF_BLEND_ENABLE) {
        uint32_t src = (bs >> TMNF_BLEND_SRC_SHIFT) & 0xFu;
        uint32_t dst = (bs >> TMNF_BLEND_DST_SHIFT) & 0xFu;
        if (src == 14u || src == 15u || dst == 14u || dst == 15u) {
            uint32_t bf = dc->blend_factor;
            if (!cache->blend_color_set || cache->blend_color != bf) {
                [enc setBlendColorRed:(float)((bf >> 16) & 0xFFu) / 255.0f
                                green:(float)((bf >> 8) & 0xFFu) / 255.0f
                                 blue:(float)(bf & 0xFFu) / 255.0f
                                alpha:(float)((bf >> 24) & 0xFFu) / 255.0f];
                cache->blend_color = bf;
                cache->blend_color_set = 1;
            }
        }
    }
    cache->state_valid = 1;
}

static int scene_shader_pipeline(const TmnfMetalShaderPipeline *sp, const TmnfMetalDrawCall *dc,
                                 id<MTLRenderPipelineState> *out_pipe, int *out_fixed,
                                 char *log, size_t cap) {
    if (!sp) return 0;
    if (sp->fixed_vertex) {
        if (!sp->fixed_vertices || sp->vertex_count < 3u) return 0;
    } else if (!sp->vertex_msl || sp->input_count == 0u || sp->input_count > 16u) {
        return 0;
    }
    const char *fsKey = (sp->fragment_msl && sp->fragment_msl[0]) ? sp->fragment_msl : NULL;
    uint32_t state_key = scene_draw_state_key(dc);
    uint64_t vs_hash = sp->vs_hash, fs_hash = sp->fs_hash;
    if (sp->fixed_vertex) {
        if (vs_hash == 0u) vs_hash = 0x9E3779B97F4A7C15ULL;
    } else if (vs_hash == 0u) {
        for (const unsigned char *p = (const unsigned char *)sp->vertex_msl; *p; p++)
            vs_hash = (vs_hash ^ *p) * 1099511628211ULL;
    }
    if (fsKey && fs_hash == 0u) {
        for (const unsigned char *p = (const unsigned char *)fsKey; *p; p++)
            fs_hash = (fs_hash ^ *p) * 1099511628211ULL;
    }
    uint64_t mix = vs_hash ^ (fs_hash * 0x9E3779B97F4A7C15ULL) ^
                   ((uint64_t)state_key * 0xBF58476D1CE4E5B9ULL) ^
                   ((uint64_t)sp->input_count << 17) ^
                   ((uint64_t)sp->fixed_vertex << 13);
    uint32_t set = (uint32_t)((mix ^ (mix >> 32)) & (SCENE_SHADER_PIPE_SETS - 1u));
    uint32_t use_clock = ++g_shader_pipe_cache_clock;
    SceneShaderPipeCacheEntry *entry = NULL;
    SceneShaderPipeCacheEntry *oldest = NULL;
    for (uint32_t way = 0u; way < SCENE_SHADER_PIPE_WAYS; way++) {
        SceneShaderPipeCacheEntry *e = &g_shader_pipe_cache[set][way];
        if (!e->pipeline) {
            if (!entry) entry = e;
            continue;
        }
        if (e->state_key == state_key && e->input_count == sp->input_count &&
            e->fixed_vertex == sp->fixed_vertex &&
            e->vs_hash == vs_hash && e->fs_hash == fs_hash) {
            int same = 1;
            for (uint32_t k = 0u; k < sp->input_count; k++) {
                if (e->input_regs[k] != sp->input_regs[k]) { same = 0; break; }
            }
            if (same) {
                e->last_use = use_clock;
                *out_pipe = (__bridge id<MTLRenderPipelineState>)e->pipeline;
                *out_fixed = e->fixed_fragment;
                return 1;
            }
        }
        if (!oldest || e->last_use < oldest->last_use) oldest = e;
    }
    if (!entry) entry = oldest ? oldest : &g_shader_pipe_cache[set][0];
    uint64_t pipe_started = scene_now_us();
    id<MTLFunction> vfn = g_scene_vs;
    MTLVertexDescriptor *vd = g_scene_vd;
    if (!sp->fixed_vertex) {
        id<MTLLibrary> vlib = nil;
        uint64_t vkey = scene_shader_lib_key(vs_hash, 1);
        if (!scene_shader_lib_get(vkey, &vlib, &vfn)) {
            NSString *vsSrc = [NSString stringWithUTF8String:sp->vertex_msl];
            if (!vsSrc) return 0;
            NSError *ves = nil;
            vlib = [g_scene_device newLibraryWithSource:vsSrc options:nil error:&ves];
            if (!vlib) {
                scene_log(log, cap, "Metal shader FAIL (VS compile): %s",
                          ves ? [[ves localizedDescription] UTF8String] : "unknown");
                return 0;
            }
            vfn = [vlib newFunctionWithName:@"tmnf_vertex"];
            if (!vfn) {
                scene_log(log, cap, "Metal shader FAIL: vertex function missing");
                return 0;
            }
            scene_shader_lib_put(vkey, vlib, vfn);
        }
        vd = [MTLVertexDescriptor vertexDescriptor];
        for (uint32_t i = 0u; i < sp->input_count; i++) {
            uint32_t reg = sp->input_regs[i];
            if (reg >= 31u) continue;
            vd.attributes[reg].format = MTLVertexFormatFloat4;
            vd.attributes[reg].offset = (NSUInteger)i * 16u;
            vd.attributes[reg].bufferIndex = 0;
        }
        vd.layouts[0].stride = (NSUInteger)sp->input_count * 16u;
        vd.layouts[0].stepFunction = MTLVertexStepFunctionPerVertex;
    }
    int fixed_fragment = 1;
    id<MTLFunction> ffn = g_shader_fixed_ps;
    if (fsKey) {
        uint64_t fkey = scene_shader_lib_key(fs_hash, 0);
        id<MTLLibrary> flib = nil;
        if (scene_shader_lib_get(fkey, &flib, &ffn)) {
            fixed_fragment = 0;
        } else {
            NSError *fes = nil;
            NSString *fsSrc = [NSString stringWithUTF8String:fsKey];
            if (fsSrc.length > 0u) {
                flib = [g_scene_device newLibraryWithSource:fsSrc options:nil error:&fes];
                if (flib) {
                    id<MTLFunction> ps = [flib newFunctionWithName:@"tmnf_fragment"];
                    if (ps) {
                        ffn = ps;
                        fixed_fragment = 0;
                        scene_shader_lib_put(fkey, flib, ps);
                    }
                }
            }
            if (fixed_fragment) {
                scene_log(log, cap, "Metal shader note: pixel shader compile failed (%s), using fixed pixel stage",
                          fes ? [[fes localizedDescription] UTF8String] : "function missing");
            }
        }
    }
    NSError *error = nil;
    MTLRenderPipelineDescriptor *pd = [[MTLRenderPipelineDescriptor alloc] init];
    pd.vertexFunction = vfn;
    pd.fragmentFunction = ffn;
    pd.vertexDescriptor = vd;
    scene_apply_pipeline_state(pd, dc);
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
    uint64_t pipe_ended = scene_now_us();
    if (pipe_ended >= pipe_started) g_scene_pipe_us_total += pipe_ended - pipe_started;
    g_scene_new_pipe_count++;
    if (entry->pipeline) scene_release_cached_object(entry->pipeline);
    memset(entry, 0, sizeof(*entry));
    entry->valid = 1u;
    entry->state_key = state_key;
    entry->input_count = sp->input_count;
    entry->fixed_vertex = sp->fixed_vertex;
    for (uint32_t i = 0u; i < sp->input_count; i++) entry->input_regs[i] = sp->input_regs[i];
    entry->vs_hash = vs_hash;
    entry->fs_hash = fs_hash;
    entry->last_use = use_clock;
    entry->pipeline = (__bridge_retained void *)pipe;
    entry->fixed_fragment = fixed_fragment;
    *out_pipe = pipe;
    *out_fixed = fixed_fragment;
    return 1;
}

static void scene_set_fragment_texture_cached(id<MTLRenderCommandEncoder> enc,
                                              SceneEncoderCache *cache,
                                              uint32_t index, id<MTLTexture> tex) {
    void *p = (__bridge void *)tex;
    if (cache->ftex[index] == p) return;
    [enc setFragmentTexture:tex atIndex:(NSUInteger)index];
    cache->ftex[index] = p;
}
static void scene_set_fragment_sampler_cached(id<MTLRenderCommandEncoder> enc,
                                              SceneEncoderCache *cache,
                                              uint32_t index, id<MTLSamplerState> samp) {
    if (!samp) return;
    void *p = (__bridge void *)samp;
    if (cache->fsamp[index] == p) return;
    [enc setFragmentSamplerState:samp atIndex:(NSUInteger)index];
    cache->fsamp[index] = p;
}
static void scene_set_vertex_texture_cached(id<MTLRenderCommandEncoder> enc,
                                            SceneEncoderCache *cache,
                                            uint32_t index, id<MTLTexture> tex) {
    void *p = (__bridge void *)tex;
    if (cache->vtex[index] == p) return;
    [enc setVertexTexture:tex atIndex:(NSUInteger)index];
    cache->vtex[index] = p;
}
static void scene_set_vertex_sampler_cached(id<MTLRenderCommandEncoder> enc,
                                            SceneEncoderCache *cache,
                                            uint32_t index, id<MTLSamplerState> samp) {
    if (!samp) return;
    void *p = (__bridge void *)samp;
    if (cache->vsamp[index] == p) return;
    [enc setVertexSamplerState:samp atIndex:(NSUInteger)index];
    cache->vsamp[index] = p;
}

static void scene_bind_fixed_pixel(id<MTLRenderCommandEncoder> enc,
                                   const TmnfMetalFixedPixel *fp,
                                   const TmnfMetalShaderTexture *textures,
                                   SceneEncoderCache *cache) {
    for (uint32_t i = 0u; i < TMNF_FIXED_MAX_STAGES; i++) {
        id<MTLTexture> tex2d = g_scene_white;
        id<MTLTexture> texcube = g_scene_white_cube;
        uint32_t state = 0u;
        int has_mips = 0;
        if (i < fp->stage_count && fp->stages[i].has_texture) {
            id<MTLTexture> tex = scene_shader_texture(&textures[i]);
            if (tex && textures[i].is_cube) {
                texcube = tex;
            } else if (tex) {
                /* The fixed pixel stage declares texture2d<float>; a depth
                 * texture would break pipeline/argument validation. */
                if (textures[i].is_depth) tex2d = g_scene_white;
                else tex2d = tex;
                has_mips = scene_texture_level_count(&textures[i]) > 1u ? 1 : 0;
            }
            state = textures[i].sampler_state;
        }
        if (state == 0u) state = TMNF_SAMPLER_PACK(1u, 1u, 2u, 1u);
        scene_set_fragment_texture_cached(enc, cache, i, tex2d);
        scene_set_fragment_texture_cached(enc, cache, 4u + i, texcube);
        id<MTLSamplerState> samp = scene_shader_sampler(state, has_mips, 0);
        scene_set_fragment_sampler_cached(enc, cache, i, samp);
    }
    if (!cache->fixed_pixel_valid ||
        memcmp(&cache->fixed_pixel, fp, sizeof(*fp)) != 0) {
        [enc setFragmentBytes:fp length:sizeof(*fp) atIndex:0];
        cache->fixed_pixel = *fp;
        cache->fixed_pixel_valid = 1;
    }
}

static void scene_set_vertex_consts_cached(id<MTLRenderCommandEncoder> enc,
                                           SceneEncoderCache *cache,
                                           const void *p, uint32_t len) {
    if (cache->vs_consts == p && cache->vs_const_len == len) return;
    [enc setVertexBytes:p length:(NSUInteger)len atIndex:1];
    cache->vs_consts = p;
    cache->vs_const_len = len;
}
static void scene_set_fragment_consts_cached(id<MTLRenderCommandEncoder> enc,
                                             SceneEncoderCache *cache,
                                             const void *p, uint32_t len) {
    if (cache->ps_consts == p && cache->ps_const_len == len) return;
    [enc setFragmentBytes:p length:(NSUInteger)len atIndex:2];
    cache->ps_consts = p;
    cache->ps_const_len = len;
}

static int scene_render_shader_draw(id<MTLRenderCommandEncoder> enc, const TmnfMetalDrawCall *dc,
                                    id<MTLBuffer> scene_vb, NSUInteger vb_offset,
                                    uint32_t scene_w, uint32_t scene_h,
                                    char *log, size_t cap, SceneEncoderCache *cache) {
    const TmnfMetalShaderPipeline *sp = dc->shader;
    if (!sp || sp->vertex_count < 3u) return 0;
    if (sp->fixed_vertex) {
        if (!sp->fixed_vertices) return 0;
    } else if (!sp->vertex_msl || !sp->vertices) {
        return 0;
    }
    id<MTLRenderPipelineState> pipe = nil;
    int fixed_fragment = 1;
    if (!scene_shader_pipeline(sp, dc, &pipe, &fixed_fragment, log, cap)) return 0;
    size_t vbytes = sp->fixed_vertex
                        ? (size_t)sp->vertex_count * sizeof(TmnfMetalVertex)
                        : (size_t)sp->vertex_count * (size_t)sp->input_count * 16u;
    if (vbytes == 0u || !scene_vb) {
        scene_log(log, cap, "Metal shader FAIL: vertex buffer");
        return 0;
    }
    [enc setVertexBuffer:scene_vb offset:vb_offset atIndex:0];
    static float zero_consts[256 * 4];
    if (sp->vs_constants && sp->vs_constant_count > 0u) {
        uint32_t cnt = sp->vs_constant_count > 256u ? 256u : sp->vs_constant_count;
        scene_set_vertex_consts_cached(enc, cache, sp->vs_constants, cnt * 16u);
    } else {
        scene_set_vertex_consts_cached(enc, cache, zero_consts, (uint32_t)sizeof(zero_consts));
    }
    for (uint32_t i = 0u; i < 4u; i++) {
        if (!(sp->vertex_sampler_mask & (1u << i))) continue;
        int cube_slot = (sp->vertex_cube_mask & (1u << i)) != 0u;
        id<MTLTexture> tex = nil;
        if (cube_slot) {
            if (sp->vertex_textures[i].is_cube) tex = scene_shader_texture(&sp->vertex_textures[i]);
            if (!tex) tex = g_scene_white_cube;
        } else {
            tex = scene_shader_texture(&sp->vertex_textures[i]);
            if (!tex) tex = g_scene_white;
        }
        uint32_t state = sp->vertex_textures[i].sampler_state;
        if (state == 0u) state = TMNF_SAMPLER_PACK(1u, 1u, 2u, 1u);
        int has_mips = scene_texture_level_count(&sp->vertex_textures[i]) > 1u ? 1 : 0;
        id<MTLSamplerState> samp = scene_shader_sampler(state, has_mips, sp->vertex_textures[i].is_depth ? 1 : 0);
        scene_set_vertex_sampler_cached(enc, cache, i, samp);
        scene_set_vertex_texture_cached(enc, cache, i, tex);
    }
    scene_set_pipeline_cached(enc, cache, pipe);
    scene_apply_encoder_state(enc, dc, scene_w, scene_h, cache);
    if (fixed_fragment) {
        scene_bind_fixed_pixel(enc, &sp->fixed_pixel, sp->fragment_textures, cache);
    } else {
        for (uint32_t i = 0u; i < 16u; i++) {
            if (!(sp->fragment_sampler_mask & (1u << i))) continue;
            int cube_slot = (sp->fragment_cube_mask & (1u << i)) != 0u;
            id<MTLTexture> tex = nil;
            if (cube_slot) {
                if (sp->fragment_textures[i].is_cube) tex = scene_shader_texture(&sp->fragment_textures[i]);
                if (!tex) tex = g_scene_white_cube;
            } else {
                tex = scene_shader_texture(&sp->fragment_textures[i]);
                if (!tex) tex = g_scene_white;
            }
            scene_set_fragment_texture_cached(enc, cache, i, tex);
            uint32_t state = sp->fragment_textures[i].sampler_state;
            if (state == 0u) state = TMNF_SAMPLER_PACK(1u, 1u, 2u, 1u);
            int has_mips = scene_texture_level_count(&sp->fragment_textures[i]) > 1u ? 1 : 0;
            id<MTLSamplerState> samp = scene_shader_sampler(state, has_mips, sp->fragment_textures[i].is_depth ? 1 : 0);
            scene_set_fragment_sampler_cached(enc, cache, i, samp);
        }
        if (sp->ps_constants && sp->ps_constant_count > 0u) {
            uint32_t cnt = sp->ps_constant_count > 224u ? 224u : sp->ps_constant_count;
            scene_set_fragment_consts_cached(enc, cache, sp->ps_constants, cnt * 16u);
        } else {
            scene_set_fragment_consts_cached(enc, cache, zero_consts, 224u * 16u);
        }
        float fog[4] = { dc->fog_color[0], dc->fog_color[1], dc->fog_color[2], dc->fog_color[3] };
        float alphaParams[4] = { dc->alpha_ref, dc->alpha_test ? 1.0f : 0.0f, (float)dc->alpha_func, 0.0f };
        if (!cache->fog_valid || memcmp(cache->fog, fog, sizeof(fog)) != 0) {
            [enc setFragmentBytes:fog length:sizeof(fog) atIndex:3];
            memcpy(cache->fog, fog, sizeof(fog));
            cache->fog_valid = 1;
        }
        if (!cache->alpha_valid || memcmp(cache->alpha, alphaParams, sizeof(alphaParams)) != 0) {
            [enc setFragmentBytes:alphaParams length:sizeof(alphaParams) atIndex:4];
            memcpy(cache->alpha, alphaParams, sizeof(alphaParams));
            cache->alpha_valid = 1;
        }
    }
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:sp->vertex_count];
    return 1;
}

static int scene_get_targets(uint32_t slot, uint32_t w, uint32_t h, id<MTLTexture> *out_color, id<MTLTexture> *out_depth) {
    SceneTargetSlot *t = &g_scene_targets[slot];
    if (t->color && t->depth && t->w == w && t->h == h) {
        *out_color = (__bridge id<MTLTexture>)t->color;
        *out_depth = (__bridge id<MTLTexture>)t->depth;
        return 1;
    }
    if (t->color) { scene_release_cached_object(t->color); t->color = NULL; }
    if (t->depth) { scene_release_cached_object(t->depth); t->depth = NULL; }
    t->w = t->h = 0u;
    MTLTextureDescriptor *desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                    width:w
                                                                                   height:h
                                                                                mipmapped:NO];
    desc.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    desc.storageMode = MTLStorageModePrivate;
    id<MTLTexture> color = [g_scene_device newTextureWithDescriptor:desc];
    if (!color) return 0;
    MTLTextureDescriptor *depthDesc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float_Stencil8
                                                                                         width:w
                                                                                        height:h
                                                                                     mipmapped:NO];
    depthDesc.usage = MTLTextureUsageRenderTarget;
    depthDesc.storageMode = MTLStorageModePrivate;
    id<MTLTexture> depth = [g_scene_device newTextureWithDescriptor:depthDesc];
    if (!depth) return 0;
    t->w = w;
    t->h = h;
    t->color = (__bridge_retained void *)color;
    t->depth = (__bridge_retained void *)depth;
    *out_color = color;
    *out_depth = depth;
    return 1;
}

static MTLRenderPassDescriptor *scene_pass_descriptor(id<MTLTexture> color, uint32_t color_slice,
                                                      id<MTLTexture> depth,
                                                      BOOL clear_color, MTLClearColor ccol,
                                                      BOOL clear_depth, double cz,
                                                      BOOL clear_stencil, uint32_t cs,
                                                      id<MTLBuffer> vis_buf) {
    MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
    rp.colorAttachments[0].texture = color;
    rp.colorAttachments[0].slice = (NSUInteger)color_slice;
    rp.colorAttachments[0].loadAction = clear_color ? MTLLoadActionClear : MTLLoadActionLoad;
    rp.colorAttachments[0].storeAction = MTLStoreActionStore;
    rp.colorAttachments[0].clearColor = ccol;
    rp.depthAttachment.texture = depth;
    rp.depthAttachment.loadAction = clear_depth ? MTLLoadActionClear : MTLLoadActionLoad;
    rp.depthAttachment.storeAction = MTLStoreActionStore;
    rp.depthAttachment.clearDepth = cz;
    rp.stencilAttachment.texture = depth;
    rp.stencilAttachment.loadAction = clear_stencil ? MTLLoadActionClear : MTLLoadActionLoad;
    rp.stencilAttachment.storeAction = MTLStoreActionStore;
    rp.stencilAttachment.clearStencil = cs;
    rp.visibilityResultBuffer = vis_buf;
    return rp;
}

/* Per-frame bookkeeping of color targets (texture + cube slice) and depth
 * targets already initialized by a pass, so later passes on the same target
 * load instead of clearing. */
#define SCENE_SEEN_MAX 96u
static int scene_seen_color(void *const *texs, const uint32_t *slices, uint32_t n,
                            id<MTLTexture> tex, uint32_t slice) {
    void *key = (__bridge void *)tex;
    for (uint32_t i = 0u; i < n; i++)
        if (texs[i] == key && slices[i] == slice) return 1;
    return 0;
}
static void scene_mark_color(void **texs, uint32_t *slices, uint32_t *n,
                             id<MTLTexture> tex, uint32_t slice) {
    if (*n >= SCENE_SEEN_MAX) return;
    texs[*n] = (__bridge void *)tex;
    slices[*n] = slice;
    (*n)++;
}
static int scene_seen_depth(void *const *texs, uint32_t n, id<MTLTexture> tex) {
    void *key = (__bridge void *)tex;
    for (uint32_t i = 0u; i < n; i++)
        if (texs[i] == key) return 1;
    return 0;
}
static void scene_mark_depth(void **texs, uint32_t *n, id<MTLTexture> tex) {
    if (*n >= SCENE_SEEN_MAX) return;
    texs[*n] = (__bridge void *)tex;
    (*n)++;
}

int tmnf_metal_render_scene(const TmnfMetalScene *scene, uint8_t *readback_rgba,
                            size_t readback_cap, char *log, size_t log_cap) {
    if (log && log_cap > 0u) log[0] = '\0';
    uint64_t render_started_us = scene_now_us();
    if (!scene || scene->width == 0u || scene->height == 0u) {
        scene_log(log, log_cap, "Metal scene FAIL: bad size");
        return 0;
    }
    if (!scene_init(log, log_cap)) return 0;
    /* 0.16.46: render into a rotating frame slot and do not wait for the GPU
     * on the ordinary present path. The game thread copies the next frame's
     * vertices into the next slot while the GPU draws the previous ones; a
     * slot is only waited on when it comes around again four frames later.
     * Readback captures still wait so the pixels are ready to copy. */
    uint32_t slot = g_scene_frame_next % SCENE_TARGET_SLOTS;
    id<MTLCommandBuffer> prev_cmd = g_scene_frame_cmd[slot];
    if (prev_cmd) {
        if (prev_cmd.status != MTLCommandBufferStatusCompleted &&
            prev_cmd.status != MTLCommandBufferStatusError) {
            uint64_t wait_started = scene_now_us();
            [prev_cmd waitUntilCompleted];
            uint64_t wait_ended = scene_now_us();
            if (wait_ended >= wait_started) g_scene_wait_us_total += wait_ended - wait_started;
        }
        g_scene_frame_cmd[slot] = nil;
        if (prev_cmd.status == MTLCommandBufferStatusError) {
            scene_log(log, log_cap, "Metal scene FAIL: command buffer: %s",
                      [[prev_cmd.error localizedDescription] UTF8String]);
            uint32_t drained_count = 0u;
            (void)scene_take_slot_occlusion(slot, NULL, 0u, &drained_count);
            g_scene_frame_next++;
            return 0;
        }
    }
    {
        /* Also drains a slot whose command buffer was not stored (readback
         * captures) so its query results are not dropped when the slot is
         * reused. */
        uint32_t drained_count = 0u;
        (void)scene_take_slot_occlusion(slot, NULL, 0u, &drained_count);
    }
    /* 0.16.44: pack every draw's vertices into one shared buffer for the whole
     * scene. The old loop allocated a new MTLBuffer per draw (400+ per race
     * frame) and copied the same data into each one. */
    size_t total_vb_bytes = 0u;
    for (uint32_t i = 0u; i < scene->draw_count; i++) {
        const TmnfMetalDrawCall *dc = &scene->draws[i];
        if (dc->is_clear) continue;
        size_t add = 0u;
        if (dc->shader) {
            if (dc->shader->vertex_count < 3u) continue;
            add = dc->shader->fixed_vertex
                      ? (size_t)dc->shader->vertex_count * sizeof(TmnfMetalVertex)
                      : (size_t)dc->shader->vertex_count * (size_t)dc->shader->input_count * 16u;
        } else {
            if (!dc->vertices || dc->vertex_count < 3u) continue;
            add = (size_t)dc->vertex_count * sizeof(TmnfMetalVertex);
        }
        if (add > (size_t)-1 - total_vb_bytes) {
            scene_log(log, log_cap, "Metal scene FAIL: vertex buffer size overflow");
            return 0;
        }
        total_vb_bytes += add;
    }
    uint8_t *vb_host = NULL;
    id<MTLBuffer> frame_vb = nil;
    if (total_vb_bytes > 0u) {
        if (!g_scene_frame_vb[slot] || g_scene_frame_vb_cap[slot] < total_vb_bytes) {
            size_t cap = g_scene_frame_vb_cap[slot] ? g_scene_frame_vb_cap[slot] : (1u << 20);
            while (cap < total_vb_bytes) {
                if (cap > ((size_t)-1) / 2u) { cap = total_vb_bytes; break; }
                cap *= 2u;
            }
            id<MTLBuffer> nb = [g_scene_device newBufferWithLength:cap
                                                           options:MTLResourceStorageModeShared];
            if (!nb) { scene_log(log, log_cap, "Metal scene FAIL: vertex buffer"); return 0; }
            g_scene_frame_vb[slot] = nb;
            g_scene_frame_vb_cap[slot] = cap;
        }
        frame_vb = g_scene_frame_vb[slot];
        vb_host = (uint8_t *)frame_vb.contents;
        if (!vb_host) { scene_log(log, log_cap, "Metal scene FAIL: vertex buffer"); return 0; }
    }
    id<MTLTexture> target = nil;
    id<MTLTexture> depthTex = nil;
    if (!scene_get_targets(slot, scene->width, scene->height, &target, &depthTex)) {
        scene_log(log, log_cap, "Metal scene FAIL: render target");
        return 0;
    }
    SceneTargetSlot *ts = &g_scene_targets[slot];
    ts->vis_pending = 0u;
    ts->vis_draws = 0u;
    ts->occ_count = 0u;
    uint32_t occ_count = 0u;
    id<MTLBuffer> vis_buf = nil;
    if (scene->occlusion_count > 0u && scene->occlusion_queries && scene->occlusion_serials) {
        occ_count = scene->occlusion_count > SCENE_OCC_MAX ? SCENE_OCC_MAX : scene->occlusion_count;
        for (uint32_t q = 0u; q < occ_count; q++) {
            ts->occ_objs[q] = scene->occlusion_queries[q];
            ts->occ_serials[q] = scene->occlusion_serials[q];
        }
        uint32_t tracked = scene->draw_count > SCENE_VIS_MAX_DRAWS ? SCENE_VIS_MAX_DRAWS : scene->draw_count;
        for (uint32_t i = 0u; i < tracked; i++) {
            uint32_t q = scene->draws[i].occlusion_query;
            ts->vis_draw_query[i] = (q >= 1u && q <= occ_count) ? (uint16_t)q : 0u;
        }
        ts->vis_draws = tracked;
        ts->occ_count = occ_count;
        if (tracked > 0u) {
            NSUInteger need = (NSUInteger)tracked * 8u;
            if (!ts->visibility || ts->vis_cap < need) {
                id<MTLBuffer> nb = [g_scene_device newBufferWithLength:need options:MTLResourceStorageModeShared];
                if (nb) {
                    if (ts->visibility) scene_release_cached_object(ts->visibility);
                    ts->visibility = (__bridge_retained void *)nb;
                    ts->vis_cap = (uint32_t)need;
                }
            }
            if (ts->visibility) {
                vis_buf = (__bridge id<MTLBuffer>)ts->visibility;
                if (vis_buf.contents) memset(vis_buf.contents, 0, need);
            }
        }
    }
    id<MTLCommandBuffer> cmd = [g_scene_queue commandBuffer];
    SceneEncoderCache cache;
    memset(&cache, 0, sizeof(cache));
    id<MTLTexture> cur_color = nil;
    id<MTLTexture> cur_depth = nil;
    id<MTLRenderCommandEncoder> enc = nil;
    uint32_t cur_target = 0u;
    uint32_t cur_slice = 0u;
    int have_target = 0;
    uint32_t cur_occ = 0u;
    void *seen_colors[SCENE_SEEN_MAX];
    uint32_t seen_color_slices[SCENE_SEEN_MAX];
    uint32_t seen_color_count = 0u;
    void *seen_depths[SCENE_SEEN_MAX];
    uint32_t seen_depth_count = 0u;
    uint32_t triangles = 0u;
    size_t vb_cursor = 0u;
    for (uint32_t i = 0u; i < scene->draw_count; i++) {
        const TmnfMetalDrawCall *dc = &scene->draws[i];
        /* 0.16.60: every draw/clear carries its D3D9 render target (2D or
         * cube face), its depth-stencil target and its backbuffer fallback.
         * Off-screen targets come from the persistent RT cache; 0 is the
         * frame slot's backbuffer. A target switch ends the current pass and
         * opens a pass on the new target, keeping earlier draws. */
        uint32_t want_target = dc->rt_obj;
        uint32_t want_face = dc->rt_face;
        uint32_t pass_w = want_target ? dc->rt_w : scene->width;
        uint32_t pass_h = want_target ? dc->rt_h : scene->height;
        id<MTLTexture> want_color = nil;
        id<MTLTexture> want_default_depth = nil;
        id<MTLTexture> want_depth = nil;
        uint32_t want_slice = 0u;
        if (want_target == 0u) {
            want_color = target;
            want_default_depth = depthTex;
        } else {
            int is_cube = (want_face != 0xFFFFFFFFu);
            if (!scene_rt_get(want_target, pass_w, pass_h,
                              is_cube ? SCENE_RT_CUBE : SCENE_RT_COLOR2D,
                              &want_color, &want_default_depth, 1) ||
                !want_color) {
                if (dc->is_clear) continue;
                want_target = 0u;
                want_face = 0xFFFFFFFFu;
                pass_w = scene->width;
                pass_h = scene->height;
                want_color = target;
                want_default_depth = depthTex;
            } else if (is_cube) {
                want_slice = (want_face <= 5u) ? want_face : 0u;
            }
        }
        want_depth = want_default_depth;
        if (dc->ds_obj != 0u) {
            id<MTLTexture> dtex = nil;
            uint32_t dw = dc->ds_w ? dc->ds_w : pass_w;
            uint32_t dh = dc->ds_h ? dc->ds_h : pass_h;
            if (scene_rt_get(dc->ds_obj, dw, dh, SCENE_RT_DEPTH, NULL, &dtex, 1) && dtex)
                want_depth = dtex;
        }
        if (!want_color || !want_depth) {
            if (dc->is_clear) continue;
            want_target = 0u;
            want_face = 0xFFFFFFFFu;
            want_slice = 0u;
            pass_w = scene->width;
            pass_h = scene->height;
            want_color = target;
            want_depth = depthTex;
        }
        int color_seen = scene_seen_color(seen_colors, seen_color_slices, seen_color_count,
                                          want_color, want_slice);
        int depth_seen = scene_seen_depth(seen_depths, seen_depth_count, want_depth);
        if (dc->is_clear) {
            if (dc->clear_flags == 0u) continue;
            if (enc) { [enc endEncoding]; enc = nil; }
            uint32_t cc = dc->clear_color;
            MTLClearColor ccol = MTLClearColorMake(
                (double)((cc >> 16) & 0xFFu) / 255.0,
                (double)((cc >> 8) & 0xFFu) / 255.0,
                (double)(cc & 0xFFu) / 255.0,
                (double)((cc >> 24) & 0xFFu) / 255.0);
            BOOL clear_color = (dc->clear_flags & 1u) != 0u;
            BOOL clear_depth = (dc->clear_flags & 2u) != 0u;
            BOOL clear_stencil = (dc->clear_flags & 4u) != 0u;
            /* The first pass on a target this frame always initializes its
             * depth (and stencil) buffer, and the colour target too: a
             * colour-only D3D9 Clear would otherwise depth-test against an
             * uninitialized or stale depth texture. */
            if (!color_seen) {
                if (!clear_color) {
                    clear_color = YES;
                    if (want_target == 0u) {
                        ccol = MTLClearColorMake(scene->clear_color[0], scene->clear_color[1],
                                                 scene->clear_color[2], scene->clear_color[3]);
                    } else {
                        ccol = MTLClearColorMake(0.0, 0.0, 0.0, 0.0);
                    }
                }
                scene_mark_color(seen_colors, seen_color_slices, &seen_color_count,
                                 want_color, want_slice);
            }
            if (!depth_seen) {
                clear_depth = YES;
                clear_stencil = YES;
                scene_mark_depth(seen_depths, &seen_depth_count, want_depth);
            }
            MTLRenderPassDescriptor *rp2 = scene_pass_descriptor(
                want_color, want_slice, want_depth,
                clear_color, ccol,
                clear_depth, clear_depth && !(dc->clear_flags & 2u) ? 1.0 : (double)dc->clear_z,
                clear_stencil, (dc->clear_flags & 4u) ? (dc->clear_stencil & 0xFFu) : 0u,
                vis_buf);
            enc = [cmd renderCommandEncoderWithDescriptor:rp2];
            if (!enc) { scene_log(log, log_cap, "Metal scene FAIL: clear pass encoder"); return 0; }
            memset(&cache, 0, sizeof(cache));
            cur_color = want_color;
            cur_depth = want_depth;
            cur_target = want_target;
            cur_slice = want_slice;
            have_target = 1;
            cur_occ = 0u;
            continue;
        }
        int skip_draw = 0;
        if (dc->shader) {
            if (dc->shader->vertex_count < 3u ||
                (dc->shader->fixed_vertex ? !dc->shader->fixed_vertices : !dc->shader->vertices))
                skip_draw = 1;
        } else if (!dc->vertices || dc->vertex_count < 3u) {
            skip_draw = 1;
        }
        if (skip_draw) continue;
        if (!have_target || cur_target != want_target || cur_slice != want_slice ||
            cur_color != want_color || cur_depth != want_depth) {
            if (enc) { [enc endEncoding]; enc = nil; }
            BOOL clear_color = color_seen ? NO : YES;
            BOOL clear_depth = depth_seen ? NO : YES;
            MTLClearColor bcol;
            if (want_target == 0u)
                bcol = MTLClearColorMake(scene->clear_color[0], scene->clear_color[1],
                                         scene->clear_color[2], scene->clear_color[3]);
            else
                bcol = MTLClearColorMake(0.0, 0.0, 0.0, 0.0);
            MTLRenderPassDescriptor *rn = scene_pass_descriptor(
                want_color, want_slice, want_depth,
                clear_color, bcol,
                clear_depth, 1.0,
                clear_depth, 0u,
                vis_buf);
            enc = [cmd renderCommandEncoderWithDescriptor:rn];
            if (!enc) { scene_log(log, log_cap, "Metal scene FAIL: encoder"); return 0; }
            memset(&cache, 0, sizeof(cache));
            cur_color = want_color;
            cur_depth = want_depth;
            cur_target = want_target;
            cur_slice = want_slice;
            have_target = 1;
            cur_occ = 0u;
            if (!color_seen)
                scene_mark_color(seen_colors, seen_color_slices, &seen_color_count,
                                 want_color, want_slice);
            if (!depth_seen)
                scene_mark_depth(seen_depths, &seen_depth_count, want_depth);
        }
        if (occ_count > 0u && vis_buf && i < ts->vis_draws) {
            uint32_t want_occ = ts->vis_draw_query[i];
            if (want_occ != cur_occ) {
                if (want_occ)
                    [enc setVisibilityResultMode:MTLVisibilityResultModeCounting offset:(NSUInteger)i * 8u];
                else
                    [enc setVisibilityResultMode:MTLVisibilityResultModeDisabled offset:0];
                cur_occ = want_occ;
            }
        }
        if (dc->shader) {
            size_t vbytes = dc->shader->fixed_vertex
                                ? (size_t)dc->shader->vertex_count * sizeof(TmnfMetalVertex)
                                : (size_t)dc->shader->vertex_count * (size_t)dc->shader->input_count * 16u;
            if (!vb_host || vbytes > total_vb_bytes - vb_cursor) {
                scene_log(log, log_cap, "Metal shader FAIL: vertex buffer");
                [enc endEncoding];
                return 0;
            }
            memcpy(vb_host + vb_cursor,
                   dc->shader->fixed_vertex ? (const void *)dc->shader->fixed_vertices
                                            : (const void *)dc->shader->vertices,
                   vbytes);
            if (!scene_render_shader_draw(enc, dc, frame_vb, (NSUInteger)vb_cursor,
                                          pass_w, pass_h, log, log_cap, &cache)) {
                [enc endEncoding];
                return 0;
            }
            vb_cursor += vbytes;
            triangles += dc->shader->vertex_count / 3u;
            continue;
        }
        size_t vbytes = (size_t)dc->vertex_count * sizeof(TmnfMetalVertex);
        if (!vb_host || vbytes > total_vb_bytes - vb_cursor) {
            scene_log(log, log_cap, "Metal scene FAIL: vertex buffer");
            [enc endEncoding];
            return 0;
        }
        memcpy(vb_host + vb_cursor, dc->vertices, vbytes);
        [enc setVertexBuffer:frame_vb offset:(NSUInteger)vb_cursor atIndex:0];
        vb_cursor += vbytes;
        scene_bind_fixed_pixel(enc, &dc->fixed_pixel, dc->fixed_textures, &cache);
        id<MTLRenderPipelineState> pipe = scene_pipeline(dc, log, log_cap);
        if (!pipe) { [enc endEncoding]; return 0; }
        scene_set_pipeline_cached(enc, &cache, pipe);
        scene_apply_encoder_state(enc, dc, pass_w, pass_h, &cache);
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:dc->vertex_count];
        triangles += dc->vertex_count / 3u;
    }
    if (!enc) {
        MTLClearColor bcol = MTLClearColorMake(scene->clear_color[0], scene->clear_color[1],
                                               scene->clear_color[2], scene->clear_color[3]);
        MTLRenderPassDescriptor *re = scene_pass_descriptor(
            target, 0u, depthTex, YES, bcol, YES, 1.0, YES, 0u, vis_buf);
        enc = [cmd renderCommandEncoderWithDescriptor:re];
    }
    if (enc) [enc endEncoding];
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
    if (rb) {
        /* Readback capture (steady-frame diagnostics/tests): wait for the GPU
         * so the blit destination buffer is ready to copy. */
        [cmd waitUntilCompleted];
        if (cmd.error) {
            scene_log(log, log_cap, "Metal scene FAIL: command buffer: %s",
                      [[cmd.error localizedDescription] UTF8String]);
            ts->vis_pending = 0u;
            g_scene_frame_next++;
            return 0;
        }
        memcpy(readback_rgba, rb.contents, need);
    } else {
        g_scene_frame_cmd[slot] = cmd;
    }
    if (occ_count > 0u) ts->vis_pending = 1u;
    g_scene_frame_next++;
    NSLock *latest_lock = scene_latest_lock();
    [latest_lock lock];
    g_scene_latest = target;
    g_scene_latest_width = scene->width;
    g_scene_latest_height = scene->height;
    g_scene_latest_serial += 1u;
    [latest_lock unlock];
    scene_log(log, log_cap, "Metal scene %ux%u: draws=%u triangles=%u%s",
              scene->width, scene->height, scene->draw_count, triangles,
              rb ? " (readback ok)" : "");
    uint64_t render_ended_us = scene_now_us();
    if (render_ended_us >= render_started_us)
        g_scene_render_us_total += render_ended_us - render_started_us;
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

static int metal_present_latest_to_view_impl(void *mtk_view, char *log, size_t log_cap) {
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
    /* 0.16.46: queue the present pass behind the scene render on the same
     * command queue, so sampling the latest scene texture is ordered after
     * the (now unwaited) scene command buffer without a CPU stall. */
    id<MTLCommandQueue> queue = (g_scene_queue && g_scene_queue.device == device) ? g_scene_queue : g_present_queue;
    id<MTLCommandBuffer> cmd = [queue commandBuffer];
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

int tmnf_metal_present_latest_to_view(void *mtk_view, char *log, size_t log_cap) {
    uint64_t started_us = scene_now_us();
    int ok = metal_present_latest_to_view_impl(mtk_view, log, log_cap);
    uint64_t ended_us = scene_now_us();
    if (ended_us >= started_us)
        __atomic_fetch_add(&g_metal_view_present_us_total, ended_us - started_us, __ATOMIC_RELAXED);
    return ok;
}
