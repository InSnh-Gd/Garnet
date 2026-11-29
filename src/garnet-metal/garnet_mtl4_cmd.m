#ifdef GARNET_METAL_MODULAR_BUILD
#include "garnet_metal_internal.h"
#endif

#if __has_include(<Metal/MTL4ArgumentTable.h>)
#import <Metal/MTL4ArgumentTable.h>
#import <Metal/MTL4CommandAllocator.h>
#import <Metal/MTL4CommandBuffer.h>
#import <Metal/MTL4CommandQueue.h>

#include "garnet_mtl4_pool.h"

NS_ASSUME_NONNULL_BEGIN

API_AVAILABLE(macos(26.0))
@interface RDNA4MTL4CommandAllocator : NSObject <MTL4CommandAllocator>
@property (readonly, nonnull) id<MTLDevice> device;
@property (readonly, nullable) NSString *label;
- (nullable instancetype)initWithDevice:(nonnull id<MTLDevice>)device
                             descriptor:(nullable MTL4CommandAllocatorDescriptor *)descriptor;
- (VkResult)rdna4Begin:(nonnull rdna4mtl4_command *)command buffer:(VkCommandBuffer _Nullable * _Nonnull)buffer;
- (VkResult)rdna4End:(nonnull rdna4mtl4_command *)command buffer:(nonnull VkCommandBuffer)buffer;
- (BOOL)rdna4Submit:(nonnull rdna4mtl4_command *)command;
- (void)rdna4Unsubmit:(nonnull rdna4mtl4_command *)command;
- (BOOL)rdna4Discard:(nonnull rdna4mtl4_command *)command;
- (BOOL)rdna4Retire:(nonnull rdna4mtl4_command *)command;
@end

@implementation RDNA4MTL4CommandAllocator {
    rdna4mtl4_pool _pool;
}

- (nullable instancetype)initWithDevice:(nonnull id<MTLDevice>)device
                             descriptor:(nullable MTL4CommandAllocatorDescriptor *)descriptor {
    if (!(self = [super init])) return nil;
    if (rdna4mtl4_pool_open(&_pool, RDNA4R.dev, RDNA4R.qfi) != VK_SUCCESS) return nil;
    _device = device;
    _label = [descriptor.label copy];
    return self;
}

- (void)dealloc {
    if (_pool.commands) rdna4mtl4_pool_close(&_pool, RDNA4R.dev);
}

- (uint64_t)allocatedSize {
    @synchronized (self) { return _pool.capacity * sizeof(*_pool.arena); }
}

- (void)reset {
    @synchronized (self) {
        VkResult result = rdna4mtl4_pool_reset(&_pool, RDNA4R.dev);
        if (result != VK_SUCCESS)
            [NSException raise:NSInternalInconsistencyException format:@"Metal 4 command allocator cannot reset (%d)", result];
    }
}

- (VkResult)rdna4Begin:(nonnull rdna4mtl4_command *)command buffer:(VkCommandBuffer _Nullable * _Nonnull)buffer {
    @synchronized (self) {
        return rdna4mtl4_pool_begin(&_pool, RDNA4R.dev, command, buffer);
    }
}

- (VkResult)rdna4End:(nonnull rdna4mtl4_command *)command buffer:(nonnull VkCommandBuffer)buffer {
    @synchronized (self) { return rdna4mtl4_pool_end(&_pool, command, buffer); }
}

- (BOOL)rdna4Submit:(nonnull rdna4mtl4_command *)command {
    @synchronized (self) { return rdna4mtl4_command_submit(command); }
}

- (void)rdna4Unsubmit:(nonnull rdna4mtl4_command *)command {
    @synchronized (self) {
        --_pool.lifecycle.busy;
        command->state = RDNA4MTL4_EXECUTABLE;
    }
}

- (BOOL)rdna4Discard:(nonnull rdna4mtl4_command *)command {
    @synchronized (self) {
        if (command->state == RDNA4MTL4_RECORDING) _pool.recording = false;
        return rdna4mtl4_command_discard(command);
    }
}

- (BOOL)rdna4Retire:(nonnull rdna4mtl4_command *)command {
    @synchronized (self) { return rdna4mtl4_command_retire(command); }
}
@end

API_AVAILABLE(macos(26.0))
@interface RDNA4MTL4CommandBuffer : NSObject <MTL4CommandBuffer>
@property (readonly, nonnull) id<MTLDevice> device;
@property (copy, atomic, nullable) NSString *label;
- (nonnull instancetype)initWithDevice:(nonnull id<MTLDevice>)device;
- (void)rdna4BeginWithAllocator:(id<MTL4CommandAllocator>)allocator;
- (nullable VkCommandBuffer)rdna4Prepare:(nonnull NSMutableArray *)retained;
- (void)rdna4Unsubmit;
- (void)rdna4Retire;
@end

@implementation RDNA4MTL4CommandBuffer {
    RDNA4MTL4CommandAllocator *_allocator;
    rdna4mtl4_command _recording;
    VkCommandBuffer _command;
    NSMutableArray<RDNA4ResidencySet *> *_residency;
    NSMutableArray<NSString *> *_debugGroups;
}

- (instancetype)initWithDevice:(id<MTLDevice>)device {
    if ((self = [super init])) _device = device;
    return self;
}

- (void)dealloc {
    [_allocator rdna4Discard:&_recording];
}

- (void)beginCommandBufferWithAllocator:(id<MTL4CommandAllocator>)allocator {
    [self rdna4BeginWithAllocator:allocator];
}

- (void)beginCommandBufferWithAllocator:(id<MTL4CommandAllocator>)allocator options:(MTL4CommandBufferOptions *)options {
    if (options.logState) [NSException raise:NSInvalidArgumentException format:@"Metal 4 shader logging is unavailable"];
    [self rdna4BeginWithAllocator:allocator];
}

- (void)rdna4BeginWithAllocator:(id<MTL4CommandAllocator>)allocator {
    if (![allocator isKindOfClass:RDNA4MTL4CommandAllocator.class] || allocator.device != _device)
        [NSException raise:NSInvalidArgumentException format:@"Incompatible Metal 4 command allocator"];
    @synchronized (self) {
        RDNA4MTL4CommandAllocator *owner = (RDNA4MTL4CommandAllocator *)allocator;
        if (_recording.state != RDNA4MTL4_IDLE && _allocator != owner)
            [NSException raise:NSInternalInconsistencyException format:@"Metal 4 command buffer is still in use"];
        VkResult result = [owner rdna4Begin:&_recording buffer:&_command];
        if (result != VK_SUCCESS)
            [NSException raise:NSInternalInconsistencyException format:@"Cannot begin Metal 4 command buffer (%d)", result];
        _allocator = owner;
        [_residency removeAllObjects];
        [_debugGroups removeAllObjects];
    }
}

- (void)endCommandBuffer {
    @synchronized (self) {
        if (_recording.state != RDNA4MTL4_RECORDING)
            [NSException raise:NSInternalInconsistencyException format:@"Metal 4 command buffer is not recording"];
        VkResult result = [_allocator rdna4End:&_recording buffer:_command];
        if (result != VK_SUCCESS)
            [NSException raise:NSInternalInconsistencyException format:@"Cannot end Metal 4 command buffer (%d)", result];
    }
}

- (nullable VkCommandBuffer)rdna4Prepare:(NSMutableArray *)retained {
    @synchronized (self) {
        if (![_allocator rdna4Submit:&_recording]) return VK_NULL_HANDLE;
        for (RDNA4ResidencySet *set in _residency) [retained addObject:[set rdna4CommittedSnapshot]];
        return _command;
    }
}

- (void)rdna4Unsubmit { @synchronized (self) { [_allocator rdna4Unsubmit:&_recording]; } }

- (void)rdna4Retire {
    @synchronized (self) {
        [_allocator rdna4Retire:&_recording];
        _allocator = nil;
        [_residency removeAllObjects];
    }
}

- (void)useResidencySet:(id<MTLResidencySet>)residencySet {
    if (_recording.state != RDNA4MTL4_RECORDING || ![residencySet isKindOfClass:RDNA4ResidencySet.class] || residencySet.device != _device)
        [NSException raise:NSInvalidArgumentException format:@"Metal 4 residency set requires an active recording on the same device"];
    if (!_residency) _residency = [NSMutableArray array];
    [_residency addObject:(RDNA4ResidencySet *)residencySet];
}

- (void)useResidencySets:(const id<MTLResidencySet> _Nonnull[_Nonnull])residencySets count:(NSUInteger)count {
    for (NSUInteger index = 0; index < count; ++index) [self useResidencySet:residencySets[index]];
}

- (void)pushDebugGroup:(NSString *)string {
    if (!_debugGroups) _debugGroups = [NSMutableArray array];
    [_debugGroups addObject:[string copy]];
}

- (void)popDebugGroup { [_debugGroups removeLastObject]; }

- (nullable id<MTL4RenderCommandEncoder>)renderCommandEncoderWithDescriptor:(MTL4RenderPassDescriptor *)descriptor { (void)descriptor; return nil; }
- (nullable id<MTL4RenderCommandEncoder>)renderCommandEncoderWithDescriptor:(MTL4RenderPassDescriptor *)descriptor
                                                           options:(MTL4RenderEncoderOptions)options { (void)descriptor; (void)options; return nil; }
- (nullable id<MTL4ComputeCommandEncoder>)computeCommandEncoder { return nil; }
- (nullable id<MTL4MachineLearningCommandEncoder>)machineLearningCommandEncoder { return nil; }
- (void)writeTimestampIntoHeap:(id<MTL4CounterHeap>)counterHeap atIndex:(NSUInteger)index {
    (void)counterHeap; (void)index;
    [NSException raise:NSInvalidArgumentException format:@"Metal 4 counter heaps are unavailable"];
}
- (void)resolveCounterHeap:(id<MTL4CounterHeap>)counterHeap withRange:(NSRange)range intoBuffer:(MTL4BufferRange)bufferRange
                 waitFence:(nullable id<MTLFence>)fenceToWait updateFence:(nullable id<MTLFence>)fenceToUpdate {
    (void)counterHeap; (void)range; (void)bufferRange; (void)fenceToWait; (void)fenceToUpdate;
    [NSException raise:NSInvalidArgumentException format:@"Metal 4 counter heaps are unavailable"];
}
@end

API_AVAILABLE(macos(26.0))
@interface RDNA4MTL4CommandQueue : NSObject <MTL4CommandQueue>
@property (readonly, nonnull) id<MTLDevice> device;
@property (readonly, nullable) NSString *label;
- (instancetype)initWithDevice:(nonnull id<MTLDevice>)device descriptor:(nullable MTL4CommandQueueDescriptor *)descriptor;
@end

@implementation RDNA4MTL4CommandQueue {
    dispatch_queue_t _work, _retirement;
    _Atomic int _fault;
    NSMutableSet<RDNA4ResidencySet *> *_residency;
}

- (instancetype)initWithDevice:(id<MTLDevice>)device descriptor:(nullable MTL4CommandQueueDescriptor *)descriptor {
    if (!(self = [super init])) return nil;
    _device = device;
    _label = [descriptor.label copy];
    _work = dispatch_queue_create("garnet.metal4.queue", DISPATCH_QUEUE_SERIAL);
    _retirement = dispatch_queue_create("garnet.metal4.retirement", DISPATCH_QUEUE_SERIAL);
    _residency = [NSMutableSet set];
    return self;
}

- (void)commit:(const id<MTL4CommandBuffer> _Nonnull[_Nonnull])buffers count:(NSUInteger)count {
    if (!count) return;
    if (!buffers || count > UINT32_MAX || count > SIZE_MAX / sizeof(VkCommandBuffer))
        [NSException raise:NSInvalidArgumentException format:@"Invalid Metal 4 command buffer array"];
    NSMutableArray<RDNA4MTL4CommandBuffer *> *batch = [NSMutableArray arrayWithCapacity:count];
    NSMutableArray *retained = [NSMutableArray array];
    NSMutableData *storage = [NSMutableData dataWithLength:count * sizeof(VkCommandBuffer)];
    VkCommandBuffer *commands = storage.mutableBytes;
    @synchronized (self) {
        for (NSUInteger index = 0; index < count; ++index) {
            id<MTL4CommandBuffer> buffer = buffers[index];
            if ([buffer isKindOfClass:RDNA4MTL4CommandBuffer.class] && buffer.device == _device)
                commands[index] = [(RDNA4MTL4CommandBuffer *)buffer rdna4Prepare:retained];
            if (!commands[index]) {
                for (RDNA4MTL4CommandBuffer *prepared in batch) [prepared rdna4Unsubmit];
                [NSException raise:NSInvalidArgumentException format:@"Metal 4 commit requires distinct ended command buffers on the same device"];
            }
            [batch addObject:(RDNA4MTL4CommandBuffer *)buffer];
        }
        for (RDNA4ResidencySet *set in _residency) [retained addObject:[set rdna4CommittedSnapshot]];
        dispatch_async(_work, ^{
            VkFence fence = VK_NULL_HANDLE;
            VkResult result = (VkResult)atomic_load(&self->_fault);
            BOOL submitted = NO;
            if (result == VK_SUCCESS) result = rdna4_fence_take(&fence);
            if (result == VK_SUCCESS) {
                rdna4_qlock();
                result = (VkResult)atomic_load(&rdna4_submit_fault);
                if (result == VK_SUCCESS) {
                    result = rdna4mtl4_submit(RDNA4R.q, (uint32_t)count, storage.bytes, fence);
                    submitted = result == VK_SUCCESS || result == VK_ERROR_DEVICE_LOST;
                }
                pthread_mutex_unlock(&RDNA4R.qlock);
            }
            if (result != VK_SUCCESS) atomic_store(&self->_fault, result);
            dispatch_async(self->_retirement, ^{
                VkResult retired = result;
                if (retired == VK_SUCCESS) retired = vkWaitForFences(RDNA4R.dev, 1, &fence, VK_TRUE, UINT64_C(60000000000));
                if (retired != VK_SUCCESS) {
                    atomic_store(&self->_fault, retired);
                    RDNA4LOG_ERR("Metal 4 queue failed (%d)", retired);
                    if (submitted) {
                        rdna4_quarantine(@[batch, retained, [NSValue valueWithPointer:fence]], retired);
                        return;
                    }
                }
                if (fence) rdna4_fence_give(fence);
                for (RDNA4MTL4CommandBuffer *buffer in batch) [buffer rdna4Retire];
            });
        });
    }
}

- (void)commit:(const id<MTL4CommandBuffer> _Nonnull[_Nonnull])buffers count:(NSUInteger)count options:(MTL4CommitOptions *)options {
    if (options) [NSException raise:NSInvalidArgumentException format:@"Metal 4 commit feedback is unavailable"];
    [self commit:buffers count:count];
}

- (void)signalEvent:(id<MTLEvent>)event value:(uint64_t)value {
    if (event.device != _device) [NSException raise:NSInvalidArgumentException format:@"Metal 4 event belongs to a different device"];
    dispatch_async(_work, ^{
        dispatch_async(self->_retirement, ^{
            if (atomic_load(&self->_fault) == VK_SUCCESS) rdna4_event_set_value(event, value);
        });
    });
}

- (void)waitForEvent:(id<MTLEvent>)event value:(uint64_t)value {
    if (event.device != _device || !rdna4_event_is_shared(event))
        [NSException raise:NSInvalidArgumentException format:@"Metal 4 wait requires a shared event on the same device"];
    dispatch_async(_work, ^{
        if (atomic_load(&self->_fault) == VK_SUCCESS && ![(id<MTLSharedEvent>)event waitUntilSignaledValue:value timeoutMS:60000])
            atomic_store(&self->_fault, VK_TIMEOUT);
    });
}

- (void)addResidencySet:(id<MTLResidencySet>)set {
    if (![set isKindOfClass:RDNA4ResidencySet.class] || set.device != _device)
        [NSException raise:NSInvalidArgumentException format:@"Metal 4 residency set belongs to a different device"];
    @synchronized (self) { [_residency addObject:(RDNA4ResidencySet *)set]; }
}

- (void)addResidencySets:(const id<MTLResidencySet> _Nonnull[_Nonnull])sets count:(NSUInteger)count {
    for (NSUInteger index = 0; index < count; ++index) [self addResidencySet:sets[index]];
}

- (void)removeResidencySet:(id<MTLResidencySet>)set {
    @synchronized (self) { [_residency removeObject:(RDNA4ResidencySet *)set]; }
}

- (void)removeResidencySets:(const id<MTLResidencySet> _Nonnull[_Nonnull])sets count:(NSUInteger)count {
    @synchronized (self) {
        for (NSUInteger index = 0; index < count; ++index) [_residency removeObject:(RDNA4ResidencySet *)sets[index]];
    }
}

- (void)signalDrawable:(id<MTLDrawable>)drawable { (void)drawable; [self doesNotRecognizeSelector:_cmd]; }
- (void)waitForDrawable:(id<MTLDrawable>)drawable { (void)drawable; [self doesNotRecognizeSelector:_cmd]; }
- (void)updateTextureMappings:(id<MTLTexture>)texture heap:(nullable id<MTLHeap>)heap
    operations:(const MTL4UpdateSparseTextureMappingOperation[_Nonnull])operations count:(NSUInteger)count {
    (void)texture; (void)heap; (void)operations; (void)count; [self doesNotRecognizeSelector:_cmd];
}
- (void)copyTextureMappingsFromTexture:(id<MTLTexture>)source toTexture:(id<MTLTexture>)destination
    operations:(const MTL4CopySparseTextureMappingOperation[_Nonnull])operations count:(NSUInteger)count {
    (void)source; (void)destination; (void)operations; (void)count; [self doesNotRecognizeSelector:_cmd];
}
- (void)updateBufferMappings:(id<MTLBuffer>)buffer heap:(nullable id<MTLHeap>)heap
    operations:(const MTL4UpdateSparseBufferMappingOperation[_Nonnull])operations count:(NSUInteger)count {
    (void)buffer; (void)heap; (void)operations; (void)count; [self doesNotRecognizeSelector:_cmd];
}
- (void)copyBufferMappingsFromBuffer:(id<MTLBuffer>)source toBuffer:(id<MTLBuffer>)destination
    operations:(const MTL4CopySparseBufferMappingOperation[_Nonnull])operations count:(NSUInteger)count {
    (void)source; (void)destination; (void)operations; (void)count; [self doesNotRecognizeSelector:_cmd];
}
@end

API_AVAILABLE(macos(26.0))
@interface RDNA4MTL4ArgumentTable : NSObject <MTL4ArgumentTable>
@property (readonly, nonnull) id<MTLDevice> device;
@property (readonly, nonatomic, nullable) NSString *label;
- (nullable instancetype)initWithDevice:(nonnull id<MTLDevice>)device
                             descriptor:(nullable MTL4ArgumentTableDescriptor *)descriptor
                                  error:(NSError * _Nullable * _Nullable)error;
- (rdna4mtl4_arguments)rdna4Snapshot;
@end

@implementation RDNA4MTL4ArgumentTable {
    rdna4mtl4_arguments _arguments;
}

- (nullable instancetype)initWithDevice:(nonnull id<MTLDevice>)device
                             descriptor:(nullable MTL4ArgumentTableDescriptor *)descriptor
                                  error:(NSError * _Nullable * _Nullable)error {
    if (!(self = [super init])) return nil;
    if (!descriptor || !rdna4mtl4_arguments_init(&_arguments, descriptor.maxBufferBindCount,
            descriptor.maxTextureBindCount, descriptor.maxSamplerStateBindCount,
            descriptor.initializeBindings, descriptor.supportAttributeStrides)) {
        if (error) *error = rdna4_err(1, @"Invalid Metal 4 argument table descriptor");
        return nil;
    }
    _device = device;
    _label = [descriptor.label copy];
    return self;
}

- (void)rdna4Write:(rdna4mtl4_binding)binding atIndex:(NSUInteger)index {
    @synchronized (self) {
        if (!rdna4mtl4_argument_write(&_arguments, index, binding))
            [NSException raise:NSInvalidArgumentException format:@"Invalid Metal 4 argument binding at index %lu", (unsigned long)index];
    }
}

- (void)setAddress:(MTLGPUAddress)address atIndex:(NSUInteger)index {
    [self rdna4Write:(rdna4mtl4_binding){RDNA4MTL4_ADDRESS, address, 0} atIndex:index];
}

- (void)setAddress:(MTLGPUAddress)address attributeStride:(NSUInteger)stride atIndex:(NSUInteger)index {
    [self rdna4Write:(rdna4mtl4_binding){RDNA4MTL4_ADDRESS_STRIDED, address, stride} atIndex:index];
}

- (void)setResource:(MTLResourceID)resource atBufferIndex:(NSUInteger)index {
    [self rdna4Write:(rdna4mtl4_binding){RDNA4MTL4_BUFFER_RESOURCE, resource._impl, 0} atIndex:index];
}

- (void)setTexture:(MTLResourceID)resource atIndex:(NSUInteger)index {
    [self rdna4Write:(rdna4mtl4_binding){RDNA4MTL4_TEXTURE, resource._impl, 0} atIndex:index];
}

- (void)setSamplerState:(MTLResourceID)resource atIndex:(NSUInteger)index {
    [self rdna4Write:(rdna4mtl4_binding){RDNA4MTL4_SAMPLER, resource._impl, 0} atIndex:index];
}

- (rdna4mtl4_arguments)rdna4Snapshot {
    @synchronized (self) { return _arguments; }
}
@end

GARNET_INTERNAL BOOL rdna4_mtl4_commands_available(NSError * _Nullable * _Nullable error) {
    unsigned paths = rdna4g_vulkan14_requests(rdna4_is_ws(), NULL, NULL, getenv("GARNET_METAL4"));
    if (!(paths & RDNA4G_VK14_METAL4)) {
        if (error) *error = rdna4_err(1, @"Metal 4 is disabled");
        return NO;
    }
    if (!rdna4_radv_open(error)) return NO;
    if (!(RDNA4R.vulkan14Paths & RDNA4G_VK14_METAL4)) {
        if (error) *error = rdna4_err(1, @"Metal 4 requires Vulkan 1.4 command support");
        return NO;
    }
    return YES;
}

@implementation GarnetDevice (GarnetMetal4)
- (nullable id<MTL4CommandAllocator>)newCommandAllocator API_AVAILABLE(macos(26.0)) {
    if (!rdna4_mtl4_commands_available(NULL)) return nil;
    return [[RDNA4MTL4CommandAllocator alloc] initWithDevice:(id<MTLDevice>)self descriptor:nil];
}

- (nullable id<MTL4CommandAllocator>)newCommandAllocatorWithDescriptor:(nonnull MTL4CommandAllocatorDescriptor *)descriptor
                                                                 error:(NSError * _Nullable * _Nullable)error API_AVAILABLE(macos(26.0)) {
    if (!rdna4_mtl4_commands_available(error)) return nil;
    id<MTL4CommandAllocator> allocator = [[RDNA4MTL4CommandAllocator alloc] initWithDevice:(id<MTLDevice>)self descriptor:descriptor];
    if (!allocator && error) *error = rdna4_err(1, @"Cannot create Metal 4 Vulkan command pool");
    return allocator;
}

- (nullable id<MTL4CommandBuffer>)newCommandBuffer API_AVAILABLE(macos(26.0)) {
    if (!rdna4_mtl4_commands_available(NULL)) return nil;
    return [[RDNA4MTL4CommandBuffer alloc] initWithDevice:(id<MTLDevice>)self];
}

- (nullable id<MTL4CommandQueue>)newMTL4CommandQueue API_AVAILABLE(macos(26.0)) {
    if (!rdna4_mtl4_commands_available(NULL)) return nil;
    return [[RDNA4MTL4CommandQueue alloc] initWithDevice:(id<MTLDevice>)self descriptor:nil];
}

- (nullable id<MTL4CommandQueue>)newMTL4CommandQueueWithDescriptor:(MTL4CommandQueueDescriptor *)descriptor
    error:(NSError * _Nullable * _Nullable)error API_AVAILABLE(macos(26.0)) {
    if (!rdna4_mtl4_commands_available(error)) return nil;
    return [[RDNA4MTL4CommandQueue alloc] initWithDevice:(id<MTLDevice>)self descriptor:descriptor];
}

- (nullable id<MTL4ArgumentTable>)newArgumentTableWithDescriptor:(nonnull MTL4ArgumentTableDescriptor *)descriptor
                                                         error:(NSError * _Nullable * _Nullable)error API_AVAILABLE(macos(26.0)) {
    if (!rdna4_mtl4_commands_available(error)) return nil;
    return [[RDNA4MTL4ArgumentTable alloc] initWithDevice:(id<MTLDevice>)self descriptor:descriptor error:error];
}

@end
NS_ASSUME_NONNULL_END
#endif
