/*
 * test-icb-lifecycle.m - Live macOS Metal fixture stressing ICB reset, copy,
 * pipeline rebinding, and command-buffer retirement across repeated frames.
 */
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <stdint.h>
#include <stdio.h>

static id<MTLDevice> pick_device(void) {
    for (id<MTLDevice> d in MTLCopyAllDevices()) {
        if ([d.name containsString:@"Garnet"] || [d.name containsString:@"Radeon"]) return d;
    }
    return MTLCreateSystemDefaultDevice();
}

static NSString *const kLifeSrc =
    @"#include <metal_stdlib>\nusing namespace metal;\n"
    @"kernel void add_k(device uint *out [[buffer(0)]], constant uint &v [[buffer(1)]],\n"
    @"                  uint tid [[thread_position_in_grid]]) { out[tid] = v + tid; }\n"
    @"kernel void mul_k(device uint *out [[buffer(0)]], constant uint &v [[buffer(1)]],\n"
    @"                  uint tid [[thread_position_in_grid]]) { out[tid] = v * (tid + 1u); }\n";

int main(void) {
    @autoreleasepool {
        id<MTLDevice> dev = pick_device();
        if (!dev) return 1;
        id<MTLCommandQueue> q = [dev newCommandQueue];
        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:kLifeSrc options:nil error:&err];
        if (!lib) return 1;

        MTLComputePipelineDescriptor *d1 = [MTLComputePipelineDescriptor new];
        d1.computeFunction = [lib newFunctionWithName:@"add_k"];
        d1.supportIndirectCommandBuffers = YES;
        id<MTLComputePipelineState> pAdd = [dev newComputePipelineStateWithDescriptor:d1 options:0 reflection:nil error:&err];

        MTLComputePipelineDescriptor *d2 = [MTLComputePipelineDescriptor new];
        d2.computeFunction = [lib newFunctionWithName:@"mul_k"];
        d2.supportIndirectCommandBuffers = YES;
        id<MTLComputePipelineState> pMul = [dev newComputePipelineStateWithDescriptor:d2 options:0 reflection:nil error:&err];
        if (!pAdd || !pMul) return 1;

        MTLIndirectCommandBufferDescriptor *idsc = [MTLIndirectCommandBufferDescriptor new];
        idsc.commandTypes = MTLIndirectCommandTypeConcurrentDispatch;
        idsc.inheritBuffers = NO;
        idsc.inheritPipelineState = NO;
        idsc.maxKernelBufferBindCount = 4;

        id<MTLIndirectCommandBuffer> src = [dev newIndirectCommandBufferWithDescriptor:idsc maxCommandCount:4 options:MTLResourceStorageModeShared];
        id<MTLIndirectCommandBuffer> dst = [dev newIndirectCommandBufferWithDescriptor:idsc maxCommandCount:4 options:MTLResourceStorageModePrivate];
        id<MTLBuffer> outBuf = [dev newBufferWithLength:16 * sizeof(uint32_t) options:MTLResourceStorageModeShared];

        for (uint32_t iter = 0; iter < 16u; ++iter) {
            @autoreleasepool {
                [src resetWithRange:NSMakeRange(0, 4)];
                uint32_t val = 10u + iter;
                id<MTLBuffer> vbuf = [dev newBufferWithBytes:&val length:sizeof(val) options:MTLResourceStorageModeShared];
                id<MTLComputePipelineState> pso = (iter & 1u) ? pMul : pAdd;

                id<MTLIndirectComputeCommand> cmd = [src indirectComputeCommandAtIndex:0];
                [cmd setComputePipelineState:pso];
                [cmd setKernelBuffer:outBuf offset:0 atIndex:0];
                [cmd setKernelBuffer:vbuf offset:0 atIndex:1];
                [cmd concurrentDispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(8, 1, 1)];

                id<MTLCommandBuffer> cb = [q commandBuffer];
                id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
                [be resetCommandsInBuffer:dst withRange:NSMakeRange(0, 4)];
                [be copyIndirectCommandBuffer:src sourceRange:NSMakeRange(0, 1) destination:dst destinationIndex:0];
                [be optimizeIndirectCommandBuffer:dst withRange:NSMakeRange(0, 1)];
                [be endEncoding];

                id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
                [ce useResource:outBuf usage:MTLResourceUsageWrite];
                [ce useResource:vbuf usage:MTLResourceUsageRead];
                [ce executeCommandsInBuffer:dst withRange:NSMakeRange(0, 1)];
                [ce endEncoding];

                [cb commit];
                [cb waitUntilCompleted];
                if (cb.status != MTLCommandBufferStatusCompleted || cb.error) {
                    fprintf(stderr, "ICB_LIFECYCLE_FAIL iter=%u cb error\n", iter);
                    return 1;
                }
                const uint32_t *out = (const uint32_t *)outBuf.contents;
                for (uint32_t lane = 0; lane < 8u; ++lane) {
                    uint32_t exp = (iter & 1u) ? (val * (lane + 1u)) : (val + lane);
                    if (out[lane] != exp) {
                        fprintf(stderr, "ICB_LIFECYCLE_FAIL iter=%u lane=%u got=%u exp=%u\n", iter, lane, out[lane], exp);
                        return 1;
                    }
                }
            }
        }
    }
    printf("ICB_LIFECYCLE_PASS iterations=16\n");
    return 0;
}
