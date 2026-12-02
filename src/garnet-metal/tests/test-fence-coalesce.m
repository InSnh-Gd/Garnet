/*
 * test-fence-coalesce.m - Live macOS Metal fixture validating MTLFence ordering
 * across chained compute -> blit -> render -> compute passes in single and multi-CB submits.
 */
#import "gm_live_fixture.h"
#include <stdio.h>
#include <stdlib.h>

static NSString *const kFenceShader =
    @"#include <metal_stdlib>\nusing namespace metal;\n"
    @"kernel void fill_seed(device uint *dst [[buffer(0)]], constant uint &seed [[buffer(1)]],\n"
    @"                      uint tid [[thread_position_in_grid]]) { dst[tid] = seed + tid * 3u; }\n"
    @"vertex float4 fs_tri(uint vid [[vertex_id]]) {\n"
    @"    float2 p[3] = { float2(-1,-1), float2(3,-1), float2(-1,3) };\n"
    @"    return float4(p[vid], 0.0, 1.0);\n"
    @"}\n"
    @"fragment uint fs_sample(device const uint *src [[buffer(0)]]) { return src[17] + 100u; }\n"
    @"kernel void reduce_out(texture2d<uint, access::read> tex [[texture(0)]],\n"
    @"                       device uint *out [[buffer(0)]], uint tid [[thread_position_in_grid]]) {\n"
    @"    if (tid == 0) out[0] = tex.read(uint2(4, 4)).x * 2u;\n"
    @"}\n";

static int run_chain(id<MTLDevice> dev, id<MTLCommandQueue> q,
                     id<MTLComputePipelineState> pFill, id<MTLRenderPipelineState> pRend,
                     id<MTLComputePipelineState> pReduce, uint32_t seed, BOOL splitCB) {
    const NSUInteger kCount = 256;
    id<MTLBuffer> bufA = [dev newBufferWithLength:kCount * sizeof(uint32_t) options:MTLResourceStorageModePrivate];
    id<MTLBuffer> bufB = [dev newBufferWithLength:kCount * sizeof(uint32_t) options:MTLResourceStorageModePrivate];
    id<MTLBuffer> outBuf = [dev newBufferWithLength:sizeof(uint32_t) options:MTLResourceStorageModeShared];
    *(uint32_t *)outBuf.contents = 0u;

    id<MTLTexture> rt = gm_live_rt2d(dev, MTLPixelFormatR32Uint, 16, 16, 1);

    id<MTLFence> f1 = [dev newFence];
    id<MTLFence> f2 = [dev newFence];
    id<MTLFence> f3 = [dev newFence];

    id<MTLCommandBuffer> cb1 = [q commandBuffer];
    id<MTLComputeCommandEncoder> ce1 = [cb1 computeCommandEncoder];
    [ce1 setComputePipelineState:pFill];
    [ce1 setBuffer:bufA offset:0 atIndex:0];
    [ce1 setBytes:&seed length:sizeof(seed) atIndex:1];
    [ce1 dispatchThreads:MTLSizeMake(kCount, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
    [ce1 updateFence:f1];
    [ce1 endEncoding];

    id<MTLBlitCommandEncoder> be = [cb1 blitCommandEncoder];
    [be waitForFence:f1];
    [be copyFromBuffer:bufA sourceOffset:0 toBuffer:bufB destinationOffset:0 size:kCount * sizeof(uint32_t)];
    [be updateFence:f2];
    [be endEncoding];

    id<MTLCommandBuffer> cb2 = splitCB ? [q commandBuffer] : cb1;
    if (splitCB) [cb1 commit];

    MTLRenderPassDescriptor *rp = gm_live_color_pass(rt, MTLClearColorMake(0, 0, 0, 0), nil);
    id<MTLRenderCommandEncoder> re = [cb2 renderCommandEncoderWithDescriptor:rp];
    [re waitForFence:f2 beforeStages:MTLRenderStageFragment];
    [re setRenderPipelineState:pRend];
    [re setFragmentBuffer:bufB offset:0 atIndex:0];
    [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [re updateFence:f3 afterStages:MTLRenderStageFragment];
    [re endEncoding];

    id<MTLComputeCommandEncoder> ce2 = [cb2 computeCommandEncoder];
    [ce2 waitForFence:f3];
    [ce2 setComputePipelineState:pReduce];
    [ce2 setTexture:rt atIndex:0];
    [ce2 setBuffer:outBuf offset:0 atIndex:0];
    [ce2 dispatchThreads:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
    [ce2 endEncoding];

    [cb2 commit];
    [cb2 waitUntilCompleted];
    if (cb2.status != MTLCommandBufferStatusCompleted || cb2.error) {
        fprintf(stderr, "FENCE_COALESCE_FAIL cb error=%s\n", cb2.error.localizedDescription.UTF8String);
        return 1;
    }
    uint32_t got = *(const uint32_t *)outBuf.contents;
    uint32_t expect = ((seed + 17u * 3u) + 100u) * 2u;
    if (got != expect) {
        fprintf(stderr, "FENCE_COALESCE_FAIL split=%d seed=%u got=%u expect=%u\n",
                (int)splitCB, seed, got, expect);
        return 1;
    }
    return 0;
}

int main(void) {
    @autoreleasepool {
        id<MTLDevice> dev = gm_live_device();
        if (!dev) return 1;
        id<MTLCommandQueue> q = [dev newCommandQueue];
        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:kFenceShader options:nil error:&err];
        if (!lib) {
            fprintf(stderr, "FENCE_COALESCE_FAIL lib=%s\n", err.localizedDescription.UTF8String);
            return 1;
        }
        id<MTLComputePipelineState> pFill = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"fill_seed"] error:&err];
        id<MTLComputePipelineState> pReduce = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"reduce_out"] error:&err];
        MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
        rpd.vertexFunction = [lib newFunctionWithName:@"fs_tri"];
        rpd.fragmentFunction = [lib newFunctionWithName:@"fs_sample"];
        rpd.colorAttachments[0].pixelFormat = MTLPixelFormatR32Uint;
        id<MTLRenderPipelineState> pRend = [dev newRenderPipelineStateWithDescriptor:rpd error:&err];
        if (!pFill || !pReduce || !pRend) return 1;

        for (uint32_t i = 0; i < 8; ++i) {
            if (run_chain(dev, q, pFill, pRend, pReduce, 1000u + i * 7u, NO) != 0) return 1;
            if (run_chain(dev, q, pFill, pRend, pReduce, 2000u + i * 11u, YES) != 0) return 1;
        }
    }
    printf("FENCE_COALESCE_PASS iterations=16\n");
    return 0;
}
