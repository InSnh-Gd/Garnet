/*
 * test-hdr-edr.m - Live macOS Metal fixture validating HDR10 / EDR render targets
 * (RGBA16Float, BGR10A2Unorm, RG11B10Float) and ST.2084 PQ code values.
 */
#import "gm_live_fixture.h"
#include <math.h>
#include <stdio.h>

static float test_f16_to_f32(uint16_t h) {
    uint32_t s = (uint32_t)(h >> 15) << 31;
    uint32_t e = (h >> 10) & 0x1Fu;
    uint32_t m = h & 0x3FFu;
    uint32_t bits;
    if (e == 0u) {
        if (m == 0u) {
            bits = s;
        } else {
            float v = ldexpf((float)m, -24);
            return s ? -v : v;
        }
    } else if (e == 31u) {
        bits = s | 0x7F800000u | (m << 13);
    } else {
        bits = s | ((e + 112u) << 23) | (m << 13);
    }
    float out;
    memcpy(&out, &bits, sizeof(out));
    return out;
}

static float test_pq_encode_nits(float nits) {
    if (!(nits > 0.0f)) return 0.0f;
    double y = (double)nits / 10000.0;
    if (y > 1.0) y = 1.0;
    const double m1 = 2610.0 / 16384.0;
    const double m2 = (2523.0 / 4096.0) * 128.0;
    const double c1 = 3424.0 / 4096.0;
    const double c2 = (2413.0 / 4096.0) * 32.0;
    const double c3 = (2392.0 / 4096.0) * 32.0;
    double ym1 = pow(y, m1);
    return (float)pow((c1 + c2 * ym1) / (1.0 + c3 * ym1), m2);
}

static uint32_t test_pq_quant10(float pq) {
    if (!(pq > 0.0f)) return 0u;
    if (pq >= 1.0f) return 1023u;
    return (uint32_t)(pq * 1023.0f + 0.5f);
}

static NSString *const kHdrShader =
    @"#include <metal_stdlib>\nusing namespace metal;\n"
    @"vertex float4 vs_quad(uint vid [[vertex_id]]) {\n"
    @"    float2 p[3] = { float2(-1,-1), float2(3,-1), float2(-1,3) };\n"
    @"    return float4(p[vid], 0.0, 1.0);\n"
    @"}\n"
    @"fragment float4 fs_const(constant float4 &col [[buffer(0)]]) { return col; }\n";

static int render_and_read(id<MTLDevice> dev, id<MTLCommandQueue> q, id<MTLLibrary> lib,
                           MTLPixelFormat pf, NSUInteger bpp, const float rgba[4], void *outPx) {
    NSError *err = nil;
    MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
    rpd.vertexFunction = [lib newFunctionWithName:@"vs_quad"];
    rpd.fragmentFunction = [lib newFunctionWithName:@"fs_const"];
    rpd.colorAttachments[0].pixelFormat = pf;
    id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rpd error:&err];
    if (!pso) {
        fprintf(stderr, "HDR_EDR_FAIL pso fmt=%lu err=%s\n", (unsigned long)pf, err.localizedDescription.UTF8String);
        return 1;
    }
    id<MTLTexture> tex = gm_live_rt2d(dev, pf, 16, 16, 1);
    NSUInteger bpr = 256;
    id<MTLBuffer> rb = [dev newBufferWithLength:bpr * 16 options:MTLResourceStorageModeShared];

    id<MTLCommandBuffer> cb = [q commandBuffer];
    MTLRenderPassDescriptor *rp = gm_live_color_pass(tex, MTLClearColorMake(0, 0, 0, 0), nil);
    id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
    [re setRenderPipelineState:pso];
    [re setFragmentBytes:rgba length:16 atIndex:0];
    [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [re endEncoding];

    gm_live_encode_readback(cb, tex, 0, 16, 16, rb, bpr);

    [cb commit];
    [cb waitUntilCompleted];
    if (cb.status != MTLCommandBufferStatusCompleted || cb.error) return 1;
    memcpy(outPx, (const uint8_t *)rb.contents + 4 * bpr + 4 * bpp, bpp);
    return 0;
}

int main(void) {
    @autoreleasepool {
        id<MTLDevice> dev = gm_live_device();
        if (!dev) return 1;
        id<MTLCommandQueue> q = [dev newCommandQueue];
        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:kHdrShader options:nil error:&err];
        if (!lib) return 1;

        /* 1. RGBA16Float extended dynamic range (> 1.0 linear nits). */
        const float edrCol[4] = { 2.5f, 1.0f, 0.25f, 1.0f };
        uint16_t f16[4] = { 0 };
        if (render_and_read(dev, q, lib, MTLPixelFormatRGBA16Float, 8, edrCol, f16) != 0) return 1;
        float r = test_f16_to_f32(f16[0]);
        float g = test_f16_to_f32(f16[1]);
        float b = test_f16_to_f32(f16[2]);
        if (fabsf(r - 2.5f) > 0.02f || fabsf(g - 1.0f) > 0.01f || fabsf(b - 0.25f) > 0.01f) {
            fprintf(stderr, "HDR_EDR_FAIL RGBA16Float got=(%f,%f,%f)\n", r, g, b);
            return 1;
        }

        /* 2. BGR10A2Unorm ST.2084 PQ code values. */
        float pq203 = test_pq_encode_nits(203.0f);
        float pq1000 = test_pq_encode_nits(1000.0f);
        const float pqCol[4] = { pq1000, pq203, 0.0f, 1.0f };
        uint32_t packed10 = 0;
        if (render_and_read(dev, q, lib, MTLPixelFormatBGR10A2Unorm, 4, pqCol, &packed10) != 0) return 1;
        uint32_t b10 = packed10 & 0x3FFu;
        uint32_t g10 = (packed10 >> 10) & 0x3FFu;
        uint32_t r10 = (packed10 >> 20) & 0x3FFu;
        uint32_t expR = test_pq_quant10(pq1000);
        uint32_t expG = test_pq_quant10(pq203);
        if (abs((int)r10 - (int)expR) > 2 || abs((int)g10 - (int)expG) > 2 || b10 > 2) {
            fprintf(stderr, "HDR_EDR_FAIL BGR10A2 got=(%u,%u,%u) exp=(%u,%u,0)\n", r10, g10, b10, expR, expG);
            return 1;
        }

        /* 3. RG11B10Float HDR render target smoke. */
        uint32_t rg11 = 0;
        if (render_and_read(dev, q, lib, MTLPixelFormatRG11B10Float, 4, edrCol, &rg11) != 0) return 1;
        if (rg11 == 0u) {
            fprintf(stderr, "HDR_EDR_FAIL RG11B10Float readback zero\n");
            return 1;
        }
    }
    printf("HDR_EDR_PASS formats=3 pq=verified\n");
    return 0;
}
