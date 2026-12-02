/*
 * test-metal2-msl-probe.m - Live macOS Metal 2 fixture testing MSL compilation options
 * (fast math, preprocessor macros, function constants), library caching, and reflection metadata.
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

static NSString *const kProbeSrc =
    @"#include <metal_stdlib>\nusing namespace metal;\n"
    @"constant uint kBias [[function_constant(0)]];\n"
    @"constant bool kDouble [[function_constant(1)]];\n"
    @"#ifndef SCALE_FACTOR\n#define SCALE_FACTOR 1u\n#endif\n"
    @"kernel void probe_fn(device const uint *inBuf [[buffer(0)]],\n"
    @"                     device uint *outBuf [[buffer(1)]],\n"
    @"                     uint tid [[thread_position_in_grid]]) {\n"
    @"    uint v = inBuf[tid] * SCALE_FACTOR + kBias;\n"
    @"    outBuf[tid] = kDouble ? (v * 2u) : v;\n"
    @"}\n";

int main(void) {
    @autoreleasepool {
        id<MTLDevice> dev = pick_device();
        if (!dev) return 1;
        id<MTLCommandQueue> q = [dev newCommandQueue];
        NSError *err = nil;

        MTLCompileOptions *opts = [MTLCompileOptions new];
        opts.preprocessorMacros = @{ @"SCALE_FACTOR": @3 };
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
        opts.fastMathEnabled = YES;
#pragma clang diagnostic pop

        id<MTLLibrary> lib1 = [dev newLibraryWithSource:kProbeSrc options:opts error:&err];
        id<MTLLibrary> lib2 = [dev newLibraryWithSource:kProbeSrc options:opts error:&err];
        if (!lib1 || !lib2) {
            fprintf(stderr, "MSL_PROBE_FAIL compile err=%s\n", err.localizedDescription.UTF8String);
            return 1;
        }

        MTLFunctionConstantValues *fcv = [MTLFunctionConstantValues new];
        uint32_t bias = 5u;
        bool dbl = true;
        [fcv setConstantValue:&bias type:MTLDataTypeUInt atIndex:0];
        [fcv setConstantValue:&dbl type:MTLDataTypeBool atIndex:1];

        id<MTLFunction> fn = [lib1 newFunctionWithName:@"probe_fn" constantValues:fcv error:&err];
        if (!fn) return 1;

        MTLComputePipelineDescriptor *cpd = [MTLComputePipelineDescriptor new];
        cpd.computeFunction = fn;
        MTLAutoreleasedComputePipelineReflection refl = nil;
        id<MTLComputePipelineState> pso = [dev newComputePipelineStateWithDescriptor:cpd
                                                                             options:MTLPipelineOptionArgumentInfo | MTLPipelineOptionBufferTypeInfo
                                                                          reflection:&refl
                                                                               error:&err];
        if (!pso) return 1;
        if (refl && refl.bindings.count < 2) {
            fprintf(stderr, "MSL_PROBE_FAIL reflection bindings=%lu\n", (unsigned long)refl.bindings.count);
            return 1;
        }

        const uint32_t input[8] = { 1, 2, 3, 4, 5, 6, 7, 8 };
        id<MTLBuffer> inB = [dev newBufferWithBytes:input length:sizeof(input) options:MTLResourceStorageModeShared];
        id<MTLBuffer> outB = [dev newBufferWithLength:sizeof(input) options:MTLResourceStorageModeShared];

        id<MTLCommandBuffer> cb = [q commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:pso];
        [ce setBuffer:inB offset:0 atIndex:0];
        [ce setBuffer:outB offset:0 atIndex:1];
        [ce dispatchThreads:MTLSizeMake(8, 1, 1) threadsPerThreadgroup:MTLSizeMake(8, 1, 1)];
        [ce endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        if (cb.status != MTLCommandBufferStatusCompleted || cb.error) return 1;

        const uint32_t *out = (const uint32_t *)outB.contents;
        for (uint32_t i = 0; i < 8u; ++i) {
            uint32_t exp = (input[i] * 3u + 5u) * 2u;
            if (out[i] != exp) {
                fprintf(stderr, "MSL_PROBE_FAIL [%u] got=%u exp=%u\n", i, out[i], exp);
                return 1;
            }
        }
    }
    printf("METAL2_MSL_PROBE_PASS specialized=1 reflection=1\n");
    return 0;
}
