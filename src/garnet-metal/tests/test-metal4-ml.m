// Metal 4 machine learning pipeline & encoder live fixture (macOS 26+).
// Build via: bash src/garnet-metal/tests/run-metal-test.sh --build-only metal4-ml <out>
// Run:       GARNET_METAL4=1 <out>/test-metal4-ml [--system|--bundle PATH]
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <Metal/MTL4ArgumentTable.h>
#import <Metal/MTL4CommandAllocator.h>
#import <Metal/MTL4CommandBuffer.h>
#import <Metal/MTL4CommandQueue.h>
#import <Metal/MTL4Compiler.h>
#import <Metal/MTL4LibraryFunctionDescriptor.h>
#import <Metal/MTL4MachineLearningCommandEncoder.h>
#import <Metal/MTL4MachineLearningPipeline.h>
#import <Metal/MTLTensor.h>
#import <objc/message.h>
#import <objc/runtime.h>

#include <dlfcn.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "garnet_mtl4_ml_pure.h"

@interface NSObject (GarnetMLTestInit)
- (instancetype)initWithAcceleratorPort:(uint32_t)port;
@end

@protocol GarnetMLTestGraphProxy <NSObject>
@optional
+ (id)deviceWithMTLDevice:(id<MTLDevice>)metalDevice;
- (instancetype)initWithShape:(NSArray<NSNumber *> *)shape dataType:(uint32_t)dataType;
- (id)placeholderWithShape:(NSArray<NSNumber *> *)shape dataType:(uint32_t)dataType name:(NSString *)name;
- (id)constantWithScalar:(double)scalar dataType:(uint32_t)dataType;
- (id)multiplicationWithPrimaryTensor:(id)lhs secondaryTensor:(id)rhs name:(NSString *)name;
- (id)compileWithDevice:(id)device feeds:(NSDictionary *)feeds targetTensors:(NSArray *)targets targetOperations:(NSArray *)ops compilationDescriptor:(id)desc;
- (void)serializeToMPSGraphPackageAtURL:(NSURL *)url descriptor:(id)desc;
- (void)createMetalPackageAtURL:(NSURL *)url descriptor:(id)desc;
@end

static void failf(const char *msg) __attribute__((noreturn));
static void failf(const char *msg) {
    fprintf(stderr, "METAL4_ML_FAIL %s\n", msg);
    exit(1);
}

static void require(bool cond, const char *msg) {
    if (!cond) failf(msg);
}

static id<MTLDevice> open_device(bool useSystem, const char *bundlePath) {
    if (useSystem) {
        id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
        require(dev != nil, "MTLCreateSystemDefaultDevice returned nil");
        return dev;
    }
    if (bundlePath && bundlePath[0]) {
        NSBundle *b = [NSBundle bundleWithPath:[NSString stringWithUTF8String:bundlePath]];
        require(b && [b load], "failed to load GarnetMetal.bundle");
        Class cls = [b classNamed:@"GarnetDevice"];
        require(cls != Nil, "GarnetDevice class missing in bundle");
        void *iokit = dlopen("/System/Library/Frameworks/IOKit.framework/IOKit", RTLD_LAZY);
        typedef uint32_t (*matching_fn)(uint32_t, CFDictionaryRef);
        typedef CFDictionaryRef (*service_matching_fn)(const char *);
        typedef int (*release_fn)(uint32_t);
        matching_fn getService = iokit ? (matching_fn)dlsym(iokit, "IOServiceGetMatchingService") : NULL;
        service_matching_fn makeMatch = iokit ? (service_matching_fn)dlsym(iokit, "IOServiceMatching") : NULL;
        release_fn relObj = iokit ? (release_fn)dlsym(iokit, "IOObjectRelease") : NULL;
        uint32_t port = (getService && makeMatch) ? getService(0u, makeMatch("GarnetAccelerator")) : 0u;
        id<MTLDevice> dev = port ? [[cls alloc] initWithAcceleratorPort:port] : [cls new];
        if (port && relObj) relObj(port);
        require(dev != nil, "failed to create GarnetDevice from bundle");
        return dev;
    }
    NSArray<id<MTLDevice>> *devices = MTLCopyAllDevices();
    for (id<MTLDevice> dev in devices) {
        if ([NSStringFromClass([dev class]) isEqualToString:@"GarnetDevice"]) return dev;
    }
    id<MTLDevice> fallback = MTLCreateSystemDefaultDevice();
    require(fallback != nil, "no Metal device available");
    return fallback;
}

static NSURL *build_mul2_mtlpackage(id<MTLDevice> device, NSURL *tmpDir, NSURL **rawMpsPkgOut) {
    require(dlopen("/System/Library/Frameworks/MetalPerformanceShaders.framework/MetalPerformanceShaders",
                   RTLD_LAZY | RTLD_LOCAL) != NULL, "dlopen MPS failed");
    require(dlopen("/System/Library/Frameworks/MetalPerformanceShadersGraph.framework/MetalPerformanceShadersGraph",
                   RTLD_LAZY | RTLD_LOCAL) != NULL, "dlopen MPSGraph failed");

    Class graphCls = NSClassFromString(@"MPSGraph");
    Class devCls = NSClassFromString(@"MPSGraphDevice");
    Class shapedCls = NSClassFromString(@"MPSGraphShapedType");
    Class serDescCls = NSClassFromString(@"MPSGraphExecutableSerializationDescriptor");
    require(graphCls && devCls && shapedCls && serDescCls, "MPSGraph classes unavailable");

    id<GarnetMLTestGraphProxy> graph = [graphCls new];
    NSArray<NSNumber *> *shape = @[@1, @4];
    id x = [graph placeholderWithShape:shape dataType:GARNET_ML_MPS_DTYPE_FLOAT32 name:@"x"];
    id two = [graph constantWithScalar:2.0 dataType:GARNET_ML_MPS_DTYPE_FLOAT32];
    id y = [graph multiplicationWithPrimaryTensor:x secondaryTensor:two name:@"mul2"];
    require(x && two && y, "failed to construct MPSGraph mul2");

    id gdev = [(Class<GarnetMLTestGraphProxy>)devCls deviceWithMTLDevice:device];
    id xType = [(id<GarnetMLTestGraphProxy>)[shapedCls alloc] initWithShape:shape dataType:GARNET_ML_MPS_DTYPE_FLOAT32];
    id<GarnetMLTestGraphProxy> exec = [graph compileWithDevice:gdev feeds:@{ x: xType } targetTensors:@[y] targetOperations:nil compilationDescriptor:nil];
    require(exec != nil, "MPSGraph compileWithDevice failed");

    id serDesc = [serDescCls new];
    NSURL *rawMpsURL = [tmpDir URLByAppendingPathComponent:@"raw.mpsgraphpackage" isDirectory:YES];
    [exec serializeToMPSGraphPackageAtURL:rawMpsURL descriptor:serDesc];
    if (rawMpsPkgOut) *rawMpsPkgOut = rawMpsURL;

    NSURL *pkgURL = [tmpDir URLByAppendingPathComponent:@"tiny_mul2.mtlpackage" isDirectory:YES];
    if ([exec respondsToSelector:@selector(createMetalPackageAtURL:descriptor:)]) {
        [exec createMetalPackageAtURL:pkgURL descriptor:serDesc];
    } else {
        NSError *fsErr = nil;
        NSFileManager *fm = [NSFileManager defaultManager];
        require([fm createDirectoryAtURL:pkgURL withIntermediateDirectories:YES attributes:nil error:&fsErr],
                "failed to create .mtlpackage directory");
        NSURL *innerURL = [pkgURL URLByAppendingPathComponent:@"library.mpsgraphpackage" isDirectory:YES];
        [exec serializeToMPSGraphPackageAtURL:innerURL descriptor:serDesc];
        NSString *manifest =
            @"{\"mtlpackage\":{\"version\":{\"major\":1,\"minor\":0,\"patch\":0},"
             "\"pkgtype\":\"MLLibrary\",\"content\":{\"mpspkgname\":\"library.mpsgraphpackage\"}}}\n";
        require([manifest writeToURL:[pkgURL URLByAppendingPathComponent:@"manifest.json"]
                          atomically:YES encoding:NSUTF8StringEncoding error:&fsErr],
                "failed to write manifest.json");
    }
    return pkgURL;
}

static void run_ml_test(id<MTLDevice> device) API_AVAILABLE(macos(26.0)) {
    NSFileManager *fm = [NSFileManager defaultManager];
    NSURL *tmpDir = [fm.temporaryDirectory URLByAppendingPathComponent:
        [NSString stringWithFormat:@"garnet-m4-ml-%d", getpid()] isDirectory:YES];
    NSError *err = nil;
    require([fm createDirectoryAtURL:tmpDir withIntermediateDirectories:YES attributes:nil error:&err],
            "failed to create temp directory");

    @try {
        NSURL *rawMpsURL = nil;
        NSURL *pkgURL = build_mul2_mtlpackage(device, tmpDir, &rawMpsURL);

        // 1. Negative: raw .mpsgraphpackage and path-traversal .mtlpackage must fail closed.
        err = nil;
        require([device newLibraryWithURL:rawMpsURL error:&err] == nil && err != nil,
                "raw .mpsgraphpackage should be rejected");

        NSURL *badPkgURL = [tmpDir URLByAppendingPathComponent:@"bad_traversal.mtlpackage" isDirectory:YES];
        require([fm createDirectoryAtURL:badPkgURL withIntermediateDirectories:YES attributes:nil error:&err],
                "failed to create bad_traversal.mtlpackage");
        NSString *badManifest =
            @"{\"mtlpackage\":{\"version\":{\"major\":1},\"pkgtype\":\"MLLibrary\",\"content\":{\"mpspkgname\":\"../raw.mpsgraphpackage\"}}}";
        require([badManifest writeToURL:[badPkgURL URLByAppendingPathComponent:@"manifest.json"]
                             atomically:YES encoding:NSUTF8StringEncoding error:&err],
                "failed to write bad manifest");
        err = nil;
        require([device newLibraryWithURL:badPkgURL error:&err] == nil && err != nil,
                "path-traversal .mtlpackage should be rejected");

        // 2. Load valid .mtlpackage via newLibraryWithURL:error:.
        err = nil;
        id<MTLLibrary> mlLib = [device newLibraryWithURL:pkgURL error:&err];
        require(mlLib != nil && err == nil, "newLibraryWithURL failed on valid .mtlpackage");
        require([mlLib.functionNames containsObject:@"main"], "ML library missing 'main' entry");

        // 3. Compile via MTL4Compiler.
        id<MTL4Compiler> compiler = [device newCompilerWithDescriptor:[MTL4CompilerDescriptor new] error:&err];
        require(compiler != nil, "newCompilerWithDescriptor failed");

        err = nil;
        require([compiler newMachineLearningPipelineStateWithDescriptor:[MTL4MachineLearningPipelineDescriptor new]
                                                                  error:&err] == nil && err != nil,
                "empty ML pipeline descriptor must fail closed");

        MTL4LibraryFunctionDescriptor *fnDesc = [MTL4LibraryFunctionDescriptor new];
        fnDesc.library = mlLib;
        fnDesc.name = @"main";

        MTL4MachineLearningPipelineDescriptor *mlDesc = [MTL4MachineLearningPipelineDescriptor new];
        mlDesc.label = @"tiny_mul2";
        mlDesc.machineLearningFunctionDescriptor = fnDesc;
        const NSInteger inputDims[] = { 4, 1 }; // innermost-first for MPSGraph [1, 4]
        [mlDesc setInputDimensions:[[MTLTensorExtents alloc] initWithRank:2 values:inputDims] atBufferIndex:0];

        err = nil;
        id<MTL4MachineLearningPipelineState> pso =
            [compiler newMachineLearningPipelineStateWithDescriptor:mlDesc error:&err];
        if (err) fprintf(stderr, "METAL4_ML compile error: %s\n", err.description.UTF8String);
        require(pso != nil && err == nil, "newMachineLearningPipelineStateWithDescriptor failed");
        require(pso.device == device && [pso.label isEqualToString:@"tiny_mul2"], "ML pipeline metadata mismatch");
        require(pso.reflection != nil && pso.reflection.bindings.count == 2, "ML pipeline reflection bindings mismatch");

        id<MTL4CommandAllocator> allocator = [device newCommandAllocator];
        id<MTL4CommandBuffer> cmdBuf = [device newCommandBuffer];
        id<MTL4CommandQueue> queue = [device newMTL4CommandQueue];
        id<MTLSharedEvent> event = [device newSharedEvent];
        require(allocator && cmdBuf && queue && event, "Metal 4 command objects unavailable");

        MTL4ArgumentTableDescriptor *tableDesc = [MTL4ArgumentTableDescriptor new];
        tableDesc.maxBufferBindCount = 4;
        id<MTL4ArgumentTable> argTable = [device newArgumentTableWithDescriptor:tableDesc error:&err];
        require(argTable != nil, "newArgumentTableWithDescriptor failed");

        id<MTLHeap> heap = nil;
        const NSUInteger heapSize = pso.intermediatesHeapSize > 0 ? pso.intermediatesHeapSize : 4096u;
        MTLHeapDescriptor *hd = [MTLHeapDescriptor new];
        hd.type = MTLHeapTypePlacement;
        hd.storageMode = MTLStorageModePrivate;
        hd.size = heapSize;
        heap = [device newHeapWithDescriptor:hd];
        require(heap != nil, "failed to allocate placement intermediates heap");

        // 4. Standalone MTLTensor dispatch (offset 0) & exact readback.
        MTLTensorDescriptor *tDesc = [MTLTensorDescriptor new];
        tDesc.dataType = MTLTensorDataTypeFloat32;
        tDesc.usage = MTLTensorUsageMachineLearning;
        tDesc.dimensions = [[MTLTensorExtents alloc] initWithRank:2 values:inputDims];
        tDesc.storageMode = MTLStorageModeShared;

        id<MTLTensor> inTensor = [device newTensorWithDescriptor:tDesc error:&err];
        id<MTLTensor> outTensor = [device newTensorWithDescriptor:tDesc error:&err];
        require(inTensor && outTensor, "newTensorWithDescriptor failed for ML tensors");

        const NSInteger zero2[] = { 0, 0 };
        const NSInteger hostStrides[] = { 1, 4 };
        MTLTensorExtents *origin = [[MTLTensorExtents alloc] initWithRank:2 values:zero2];
        MTLTensorExtents *extent = [[MTLTensorExtents alloc] initWithRank:2 values:inputDims];
        MTLTensorExtents *strides = [[MTLTensorExtents alloc] initWithRank:2 values:hostStrides];

        const float hostIn[4] = { 1.0f, 2.0f, 3.0f, 4.0f };
        float hostOut[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
        [inTensor replaceSliceOrigin:origin sliceDimensions:extent withBytes:hostIn strides:strides];
        [outTensor replaceSliceOrigin:origin sliceDimensions:extent withBytes:hostOut strides:strides];

        [argTable setResource:inTensor.gpuResourceID atBufferIndex:0];
        [argTable setResource:outTensor.gpuResourceID atBufferIndex:1];

        [cmdBuf beginCommandBufferWithAllocator:allocator];
        id<MTL4MachineLearningCommandEncoder> mlEnc = [cmdBuf machineLearningCommandEncoder];
        require(mlEnc != nil, "machineLearningCommandEncoder returned nil");
        [mlEnc setPipelineState:pso];
        [mlEnc setArgumentTable:argTable];
        [mlEnc dispatchNetworkWithIntermediatesHeap:heap];
        [mlEnc barrierAfterEncoderStages:MTLStageMachineLearning
                     beforeEncoderStages:MTLStageDispatch
                       visibilityOptions:MTL4VisibilityOptionDevice];
        [mlEnc endEncoding];
        [cmdBuf endCommandBuffer];

        [queue commit:&cmdBuf count:1];
        [queue signalEvent:event value:1];
        require([event waitUntilSignaledValue:1 timeoutMS:5000], "ML dispatch timed out");

        [outTensor getBytes:hostOut strides:strides fromSliceOrigin:origin sliceDimensions:extent];
        for (int i = 0; i < 4; ++i) {
            const float expected = hostIn[i] * 2.0f;
            require(fabsf(hostOut[i] - expected) < 1e-5f, "standalone tensor ML output mismatch");
        }

        // 5. Buffer-view MTLTensor dispatch with non-zero byte offsets on one backing buffer.
        id<MTLBuffer> sharedBuf = [device newBufferWithLength:256 options:MTLResourceStorageModeShared];
        require(sharedBuf != nil, "newBufferWithLength failed");
        const float viewIn[4] = { 10.0f, -5.0f, 0.25f, 42.0f };
        memcpy((uint8_t *)sharedBuf.contents + 64, viewIn, sizeof(viewIn));
        memset((uint8_t *)sharedBuf.contents + 128, 0, sizeof(viewIn));

        id<MTLTensor> inView = [sharedBuf newTensorWithDescriptor:tDesc offset:64 error:&err];
        id<MTLTensor> outView = [sharedBuf newTensorWithDescriptor:tDesc offset:128 error:&err];
        require(inView && outView, "buffer-backed ML tensor view creation failed");

        [argTable setResource:inView.gpuResourceID atBufferIndex:0];
        [argTable setResource:outView.gpuResourceID atBufferIndex:1];

        [allocator reset];
        [cmdBuf beginCommandBufferWithAllocator:allocator];
        mlEnc = [cmdBuf machineLearningCommandEncoder];
        require(mlEnc != nil, "second machineLearningCommandEncoder returned nil");
        [mlEnc setPipelineState:pso];
        [mlEnc setArgumentTable:argTable];
        [mlEnc dispatchNetworkWithIntermediatesHeap:heap];
        [mlEnc endEncoding];
        [cmdBuf endCommandBuffer];

        [queue commit:&cmdBuf count:1];
        [queue signalEvent:event value:2];
        require([event waitUntilSignaledValue:2 timeoutMS:5000], "offset-view ML dispatch timed out");

        const float *viewOut = (const float *)((const uint8_t *)sharedBuf.contents + 128);
        for (int i = 0; i < 4; ++i) {
            const float expected = viewIn[i] * 2.0f;
            require(fabsf(viewOut[i] - expected) < 1e-5f, "offset-view tensor ML output mismatch");
        }

        // 6. Negative: missing output binding must throw NSInvalidArgumentException.
        [argTable setResource:(MTLResourceID){._impl = 0} atBufferIndex:1];
        [allocator reset];
        [cmdBuf beginCommandBufferWithAllocator:allocator];
        mlEnc = [cmdBuf machineLearningCommandEncoder];
        [mlEnc setPipelineState:pso];
        [mlEnc setArgumentTable:argTable];
        bool caught = false;
        @try {
            [mlEnc dispatchNetworkWithIntermediatesHeap:heap];
        } @catch (NSException *ex) {
            caught = [ex.name isEqualToString:NSInvalidArgumentException];
        }
        [mlEnc endEncoding];
        [cmdBuf endCommandBuffer];
        require(caught, "unbound ML output slot did not fail closed");

        puts("METAL4_ML_PASS standalone=[2,4,6,8] offset_view=[20,-10,0.5,84]");
    } @finally {
        [fm removeItemAtURL:tmpDir error:nil];
    }
}

int main(int argc, const char **argv) {
    bool useSystem = false;
    const char *bundlePath = NULL;
    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--system") == 0) useSystem = true;
        else if (strcmp(argv[i], "--bundle") == 0 && i + 1 < argc) bundlePath = argv[++i];
        else failf("unknown argument");
    }
    if (@available(macOS 26.0, *)) {
        @autoreleasepool {
            setenv("GARNET_METAL4", "1", 1);
            id<MTLDevice> dev = open_device(useSystem, bundlePath);
            require([dev supportsFamily:MTLGPUFamilyMetal4], "device does not report Metal 4 support");
            run_ml_test(dev);
        }
        return 0;
    }
    return 77;
}
