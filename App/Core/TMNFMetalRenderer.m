#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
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
static id<MTLTexture> g_scene_white = nil;

static void scene_log(char *log, size_t cap, const char *fmt, ...) {
    if (!log || cap == 0u) return;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(log, cap, fmt, ap);
    va_end(ap);
}

static int scene_init(char *log, size_t cap) {
    if (g_scene_device && g_scene_queue && g_scene_vs && g_scene_ps && g_scene_vd && g_scene_white) return 1;
    g_scene_device = MTLCreateSystemDefaultDevice();
    if (!g_scene_device) { scene_log(log, cap, "Metal scene FAIL: no device"); return 0; }
    g_scene_queue = [g_scene_device newCommandQueue];
    if (!g_scene_queue) { scene_log(log, cap, "Metal scene FAIL: no command queue"); return 0; }
    NSString *src =
        @"#include <metal_stdlib>\n"
        "using namespace metal;\n"
        "struct VIn { float4 pos [[attribute(0)]]; float2 uv [[attribute(1)]]; float4 color [[attribute(2)]]; };\n"
        "struct VOut { float4 pos [[position]]; float2 uv; float4 color; };\n"
        "vertex VOut tmnf_scene_vertex(const device VIn *verts [[buffer(0)]], uint vid [[vertex_id]]) {\n"
        "  VOut o; o.pos = verts[vid].pos; o.uv = verts[vid].uv; o.color = verts[vid].color; return o;\n"
        "}\n"
        "fragment float4 tmnf_scene_fragment(VOut in [[stage_in]], texture2d<float> tex [[texture(0)]], sampler samp [[sampler(0)]], constant float4 &factor [[buffer(0)]], constant uint &hasTex [[buffer(1)]]) {\n"
        "  float4 c = in.color;\n"
        "  if (hasTex != 0u) c *= tex.sample(samp, in.uv);\n"
        "  c *= factor;\n"
        "  return c;\n"
        "}\n";
    NSError *error = nil;
    g_scene_library = [g_scene_device newLibraryWithSource:src options:nil error:&error];
    if (!g_scene_library) {
        scene_log(log, cap, "Metal scene FAIL: shader compile: %s", error ? [[error localizedDescription] UTF8String] : "unknown");
        return 0;
    }
    g_scene_vs = [g_scene_library newFunctionWithName:@"tmnf_scene_vertex"];
    g_scene_ps = [g_scene_library newFunctionWithName:@"tmnf_scene_fragment"];
    if (!g_scene_vs || !g_scene_ps) { scene_log(log, cap, "Metal scene FAIL: shader functions missing"); return 0; }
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
    g_scene_pipelines = [NSMutableDictionary dictionary];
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

static id<MTLRenderPipelineState> scene_pipeline(uint32_t blend_state, char *log, size_t cap) {
    NSNumber *key = @(blend_state);
    id<MTLRenderPipelineState> pipe = g_scene_pipelines[key];
    if (pipe) return pipe;
    MTLRenderPipelineDescriptor *pd = [[MTLRenderPipelineDescriptor alloc] init];
    pd.vertexFunction = g_scene_vs;
    pd.fragmentFunction = g_scene_ps;
    pd.vertexDescriptor = g_scene_vd;
    pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
    if (blend_state & TMNF_BLEND_ENABLE) {
        MTLRenderPipelineColorAttachmentDescriptor *ca = pd.colorAttachments[0];
        ca.blendingEnabled = YES;
        ca.sourceRGBBlendFactor = scene_blend_factor((blend_state >> TMNF_BLEND_SRC_SHIFT) & 0xFu);
        ca.destinationRGBBlendFactor = scene_blend_factor((blend_state >> TMNF_BLEND_DST_SHIFT) & 0xFu);
        ca.sourceAlphaBlendFactor = scene_blend_factor((blend_state >> TMNF_BLEND_SRCALPHA_SHIFT) & 0xFu);
        ca.destinationAlphaBlendFactor = scene_blend_factor((blend_state >> TMNF_BLEND_DSTALPHA_SHIFT) & 0xFu);
        ca.rgbBlendOperation = MTLBlendOperationAdd;
        ca.alphaBlendOperation = MTLBlendOperationAdd;
    }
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
        if (!dc->vertices || dc->vertex_count < 3u) continue;
        id<MTLBuffer> vb = [g_scene_device newBufferWithBytes:dc->vertices
                                                       length:(NSUInteger)dc->vertex_count * sizeof(TmnfMetalVertex)
                                                      options:MTLResourceStorageModeShared];
        if (!vb) { scene_log(log, log_cap, "Metal scene FAIL: vertex buffer"); return 0; }
        [enc setVertexBuffer:vb offset:0 atIndex:0];
        id<MTLTexture> tex = g_scene_white;
        uint32_t has_tex = 0u;
        if (dc->has_texture && dc->texture_rgba && dc->texture_width > 0u && dc->texture_height > 0u) {
            MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                           width:dc->texture_width
                                                                                          height:dc->texture_height
                                                                                       mipmapped:NO];
            td.usage = MTLTextureUsageShaderRead;
            td.storageMode = MTLStorageModeShared;
            id<MTLTexture> t = [g_scene_device newTextureWithDescriptor:td];
            if (t) {
                [t replaceRegion:MTLRegionMake2D(0, 0, dc->texture_width, dc->texture_height)
                     mipmapLevel:0
                       withBytes:dc->texture_rgba
                     bytesPerRow:dc->texture_width * 4u];
                tex = t;
                has_tex = 1u;
            }
        }
        [enc setFragmentTexture:tex atIndex:0];
        MTLSamplerDescriptor *sd = [[MTLSamplerDescriptor alloc] init];
        sd.magFilter = TMNF_SAMPLER_MAG(dc->sampler_state) >= 2u ? MTLSamplerMinMagFilterLinear : MTLSamplerMinMagFilterNearest;
        sd.minFilter = TMNF_SAMPLER_MIN(dc->sampler_state) >= 2u ? MTLSamplerMinMagFilterLinear : MTLSamplerMinMagFilterNearest;
        sd.mipFilter = MTLSamplerMipFilterNotMipmapped;
        sd.sAddressMode = scene_address_mode(TMNF_SAMPLER_ADDRU(dc->sampler_state));
        sd.tAddressMode = scene_address_mode(TMNF_SAMPLER_ADDRV(dc->sampler_state));
        id<MTLSamplerState> samp = [g_scene_device newSamplerStateWithDescriptor:sd];
        if (samp) [enc setFragmentSamplerState:samp atIndex:0];
        id<MTLRenderPipelineState> pipe = scene_pipeline(dc->blend_state, log, log_cap);
        if (!pipe) return 0;
        [enc setRenderPipelineState:pipe];
        float vx = dc->viewport[0], vy = dc->viewport[1], vw = dc->viewport[2], vh = dc->viewport[3];
        if (vw <= 0.0f) vw = (float)scene->width;
        if (vh <= 0.0f) vh = (float)scene->height;
        MTLViewport vp = { vx, vy, vw, vh, 0.0, 1.0 };
        [enc setViewport:vp];
        float tf[4] = { dc->texture_factor[0], dc->texture_factor[1], dc->texture_factor[2], dc->texture_factor[3] };
        [enc setFragmentBytes:tf length:sizeof(tf) atIndex:0];
        [enc setFragmentBytes:&has_tex length:sizeof(has_tex) atIndex:1];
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
    scene_log(log, log_cap, "Metal scene %ux%u: draws=%u triangles=%u%s",
              scene->width, scene->height, scene->draw_count, triangles,
              rb ? " (readback ok)" : "");
    return 1;
}
