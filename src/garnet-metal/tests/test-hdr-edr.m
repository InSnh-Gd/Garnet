// test-hdr-edr.m: macOS Metal fixture verifying 10-bit BGR10A2Unorm ramp precision,
// unclamped RGBA16Float EDR 1.0/2.0/4.0 nit blocks, GPU Compute-PQ vs CPU ST.2084 oracle (<= 1 LSB),
// and CAMetalLayer/NSScreen EDR headroom contract.
// Build/run on macOS via:
//   bash run-metal-test.sh --quartz --appkit --iokit test-hdr-edr <out-dir> [-- --present]
#import <AppKit/AppKit.h>
#import <CoreGraphics/CoreGraphics.h>
#import <Foundation/Foundation.h>
#import <IOSurface/IOSurface.h>
#import <Metal/Metal.h>
#import <QuartzCore/CAMetalLayer.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "garnet_hdr_pq.h"

static unsigned g_checks, g_fails;

#define CHECK(name, cond) do { \
    g_checks++; \
    if (!(cond)) { \
        g_fails++; \
        fprintf(stderr, "HDR_EDR_FAIL [%s:%d] %s\n", __FILE__, __LINE__, (name)); \
    } \
} while (0)

static NSString *const kHdrEdrShaderSrc =
    @"#include <metal_stdlib>\n"
     "using namespace metal;\n"
     "struct QuadOut { float4 pos [[position]]; float2 uv; };\n"
     "vertex QuadOut hdr_quad_vs(uint vid [[vertex_id]]) {\n"
     "    const float2 p[3] = { float2(-1.0, -1.0), float2(3.0, -1.0), float2(-1.0, 3.0) };\n"
     "    QuadOut o; o.pos = float4(p[vid], 0.0, 1.0); o.uv = p[vid] * 0.5 + 0.5; return o;\n"
     "}\n"
     "fragment float4 ramp10_fs(QuadOut in [[stage_in]]) {\n"
     "    uint x = min(uint(in.pos.x), 1023u);\n"
     "    float v = float(x) / 1023.0;\n"
     "    return float4(v, v, v, 1.0);\n"
     "}\n"
     "fragment float4 edr_blocks_fs(QuadOut in [[stage_in]]) {\n"
     "    uint x = uint(in.pos.x);\n"
     "    float v = (x < 64u) ? 0.0 : (x < 128u) ? 1.0 : (x < 192u) ? 2.0 : (x < 256u) ? 4.0 : 60.0;\n"
     "    return float4(v, v, v, 1.0);\n"
     "}\n"
     "struct HdrPqPC {\n"
     "    uint width, height, srcPitchBytes, dstPitchBytes, mode;\n"
     "    float refWhiteNits;\n"
     "    uint srcOffsetBytes, reserved;\n"
     "    float4 matRow0, matRow1, matRow2;\n"
     "};\n"
     "kernel void compute_pq_kernel(const device uint *src [[buffer(0)]],\n"
     "                              device uint *dst [[buffer(1)]],\n"
     "                              constant HdrPqPC &pc [[buffer(2)]],\n"
     "                              uint2 gid [[thread_position_in_grid]]) {\n"
     "    if (gid.x >= pc.width || gid.y >= pc.height) return;\n"
     "    uint rowBase = (pc.srcOffsetBytes >> 2u) + gid.y * (pc.srcPitchBytes >> 2u);\n"
     "    float3 rgb;\n"
     "    if (pc.mode == 0u) {\n"
     "        uint idx = rowBase + (gid.x << 1u);\n"
     "        half2 rg = as_type<half2>(src[idx]);\n"
     "        half2 ba = as_type<half2>(src[idx + 1u]);\n"
     "        rgb = float3(float(rg.x), float(rg.y), float(ba.x));\n"
     "    } else {\n"
     "        uint px = src[rowBase + gid.x];\n"
     "        rgb = (float3(float((px >> 20u) & 0x3FFu),\n"
     "                      float((px >> 10u) & 0x3FFu),\n"
     "                      float( px         & 0x3FFu)) - float3(384.0)) / float3(511.0);\n"
     "    }\n"
     "    float3 bt2020 = float3(dot(pc.matRow0.xyz, rgb), dot(pc.matRow1.xyz, rgb), dot(pc.matRow2.xyz, rgb));\n"
     "    float3 nits = bt2020 * pc.refWhiteNits;\n"
     "    const float m1 = 2610.0 / 16384.0;\n"
     "    const float m2 = (2523.0 / 4096.0) * 128.0;\n"
     "    const float c1 = 3424.0 / 4096.0;\n"
     "    const float c2 = (2413.0 / 4096.0) * 32.0;\n"
     "    const float c3 = (2392.0 / 4096.0) * 32.0;\n"
     "    float3 safeY = clamp(nits * 0.0001, float3(1e-30), float3(1.0));\n"
     "    float3 ym1 = pow(safeY, float3(m1));\n"
     "    float3 pq = clamp(pow((float3(c1) + c2 * ym1) / (float3(1.0) + c3 * ym1), float3(m2)), float3(0.0), float3(1.0));\n"
     "    pq = select(pq, float3(1.0), nits >= float3(10000.0));\n"
     "    pq = select(float3(0.0), pq, nits > float3(0.0));\n"
     "    uint3 q10 = min(uint3(pq * 1023.0 + 0.5), uint3(1023u));\n"
     "    dst[gid.y * (pc.dstPitchBytes >> 2u) + gid.x] = (3u << 30u) | (q10.x << 20u) | (q10.y << 10u) | q10.z;\n"
     "}\n";

static void run_10bit_ramp_test(id<MTLDevice> dev, id<MTLCommandQueue> q, id<MTLLibrary> lib) {
    NSError *err = nil;
    MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
    rpd.vertexFunction = [lib newFunctionWithName:@"hdr_quad_vs"];
    rpd.fragmentFunction = [lib newFunctionWithName:@"ramp10_fs"];
    rpd.colorAttachments[0].pixelFormat = MTLPixelFormatBGR10A2Unorm;
    id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rpd error:&err];
    CHECK("10-bit BGR10A2Unorm pipeline created", pso != nil && err == nil);
    if (!pso) return;

    IOSurfaceRef surf = IOSurfaceCreate((__bridge CFDictionaryRef)@{
        (id)kIOSurfaceWidth: @1024, (id)kIOSurfaceHeight: @16,
        (id)kIOSurfaceBytesPerElement: @4, (id)kIOSurfaceBytesPerRow: @4096,
        (id)kIOSurfaceAllocSize: @65536, (id)kIOSurfacePixelFormat: @(RDNA4S_FOURCC_L10R),
    });
    CHECK("10-bit l10r IOSurface created", surf != NULL);
    if (!surf) return;

    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGR10A2Unorm
                                                                                  width:1024 height:16 mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    id<MTLTexture> tex = [dev newTextureWithDescriptor:td iosurface:surf plane:0];
    CHECK("10-bit l10r IOSurface texture created", tex != nil);
    if (!tex) { CFRelease(surf); return; }

    id<MTLCommandBuffer> cb = [q commandBuffer];
    MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
    rp.colorAttachments[0].texture = tex;
    rp.colorAttachments[0].loadAction = MTLLoadActionClear;
    rp.colorAttachments[0].storeAction = MTLStoreActionStore;
    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
    [enc setRenderPipelineState:pso];
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [enc endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    CHECK("10-bit ramp CB completed", cb.status == MTLCommandBufferStatusCompleted && cb.error == nil);

    uint32_t row[1024];
    memset(row, 0, sizeof row);
    [tex getBytes:row bytesPerRow:4096 fromRegion:MTLRegionMake2D(0, 8, 1024, 1) mipmapLevel:0];
    uint8_t seen[1024] = { 0 };
    unsigned bad = 0;
    for (uint32_t x = 0; x < 1024u; x++) {
        uint32_t r = (row[x] >> 20) & 0x3FFu;
        uint32_t g = (row[x] >> 10) & 0x3FFu;
        uint32_t b =  row[x]        & 0x3FFu;
        if (abs((int)r - (int)x) > 1 || abs((int)g - (int)x) > 1 || abs((int)b - (int)x) > 1) bad++;
        seen[r] = 1;
    }
    unsigned distinct = 0;
    for (unsigned i = 0; i < 1024u; i++) distinct += seen[i];
    CHECK("10-bit ramp preserves 1024 distinct levels without 8-bit banding", bad == 0 && distinct >= 1020u);
    printf("HDR_EDR_10BIT_RAMP distinct=%u bad=%u\n", distinct, bad);
    CFRelease(surf);
}

static void run_edr_blocks_test(id<MTLDevice> dev, id<MTLCommandQueue> q, id<MTLLibrary> lib) {
    NSError *err = nil;
    MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
    rpd.vertexFunction = [lib newFunctionWithName:@"hdr_quad_vs"];
    rpd.fragmentFunction = [lib newFunctionWithName:@"edr_blocks_fs"];
    rpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA16Float;
    id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rpd error:&err];
    CHECK("RGBA16Float EDR pipeline created", pso != nil && err == nil);
    if (!pso) return;

    IOSurfaceRef surf = IOSurfaceCreate((__bridge CFDictionaryRef)@{
        (id)kIOSurfaceWidth: @320, (id)kIOSurfaceHeight: @16,
        (id)kIOSurfaceBytesPerElement: @8, (id)kIOSurfaceBytesPerRow: @2560,
        (id)kIOSurfaceAllocSize: @40960, (id)kIOSurfacePixelFormat: @(RDNA4S_FOURCC_RGHA),
    });
    CHECK("RGBA16Float RGhA IOSurface created", surf != NULL);
    if (!surf) return;
    IOSurfaceSetValue(surf, kIOSurfaceColorSpace, kCGColorSpaceExtendedLinearDisplayP3);

    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA16Float
                                                                                  width:320 height:16 mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    id<MTLTexture> tex = [dev newTextureWithDescriptor:td iosurface:surf plane:0];
    CHECK("RGBA16Float RGhA texture created", tex != nil);
    if (!tex) { CFRelease(surf); return; }

    id<MTLCommandBuffer> cb = [q commandBuffer];
    MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
    rp.colorAttachments[0].texture = tex;
    rp.colorAttachments[0].loadAction = MTLLoadActionClear;
    rp.colorAttachments[0].storeAction = MTLStoreActionStore;
    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
    [enc setRenderPipelineState:pso];
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [enc endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    CHECK("EDR blocks CB completed", cb.status == MTLCommandBufferStatusCompleted && cb.error == nil);

    uint16_t row[320 * 4];
    memset(row, 0, sizeof row);
    [tex getBytes:row bytesPerRow:2560 fromRegion:MTLRegionMake2D(0, 8, 320, 1) mipmapLevel:0];
    const float expected[5] = { 0.0f, 1.0f, 2.0f, 4.0f, 60.0f };
    const unsigned xs[5] = { 32u, 96u, 160u, 224u, 288u };
    unsigned bad = 0;
    for (unsigned b = 0; b < 5u; b++) {
        float r = garnet_hdr_f16_to_f32(row[xs[b] * 4u + 0u]);
        float g = garnet_hdr_f16_to_f32(row[xs[b] * 4u + 1u]);
        float bl = garnet_hdr_f16_to_f32(row[xs[b] * 4u + 2u]);
        if (fabsf(r - expected[b]) > 1e-2f || fabsf(g - expected[b]) > 1e-2f || fabsf(bl - expected[b]) > 1e-2f)
            bad++;
    }
    CHECK("EDR 0.0/1.0/2.0/4.0/60.0 blocks unclamped in RGBA16Float", bad == 0);
    printf("HDR_EDR_BLOCKS bad=%u\n", bad);
    CFRelease(surf);
}

static void run_compute_pq_oracle_test(id<MTLDevice> dev, id<MTLCommandQueue> q, id<MTLLibrary> lib) {
    NSError *err = nil;
    id<MTLFunction> fn = [lib newFunctionWithName:@"compute_pq_kernel"];
    id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:fn error:&err];
    CHECK("Compute-PQ Metal pipeline created", cps != nil && err == nil);
    if (!cps) return;

    const uint32_t w = 64u, h = 16u;
    const uint32_t npix = w * h; // 1024 test pixels
    id<MTLBuffer> srcFp16 = [dev newBufferWithLength:(size_t)npix * 8u options:MTLResourceStorageModeShared];
    id<MTLBuffer> srcW30r = [dev newBufferWithLength:(size_t)npix * 4u options:MTLResourceStorageModeShared];
    id<MTLBuffer> dstBuf  = [dev newBufferWithLength:(size_t)npix * 4u options:MTLResourceStorageModeShared];
    CHECK("Compute-PQ oracle buffers allocated", srcFp16 != nil && srcW30r != nil && dstBuf != nil);
    if (!srcFp16 || !srcW30r || !dstBuf) return;

    uint16_t *fp = (uint16_t *)srcFp16.contents;
    uint32_t *w3 = (uint32_t *)srcW30r.contents;
    for (uint32_t i = 0; i < npix; i++) {
        float t = (float)i / (float)(npix - 1u);
        float r = (i == 0u) ? 0.0f : (i == 1u ? -0.25f : powf(10.0f, -3.0f + 5.0f * t) / 203.0f);
        float g = (i == 2u) ? 1.0f : (r * 0.7f);
        float b = (i == 3u) ? 4.0f : (r * 0.35f);
        fp[i * 4u + 0u] = garnet_hdr_f32_to_f16(r);
        fp[i * 4u + 1u] = garnet_hdr_f32_to_f16(g);
        fp[i * 4u + 2u] = garnet_hdr_f32_to_f16(b);
        fp[i * 4u + 3u] = garnet_hdr_f32_to_f16(1.0f);
        uint32_t c = i & 0x3FFu;
        w3[i] = (c << 20) | (((c + 128u) & 0x3FFu) << 10) | ((1023u - c) & 0x3FFu);
    }

    const garnet_colorspace_t spaces[3] = {
        GARNET_CS_EXT_LINEAR_SRGB, GARNET_CS_EXT_LINEAR_DISPLAY_P3, GARNET_CS_EXT_LINEAR_ITUR_2020
    };
    unsigned max_diff = 0u, mismatches = 0u;
    for (unsigned si = 0; si < 3u; si++) {
        for (unsigned mode = 0u; mode < 2u; mode++) {
            garnet_hdr_pq_pc_t pc;
            garnet_scan_action_t act = mode == 0u ? GARNET_SCAN_COMPUTE_PQ_FP16 : GARNET_SCAN_COMPUTE_PQ_W30R;
            uint32_t spitch = mode == 0u ? w * 8u : w * 4u;
            CHECK("fill_pc oracle", garnet_hdr_pq_fill_pc(&pc, act, spaces[si], w, h, spitch, w * 4u, 0u, 203.0f) == 1);
            memset(dstBuf.contents, 0, (size_t)npix * 4u);

            id<MTLCommandBuffer> cb = [q commandBuffer];
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cps];
            [ce setBuffer:(mode == 0u ? srcFp16 : srcW30r) offset:0 atIndex:0];
            [ce setBuffer:dstBuf offset:0 atIndex:1];
            [ce setBytes:&pc length:sizeof pc atIndex:2];
            uint32_t gx = 0, gy = 0;
            garnet_hdr_pq_dispatch_groups(w, h, &gx, &gy);
            [ce dispatchThreadgroups:MTLSizeMake(gx, gy, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
            [ce endEncoding];
            [cb commit];
            [cb waitUntilCompleted];
            CHECK("Compute-PQ dispatch completed", cb.status == MTLCommandBufferStatusCompleted && cb.error == nil);

            const uint32_t *gpu = (const uint32_t *)dstBuf.contents;
            for (uint32_t i = 0; i < npix; i++) {
                float rgb[3];
                if (mode == 0u) {
                    rgb[0] = garnet_hdr_f16_to_f32(fp[i * 4u + 0u]);
                    rgb[1] = garnet_hdr_f16_to_f32(fp[i * 4u + 1u]);
                    rgb[2] = garnet_hdr_f16_to_f32(fp[i * 4u + 2u]);
                } else {
                    garnet_hdr_decode_w30r(w3[i], rgb);
                }
                uint32_t ref = garnet_hdr_encode_argb2101010_pixel(rgb[0], rgb[1], rgb[2], spaces[si], 203.0f);
                uint32_t got = gpu[i];
                if ((got >> 30) != 3u) mismatches++;
                for (unsigned ch = 0; ch < 3u; ch++) {
                    unsigned shift = ch == 0u ? 20u : (ch == 1u ? 10u : 0u);
                    unsigned d = (unsigned)abs((int)((got >> shift) & 0x3FFu) - (int)((ref >> shift) & 0x3FFu));
                    if (d > max_diff) max_diff = d;
                    if (d > 1u) mismatches++;
                }
            }
        }
    }
    CHECK("Compute-PQ GPU matches CPU ST.2084 oracle <= 1 LSB (6144 pixels)", mismatches == 0u && max_diff <= 1u);
    printf("HDR_EDR_COMPUTE_PQ_ORACLE max_lsb_diff=%u mismatches=%u\n", max_diff, mismatches);
}

static void probe_edr_layer_contract(id<MTLDevice> dev) {
    CAMetalLayer *layer = [CAMetalLayer layer];
    layer.device = dev;
    layer.pixelFormat = MTLPixelFormatRGBA16Float;
    layer.wantsExtendedDynamicRangeContent = YES;
    CGColorSpaceRef cs = CGColorSpaceCreateWithName(kCGColorSpaceExtendedLinearDisplayP3);
    layer.colorspace = cs;
    CHECK("CAMetalLayer accepts RGBA16Float + EDR + ExtendedLinearDisplayP3",
          layer.pixelFormat == MTLPixelFormatRGBA16Float &&
          layer.wantsExtendedDynamicRangeContent == YES &&
          layer.colorspace != NULL);
    if (cs) CGColorSpaceRelease(cs);

    NSScreen *scr = [NSScreen mainScreen];
    if (scr) {
        printf("HDR_EDR_SCREEN potential=%.3f current=%.3f reference=%.3f\n",
               (double)scr.maximumPotentialExtendedDynamicRangeColorComponentValue,
               (double)scr.maximumExtendedDynamicRangeColorComponentValue,
               (double)scr.maximumReferenceExtendedDynamicRangeColorComponentValue);
    } else {
        printf("HDR_EDR_SCREEN headless (no NSScreen)\n");
    }
}

int main(int argc, char **argv) {
    (void)argc; (void)argv;
    @autoreleasepool {
        id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
        CHECK("MTLCreateSystemDefaultDevice succeeded", dev != nil);
        if (!dev) return 1;
        printf("HDR_EDR_DEVICE %s\n", dev.name.UTF8String);

        id<MTLCommandQueue> q = [dev newCommandQueue];
        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:kHdrEdrShaderSrc options:nil error:&err];
        CHECK("HDR/EDR shader library compiled", lib != nil && err == nil);
        if (q && lib) {
            run_10bit_ramp_test(dev, q, lib);
            run_edr_blocks_test(dev, q, lib);
            run_compute_pq_oracle_test(dev, q, lib);
        }
        probe_edr_layer_contract(dev);
        printf("test-hdr-edr: %u checks, %u failed\n", g_checks, g_fails);
        return g_fails ? 1 : 0;
    }
}
