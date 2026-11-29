#import <Metal/Metal.h>
#include <assert.h>

#include "../GarnetDevice.m"

static void test_commands(id<MTLDevice> device) API_AVAILABLE(macos(26.0)) {
    MTL4CommandAllocatorDescriptor *descriptor = [MTL4CommandAllocatorDescriptor new];
    descriptor.label = @"recording arena";
    NSError *error = nil;
    id<MTL4CommandAllocator> allocator = [device newCommandAllocatorWithDescriptor:descriptor error:&error];
    descriptor.label = @"changed";
    assert(allocator.device == device && [allocator.label isEqualToString:@"recording arena"]);
    id<MTL4CommandQueue> queue = [device newMTL4CommandQueue];
    id<MTLSharedEvent> event = [device newSharedEvent];
    id<MTL4CommandBuffer> commands[] = {[device newCommandBuffer], [device newCommandBuffer]};
    assert(queue && event && commands[0] && commands[1]);
    for (uint64_t frame = 1; frame <= 3; ++frame) {
        for (NSUInteger index = 0; index < 2; ++index) {
            [commands[index] beginCommandBufferWithAllocator:allocator];
            BOOL rejected = NO;
            @try { [allocator reset]; }
            @catch (NSException *exception) { rejected = [exception.name isEqualToString:NSInternalInconsistencyException]; }
            assert(rejected);
            [commands[index] endCommandBuffer];
        }
        [queue commit:commands count:2];
        [queue signalEvent:event value:frame];
        assert([event waitUntilSignaledValue:frame timeoutMS:5000]);
        assert(allocator.allocatedSize > 0);
        [allocator reset];
    }
    MTLTensorDescriptor *tensor = [MTLTensorDescriptor new];
    const NSInteger shape[] = {7, 11, 13};
    tensor.dataType = MTLTensorDataTypeFloat16;
    tensor.dimensions = [[MTLTensorExtents alloc] initWithRank:3 values:shape];
    MTLSizeAndAlign size = [device tensorSizeAndAlignWithDescriptor:tensor];
    assert(size.size >= 2002 && size.align >= 2);
    tensor.usage = MTLTensorUsageMachineLearning;
    assert([device tensorSizeAndAlignWithDescriptor:tensor].size == 0);
    tensor.usage = MTLTensorUsageCompute;
    id<MTLTensor> owned = [device newTensorWithDescriptor:tensor error:&error];
    assert(owned && !owned.buffer && owned.allocatedSize >= 2002);
    id<MTLBuffer> backing = [device newBufferWithLength:64 options:MTLResourceStorageModeShared];
    const NSInteger viewShape[] = {3, 2}, viewStrides[] = {1, 5};
    tensor.dimensions = [[MTLTensorExtents alloc] initWithRank:2 values:viewShape];
    tensor.strides = [[MTLTensorExtents alloc] initWithRank:2 values:viewStrides];
    id<MTLTensor> view = [backing newTensorWithDescriptor:tensor offset:16 error:&error];
    assert(view && view.buffer == backing && view.bufferOffset == 16);
    const NSInteger sliceOrigin[] = {1, 0}, sliceShape[] = {2, 2}, sliceStrides[] = {1, 2};
    MTLTensorExtents *origin = [[MTLTensorExtents alloc] initWithRank:2 values:sliceOrigin];
    MTLTensorExtents *extent = [[MTLTensorExtents alloc] initWithRank:2 values:sliceShape];
    MTLTensorExtents *strides = [[MTLTensorExtents alloc] initWithRank:2 values:sliceStrides];
    const uint16_t input[] = {3, 5, 8, 13};
    [view replaceSliceOrigin:origin sliceDimensions:extent withBytes:input strides:strides];
    const uint16_t *words = backing.contents;
    assert(words[9] == 3 && words[10] == 5 && words[14] == 8 && words[15] == 13);
    uint16_t readback[4] = {0};
    [view getBytes:readback strides:strides fromSliceOrigin:origin sliceDimensions:extent];
    assert(!memcmp(input, readback, sizeof(input)));
    assert(![backing newTensorWithDescriptor:tensor offset:60 error:&error] && error.code == MTLTensorErrorInvalidDescriptor);
    id<MTL4Compiler> compiler = [device newCompilerWithDescriptor:[MTL4CompilerDescriptor new] error:&error];
    assert(compiler && compiler.device == device);
    MTL4LibraryDescriptor *libraryDesc = [MTL4LibraryDescriptor new];
    libraryDesc.source = @"#include <metal_stdlib>\nusing namespace metal; kernel void fill(device uint *out [[buffer(0)]]) { *out = 17; }";
    id<MTLLibrary> library = [compiler newLibraryWithDescriptor:libraryDesc error:&error];
    assert(library);
    MTL4LibraryFunctionDescriptor *function = [MTL4LibraryFunctionDescriptor new];
    function.library = library;
    function.name = @"fill";
    MTL4ComputePipelineDescriptor *compute = [MTL4ComputePipelineDescriptor new];
    compute.computeFunctionDescriptor = function;
    dispatch_semaphore_t compiled = dispatch_semaphore_create(0);
    id<MTL4CompilerTask> task = [compiler newComputePipelineStateWithDescriptor:compute compilerTaskOptions:nil
        completionHandler:^(id<MTLComputePipelineState> state, NSError *failure) {
            assert(state && !failure);
            dispatch_semaphore_signal(compiled);
        }];
    assert(dispatch_semaphore_wait(compiled, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC)) == 0);
    assert(task.status == MTL4CompilerTaskStatusFinished);
    error = nil;
    assert(![compiler newRenderPipelineStateWithDescriptor:[MTL4TileRenderPipelineDescriptor new] compilerTaskOptions:nil error:&error] && error);
    error = nil;
    assert(![compiler newMachineLearningPipelineStateWithDescriptor:[MTL4MachineLearningPipelineDescriptor new] error:&error] && error);
    puts("Metal 4 public command buffers retired in one commit and reused their allocator");
}

static void test_arguments(void) API_AVAILABLE(macos(26.0)) {
    _Static_assert((uint64_t)MTLStageVertex == RDNA4MTL4_STAGE_VERTEX &&
                   (uint64_t)MTLStageFragment == RDNA4MTL4_STAGE_FRAGMENT &&
                   (uint64_t)MTLStageObject == RDNA4MTL4_STAGE_OBJECT &&
                   (uint64_t)MTLStageMesh == RDNA4MTL4_STAGE_MESH &&
                   (uint64_t)MTLStageDispatch == RDNA4MTL4_STAGE_DISPATCH &&
                   (uint64_t)MTLStageBlit == RDNA4MTL4_STAGE_BLIT &&
                   (uint64_t)MTLStageAccelerationStructure == RDNA4MTL4_STAGE_ACCELERATION_STRUCTURE &&
                   (uint64_t)MTLStageAll == INT64_MAX, "Metal 4 stage ABI");
    _Static_assert((uint64_t)MTL4VisibilityOptionDevice == RDNA4MTL4_VISIBILITY_DEVICE &&
                   (uint64_t)MTL4VisibilityOptionResourceAlias == RDNA4MTL4_VISIBILITY_RESOURCE_ALIAS, "Metal 4 visibility ABI");
    @autoreleasepool {
        id<MTLDevice> device = (id<MTLDevice>)[NSObject new];
        MTL4ArgumentTableDescriptor *descriptor = [MTL4ArgumentTableDescriptor new];
        descriptor.maxBufferBindCount = 31;
        descriptor.maxTextureBindCount = 128;
        descriptor.maxSamplerStateBindCount = 16;
        descriptor.label = @"bindings";
        descriptor.supportAttributeStrides = YES;
        NSError *error = nil;
        RDNA4MTL4ArgumentTable *table = [[RDNA4MTL4ArgumentTable alloc] initWithDevice:device descriptor:descriptor error:&error];
        assert(table && !error && table.device == device && [table.label isEqualToString:@"bindings"]);
        [table setAddress:0x2000 attributeStride:32 atIndex:30];
        [table setTexture:(MTLResourceID){._impl = 44} atIndex:127];
        [table setSamplerState:(MTLResourceID){._impl = 55} atIndex:15];
        descriptor.maxBufferBindCount = 1;
        descriptor.label = @"changed";
        rdna4mtl4_arguments snapshot = [table rdna4Snapshot];
        rdna4mtl4_binding binding;
        assert([table.label isEqualToString:@"bindings"]);
        assert(rdna4mtl4_argument_read(&snapshot, RDNA4MTL4_ADDRESS, 30, &binding));
        assert(binding.kind == RDNA4MTL4_ADDRESS_STRIDED && binding.value == 0x2000 && binding.stride == 32);
        [table setResource:(MTLResourceID){._impl = 99} atBufferIndex:30];
        assert(rdna4mtl4_argument_read(&snapshot, RDNA4MTL4_ADDRESS, 30, &binding) && binding.value == 0x2000);
        snapshot = [table rdna4Snapshot];
        assert(rdna4mtl4_argument_read(&snapshot, RDNA4MTL4_ADDRESS, 30, &binding) && binding.value == 99);
        assert(rdna4mtl4_argument_read(&snapshot, RDNA4MTL4_TEXTURE, 127, &binding) && binding.value == 44);

        BOOL rejected = NO;
        @try { [table setAddress:1 atIndex:31]; }
        @catch (NSException *exception) { rejected = [exception.name isEqualToString:NSInvalidArgumentException]; }
        assert(rejected);

        descriptor.maxBufferBindCount = 32;
        assert(![[RDNA4MTL4ArgumentTable alloc] initWithDevice:device descriptor:descriptor error:&error] && error);
        puts("Metal 4 argument table snapshot and bounds passed");
    }
}

int main(int argc, const char **argv) {
    if (@available(macOS 26.0, *)) {
        @autoreleasepool {
            test_arguments();
            if (argc == 2 && !strcmp(argv[1], "--commands")) {
                setenv("GARNET_METAL4", "1", 1);
                id<MTLDevice> device = (id<MTLDevice>)[GarnetDevice new];
                assert(device && ![device supportsFamily:MTLGPUFamilyMetal4]);
                test_commands(device);
            } else if (argc != 1) return 2;
        }
    }
    else return 77;
    return 0;
}
