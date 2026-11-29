#import <Metal/Metal.h>
#import <Metal/MTL4AccelerationStructure.h>
#import <Metal/MTL4BinaryFunction.h>
#import <Metal/MTL4BinaryFunctionDescriptor.h>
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
    MTL4CounterHeapDescriptor *counterDescriptor = [MTL4CounterHeapDescriptor new];
    counterDescriptor.type = MTL4CounterHeapTypeTimestamp;
    counterDescriptor.count = 3;
    const NSUInteger counterBytes = 3 * sizeof(MTL4TimestampHeapEntry);
    assert([device sizeOfCounterHeapEntry:MTL4CounterHeapTypeTimestamp] == sizeof(MTL4TimestampHeapEntry));
    id<MTL4CounterHeap> counters = [device newCounterHeapWithDescriptor:counterDescriptor error:&error];
    id<MTLBuffer> counterOutput = [device newBufferWithLength:counterBytes + 8 options:MTLResourceStorageModeShared];
    const MTL4BufferRange counterRange = {counterOutput.gpuAddress + 8, counterBytes};
    assert(counters.count == 3 && counters.type == MTL4CounterHeapTypeTimestamp && counterOutput);
    for (uint64_t frame = 1; frame <= 3; ++frame) {
        for (NSUInteger index = 0; index < 2; ++index) {
            [commands[index] beginCommandBufferWithAllocator:allocator];
            BOOL rejected = NO;
            @try { [allocator reset]; }
            @catch (NSException *exception) { rejected = [exception.name isEqualToString:NSInternalInconsistencyException]; }
            assert(rejected);
            [commands[index] writeTimestampIntoHeap:counters atIndex:index];
            if (index) [commands[index] resolveCounterHeap:counters withRange:NSMakeRange(0, 3)
                intoBuffer:counterRange waitFence:nil updateFence:nil];
            [commands[index] endCommandBuffer];
        }
        MTL4CommitOptions *options = [MTL4CommitOptions new];
        dispatch_semaphore_t feedbackReady = dispatch_semaphore_create(0);
        [options addFeedbackHandler:^(id<MTL4CommitFeedback> feedback) {
            assert(feedback && !feedback.error);
            assert(feedback.GPUStartTime <= feedback.GPUEndTime);
            dispatch_semaphore_signal(feedbackReady);
        }];
        [queue commit:commands count:2 options:options];
        [queue signalEvent:event value:frame];
        assert([event waitUntilSignaledValue:frame timeoutMS:5000]);
        assert(dispatch_semaphore_wait(feedbackReady, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC)) == 0);
        NSData *samples = [counters resolveCounterRange:NSMakeRange(0, 3)];
        assert(samples.length == counterBytes && !memcmp(samples.bytes, (const uint8_t *)counterOutput.contents + 8, counterBytes));
        const MTL4TimestampHeapEntry *timestamps = samples.bytes;
        assert(timestamps[0].timestamp && timestamps[1].timestamp >= timestamps[0].timestamp && !timestamps[2].timestamp);
        [counters invalidateCounterRange:NSMakeRange(0, 2)];
        const uint64_t zeros[3] = {0};
        assert(!memcmp([counters resolveCounterRange:NSMakeRange(0, 3)].bytes, zeros, counterBytes));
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
    assert(owned.gpuResourceID._impl && view.gpuResourceID._impl && owned.gpuResourceID._impl != view.gpuResourceID._impl);
    RDNA4Buffer *gpuTensor = rdna4_mtl4_lookup_tensor(device, view.gpuResourceID._impl);
    const rdna4_tensor_gpu_descriptor *gpuDescriptor = [gpuTensor contents];
    assert(gpuDescriptor && gpuDescriptor->address == backing.gpuAddress + 16 && gpuDescriptor->extents[1] == 2 &&
        gpuDescriptor->byte_strides[1] == 10);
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
    MTLHeapDescriptor *heapDescriptor = [MTLHeapDescriptor new];
    heapDescriptor.storageMode = MTLStorageModePrivate;
    heapDescriptor.size = [device heapBufferSizeAndAlignWithLength:64 options:MTLResourceStorageModePrivate].size;
    id<MTLHeap> heap = [device newHeapWithDescriptor:heapDescriptor];
    id<MTLBuffer> heapBacking = [heap newBufferWithLength:64 options:MTLResourceStorageModePrivate];
    id<MTLTensor> heapView = [heapBacking newTensorWithDescriptor:tensor offset:16 error:&error];
    assert(heap && heapView.heap == heap && heapView.heapOffset == heapBacking.heapOffset + 16 && heapView.gpuResourceID._impl);
    id<MTL4Compiler> compiler = [device newCompilerWithDescriptor:[MTL4CompilerDescriptor new] error:&error];
    assert(compiler && compiler.device == device);
    MTL4LibraryDescriptor *libraryDesc = [MTL4LibraryDescriptor new];
    libraryDesc.source = @"#include <metal_stdlib>\nusing namespace metal; kernel void fill(device uint *out [[buffer(0)]]) { *out = 17; }";
    id<MTLLibrary> library = [compiler newLibraryWithDescriptor:libraryDesc error:&error];
    assert(library);
    MTL4LibraryFunctionDescriptor *function = [MTL4LibraryFunctionDescriptor new];
    function.library = library;
    function.name = @"fill";
    MTL4BinaryFunctionDescriptor *binaryDescriptor = [MTL4BinaryFunctionDescriptor new];
    binaryDescriptor.name = @"fill.binary";
    binaryDescriptor.functionDescriptor = function;
    id<MTL4BinaryFunction> binary = [compiler newBinaryFunctionWithDescriptor:binaryDescriptor compilerTaskOptions:nil error:&error];
    assert([binary.name isEqualToString:@"fill.binary"] && binary.functionType == MTLFunctionTypeKernel);
    binaryDescriptor.options = MTL4BinaryFunctionOptionPipelineIndependent;
    error = nil;
    assert(![compiler newBinaryFunctionWithDescriptor:binaryDescriptor compilerTaskOptions:nil error:&error] && error);
    error = nil;
    MTL4ComputePipelineDescriptor *compute = [MTL4ComputePipelineDescriptor new];
    compute.computeFunctionDescriptor = function;
    id<MTLComputePipelineState> pipeline = [compiler newComputePipelineStateWithDescriptor:compute compilerTaskOptions:nil error:&error];
    assert(pipeline);
    MTL4ArgumentTableDescriptor *bindings = [MTL4ArgumentTableDescriptor new];
    bindings.maxBufferBindCount = 1;
    id<MTL4ArgumentTable> table = [device newArgumentTableWithDescriptor:bindings error:&error];
    id<MTLBuffer> written = [device newBufferWithLength:8 options:MTLResourceStorageModeShared];
    id<MTLBuffer> copied = [device newBufferWithLength:8 options:MTLResourceStorageModeShared];
    id<MTLFence> fence = [device newFence];
    assert(fence);
    [commands[0] beginCommandBufferWithAllocator:allocator];
    id<MTL4ComputeCommandEncoder> encoder = [commands[0] computeCommandEncoder];
    assert(encoder && encoder.commandBuffer == commands[0]);
    [encoder setComputePipelineState:pipeline];
    [encoder setArgumentTable:table];
    [table setAddress:written.gpuAddress + 4 atIndex:0];
    [encoder dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
    [encoder barrierAfterEncoderStages:MTLStageDispatch beforeEncoderStages:MTLStageBlit visibilityOptions:MTL4VisibilityOptionDevice];
    [encoder updateFence:fence afterEncoderStages:MTLStageDispatch];
    [encoder endEncoding];
    encoder = [commands[0] computeCommandEncoder];
    [encoder waitForFence:fence beforeEncoderStages:MTLStageBlit];
    [encoder copyFromBuffer:written sourceOffset:4 toBuffer:copied destinationOffset:0 size:4];
    [encoder endEncoding];
    [commands[0] writeTimestampIntoHeap:counters atIndex:2];
    [commands[0] resolveCounterHeap:counters withRange:NSMakeRange(2, 1)
        intoBuffer:(MTL4BufferRange){counterRange.bufferAddress + 2 * sizeof(MTL4TimestampHeapEntry), sizeof(MTL4TimestampHeapEntry)}
        waitFence:fence updateFence:fence];
    [commands[0] endCommandBuffer];
    [queue commit:commands count:1];
    [queue signalEvent:event value:4];
    assert([event waitUntilSignaledValue:4 timeoutMS:5000]);
    assert(((const uint32_t *)copied.contents)[0] == 17);
    assert(((const MTL4TimestampHeapEntry *)((const uint8_t *)counterOutput.contents + 8))[2].timestamp);
    if (device.supportsRaytracing) {
        MTL4AccelerationStructureTriangleGeometryDescriptor *triangle = [MTL4AccelerationStructureTriangleGeometryDescriptor new];
        triangle.vertexFormat = MTLAttributeFormatFloat3;
        triangle.vertexStride = 12;
        triangle.triangleCount = 1;
        MTL4PrimitiveAccelerationStructureDescriptor *primitive = [MTL4PrimitiveAccelerationStructureDescriptor new];
        primitive.geometryDescriptors = @[triangle];
        primitive.usage = MTLAccelerationStructureUsageRefit;
        MTLAccelerationStructureSizes sizes = [device accelerationStructureSizesWithDescriptor:primitive];
        assert(sizes.accelerationStructureSize && sizes.buildScratchBufferSize);
        const float vertices[15] = {0, 0, 0, 0, -1, -1, 0, 1, -1, 0, 0, 1};
        id<MTLBuffer> vertexBuffer = [device newBufferWithBytes:vertices length:sizeof(vertices) options:MTLResourceStorageModeShared];
        id<MTLBuffer> scratch = [device newBufferWithLength:MAX(sizes.buildScratchBufferSize, sizes.refitScratchBufferSize)
            options:MTLResourceStorageModePrivate];
        id<MTLAccelerationStructure> acceleration = [device newAccelerationStructureWithDescriptor:primitive];
        assert(vertexBuffer && scratch && acceleration);
        triangle.vertexBuffer = (MTL4BufferRange){vertexBuffer.gpuAddress + 12, 36};
        [commands[0] beginCommandBufferWithAllocator:allocator];
        encoder = [commands[0] computeCommandEncoder];
        [encoder buildAccelerationStructure:acceleration descriptor:primitive scratchBuffer:(MTL4BufferRange){scratch.gpuAddress, scratch.length}];
        [encoder refitAccelerationStructure:acceleration descriptor:primitive destination:nil
            scratchBuffer:(MTL4BufferRange){scratch.gpuAddress, scratch.length}];
        [encoder endEncoding];
        [commands[0] endCommandBuffer];
        [queue commit:commands count:1];
        [queue signalEvent:event value:5];
        assert([event waitUntilSignaledValue:5 timeoutMS:5000]);
        const char *motionMode = getenv("GARNET_RT_MOTION");
        if (motionMode && !strcmp(motionMode, "1")) {
            MTL4AccelerationStructureMotionTriangleGeometryDescriptor *moving = [MTL4AccelerationStructureMotionTriangleGeometryDescriptor new];
            moving.vertexFormat = triangle.vertexFormat;
            moving.vertexStride = triangle.vertexStride;
            moving.triangleCount = triangle.triangleCount;
            const MTL4BufferRange keyframes[] = {triangle.vertexBuffer, triangle.vertexBuffer};
            id<MTLBuffer> keyframeBuffer = [device newBufferWithBytes:keyframes length:sizeof(keyframes) options:MTLResourceStorageModeShared];
            assert(keyframeBuffer);
            primitive.geometryDescriptors = @[moving];
            primitive.motionKeyframeCount = 2;
            primitive.motionEndTime = 1;
            sizes = [device accelerationStructureSizesWithDescriptor:primitive];
            assert(sizes.accelerationStructureSize && sizes.buildScratchBufferSize && sizes.refitScratchBufferSize);
            moving.vertexBuffers = (MTL4BufferRange){keyframeBuffer.gpuAddress, keyframeBuffer.length};
            acceleration = [device newAccelerationStructureWithDescriptor:primitive];
            scratch = [device newBufferWithLength:MAX(sizes.buildScratchBufferSize, sizes.refitScratchBufferSize)
                options:MTLResourceStorageModePrivate];
            assert(acceleration && scratch);
            [commands[0] beginCommandBufferWithAllocator:allocator];
            encoder = [commands[0] computeCommandEncoder];
            const MTL4BufferRange motionScratch = {scratch.gpuAddress, scratch.length};
            [encoder buildAccelerationStructure:acceleration descriptor:primitive scratchBuffer:motionScratch];
            [encoder refitAccelerationStructure:acceleration descriptor:primitive destination:nil scratchBuffer:motionScratch];
            [encoder endEncoding];
            [commands[0] endCommandBuffer];
            [queue commit:commands count:1];
            [queue signalEvent:event value:6];
            assert([event waitUntilSignaledValue:6 timeoutMS:5000]);
            const MTLIndirectAccelerationStructureMotionInstanceDescriptor instance = {
                .mask = 0xff, .accelerationStructureID = acceleration.gpuResourceID,
                .motionTransformsCount = 2, .motionEndTime = 1,
            };
            const float transforms[] = {1, 0, 0, 0, 1, 0, 0, 0, 1, 0, 0, 0,
                                        1, 0, 0, 0, 1, 0, 0, 0, 1, 1, 0, 0};
            id<MTLBuffer> instances = [device newBufferWithBytes:&instance length:sizeof(instance) options:MTLResourceStorageModeShared];
            id<MTLBuffer> matrices = [device newBufferWithBytes:transforms length:sizeof(transforms) options:MTLResourceStorageModeShared];
            assert(instances && matrices);
            MTL4InstanceAccelerationStructureDescriptor *top = [MTL4InstanceAccelerationStructureDescriptor new];
            top.instanceDescriptorType = MTLAccelerationStructureInstanceDescriptorTypeIndirectMotion;
            top.instanceCount = 1;
            top.motionTransformCount = 2;
            top.instanceDescriptorBuffer = (MTL4BufferRange){instances.gpuAddress, instances.length};
            top.motionTransformBuffer = (MTL4BufferRange){matrices.gpuAddress, matrices.length};
            sizes = [device accelerationStructureSizesWithDescriptor:top];
            id<MTLAccelerationStructure> topLevel = [device newAccelerationStructureWithDescriptor:top];
            scratch = [device newBufferWithLength:sizes.buildScratchBufferSize options:MTLResourceStorageModePrivate];
            assert(topLevel && scratch);
            [commands[0] beginCommandBufferWithAllocator:allocator];
            encoder = [commands[0] computeCommandEncoder];
            [encoder buildAccelerationStructure:topLevel descriptor:top scratchBuffer:(MTL4BufferRange){scratch.gpuAddress, scratch.length}];
            [encoder endEncoding];
            [commands[0] endCommandBuffer];
            [queue commit:commands count:1];
            [queue signalEvent:event value:7];
            assert([event waitUntilSignaledValue:7 timeoutMS:5000]);
        }
    }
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

static void test_tensor_matrix(id<MTLDevice> device) API_AVAILABLE(macos(26.0)) {
    NSError *error = nil;
    id<MTL4Compiler> compiler = [device newCompilerWithDescriptor:[MTL4CompilerDescriptor new] error:&error];
    MTL4LibraryDescriptor *source = [MTL4LibraryDescriptor new];
    source.options = [MTLCompileOptions new];
    source.options.languageVersion = MTLLanguageVersion4_0;
    source.source = @"#include <metal_tensor>\n"
        "#include <MetalPerformancePrimitives/MetalPerformancePrimitives.h>\n"
        "using namespace metal; using namespace mpp;\n"
        "kernel void tensor_gemm(tensor<device half, dextents<int, 2>> a [[buffer(0)]],\n"
        "                        tensor<device half, dextents<int, 2>> b [[buffer(1)]],\n"
        "                        tensor<device float, dextents<int, 2>> c [[buffer(2)]],\n"
        "                        uint2 group [[threadgroup_position_in_grid]]) {\n"
        "    constexpr auto desc = tensor_ops::matmul2d_descriptor(16, 16, 0);\n"
        "    tensor_ops::matmul2d<desc, execution_simdgroups<1>> op;\n"
        "    auto left = a.slice(0, group.y * 16);\n"
        "    auto right = b.slice(group.x * 16, 0);\n"
        "    auto result = c.slice(group.x * 16, group.y * 16);\n"
        "    op.run(left, right, result);\n"
        "}\n";
    id<MTLLibrary> library = [compiler newLibraryWithDescriptor:source error:&error];
    if (!library) fprintf(stderr, "Metal 4 GEMM library: %s\n", error.localizedDescription.UTF8String);
    assert(library);
    MTL4LibraryFunctionDescriptor *function = [MTL4LibraryFunctionDescriptor new];
    function.library = library;
    function.name = @"tensor_gemm";
    MTL4ComputePipelineDescriptor *compute = [MTL4ComputePipelineDescriptor new];
    compute.computeFunctionDescriptor = function;
    id<MTLComputePipelineState> pipeline = [compiler newComputePipelineStateWithDescriptor:compute compilerTaskOptions:nil error:&error];
    if (!pipeline) fprintf(stderr, "Metal 4 GEMM pipeline: %s\n", error.localizedDescription.UTF8String);
    assert(pipeline && pipeline.threadExecutionWidth == 32);

    MTL4ArgumentTableDescriptor *bindings = [MTL4ArgumentTableDescriptor new];
    bindings.maxBufferBindCount = 3;
    id<MTL4ArgumentTable> table = [device newArgumentTableWithDescriptor:bindings error:&error];
    id<MTL4CommandAllocator> allocator = [device newCommandAllocator];
    id<MTL4CommandQueue> queue = [device newMTL4CommandQueue];
    id<MTL4CommandBuffer> command = [device newCommandBuffer];
    id<MTLSharedEvent> event = [device newSharedEvent];
    assert(table && allocator && queue && command && event);

    const NSInteger configs[][3] = {{16, 16, 16}, {19, 23, 17}};
    enum { stride = 32 };
    const uint16_t halves[] = {0xbc00, 0x0000, 0x3c00, 0x4000};
    for (NSUInteger test = 0; test < sizeof(configs) / sizeof(configs[0]); ++test) {
        NSInteger rows = configs[test][0], columns = configs[test][1], inner = configs[test][2];
        const NSInteger shapes[][2] = {{inner, rows}, {columns, inner}, {columns, rows}};
        const NSInteger steps[] = {1, stride};
        id<MTLBuffer> backing[3];
        id<MTLTensor> tensors[3];
        for (NSUInteger index = 0; index < 3; ++index) {
            MTLTensorDescriptor *descriptor = [MTLTensorDescriptor new];
            descriptor.usage = MTLTensorUsageCompute;
            descriptor.dataType = index == 2 ? MTLTensorDataTypeFloat32 : MTLTensorDataTypeFloat16;
            descriptor.dimensions = [[MTLTensorExtents alloc] initWithRank:2 values:shapes[index]];
            descriptor.strides = [[MTLTensorExtents alloc] initWithRank:2 values:steps];
            backing[index] = [device newBufferWithLength:(index == 2 ? sizeof(float) : sizeof(uint16_t)) * stride * stride
                options:MTLResourceStorageModeShared];
            tensors[index] = [backing[index] newTensorWithDescriptor:descriptor offset:0 error:&error];
            assert(tensors[index]);
            [table setResource:tensors[index].gpuResourceID atBufferIndex:index];
        }
        uint16_t *left = backing[0].contents, *right = backing[1].contents;
        float *output = backing[2].contents;
        for (NSInteger row = 0; row < rows; ++row)
            for (NSInteger kIndex = 0; kIndex < inner; ++kIndex) left[row * stride + kIndex] = halves[(row + 3 * kIndex) % 4];
        for (NSInteger kIndex = 0; kIndex < inner; ++kIndex)
            for (NSInteger column = 0; column < columns; ++column) right[kIndex * stride + column] = halves[(3 * kIndex + column) % 4];
        for (NSInteger index = 0; index < stride * stride; ++index) output[index] = -987;

        [command beginCommandBufferWithAllocator:allocator];
        id<MTL4ComputeCommandEncoder> encoder = [command computeCommandEncoder];
        assert(encoder);
        [encoder setComputePipelineState:pipeline];
        [encoder setArgumentTable:table];
        [encoder dispatchThreadgroups:MTLSizeMake((columns + 15) / 16, (rows + 15) / 16, 1)
                threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
        [encoder endEncoding];
        [command endCommandBuffer];
        id<MTL4CommandBuffer> commands[] = {command};
        [queue commit:commands count:1];
        [queue signalEvent:event value:test + 1];
        assert([event waitUntilSignaledValue:test + 1 timeoutMS:5000]);
        [allocator reset];
        for (NSInteger row = 0; row < stride; ++row) {
            for (NSInteger column = 0; column < stride; ++column) {
                if (row >= rows || column >= columns) {
                    assert(output[row * stride + column] == -987);
                    continue;
                }
                double expected = 0;
                for (NSInteger kIndex = 0; kIndex < inner; ++kIndex)
                    expected += (double)((row + 3 * kIndex) % 4 - 1) * ((3 * kIndex + column) % 4 - 1);
                assert(output[row * stride + column] == expected);
            }
        }
        printf("Metal 4 GEMM matched all %ld outputs and preserved padding\n", (long)(rows * columns));
    }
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
            if (argc == 2 && (!strcmp(argv[1], "--commands") || !strcmp(argv[1], "--matrix"))) {
                setenv("GARNET_METAL4", "1", 1);
                id<MTLDevice> device = (id<MTLDevice>)[GarnetDevice new];
                assert(device && [device supportsFamily:MTLGPUFamilyMetal4] && ![device supportsFamily:MTLGPUFamilyApple1]);
                if (!strcmp(argv[1], "--matrix")) test_tensor_matrix(device);
                else test_commands(device);
            } else if (argc != 1) return 2;
        }
    }
    else return 77;
    return 0;
}
