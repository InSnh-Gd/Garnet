// test-metal3-rt-mlas.m: live macOS / RX 9060 XT verification for multi-level instancing
// (VK_AMDX_multi_level_acceleration_structure lazy promotion: Depth-2 & Depth-3 nested static,
//  refit, compaction, indirect, motion, direct TOP_LEVEL_KHR alias tracing, and fail-closed
//  Depth-4 / cycle / GARNET_RT_MLAS=0 negative gates).
//
// Build on macOS:
//   clang -arch x86_64 -mmacosx-version-min=13.0 -fobjc-arc -O2 -Wall -Wextra -Werror \
//     -framework Foundation -framework Metal src/garnet-metal/tests/test-metal3-rt-mlas.m \
//     -o "$TMPDIR/test-metal3-rt-mlas"
// Run:
//   sudo RDNA4M_ALLOW=1 GARNET_XLATE_V4=1 "$TMPDIR/test-metal3-rt-mlas" /path/to/GarnetMetal.bundle
//   sudo RDNA4M_ALLOW=1 GARNET_XLATE_V4=1 GARNET_RT_MLAS=0 "$TMPDIR/test-metal3-rt-mlas" /path/to/GarnetMetal.bundle --expect-mlas-disabled
//   "$TMPDIR/test-metal3-rt-mlas" --reference
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <objc/message.h>
#import <objc/runtime.h>

#include <dlfcn.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

@interface NSObject (GarnetTestMlasInit)
- (instancetype)initWithAcceleratorPort:(uint32_t)port;
@end

static id<MTLDevice> createGarnetDevice(Class cls) {
    id<MTLDevice> dev = nil;
    void *iokit = dlopen("/System/Library/Frameworks/IOKit.framework/IOKit", RTLD_LAZY);
    if (iokit) {
        typedef void *(*io_matching_fn)(const char *);
        typedef uint32_t (*io_get_svc_fn)(uint32_t, void *);
        typedef int (*io_rel_fn)(uint32_t);
        io_matching_fn matchFn = (io_matching_fn)dlsym(iokit, "IOServiceMatching");
        io_get_svc_fn getSvcFn = (io_get_svc_fn)dlsym(iokit, "IOServiceGetMatchingService");
        io_rel_fn relFn = (io_rel_fn)dlsym(iokit, "IOObjectRelease");
        if (matchFn && getSvcFn) {
            void *matching = matchFn("GarnetAccelerator");
            uint32_t port = matching ? getSvcFn(0u, matching) : 0u;
            if (port) {
                if ([cls instancesRespondToSelector:@selector(initWithAcceleratorPort:)])
                    dev = [[cls alloc] initWithAcceleratorPort:port];
                if (relFn) relFn(port);
            }
        }
    }
    if (!dev) {
        dev = [[cls alloc] init];
        if (dev && [dev respondsToSelector:sel_registerName("initLimits")])
            ((void (*)(id, SEL))objc_msgSend)(dev, sel_registerName("initLimits"));
    }
    return dev;
}

static void failf(NSString *msg) __attribute__((noreturn));
static void failf(NSString *msg) {
    fprintf(stderr, "METAL3_RT_MLAS_FAIL %s\n", msg.UTF8String);
    _exit(1);
}

static void require(BOOL cond, NSString *msg) {
    if (!cond) failf(msg);
}

static void finishOK(id<MTLCommandBuffer> cb, NSString *tag) {
    require(cb != nil, [NSString stringWithFormat:@"%@: nil command buffer", tag]);
    [cb commit];
    [cb waitUntilCompleted];
    require(cb.status == MTLCommandBufferStatusCompleted && !cb.error,
            [NSString stringWithFormat:@"%@: status=%lu err=%@", tag, (unsigned long)cb.status, cb.error]);
}

static void finishExpectError(id<MTLCommandBuffer> cb, NSString *tag) {
    require(cb != nil, [NSString stringWithFormat:@"%@: nil command buffer", tag]);
    [cb commit];
    [cb waitUntilCompleted];
    require(cb.status == MTLCommandBufferStatusError || cb.error != nil,
            [NSString stringWithFormat:@"%@: expected error, got status=%lu err=%@",
             tag, (unsigned long)cb.status, cb.error]);
}

static MTLPackedFloat4x3 makeTranslate(float tx, float ty, float tz) {
    MTLPackedFloat4x3 m;
    m.columns[0] = MTLPackedFloat3Make(1.0f, 0.0f, 0.0f);
    m.columns[1] = MTLPackedFloat3Make(0.0f, 1.0f, 0.0f);
    m.columns[2] = MTLPackedFloat3Make(0.0f, 0.0f, 1.0f);
    m.columns[3] = MTLPackedFloat3Make(tx, ty, tz);
    return m;
}

typedef struct {
    float ox, oy, oz, tmin;
    float dx, dy, dz, tmax;
} TraceRay;

typedef struct {
    uint32_t hit;
    float dist;
    uint32_t instId;
    uint32_t primId;
} TraceHit;

static NSString *const kMlasTraceMSL =
    @"#include <metal_stdlib>\n"
    @"#include <metal_raytracing>\n"
    @"using namespace metal;\n"
    @"using namespace metal::raytracing;\n"
    @"struct TraceRay { packed_float3 o; float tmin; packed_float3 d; float tmax; };\n"
    @"struct TraceHit { uint hit; float dist; uint instId; uint primId; };\n"
    @"kernel void trace_d1(\n"
    @"    instance_acceleration_structure scene [[buffer(0)]],\n"
    @"    constant TraceRay *rays [[buffer(1)]],\n"
    @"    device TraceHit *hits [[buffer(2)]],\n"
    @"    uint gid [[thread_position_in_grid]]) {\n"
    @"    intersector<triangle_data, instancing> isect;\n"
    @"    ray r(float3(rays[gid].o), float3(rays[gid].d), rays[gid].tmin, rays[gid].tmax);\n"
    @"    auto res = isect.intersect(r, scene);\n"
    @"    TraceHit h = { res.type != intersection_type::none ? 1u : 0u,\n"
    @"                   res.distance, res.instance_id, res.primitive_id };\n"
    @"    hits[gid] = h;\n"
    @"}\n"
    @"kernel void trace_d2(\n"
    @"    instance_acceleration_structure scene [[buffer(0)]],\n"
    @"    constant TraceRay *rays [[buffer(1)]],\n"
    @"    device TraceHit *hits [[buffer(2)]],\n"
    @"    uint gid [[thread_position_in_grid]]) {\n"
    @"    intersector<triangle_data, instancing, max_levels<3>> isect;\n"
    @"    ray r(float3(rays[gid].o), float3(rays[gid].d), rays[gid].tmin, rays[gid].tmax);\n"
    @"    auto res = isect.intersect(r, scene);\n"
    @"    TraceHit h = { res.type != intersection_type::none ? 1u : 0u,\n"
    @"                   res.distance, res.instance_id[0], res.primitive_id };\n"
    @"    hits[gid] = h;\n"
    @"}\n"
    @"kernel void trace_d3(\n"
    @"    instance_acceleration_structure scene [[buffer(0)]],\n"
    @"    constant TraceRay *rays [[buffer(1)]],\n"
    @"    device TraceHit *hits [[buffer(2)]],\n"
    @"    uint gid [[thread_position_in_grid]]) {\n"
    @"    intersector<triangle_data, instancing, max_levels<4>> isect;\n"
    @"    ray r(float3(rays[gid].o), float3(rays[gid].d), rays[gid].tmin, rays[gid].tmax);\n"
    @"    auto res = isect.intersect(r, scene);\n"
    @"    TraceHit h = { res.type != intersection_type::none ? 1u : 0u,\n"
    @"                   res.distance, res.instance_id[0], res.primitive_id };\n"
    @"    hits[gid] = h;\n"
    @"}\n";

static TraceHit runTrace(id<MTLDevice> dev, id<MTLCommandQueue> q,
                         id<MTLComputePipelineState> pso,
                         id<MTLAccelerationStructure> scene,
                         NSArray<id<MTLAccelerationStructure>> *deps,
                         float x, float y, NSString *tag) {
    TraceRay ray = { x, y, 5.0f, 0.01f, 0.0f, 0.0f, -1.0f, 100.0f };
    id<MTLBuffer> rbuf = [dev newBufferWithBytes:&ray length:sizeof(ray) options:MTLResourceStorageModeShared];
    id<MTLBuffer> hbuf = [dev newBufferWithLength:sizeof(TraceHit) options:MTLResourceStorageModeShared];
    memset(hbuf.contents, 0, sizeof(TraceHit));
    id<MTLCommandBuffer> cb = [q commandBuffer];
    id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
    [ce setComputePipelineState:pso];
    [ce setAccelerationStructure:scene atBufferIndex:0];
    [ce setBuffer:rbuf offset:0 atIndex:1];
    [ce setBuffer:hbuf offset:0 atIndex:2];
    for (id<MTLAccelerationStructure> d in deps)
        [ce useResource:d usage:MTLResourceUsageRead];
    [ce dispatchThreads:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
    [ce endEncoding];
    finishOK(cb, tag);
    TraceHit out;
    memcpy(&out, hbuf.contents, sizeof(out));
    return out;
}

static id<MTLAccelerationStructure> buildInstanceAS(
    id<MTLDevice> dev, id<MTLCommandQueue> q,
    NSArray<id<MTLAccelerationStructure>> *children,
    float tx, float ty, float tz,
    MTLAccelerationStructureUsage usage,
    id<MTLBuffer> *instBufOut,
    MTLInstanceAccelerationStructureDescriptor **descOut,
    NSString *tag) {
    MTLAccelerationStructureInstanceDescriptor inst;
    memset(&inst, 0, sizeof(inst));
    inst.transformationMatrix = makeTranslate(tx, ty, tz);
    inst.options = MTLAccelerationStructureInstanceOptionOpaque;
    inst.mask = 0xFFu;
    inst.accelerationStructureIndex = 0u;
    id<MTLBuffer> ibuf = [dev newBufferWithBytes:&inst length:sizeof(inst) options:MTLResourceStorageModeShared];
    MTLInstanceAccelerationStructureDescriptor *d = [MTLInstanceAccelerationStructureDescriptor descriptor];
    d.usage = usage;
    d.instanceCount = 1;
    d.instanceDescriptorBuffer = ibuf;
    d.instancedAccelerationStructures = children;
    MTLAccelerationStructureSizes sz = [dev accelerationStructureSizesWithDescriptor:d];
    require(sz.accelerationStructureSize > 0, [NSString stringWithFormat:@"%@: zero AS size", tag]);
    id<MTLAccelerationStructure> as = [dev newAccelerationStructureWithSize:sz.accelerationStructureSize];
    id<MTLBuffer> scr = [dev newBufferWithLength:sz.buildScratchBufferSize ?: 256 options:MTLResourceStorageModePrivate];
    id<MTLCommandBuffer> cb = [q commandBuffer];
    id<MTLAccelerationStructureCommandEncoder> enc = [cb accelerationStructureCommandEncoder];
    [enc buildAccelerationStructure:as descriptor:d scratchBuffer:scr scratchBufferOffset:0];
    [enc endEncoding];
    finishOK(cb, tag);
    if (instBufOut) *instBufOut = ibuf;
    if (descOut) *descOut = d;
    return as;
}

int main(int argc, char **argv) {
    @autoreleasepool {
        setvbuf(stdout, NULL, _IONBF, 0);
        if (argc < 2 || argc > 3) {
            fprintf(stderr, "Usage: %s BUNDLE|--reference [--expect-mlas-disabled]\n", argv[0]);
            return 2;
        }
        BOOL reference = strcmp(argv[1], "--reference") == 0;
        BOOL expectDisabled = (argc == 3 && strcmp(argv[2], "--expect-mlas-disabled") == 0);
        id<MTLDevice> dev = nil;
        if (reference) {
            dev = MTLCreateSystemDefaultDevice();
        } else {
            setenv("RDNA4M_ALLOW", "1", 1);
            setenv("GARNET_XLATE_V4", "1", 1);
            NSError *err = nil;
            if (![[NSBundle bundleWithPath:@(argv[1])] loadAndReturnError:&err])
                failf([NSString stringWithFormat:@"bundle load: %@", err]);
            Class cls = objc_getClass("GarnetDevice");
            require(cls != Nil, @"GarnetDevice missing");
            dev = createGarnetDevice(cls);
        }
        require(dev != nil, @"device unavailable");
        require(dev.supportsRaytracing, @"device does not support ray tracing");
        id<MTLCommandQueue> q = [dev newCommandQueue];
        require(q != nil, @"command queue unavailable");

        // Compile ray-query shaders (Depth 1, 2, 3; max_levels<N> requires MSL 3.2+).
        NSError *err = nil;
        MTLCompileOptions *opts = [MTLCompileOptions new];
        if (@available(macOS 15.0, *)) {
            opts.languageVersion = MTLLanguageVersion3_2;
        } else {
            opts.languageVersion = MTLLanguageVersion3_0;
        }
        id<MTLLibrary> lib = [dev newLibraryWithSource:kMlasTraceMSL options:opts error:&err];
        require(lib != nil, [NSString stringWithFormat:@"MSL compile failed: %@", err]);
        id<MTLComputePipelineState> pso1 = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"trace_d1"] error:&err];
        require(pso1 != nil, [NSString stringWithFormat:@"trace_d1 PSO failed: %@", err]);

        // Build unit triangle BLAS centered around (0, 0, 0).
        const float verts[9] = { -1.0f, -1.0f, 0.0f,  1.0f, -1.0f, 0.0f,  0.0f, 1.0f, 0.0f };
        id<MTLBuffer> vbuf = [dev newBufferWithBytes:verts length:sizeof(verts) options:MTLResourceStorageModeShared];
        MTLAccelerationStructureTriangleGeometryDescriptor *tg = [MTLAccelerationStructureTriangleGeometryDescriptor descriptor];
        tg.vertexBuffer = vbuf;
        tg.vertexStride = sizeof(float) * 3;
        tg.triangleCount = 1;
        tg.opaque = YES;
        MTLPrimitiveAccelerationStructureDescriptor *pd = [MTLPrimitiveAccelerationStructureDescriptor descriptor];
        pd.geometryDescriptors = @[ tg ];
        MTLAccelerationStructureSizes bsz = [dev accelerationStructureSizesWithDescriptor:pd];
        id<MTLAccelerationStructure> blas = [dev newAccelerationStructureWithSize:bsz.accelerationStructureSize];
        id<MTLBuffer> bscr = [dev newBufferWithLength:bsz.buildScratchBufferSize ?: 256 options:MTLResourceStorageModePrivate];
        {
            id<MTLCommandBuffer> cb = [q commandBuffer];
            id<MTLAccelerationStructureCommandEncoder> enc = [cb accelerationStructureCommandEncoder];
            [enc buildAccelerationStructure:blas descriptor:pd scratchBuffer:bscr scratchBufferOffset:0];
            [enc endEncoding];
            finishOK(cb, @"build-blas");
        }

        // Depth-1 TLAS (Mid2): translates BLAS to X=+10.
        id<MTLBuffer> mid2InstBuf = nil;
        MTLInstanceAccelerationStructureDescriptor *mid2Desc = nil;
        id<MTLAccelerationStructure> mid2 = buildInstanceAS(
            dev, q, @[ blas ], 10.0f, 0.0f, 0.0f, MTLAccelerationStructureUsageRefit,
            &mid2InstBuf, &mid2Desc, @"build-d1-mid2");

        TraceHit h1 = runTrace(dev, q, pso1, mid2, @[ blas ], 10.0f, 0.0f, @"trace-d1-mid2");
        require(h1.hit == 1u && fabsf(h1.dist - 5.0f) < 1e-3f, @"Depth-1 Mid2 ray hit mismatch");

        if (expectDisabled) {
            // With GARNET_RT_MLAS=0, Depth-2 nesting must fail closed!
            MTLAccelerationStructureInstanceDescriptor inst;
            memset(&inst, 0, sizeof(inst));
            inst.transformationMatrix = makeTranslate(0.0f, 5.0f, 0.0f);
            inst.mask = 0xFFu;
            id<MTLBuffer> ibuf = [dev newBufferWithBytes:&inst length:sizeof(inst) options:MTLResourceStorageModeShared];
            MTLInstanceAccelerationStructureDescriptor *d = [MTLInstanceAccelerationStructureDescriptor descriptor];
            d.instanceCount = 1;
            d.instanceDescriptorBuffer = ibuf;
            d.instancedAccelerationStructures = @[ mid2 ];
            MTLAccelerationStructureSizes sz = [dev accelerationStructureSizesWithDescriptor:d];
            if (sz.accelerationStructureSize > 0) {
                id<MTLAccelerationStructure> root = [dev newAccelerationStructureWithSize:sz.accelerationStructureSize];
                id<MTLBuffer> scr = [dev newBufferWithLength:sz.buildScratchBufferSize ?: 256 options:MTLResourceStorageModePrivate];
                id<MTLCommandBuffer> cb = [q commandBuffer];
                id<MTLAccelerationStructureCommandEncoder> enc = [cb accelerationStructureCommandEncoder];
                [enc buildAccelerationStructure:root descriptor:d scratchBuffer:scr scratchBufferOffset:0];
                [enc endEncoding];
                finishExpectError(cb, @"mlas-disabled-depth2-rejected");
            }
            printf("METAL3_RT_MLAS_PASS (mlas-disabled fail-closed verified)\n");
            return 0;
        }

        id<MTLComputePipelineState> pso2 = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"trace_d2"] error:&err];
        id<MTLComputePipelineState> pso3 = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"trace_d3"] error:&err];
        require(pso2 != nil && pso3 != nil, [NSString stringWithFormat:@"trace_d2/d3 PSO failed: %@", err]);

        // 1. Depth-2 build (Mid1 -> Mid2 -> BLAS): Mid1 adds Y=+20 -> world (10, 20, 0).
        //    Lazily promotes Mid2 from TOP_LEVEL_KHR to MID_LEVEL_AMDX while preserving TOP_LEVEL alias.
        MTLInstanceAccelerationStructureDescriptor *mid1Desc = nil;
        id<MTLAccelerationStructure> mid1 = buildInstanceAS(
            dev, q, @[ mid2 ], 0.0f, 20.0f, 0.0f, MTLAccelerationStructureUsageRefit,
            nil, &mid1Desc, @"build-d2-mid1");

        // Negative guard: single-level pipeline (trace_d1) must fail closed on depth-2 mid1 instead of stalling GPU.
        {
            TraceRay ray = { 10.0f, 20.0f, 5.0f, 0.01f, 0.0f, 0.0f, -1.0f, 100.0f };
            id<MTLBuffer> rbuf = [dev newBufferWithBytes:&ray length:sizeof(ray) options:MTLResourceStorageModeShared];
            id<MTLBuffer> hbuf = [dev newBufferWithLength:sizeof(TraceHit) options:MTLResourceStorageModeShared];
            id<MTLCommandBuffer> cb = [q commandBuffer];
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:pso1];
            [ce setAccelerationStructure:mid1 atBufferIndex:0];
            [ce setBuffer:rbuf offset:0 atIndex:1];
            [ce setBuffer:hbuf offset:0 atIndex:2];
            [ce useResource:mid2 usage:MTLResourceUsageRead];
            [ce useResource:blas usage:MTLResourceUsageRead];
            [ce dispatchThreads:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
            [ce endEncoding];
            finishExpectError(cb, @"single-level-pso-rejects-depth2");
        }

        TraceHit h2 = runTrace(dev, q, pso2, mid1, @[ mid2, blas ], 10.0f, 20.0f, @"trace-d2-mid1");
        require(h2.hit == 1u && fabsf(h2.dist - 5.0f) < 1e-3f, @"Depth-2 Mid1 ray hit mismatch");

        // Verify Mid2's preserved TOP_LEVEL_KHR alias still traces directly!
        TraceHit h2Alias = runTrace(dev, q, pso1, mid2, @[ blas ], 10.0f, 0.0f, @"trace-d1-mid2-alias");
        require(h2Alias.hit == 1u && fabsf(h2Alias.dist - 5.0f) < 1e-3f, @"Promoted Mid2 TOP_LEVEL alias trace failed");

        // 2. Refit promoted Mid2 (move X: 10 -> 14) and refit Mid1 -> world (14, 20, 0).
        {
            MTLAccelerationStructureInstanceDescriptor *p = (MTLAccelerationStructureInstanceDescriptor *)mid2InstBuf.contents;
            p->transformationMatrix = makeTranslate(14.0f, 0.0f, 0.0f);
            MTLAccelerationStructureSizes s2 = [dev accelerationStructureSizesWithDescriptor:mid2Desc];
            MTLAccelerationStructureSizes s1 = [dev accelerationStructureSizesWithDescriptor:mid1Desc];
            id<MTLBuffer> scr2 = [dev newBufferWithLength:s2.refitScratchBufferSize ?: 256 options:MTLResourceStorageModePrivate];
            id<MTLBuffer> scr1 = [dev newBufferWithLength:s1.refitScratchBufferSize ?: 256 options:MTLResourceStorageModePrivate];
            id<MTLCommandBuffer> cb = [q commandBuffer];
            id<MTLAccelerationStructureCommandEncoder> enc = [cb accelerationStructureCommandEncoder];
            [enc refitAccelerationStructure:mid2 descriptor:mid2Desc destination:mid2 scratchBuffer:scr2 scratchBufferOffset:0];
            [enc refitAccelerationStructure:mid1 descriptor:mid1Desc destination:mid1 scratchBuffer:scr1 scratchBufferOffset:0];
            [enc endEncoding];
            finishOK(cb, @"refit-d2-mid2-and-mid1");
        }
        TraceHit hRefit = runTrace(dev, q, pso2, mid1, @[ mid2, blas ], 14.0f, 20.0f, @"trace-d2-after-refit");
        require(hRefit.hit == 1u && fabsf(hRefit.dist - 5.0f) < 1e-3f, @"Depth-2 refit hit mismatch");

        // 3. Compaction of promoted Mid2 and re-nesting into Depth-2.
        {
            id<MTLBuffer> cszBuf = [dev newBufferWithLength:8 options:MTLResourceStorageModeShared];
            id<MTLCommandBuffer> cb = [q commandBuffer];
            id<MTLAccelerationStructureCommandEncoder> enc = [cb accelerationStructureCommandEncoder];
            [enc writeCompactedAccelerationStructureSize:mid2 toBuffer:cszBuf offset:0 sizeDataType:MTLDataTypeULong];
            [enc endEncoding];
            finishOK(cb, @"query-compact-mdlas");
            uint64_t cmpSize = *(const uint64_t *)cszBuf.contents;
            require(cmpSize > 0, @"compacted MDLAS size is 0");
            id<MTLAccelerationStructure> mid2Cmp = [dev newAccelerationStructureWithSize:(NSUInteger)cmpSize];
            cb = [q commandBuffer];
            enc = [cb accelerationStructureCommandEncoder];
            [enc copyAndCompactAccelerationStructure:mid2 toAccelerationStructure:mid2Cmp];
            [enc endEncoding];
            finishOK(cb, @"compact-mdlas");
            id<MTLAccelerationStructure> rootCmp = buildInstanceAS(
                dev, q, @[ mid2Cmp ], 0.0f, -10.0f, 0.0f, MTLAccelerationStructureUsageNone,
                nil, nil, @"build-d2-over-compacted-mdlas");
            TraceHit hCmp = runTrace(dev, q, pso2, rootCmp, @[ mid2Cmp, blas ], 14.0f, -10.0f, @"trace-d2-compacted");
            require(hCmp.hit == 1u && fabsf(hCmp.dist - 5.0f) < 1e-3f, @"Depth-2 compacted MDLAS hit mismatch");
        }

        // 4. Depth-3 build (Root3 -> Mid1 -> Mid2 -> BLAS): Root3 adds X=+6, Y=+5 -> world (20, 25, 0).
        id<MTLAccelerationStructure> root3 = buildInstanceAS(
            dev, q, @[ mid1 ], 6.0f, 5.0f, 0.0f, MTLAccelerationStructureUsageNone,
            nil, nil, @"build-d3-root3");
        TraceHit h3 = runTrace(dev, q, pso3, root3, @[ mid1, mid2, blas ], 20.0f, 25.0f, @"trace-d3-root3");
        require(h3.hit == 1u && fabsf(h3.dist - 5.0f) < 1e-3f, @"Depth-3 Root3 hit mismatch");

        // 5. Depth-2 Indirect instance AS referencing promoted Mid2 via gpuResourceID.
        if (@available(macOS 14.0, *)) {
            MTLIndirectAccelerationStructureInstanceDescriptor ind;
            memset(&ind, 0, sizeof(ind));
            ind.transformationMatrix = makeTranslate(0.0f, 30.0f, 0.0f);
            ind.options = MTLAccelerationStructureInstanceOptionOpaque;
            ind.mask = 0xFFu;
            ind.accelerationStructureID = mid2.gpuResourceID;
            uint32_t cnt = 1u;
            id<MTLBuffer> indBuf = [dev newBufferWithBytes:&ind length:sizeof(ind) options:MTLResourceStorageModeShared];
            id<MTLBuffer> cntBuf = [dev newBufferWithBytes:&cnt length:sizeof(cnt) options:MTLResourceStorageModeShared];
            MTLIndirectInstanceAccelerationStructureDescriptor *idsc =
                [MTLIndirectInstanceAccelerationStructureDescriptor descriptor];
            idsc.instanceDescriptorType = MTLAccelerationStructureInstanceDescriptorTypeIndirect;
            idsc.instanceDescriptorBuffer = indBuf;
            idsc.instanceCountBuffer = cntBuf;
            idsc.maxInstanceCount = 1;
            MTLAccelerationStructureSizes isz = [dev accelerationStructureSizesWithDescriptor:idsc];
            id<MTLAccelerationStructure> rootInd = [dev newAccelerationStructureWithSize:isz.accelerationStructureSize];
            id<MTLBuffer> iscr = [dev newBufferWithLength:isz.buildScratchBufferSize ?: 256 options:MTLResourceStorageModePrivate];
            id<MTLCommandBuffer> cb = [q commandBuffer];
            id<MTLAccelerationStructureCommandEncoder> enc = [cb accelerationStructureCommandEncoder];
            [enc useResource:mid2 usage:MTLResourceUsageRead];
            [enc buildAccelerationStructure:rootInd descriptor:idsc scratchBuffer:iscr scratchBufferOffset:0];
            [enc endEncoding];
            finishOK(cb, @"build-d2-indirect");
            TraceHit hInd = runTrace(dev, q, pso2, rootInd, @[ mid2, blas ], 14.0f, 30.0f, @"trace-d2-indirect");
            require(hInd.hit == 1u && fabsf(hInd.dist - 5.0f) < 1e-3f, @"Depth-2 Indirect hit mismatch");
        }

        // 5b. Depth-2 Motion instance AS referencing promoted Mid2 (when motion blur is enabled).
        const char *motEnv = getenv("GARNET_RT_MOTION");
        if (reference || (motEnv && strcmp(motEnv, "1") == 0)) {
            MTLPackedFloat4x3 xforms[2] = { makeTranslate(0.0f, 40.0f, 0.0f), makeTranslate(0.0f, 44.0f, 0.0f) };
            MTLAccelerationStructureMotionInstanceDescriptor minst;
            memset(&minst, 0, sizeof(minst));
            minst.options = MTLAccelerationStructureInstanceOptionOpaque;
            minst.mask = 0xFFu;
            minst.accelerationStructureIndex = 0u;
            minst.motionTransformsStartIndex = 0u;
            minst.motionTransformsCount = 2u;
            minst.motionStartBorderMode = MTLMotionBorderModeClamp;
            minst.motionEndBorderMode = MTLMotionBorderModeClamp;
            minst.motionStartTime = 0.0f;
            minst.motionEndTime = 1.0f;
            id<MTLBuffer> mibuf = [dev newBufferWithBytes:&minst length:sizeof(minst) options:MTLResourceStorageModeShared];
            id<MTLBuffer> mxbuf = [dev newBufferWithBytes:xforms length:sizeof(xforms) options:MTLResourceStorageModeShared];
            MTLInstanceAccelerationStructureDescriptor *md = [MTLInstanceAccelerationStructureDescriptor descriptor];
            md.instanceDescriptorType = MTLAccelerationStructureInstanceDescriptorTypeMotion;
            md.instanceCount = 1;
            md.instanceDescriptorBuffer = mibuf;
            md.motionTransformBuffer = mxbuf;
            md.motionTransformCount = 2;
            md.instancedAccelerationStructures = @[ mid2 ];
            MTLAccelerationStructureSizes msz = [dev accelerationStructureSizesWithDescriptor:md];
            require(msz.accelerationStructureSize > 0, @"Depth-2 Motion AS size is 0");
            id<MTLAccelerationStructure> rootMot = [dev newAccelerationStructureWithSize:msz.accelerationStructureSize];
            id<MTLBuffer> mscr = [dev newBufferWithLength:msz.buildScratchBufferSize ?: 256 options:MTLResourceStorageModePrivate];
            id<MTLCommandBuffer> cb = [q commandBuffer];
            id<MTLAccelerationStructureCommandEncoder> enc = [cb accelerationStructureCommandEncoder];
            [enc buildAccelerationStructure:rootMot descriptor:md scratchBuffer:mscr scratchBufferOffset:0];
            [enc endEncoding];
            finishOK(cb, @"build-d2-motion");
        }

        // 6. Negative fail-closed gates: Depth-4 and cycle/self-reference.
        if (!reference) {
            MTLAccelerationStructureInstanceDescriptor inst;
            memset(&inst, 0, sizeof(inst));
            inst.transformationMatrix = makeTranslate(1.0f, 0.0f, 0.0f);
            inst.mask = 0xFFu;
            id<MTLBuffer> ibuf = [dev newBufferWithBytes:&inst length:sizeof(inst) options:MTLResourceStorageModeShared];

            // Depth-4 attempt: Root4 -> Root3 (depth 3).
            MTLInstanceAccelerationStructureDescriptor *d4 = [MTLInstanceAccelerationStructureDescriptor descriptor];
            d4.instanceCount = 1;
            d4.instanceDescriptorBuffer = ibuf;
            d4.instancedAccelerationStructures = @[ root3 ];
            MTLAccelerationStructureSizes sz4 = [dev accelerationStructureSizesWithDescriptor:d4];
            if (sz4.accelerationStructureSize > 0) {
                id<MTLAccelerationStructure> root4 = [dev newAccelerationStructureWithSize:sz4.accelerationStructureSize];
                id<MTLBuffer> scr4 = [dev newBufferWithLength:sz4.buildScratchBufferSize ?: 256 options:MTLResourceStorageModePrivate];
                id<MTLCommandBuffer> cb = [q commandBuffer];
                id<MTLAccelerationStructureCommandEncoder> enc = [cb accelerationStructureCommandEncoder];
                [enc buildAccelerationStructure:root4 descriptor:d4 scratchBuffer:scr4 scratchBufferOffset:0];
                [enc endEncoding];
                finishExpectError(cb, @"depth4-rejected");
            }

            // Self-reference: Mid2 -> Mid2.
            MTLInstanceAccelerationStructureDescriptor *dSelf = [MTLInstanceAccelerationStructureDescriptor descriptor];
            dSelf.instanceCount = 1;
            dSelf.instanceDescriptorBuffer = ibuf;
            dSelf.instancedAccelerationStructures = @[ mid2 ];
            {
                id<MTLBuffer> scr = [dev newBufferWithLength:4096 options:MTLResourceStorageModePrivate];
                id<MTLCommandBuffer> cb = [q commandBuffer];
                id<MTLAccelerationStructureCommandEncoder> enc = [cb accelerationStructureCommandEncoder];
                [enc buildAccelerationStructure:mid2 descriptor:dSelf scratchBuffer:scr scratchBufferOffset:0];
                [enc endEncoding];
                finishExpectError(cb, @"self-reference-rejected");
            }

            // 2-hop cycle: Mid2 -> Mid1 (while Mid1 -> Mid2).
            MTLInstanceAccelerationStructureDescriptor *dCyc = [MTLInstanceAccelerationStructureDescriptor descriptor];
            dCyc.instanceCount = 1;
            dCyc.instanceDescriptorBuffer = ibuf;
            dCyc.instancedAccelerationStructures = @[ mid1 ];
            {
                id<MTLBuffer> scr = [dev newBufferWithLength:4096 options:MTLResourceStorageModePrivate];
                id<MTLCommandBuffer> cb = [q commandBuffer];
                id<MTLAccelerationStructureCommandEncoder> enc = [cb accelerationStructureCommandEncoder];
                [enc buildAccelerationStructure:mid2 descriptor:dCyc scratchBuffer:scr scratchBufferOffset:0];
                [enc endEncoding];
                finishExpectError(cb, @"2-cycle-rejected");
            }
        }

        printf("METAL3_RT_MLAS_PASS\n");
        return 0;
    }
}
