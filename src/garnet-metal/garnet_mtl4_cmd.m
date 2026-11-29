#ifdef GARNET_METAL_MODULAR_BUILD
#include "garnet_metal_internal.h"
#endif

#if __has_include(<Metal/MTL4ArgumentTable.h>)
#import <Metal/MTL4ArgumentTable.h>
#import <Metal/MTL4CommandAllocator.h>
#import <Metal/MTL4CommandBuffer.h>
#import <Metal/MTL4CommandQueue.h>
#import <Metal/MTL4CommitFeedback.h>
#import <Metal/MTL4Counters.h>

#include "garnet_mtl4_pool.h"
#include "garnet_mtl4_counter.h"
#include "garnet_mtl4_enc.h"
#include "garnet_arguments_internal.h"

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
@interface RDNA4MTL4CounterHeap : NSObject <MTL4CounterHeap>
@property (copy, atomic, nullable) NSString *label;
@property (readonly) NSUInteger count;
@property (readonly) RDNA4Buffer *buffer;
- (nullable instancetype)initWithDevice:(id<MTLDevice>)device count:(NSUInteger)count;
- (void)rdna4ValidateRange:(NSRange)range;
- (void)rdna4Write:(VkCommandBuffer)command index:(NSUInteger)index;
@end

@implementation RDNA4MTL4CounterHeap {
    VkQueryPool _pool;
    PFN_vkCmdWriteTimestamp2 _timestamp;
    PFN_vkCmdCopyQueryPoolResults _copy;
}

- (nullable instancetype)initWithDevice:(id<MTLDevice>)device count:(NSUInteger)count {
    if (!(self = [super init])) return nil;
    _timestamp = (PFN_vkCmdWriteTimestamp2)vkGetDeviceProcAddr(RDNA4R.dev, "vkCmdWriteTimestamp2");
    _copy = (PFN_vkCmdCopyQueryPoolResults)vkGetDeviceProcAddr(RDNA4R.dev, "vkCmdCopyQueryPoolResults");
    if (!RDNA4R.timestampValidBits || !_timestamp || !_copy || !vkCreateQueryPool || !vkDestroyQueryPool ||
        !vkCmdResetQueryPool) return nil;
    _buffer = (RDNA4Buffer *)[device newBufferWithLength:count * sizeof(MTL4TimestampHeapEntry)
        options:MTLResourceStorageModeShared];
    if (![_buffer contents]) return nil;
    const VkQueryPoolCreateInfo info = {.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO,
        .queryType = VK_QUERY_TYPE_TIMESTAMP, .queryCount = (uint32_t)count};
    if (vkCreateQueryPool(RDNA4R.dev, &info, NULL, &_pool) != VK_SUCCESS) return nil;
    _count = count;
    return self;
}

- (void)dealloc { if (_pool) vkDestroyQueryPool(RDNA4R.dev, _pool, NULL); }
- (MTL4CounterHeapType)type { return MTL4CounterHeapTypeTimestamp; }
- (void)rdna4ValidateRange:(NSRange)range {
    if (range.location > _count || range.length > _count - range.location)
        [NSException raise:NSRangeException format:@"Metal 4 counter heap range exceeds %lu entries", (unsigned long)_count];
}
- (nullable NSData *)resolveCounterRange:(NSRange)range {
    [self rdna4ValidateRange:range];
    const MTL4TimestampHeapEntry *samples = [_buffer contents];
    return [NSData dataWithBytes:samples + range.location length:range.length * sizeof(*samples)];
}
- (void)invalidateCounterRange:(NSRange)range {
    [self rdna4ValidateRange:range];
    MTL4TimestampHeapEntry *samples = [_buffer contents];
    memset(samples + range.location, 0, range.length * sizeof(*samples));
}
- (void)rdna4Write:(VkCommandBuffer)command index:(NSUInteger)index {
    [self rdna4ValidateRange:NSMakeRange(index, 1)];
    rdna4_full_barrier(command);
    rdna4mtl4_record_timestamp(command, _pool, (uint32_t)index, [_buffer vkBuffer],
        [_buffer rdna4VkOffset] + index * sizeof(MTL4TimestampHeapEntry), _timestamp, _copy);
}
@end

API_AVAILABLE(macos(26.0))
@interface RDNA4MTL4CommandBuffer : NSObject <RDNA4MTL4EncoderOwner>
@property (readonly, nonnull) id<MTLDevice> device;
@property (copy, atomic, nullable) NSString *label;
- (nonnull instancetype)initWithDevice:(nonnull id<MTLDevice>)device;
- (void)rdna4BeginWithAllocator:(id<MTL4CommandAllocator>)allocator;
- (nullable VkCommandBuffer)rdna4Prepare:(nonnull NSMutableArray *)retained;
- (void)rdna4Unsubmit;
- (void)rdna4PublishSubmission:(uint64_t)epoch;
- (void)rdna4Retire:(BOOL)submitted;
@end

@implementation RDNA4MTL4CommandBuffer {
    RDNA4MTL4CommandAllocator *_allocator;
    rdna4mtl4_command _recording;
    VkCommandBuffer _command;
    NSMutableArray<RDNA4ResidencySet *> *_residency;
    NSMutableArray<NSString *> *_debugGroups;
    NSMutableArray *_resources;
    RDNA4CommandBuffer *_encoderRecording;
    id<MTL4CommandEncoder> _encoder;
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
        _resources = [NSMutableArray array];
        _encoderRecording = nil;
        _encoder = nil;
    }
}

- (void)endCommandBuffer {
    @synchronized (self) {
        if (_recording.state != RDNA4MTL4_RECORDING)
            [NSException raise:NSInternalInconsistencyException format:@"Metal 4 command buffer is not recording"];
        if (_encoder)
            [NSException raise:NSInternalInconsistencyException format:@"Metal 4 encoder must end before its command buffer"];
        if (_encoderRecording && ![_encoderRecording rdna4FinishMetal4Recording]) {
            NSError *error = [_encoderRecording rdna4Error];
            [_allocator rdna4Discard:&_recording];
            [NSException raise:NSInternalInconsistencyException format:@"Metal 4 recording failed: %@", error.localizedDescription];
        }
        if (!_encoderRecording) rdna4_host_visibility_barrier(_command);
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

- (void)rdna4PublishSubmission:(uint64_t)epoch { [_encoderRecording rdna4PublishMetal4Submission:epoch]; }

- (void)rdna4Retire:(BOOL)submitted {
    @synchronized (self) {
        if (submitted) [_encoderRecording rdna4RetireMetal4Recording];
        [_allocator rdna4Retire:&_recording];
        _allocator = nil;
        [_residency removeAllObjects];
        _resources = nil;
        _encoderRecording = nil;
    }
}

- (void)useResidencySet:(id<MTLResidencySet>)residencySet {
    if (_recording.state != RDNA4MTL4_RECORDING || ![residencySet isKindOfClass:RDNA4ResidencySet.class] || residencySet.device != _device)
        [NSException raise:NSInvalidArgumentException format:@"Metal 4 residency set requires an active recording on the same device"];
    if (!_residency) _residency = [NSMutableArray array];
    RDNA4ResidencySet *set = (RDNA4ResidencySet *)residencySet;
    [_residency addObject:set];
    [_encoderRecording rdna4AttachResidencySnapshot:[set rdna4CommittedSnapshot]];
}

- (void)useResidencySets:(const id<MTLResidencySet> _Nonnull[_Nonnull])residencySets count:(NSUInteger)count {
    for (NSUInteger index = 0; index < count; ++index) [self useResidencySet:residencySets[index]];
}

- (void)pushDebugGroup:(NSString *)string {
    if (!_debugGroups) _debugGroups = [NSMutableArray array];
    [_debugGroups addObject:[string copy]];
}

- (void)popDebugGroup { [_debugGroups removeLastObject]; }

- (BOOL)rdna4BeginEncoder {
    if (_recording.state != RDNA4MTL4_RECORDING || _encoder)
        [NSException raise:NSInternalInconsistencyException format:@"Metal 4 requires an active recording with no open encoder"];
    if (!_encoderRecording) _encoderRecording = [[RDNA4CommandBuffer alloc] initWithMetal4Device:_device command:_command];
    for (RDNA4ResidencySet *set in _residency)
        [_encoderRecording rdna4AttachResidencySnapshot:[set rdna4CommittedSnapshot]];
    return _encoderRecording != nil;
}
- (void)rdna4EncoderEnded:(id<MTL4CommandEncoder>)encoder {
    if (_encoder == encoder) _encoder = nil;
}
- (nullable id<MTL4RenderCommandEncoder>)renderCommandEncoderWithDescriptor:(MTL4RenderPassDescriptor *)descriptor {
    return [self renderCommandEncoderWithDescriptor:descriptor options:0];
}
- (nullable id<MTL4RenderCommandEncoder>)renderCommandEncoderWithDescriptor:(MTL4RenderPassDescriptor *)descriptor
                                                           options:(MTL4RenderEncoderOptions)options {
    if (options || ![self rdna4BeginEncoder]) return nil;
    id<MTL4RenderCommandEncoder> encoder = rdna4_mtl4_render_encoder(self, _encoderRecording, descriptor);
    _encoder = encoder;
    return encoder;
}
- (nullable id<MTL4ComputeCommandEncoder>)computeCommandEncoder {
    if (![self rdna4BeginEncoder]) return nil;
    id<MTL4ComputeCommandEncoder> encoder = rdna4_mtl4_compute_encoder(self, _encoderRecording);
    _encoder = encoder;
    return encoder;
}
- (nullable id<MTL4MachineLearningCommandEncoder>)machineLearningCommandEncoder { return nil; }
- (RDNA4MTL4CounterHeap *)rdna4CounterHeap:(id<MTL4CounterHeap>)counterHeap {
    if (_recording.state != RDNA4MTL4_RECORDING || ![counterHeap isKindOfClass:RDNA4MTL4CounterHeap.class] ||
        [(RDNA4MTL4CounterHeap *)counterHeap buffer].device != _device)
        [NSException raise:NSInvalidArgumentException format:@"Metal 4 counters require an active recording and a heap on the same device"];
    return (RDNA4MTL4CounterHeap *)counterHeap;
}
- (void)writeTimestampIntoHeap:(id<MTL4CounterHeap>)counterHeap atIndex:(NSUInteger)index {
    RDNA4MTL4CounterHeap *heap = [self rdna4CounterHeap:counterHeap];
    [heap rdna4Write:_command index:index];
    [_resources addObject:heap];
}
- (void)resolveCounterHeap:(id<MTL4CounterHeap>)counterHeap withRange:(NSRange)range intoBuffer:(MTL4BufferRange)bufferRange
                 waitFence:(nullable id<MTLFence>)fenceToWait updateFence:(nullable id<MTLFence>)fenceToUpdate {
    RDNA4MTL4CounterHeap *heap = [self rdna4CounterHeap:counterHeap];
    [heap rdna4ValidateRange:range];
    if (!range.length) return;
    if ((fenceToWait || fenceToUpdate) && ![self rdna4BeginEncoder])
        [NSException raise:NSInternalInconsistencyException format:@"Cannot initialize the Metal 4 recording"];
    const VkDeviceSize bytes = range.length * sizeof(MTL4TimestampHeapEntry);
    VkDeviceSize offset;
    RDNA4Buffer *destination = rdna4_mtl4_lookup_buffer(_device, bufferRange.bufferAddress, bufferRange.length, &offset);
    if (!destination || [destination rdna4HostReadOnly] || bytes > bufferRange.length ||
        (([destination rdna4VkOffset] + offset) % sizeof(MTL4TimestampHeapEntry)))
        [NSException raise:NSInvalidArgumentException format:@"Invalid Metal 4 counter resolve buffer range"];
    RDNA4Buffer *source = heap.buffer;
    const VkBufferCopy region = {.srcOffset = [source rdna4VkOffset] + range.location * sizeof(MTL4TimestampHeapEntry),
        .dstOffset = [destination rdna4VkOffset] + offset, .size = bytes};
    if (fenceToWait) [_encoderRecording rdna4WaitForFence:fenceToWait];
    else rdna4_full_barrier(_command);
    vkCmdCopyBuffer(_command, [source vkBuffer], [destination vkBuffer], 1, &region);
    if (fenceToUpdate) [_encoderRecording rdna4UpdateFence:fenceToUpdate];
    [_resources addObject:heap];
    [_resources addObject:destination];
}
@end

API_AVAILABLE(macos(26.0))
@interface RDNA4MTL4CommitFeedback : NSObject <MTL4CommitFeedback>
@property (readonly, nonatomic, nullable) NSError *error;
@property (readonly, nonatomic) CFTimeInterval GPUStartTime, GPUEndTime;
- (instancetype)initWithResult:(VkResult)result start:(CFTimeInterval)start end:(CFTimeInterval)end;
@end

@implementation RDNA4MTL4CommitFeedback
- (instancetype)initWithResult:(VkResult)result start:(CFTimeInterval)start end:(CFTimeInterval)end {
    if (!(self = [super init])) return nil;
    _GPUStartTime = start;
    _GPUEndTime = end;
    if (result != VK_SUCCESS) {
        MTLCommandBufferError code = MTLCommandBufferErrorInternal;
        if (result == VK_TIMEOUT) code = MTLCommandBufferErrorTimeout;
        if (result == VK_ERROR_DEVICE_LOST) code = MTLCommandBufferErrorDeviceRemoved;
        _error = [NSError errorWithDomain:MTLCommandBufferErrorDomain code:code
            userInfo:@{NSLocalizedDescriptionKey: [NSString stringWithFormat:@"Metal 4 queue failed (%d)", result]}];
    }
    return self;
}
@end

static void rdna4_mtl4_resolve_timing(rdna4mtl4_timing timing, uint64_t earliest, double *times) {
    uint64_t ticks[2];
    if (vkGetQueryPoolResults(RDNA4R.dev, timing.queries, 0, 2, sizeof(ticks), ticks, sizeof(*ticks),
            VK_QUERY_RESULT_64_BIT) != VK_SUCCESS) return;
    const VkCalibratedTimestampInfoKHR domain = {.sType = VK_STRUCTURE_TYPE_CALIBRATED_TIMESTAMP_INFO_KHR,
        .timeDomain = VK_TIME_DOMAIN_DEVICE_KHR};
    uint64_t calibration, deviation;
    const uint64_t before = rdna4_now();
    const VkResult result = RDNA4R.calibratedTimestamps(RDNA4R.dev, 1, &domain, &calibration, &deviation);
    const uint64_t after = rdna4_now();
    double nanoseconds[2];
    if (result != VK_SUCCESS || after - before > 2000000 || deviation > 2000000 ||
        !rdna4mtl4_feedback_times(ticks, calibration, RDNA4R.timestampValidBits, RDNA4R.timestampPeriod,
            before + (after - before) * 0.5, nanoseconds) || nanoseconds[0] + 2000000 < earliest) return;
    times[0] = nanoseconds[0] / NSEC_PER_SEC;
    times[1] = nanoseconds[1] / NSEC_PER_SEC;
}

API_AVAILABLE(macos(26.0))
@protocol RDNA4MTL4FeedbackDispatch <NSObject>
- (void)executeBlocksWithCommitFeedback:(id<MTL4CommitFeedback>)feedback;
@end

API_AVAILABLE(macos(26.0))
@interface MTL4CommitOptions (GarnetMetal4Feedback)
- (nullable id<RDNA4MTL4FeedbackDispatch>)commitFeedbackDispatch;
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
    [self rdna4Commit:buffers count:count feedbackDispatch:nil];
}

- (void)commit:(const id<MTL4CommandBuffer> _Nonnull[_Nonnull])buffers count:(NSUInteger)count
       options:(MTL4CommitOptions *)options {
    if (options && ![options respondsToSelector:@selector(commitFeedbackDispatch)])
        [NSException raise:NSInvalidArgumentException format:@"Metal 4 commit feedback is unavailable on this runtime"];
    id<RDNA4MTL4FeedbackDispatch> feedbackDispatch = [options commitFeedbackDispatch];
    if (feedbackDispatch && ![feedbackDispatch respondsToSelector:@selector(executeBlocksWithCommitFeedback:)])
        [NSException raise:NSInvalidArgumentException format:@"Incompatible Metal 4 commit feedback dispatcher"];
    [self rdna4Commit:buffers count:count feedbackDispatch:feedbackDispatch];
}

- (void)rdna4Commit:(const id<MTL4CommandBuffer> _Nonnull[_Nonnull])buffers count:(NSUInteger)count
   feedbackDispatch:(nullable id<RDNA4MTL4FeedbackDispatch>)feedbackDispatch {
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
            uint64_t submissionEpoch = 0;
            uint64_t earliest = 0;
            rdna4mtl4_timing timing = {0};
            NSData *submission = storage;
            uint32_t submissionCount = (uint32_t)count;
            if (result == VK_SUCCESS) result = rdna4_fence_take(&fence);
            if (result == VK_SUCCESS && feedbackDispatch && RDNA4R.calibratedTimestamps && RDNA4R.timestampValidBits &&
                count <= UINT32_MAX - 2u && count <= SIZE_MAX / sizeof(VkCommandBuffer) - 2u) {
                PFN_vkCmdWriteTimestamp2 writeTimestamp = (PFN_vkCmdWriteTimestamp2)vkGetDeviceProcAddr(RDNA4R.dev, "vkCmdWriteTimestamp2");
                if (writeTimestamp && vkGetQueryPoolResults &&
                    rdna4mtl4_timing_open(RDNA4R.dev, RDNA4R.qfi, writeTimestamp, &timing)) {
                    NSMutableData *timedSubmission = [NSMutableData dataWithLength:(count + 2) * sizeof(VkCommandBuffer)];
                    VkCommandBuffer *timedCommands = timedSubmission.mutableBytes;
                    timedCommands[0] = timing.commands[0];
                    memcpy(timedCommands + 1, storage.bytes, storage.length);
                    timedCommands[count + 1] = timing.commands[1];
                    submission = timedSubmission;
                    submissionCount += 2;
                }
            }
            if (result == VK_SUCCESS) {
                rdna4_qlock();
                result = (VkResult)atomic_load(&rdna4_submit_fault);
                if (result == VK_SUCCESS) {
                    if (timing.queries) earliest = rdna4_now();
                    result = rdna4mtl4_submit(RDNA4R.q, submissionCount, submission.bytes, fence);
                    submitted = result == VK_SUCCESS || result == VK_ERROR_DEVICE_LOST;
                    if (result == VK_SUCCESS) submissionEpoch = rdna4_argument_next_submission_epoch();
                }
                pthread_mutex_unlock(&RDNA4R.qlock);
            }
            if (result == VK_SUCCESS)
                for (RDNA4MTL4CommandBuffer *buffer in batch) [buffer rdna4PublishSubmission:submissionEpoch];
            if (result != VK_SUCCESS) atomic_store(&self->_fault, result);
            dispatch_async(self->_retirement, ^{
                VkResult retired = result;
                double times[2] = {0};
                if (retired == VK_SUCCESS) retired = vkWaitForFences(RDNA4R.dev, 1, &fence, VK_TRUE, UINT64_C(60000000000));
                if (retired == VK_SUCCESS && timing.queries) rdna4_mtl4_resolve_timing(timing, earliest, times);
                if (retired != VK_SUCCESS) {
                    atomic_store(&self->_fault, retired);
                    RDNA4LOG_ERR("Metal 4 queue failed (%d)", retired);
                    if (submitted) {
                        rdna4_quarantine(@[batch, retained, [NSValue valueWithPointer:fence],
                            [NSValue valueWithPointer:timing.pool], [NSValue valueWithPointer:timing.queries]], retired);
                    }
                }
                if (retired == VK_SUCCESS || !submitted) {
                    rdna4mtl4_timing_close(RDNA4R.dev, timing);
                    if (fence) rdna4_fence_give(fence);
                    for (RDNA4MTL4CommandBuffer *buffer in batch) [buffer rdna4Retire:submitted];
                }
                if (feedbackDispatch) {
                    RDNA4MTL4CommitFeedback *feedback = [[RDNA4MTL4CommitFeedback alloc] initWithResult:retired start:times[0] end:times[1]];
                    dispatch_async(dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0), ^{
                        [feedbackDispatch executeBlocksWithCommitFeedback:feedback];
                    });
                }
            });
        });
    }
}

- (void)signalEvent:(id<MTLEvent>)event value:(uint64_t)value {
    // MTLSharedEvent.device is nil on macOS; reject nil events or explicit foreign devices.
    if (!event || (event.device && event.device != _device)) [NSException raise:NSInvalidArgumentException format:@"Metal 4 event belongs to a different device"];
    dispatch_async(_work, ^{
        dispatch_async(self->_retirement, ^{
            if (atomic_load(&self->_fault) == VK_SUCCESS) rdna4_event_set_value(event, value);
        });
    });
}

- (void)waitForEvent:(id<MTLEvent>)event value:(uint64_t)value {
    if (!event || (event.device && event.device != _device) || !rdna4_event_is_shared(event))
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
- (NSUInteger)sizeOfCounterHeapEntry:(MTL4CounterHeapType)type API_AVAILABLE(macos(26.0)) {
    return type == MTL4CounterHeapTypeTimestamp ? sizeof(MTL4TimestampHeapEntry) : 0;
}

- (nullable id<MTL4CounterHeap>)newCounterHeapWithDescriptor:(MTL4CounterHeapDescriptor *)descriptor
    error:(NSError **)error API_AVAILABLE(macos(26.0)) {
    if (!rdna4_mtl4_commands_available(error)) return nil;
    const NSUInteger count = descriptor.count;
    if (descriptor.type != MTL4CounterHeapTypeTimestamp || !count || count > UINT32_MAX) {
        if (error) *error = rdna4_err(1, @"Invalid Metal 4 counter heap descriptor");
        return nil;
    }
    RDNA4MTL4CounterHeap *heap = [[RDNA4MTL4CounterHeap alloc] initWithDevice:(id<MTLDevice>)self count:count];
    if (!heap && error) *error = rdna4_err(1, @"Cannot allocate Metal 4 timestamp heap");
    return heap;
}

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
