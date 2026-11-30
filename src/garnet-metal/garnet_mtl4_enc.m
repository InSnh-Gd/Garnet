#ifdef GARNET_METAL_MODULAR_BUILD
#include "garnet_metal_internal.h"
#endif

#if __has_include(<Metal/MTL4ArgumentTable.h>)
#include "garnet_mtl4_enc.h"
#include "garnet_arguments_internal.h"
#include "garnet_commands_internal.h"
#include "garnet_rt_internal.h"
#import <Metal/MTL4RenderPass.h>

NS_ASSUME_NONNULL_BEGIN

API_AVAILABLE(macos(26.0))
@interface RDNA4MTL4Encoder : NSObject <MTL4CommandEncoder> {
    RDNA4CommandBuffer *_recording;
    id<MTLCommandEncoder> _legacy;
    BOOL _ended;
}
@property (nullable, copy, atomic) NSString *label;
@property (nullable, readonly, nonatomic) id<MTL4CommandBuffer> commandBuffer;
- (nullable instancetype)initWithOwner:(id<RDNA4MTL4EncoderOwner>)owner recording:(RDNA4CommandBuffer *)recording
                               legacy:(nullable id<MTLCommandEncoder>)legacy;
- (void)rdna4CheckEncoding;
@end

@implementation RDNA4MTL4Encoder {
    __weak id<RDNA4MTL4EncoderOwner> _owner;
}
- (nullable instancetype)initWithOwner:(id<RDNA4MTL4EncoderOwner>)owner recording:(RDNA4CommandBuffer *)recording
                               legacy:(nullable id<MTLCommandEncoder>)legacy {
    if (!legacy || !(self = [super init])) return nil;
    _owner = owner;
    _recording = recording;
    _legacy = legacy;
    return self;
}
- (nullable id<MTL4CommandBuffer>)commandBuffer { return _owner; }
- (void)rdna4CheckEncoding {
    if (_ended || !_owner) [NSException raise:NSInternalInconsistencyException format:@"Metal 4 encoder has ended"];
}
- (void)endEncoding {
    [self rdna4CheckEncoding];
    [_legacy endEncoding];
    _ended = YES;
    [_owner rdna4EncoderEnded:self];
    _recording = nil;
    _legacy = nil;
}
- (void)pushDebugGroup:(NSString *)group { [self rdna4CheckEncoding]; [_legacy pushDebugGroup:group]; }
- (void)popDebugGroup { [self rdna4CheckEncoding]; [_legacy popDebugGroup]; }
- (void)insertDebugSignpost:(NSString *)signpost { [self rdna4CheckEncoding]; [_legacy insertDebugSignpost:signpost]; }
- (void)barrierAfterEncoderStages:(MTLStages)after beforeEncoderStages:(MTLStages)before
                visibilityOptions:(MTL4VisibilityOptions)visibility {
    [self rdna4CheckEncoding];
    VkPipelineStageFlags2 optional = 0;
    if (RDNA4R.objectShader) optional |= VK_PIPELINE_STAGE_2_TASK_SHADER_BIT_EXT;
    if (RDNA4R.meshShader) optional |= VK_PIPELINE_STAGE_2_MESH_SHADER_BIT_EXT;
    if (RDNA4R.accelStruct) optional |= VK_PIPELINE_STAGE_2_ACCELERATION_STRUCTURE_BUILD_BIT_KHR;
    VkMemoryBarrier2 barrier;
    if (!rdna4mtl4_barrier(after, before, visibility, optional, &barrier))
        [NSException raise:NSInvalidArgumentException format:@"Invalid or unavailable Metal 4 barrier stages"];
    if ([(id)_legacy isKindOfClass:RDNA4RenderEncoder.class]) [(RDNA4RenderEncoder *)_legacy rdna4EndPass];
    const VkDependencyInfo dependency = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
        .memoryBarrierCount = 1, .pMemoryBarriers = &barrier};
    RDNA4R.cmdPipelineBarrier2([_recording vk], &dependency);
}
- (void)barrierAfterQueueStages:(MTLStages)after beforeStages:(MTLStages)before visibilityOptions:(MTL4VisibilityOptions)visibility {
    [self barrierAfterEncoderStages:after beforeEncoderStages:before visibilityOptions:visibility];
}
- (void)barrierAfterStages:(MTLStages)after beforeQueueStages:(MTLStages)before visibilityOptions:(MTL4VisibilityOptions)visibility {
    [self barrierAfterEncoderStages:after beforeEncoderStages:before visibilityOptions:visibility];
}
- (void)updateFence:(id<MTLFence>)fence afterEncoderStages:(MTLStages)stages {
    [self barrierAfterEncoderStages:stages beforeEncoderStages:MTLStageAll visibilityOptions:MTL4VisibilityOptionDevice];
    [_recording rdna4UpdateFence:fence];
}
- (void)waitForFence:(id<MTLFence>)fence beforeEncoderStages:(MTLStages)stages {
    [self barrierAfterEncoderStages:MTLStageAll beforeEncoderStages:stages visibilityOptions:MTL4VisibilityOptionDevice];
    [_recording rdna4WaitForFence:fence];
}
@end

API_AVAILABLE(macos(26.0))
static RDNA4MTL4ArgumentTable * _Nullable rdna4_mtl4_table(id<MTL4ArgumentTable> _Nullable table, id device) {
    if (table && (![table isKindOfClass:RDNA4MTL4ArgumentTable.class] || table.device != device))
        [NSException raise:NSInvalidArgumentException format:@"Metal 4 argument table belongs to a different device"];
    return (RDNA4MTL4ArgumentTable *)table;
}

static id<MTLBuffer> rdna4_mtl4_indirect_buffer(id device, uint64_t address, size_t size, VkDeviceSize *offset) {
    RDNA4Buffer *buffer = rdna4_mtl4_lookup_buffer(device, address, size, offset);
    if (!buffer || ([buffer rdna4VkOffset] + *offset) % sizeof(uint32_t))
        [NSException raise:NSInvalidArgumentException format:@"Invalid Metal 4 indirect argument range"];
    return (id<MTLBuffer>)buffer;
}

typedef struct { uint32_t buffers, textures, samplers; } RDNA4MTL4BindingCounts;

API_AVAILABLE(macos(26.0))
static void rdna4_mtl4_bind(id encoder, id device, RDNA4MTL4ArgumentTable * _Nullable table, RDNA4MTL4BindingCounts *bound,
    SEL setBuffer, SEL _Nullable setStridedBuffer, SEL setTexture, SEL setSampler) {
    const rdna4mtl4_arguments arguments = table ? [table rdna4Snapshot] : (rdna4mtl4_arguments){0};
    for (uint32_t index = 0; index < MAX(bound->buffers, arguments.buffers); ++index) {
        rdna4mtl4_binding binding = {0};
        rdna4mtl4_argument_read(&arguments, RDNA4MTL4_ADDRESS, index, &binding);
        RDNA4Buffer *buffer = nil;
        VkDeviceSize offset = 0;
        if (binding.value) {
            buffer = binding.kind == RDNA4MTL4_BUFFER_RESOURCE ? rdna4_mtl4_lookup_tensor(device, binding.value) :
                rdna4_mtl4_lookup_buffer(device, binding.value, 1, &offset);
            if (!buffer) [NSException raise:NSInvalidArgumentException format:@"Unknown Metal 4 buffer binding"];
        }
        if (binding.kind == RDNA4MTL4_ADDRESS_STRIDED && binding.value) {
            if (!setStridedBuffer) [NSException raise:NSInvalidArgumentException format:@"Strided bindings are unavailable for this stage"];
            ((void (*)(id, SEL, id, NSUInteger, NSUInteger, NSUInteger))objc_msgSend)(encoder,
                setStridedBuffer, buffer, offset, binding.stride, index);
        } else {
            ((void (*)(id, SEL, id, NSUInteger, NSUInteger))objc_msgSend)(encoder, setBuffer, buffer, offset, index);
        }
    }
    for (uint32_t index = 0; index < MAX(bound->textures, arguments.textures); ++index) {
        rdna4mtl4_binding binding = {0};
        rdna4mtl4_argument_read(&arguments, RDNA4MTL4_TEXTURE, index, &binding);
        id texture = rdna4_argument_resource_for_token(binding.value, YES, device);
        if (binding.value && !texture) [NSException raise:NSInvalidArgumentException format:@"Unknown Metal 4 texture resource"];
        ((void (*)(id, SEL, id, NSUInteger))objc_msgSend)(encoder, setTexture, texture, index);
    }
    for (uint32_t index = 0; index < MAX(bound->samplers, arguments.samplers); ++index) {
        rdna4mtl4_binding binding = {0};
        rdna4mtl4_argument_read(&arguments, RDNA4MTL4_SAMPLER, index, &binding);
        id sampler = rdna4_argument_resource_for_token(binding.value, NO, device);
        if (binding.value && !sampler) [NSException raise:NSInvalidArgumentException format:@"Unknown Metal 4 sampler resource"];
        ((void (*)(id, SEL, id, NSUInteger))objc_msgSend)(encoder, setSampler, sampler, index);
    }
    *bound = (RDNA4MTL4BindingCounts){arguments.buffers, arguments.textures, arguments.samplers};
}

API_AVAILABLE(macos(26.0))
@interface RDNA4MTL4ComputeCommandEncoder : RDNA4MTL4Encoder <MTL4ComputeCommandEncoder>
@end

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wprotocol"
@implementation RDNA4MTL4ComputeCommandEncoder {
    RDNA4MTL4ArgumentTable *_table;
    RDNA4MTL4BindingCounts _bound;
    id<MTLBlitCommandEncoder> _blit;
    GarnetAccelerationStructureCommandEncoder *_acceleration;
}
- (MTLStages)stages {
    return MTLStageDispatch | MTLStageBlit | (RDNA4R.accelStruct ? MTLStageAccelerationStructure : 0);
}
- (void)setArgumentTable:(nullable id<MTL4ArgumentTable>)table {
    [self rdna4CheckEncoding];
    _table = rdna4_mtl4_table(table, _recording.device);
}
- (void)rdna4Bind {
    [self rdna4CheckEncoding];
    rdna4_mtl4_bind(_legacy, _recording.device, _table, &_bound, @selector(setBuffer:offset:atIndex:),
        @selector(setBuffer:offset:attributeStride:atIndex:), @selector(setTexture:atIndex:), @selector(setSamplerState:atIndex:));
}
- (void)dispatchThreads:(MTLSize)grid threadsPerThreadgroup:(MTLSize)local {
    [self rdna4Bind];
    [(id<MTLComputeCommandEncoder>)_legacy dispatchThreads:grid threadsPerThreadgroup:local];
}
- (void)dispatchThreadgroups:(MTLSize)grid threadsPerThreadgroup:(MTLSize)local {
    [self rdna4Bind];
    [(id<MTLComputeCommandEncoder>)_legacy dispatchThreadgroups:grid threadsPerThreadgroup:local];
}
- (void)dispatchThreadgroupsWithIndirectBuffer:(MTLGPUAddress)address threadsPerThreadgroup:(MTLSize)local {
    [self rdna4Bind];
    VkDeviceSize offset;
    id<MTLBuffer> buffer = rdna4_mtl4_indirect_buffer(_recording.device, address, sizeof(MTLDispatchThreadgroupsIndirectArguments), &offset);
    [(id<MTLComputeCommandEncoder>)_legacy dispatchThreadgroupsWithIndirectBuffer:buffer
        indirectBufferOffset:offset threadsPerThreadgroup:local];
}
- (void)executeCommandsInBuffer:(id<MTLIndirectCommandBuffer>)buffer withRange:(NSRange)range {
    [self rdna4Bind];
    [(id<MTLComputeCommandEncoder>)_legacy executeCommandsInBuffer:buffer withRange:range];
}
- (void)executeCommandsInBuffer:(id<MTLIndirectCommandBuffer>)buffer indirectBuffer:(MTLGPUAddress)address {
    [self rdna4Bind];
    VkDeviceSize offset;
    id<MTLBuffer> range = rdna4_mtl4_indirect_buffer(_recording.device, address, sizeof(MTLIndirectCommandBufferExecutionRange), &offset);
    [(id<MTLComputeCommandEncoder>)_legacy executeCommandsInBuffer:buffer indirectBuffer:range indirectBufferOffset:offset];
}
- (void)writeTimestampWithGranularity:(MTL4TimestampGranularity)granularity intoHeap:(id<MTL4CounterHeap>)heap atIndex:(NSUInteger)index {
    [self rdna4CheckEncoding];
    if (granularity != MTL4TimestampGranularityRelaxed && granularity != MTL4TimestampGranularityPrecise)
        [NSException raise:NSInvalidArgumentException format:@"Invalid Metal 4 timestamp granularity"];
    [self.commandBuffer writeTimestampIntoHeap:heap atIndex:index];
}
- (GarnetAccelerationStructureCommandEncoder *)rdna4AccelerationEncoder {
    [self rdna4CheckEncoding];
    if (!RDNA4R.accelStruct)
        [NSException raise:NSInvalidArgumentException format:@"Metal 4 acceleration structures are unavailable"];
    if (!_acceleration) _acceleration = [[GarnetAccelerationStructureCommandEncoder alloc]
        initWithCommandBuffer:_recording descriptor:nil];
    return _acceleration;
}
- (nullable id<MTLBuffer>)rdna4Scratch:(MTL4BufferRange)range {
    id<MTLBuffer> buffer;
    if (!rdna4_mtl4_as_buffer(_recording.device, range, &buffer))
        [NSException raise:NSInvalidArgumentException format:@"Invalid Metal 4 scratch range"];
    return buffer;
}
- (void)buildAccelerationStructure:(id<MTLAccelerationStructure>)acceleration
                        descriptor:(MTL4AccelerationStructureDescriptor *)descriptor scratchBuffer:(MTL4BufferRange)range {
    GarnetAccelerationStructureCommandEncoder *encoder = [self rdna4AccelerationEncoder];
    [encoder buildAccelerationStructure:acceleration descriptor:descriptor scratchBuffer:[self rdna4Scratch:range] scratchBufferOffset:0];
}
- (void)refitAccelerationStructure:(id<MTLAccelerationStructure>)source descriptor:(MTL4AccelerationStructureDescriptor *)descriptor
                       destination:(nullable id<MTLAccelerationStructure>)destination scratchBuffer:(MTL4BufferRange)range {
    [self refitAccelerationStructure:source descriptor:descriptor destination:destination scratchBuffer:range
        options:MTLAccelerationStructureRefitOptionVertexData | MTLAccelerationStructureRefitOptionPerPrimitiveData];
}
- (void)refitAccelerationStructure:(id<MTLAccelerationStructure>)source descriptor:(MTL4AccelerationStructureDescriptor *)descriptor
                       destination:(nullable id<MTLAccelerationStructure>)destination scratchBuffer:(MTL4BufferRange)range
                           options:(MTLAccelerationStructureRefitOptions)options {
    GarnetAccelerationStructureCommandEncoder *encoder = [self rdna4AccelerationEncoder];
    [encoder refitAccelerationStructure:source descriptor:descriptor destination:destination
        scratchBuffer:[self rdna4Scratch:range] scratchBufferOffset:0 options:options];
}
- (void)copyAccelerationStructure:(id<MTLAccelerationStructure>)source toAccelerationStructure:(id<MTLAccelerationStructure>)destination {
    [[self rdna4AccelerationEncoder] copyAccelerationStructure:source toAccelerationStructure:destination];
}
- (void)copyAndCompactAccelerationStructure:(id<MTLAccelerationStructure>)source toAccelerationStructure:(id<MTLAccelerationStructure>)destination {
    [[self rdna4AccelerationEncoder] copyAndCompactAccelerationStructure:source toAccelerationStructure:destination];
}
- (void)writeCompactedAccelerationStructureSize:(id<MTLAccelerationStructure>)acceleration toBuffer:(MTL4BufferRange)range {
    GarnetAccelerationStructureCommandEncoder *encoder = [self rdna4AccelerationEncoder];
    VkDeviceSize offset;
    RDNA4Buffer *buffer = rdna4_mtl4_lookup_buffer(_recording.device, range.bufferAddress, range.length, &offset);
    if (!buffer || range.length < sizeof(uint64_t) || ([buffer rdna4VkOffset] + offset) % sizeof(uint32_t))
        [NSException raise:NSInvalidArgumentException format:@"Invalid Metal 4 compacted-size range"];
    [encoder writeCompactedAccelerationStructureSize:acceleration toBuffer:(id<MTLBuffer>)buffer offset:offset sizeDataType:MTLDataTypeULong];
}
static BOOL rdna4_mtl4_compute_is_blit_sel(SEL selector) {
    const char *name = sel_getName(selector);
    return !strncmp(name, "copyFrom", 8) || !strncmp(name, "optimizeContentsFor", 19) ||
        selector == @selector(fillBuffer:range:value:) || selector == @selector(generateMipmapsForTexture:) ||
        selector == @selector(resetCommandsInBuffer:withRange:) || selector == @selector(optimizeIndirectCommandBuffer:withRange:) ||
        selector == @selector(copyIndirectCommandBuffer:sourceRange:destination:destinationIndex:);
}
- (BOOL)respondsToSelector:(SEL)selector {
    if ([super respondsToSelector:selector]) return YES;
    if (selector == @selector(setComputePipelineState:) || selector == @selector(setThreadgroupMemoryLength:atIndex:))
        return [_legacy respondsToSelector:selector];
    return rdna4_mtl4_compute_is_blit_sel(selector) && [RDNA4BlitEncoder instancesRespondToSelector:selector];
}
- (id)forwardingTargetForSelector:(SEL)selector {
    [self rdna4CheckEncoding];
    if (rdna4_mtl4_compute_is_blit_sel(selector)) {
        if (!_blit) _blit = (id<MTLBlitCommandEncoder>)[[RDNA4BlitEncoder alloc] initWithCommandBuffer:_recording blit:0];
        if ([_blit respondsToSelector:selector]) return _blit;
    }
    if (selector == @selector(setComputePipelineState:) || selector == @selector(setThreadgroupMemoryLength:atIndex:)) return _legacy;
    return [super forwardingTargetForSelector:selector];
}
- (void)endEncoding {
    [_blit endEncoding];
    [_acceleration endEncoding];
    _blit = nil;
    _acceleration = nil;
    [super endEncoding];
}
@end

API_AVAILABLE(macos(26.0))
@interface RDNA4MTL4RenderCommandEncoder : RDNA4MTL4Encoder <MTL4RenderCommandEncoder>
@end

@implementation RDNA4MTL4RenderCommandEncoder {
    RDNA4MTL4ArgumentTable *_tables[4];
    RDNA4MTL4BindingCounts _bound[4];
}
- (NSUInteger)tileWidth { return 0; }
- (NSUInteger)tileHeight { return 0; }
static const MTLRenderStages rdna4_mtl4_render_stages[] API_AVAILABLE(macos(26.0)) = {
    MTLRenderStageVertex, MTLRenderStageFragment, MTLRenderStageObject, MTLRenderStageMesh,
};
- (void)setArgumentTable:(nullable id<MTL4ArgumentTable>)table atStages:(MTLRenderStages)stages {
    [self rdna4CheckEncoding];
    if (!stages || (stages & ~(MTLRenderStageVertex | MTLRenderStageFragment | MTLRenderStageObject | MTLRenderStageMesh)))
        [NSException raise:NSInvalidArgumentException format:@"Invalid Metal 4 render argument stages"];
    RDNA4MTL4ArgumentTable *arguments = rdna4_mtl4_table(table, _recording.device);
    for (NSUInteger stage = 0; stage < 4; ++stage)
        if (stages & rdna4_mtl4_render_stages[stage]) _tables[stage] = arguments;
}
- (void)rdna4Bind {
    [self rdna4CheckEncoding];
    const SEL buffer[] = {@selector(setVertexBuffer:offset:atIndex:), @selector(setFragmentBuffer:offset:atIndex:),
        @selector(setObjectBuffer:offset:atIndex:), @selector(setMeshBuffer:offset:atIndex:)};
    const SEL texture[] = {@selector(setVertexTexture:atIndex:), @selector(setFragmentTexture:atIndex:),
        @selector(setObjectTexture:atIndex:), @selector(setMeshTexture:atIndex:)};
    const SEL sampler[] = {@selector(setVertexSamplerState:atIndex:), @selector(setFragmentSamplerState:atIndex:),
        @selector(setObjectSamplerState:atIndex:), @selector(setMeshSamplerState:atIndex:)};
    for (NSUInteger stage = 0; stage < 4; ++stage) {
        const SEL stride = stage == 0 ? @selector(setVertexBuffer:offset:attributeStride:atIndex:) : NULL;
        rdna4_mtl4_bind(_legacy, _recording.device, _tables[stage], &_bound[stage], buffer[stage], stride, texture[stage], sampler[stage]);
    }
}
- (void)setColorAttachmentMap:(nullable MTLLogicalToPhysicalColorAttachmentMap *)mapping {
    [self rdna4CheckEncoding];
    if (mapping) [NSException raise:NSInvalidArgumentException format:@"Metal 4 color attachment remapping is unavailable"];
}
- (BOOL)respondsToSelector:(SEL)selector {
    if ([super respondsToSelector:selector]) return YES;
    struct objc_method_description description = protocol_getMethodDescription(@protocol(MTL4RenderCommandEncoder), selector, YES, YES);
    return description.name && [_legacy respondsToSelector:selector];
}
- (nullable NSMethodSignature *)methodSignatureForSelector:(SEL)selector {
    NSMethodSignature *signature = [super methodSignatureForSelector:selector];
    if (signature) return signature;
    struct objc_method_description description = protocol_getMethodDescription(@protocol(MTL4RenderCommandEncoder), selector, YES, YES);
    if (description.name) return [(id)_legacy methodSignatureForSelector:selector];
    return nil;
}
- (void)forwardInvocation:(NSInvocation *)invocation {
    [self rdna4CheckEncoding];
    const char *name = sel_getName(invocation.selector);
    if (!strncmp(name, "draw", 4) || !strncmp(name, "executeCommands", 15)) [self rdna4Bind];
    [invocation invokeWithTarget:_legacy];
}
- (void)drawPrimitives:(MTLPrimitiveType)type indirectBuffer:(MTLGPUAddress)address {
    [self rdna4Bind];
    VkDeviceSize offset;
    id<MTLBuffer> buffer = rdna4_mtl4_indirect_buffer(_recording.device, address, sizeof(MTLDrawPrimitivesIndirectArguments), &offset);
    [(id<MTLRenderCommandEncoder>)_legacy drawPrimitives:type indirectBuffer:buffer indirectBufferOffset:offset];
}
- (void)drawMeshThreadgroupsWithIndirectBuffer:(MTLGPUAddress)address threadsPerObjectThreadgroup:(MTLSize)object
                     threadsPerMeshThreadgroup:(MTLSize)mesh {
    [self rdna4Bind];
    VkDeviceSize offset;
    id<MTLBuffer> buffer = rdna4_mtl4_indirect_buffer(_recording.device, address, sizeof(MTLDispatchThreadgroupsIndirectArguments), &offset);
    [(id<MTLRenderCommandEncoder>)_legacy drawMeshThreadgroupsWithIndirectBuffer:buffer indirectBufferOffset:offset
        threadsPerObjectThreadgroup:object threadsPerMeshThreadgroup:mesh];
}
- (void)executeCommandsInBuffer:(id<MTLIndirectCommandBuffer>)commands indirectBuffer:(MTLGPUAddress)address {
    [self rdna4Bind];
    VkDeviceSize offset;
    id<MTLBuffer> range = rdna4_mtl4_indirect_buffer(_recording.device, address, sizeof(MTLIndirectCommandBufferExecutionRange), &offset);
    [(id<MTLRenderCommandEncoder>)_legacy executeCommandsInBuffer:commands indirectBuffer:range indirectBufferOffset:offset];
}
- (void)drawIndexedPrimitives:(MTLPrimitiveType)type indexCount:(NSUInteger)count indexType:(MTLIndexType)indexType
                  indexBuffer:(MTLGPUAddress)address indexBufferLength:(NSUInteger)length instanceCount:(NSUInteger)instances
                   baseVertex:(NSInteger)baseVertex baseInstance:(NSUInteger)baseInstance {
    [self rdna4Bind];
    VkDeviceSize offset;
    RDNA4Buffer *buffer = rdna4_mtl4_lookup_buffer(_recording.device, address, length, &offset);
    const NSUInteger element = indexType == MTLIndexTypeUInt16 ? 2 : 4;
    if (!buffer || count > length / element || length % element || ([buffer rdna4VkOffset] + offset) % element)
        [NSException raise:NSInvalidArgumentException format:@"Invalid Metal 4 index range"];
    [(id<MTLRenderCommandEncoder>)_legacy drawIndexedPrimitives:type indexCount:count indexType:indexType
        indexBuffer:(id<MTLBuffer>)buffer indexBufferOffset:offset instanceCount:instances baseVertex:baseVertex baseInstance:baseInstance];
}
- (void)drawIndexedPrimitives:(MTLPrimitiveType)type indexCount:(NSUInteger)count indexType:(MTLIndexType)indexType
                  indexBuffer:(MTLGPUAddress)address indexBufferLength:(NSUInteger)length instanceCount:(NSUInteger)instances {
    [self drawIndexedPrimitives:type indexCount:count indexType:indexType indexBuffer:address indexBufferLength:length
        instanceCount:instances baseVertex:0 baseInstance:0];
}
- (void)drawIndexedPrimitives:(MTLPrimitiveType)type indexCount:(NSUInteger)count indexType:(MTLIndexType)indexType
                  indexBuffer:(MTLGPUAddress)address indexBufferLength:(NSUInteger)length {
    [self drawIndexedPrimitives:type indexCount:count indexType:indexType indexBuffer:address indexBufferLength:length instanceCount:1];
}
- (void)drawIndexedPrimitives:(MTLPrimitiveType)type indexType:(MTLIndexType)indexType
                  indexBuffer:(MTLGPUAddress)address indexBufferLength:(NSUInteger)length
               indirectBuffer:(MTLGPUAddress)indirectAddress {
    [self rdna4Bind];
    VkDeviceSize indexOffset = 0, indirectOffset = 0;
    RDNA4Buffer *indexBuffer = rdna4_mtl4_lookup_buffer(_recording.device, address, length, &indexOffset);
    const NSUInteger element = indexType == MTLIndexTypeUInt16 ? 2 : 4;
    if (!indexBuffer || !length || length % element || ([indexBuffer rdna4VkOffset] + indexOffset) % element)
        [NSException raise:NSInvalidArgumentException format:@"Invalid Metal 4 indirect index range"];
    id<MTLBuffer> indirectBuffer = rdna4_mtl4_indirect_buffer(_recording.device, indirectAddress,
        sizeof(MTLDrawIndexedPrimitivesIndirectArguments), &indirectOffset);
    [(id<MTLRenderCommandEncoder>)_legacy drawIndexedPrimitives:type indexType:indexType
        indexBuffer:(id<MTLBuffer>)indexBuffer indexBufferOffset:indexOffset
        indirectBuffer:indirectBuffer indirectBufferOffset:indirectOffset];
}
- (void)writeTimestampWithGranularity:(MTL4TimestampGranularity)granularity afterStage:(MTLRenderStages)stage
                             intoHeap:(id<MTL4CounterHeap>)heap atIndex:(NSUInteger)index {
    [self rdna4CheckEncoding];
    if ((granularity != MTL4TimestampGranularityRelaxed && granularity != MTL4TimestampGranularityPrecise) ||
        !stage || (stage & ~(MTLRenderStageVertex | MTLRenderStageFragment | MTLRenderStageObject | MTLRenderStageMesh)))
        [NSException raise:NSInvalidArgumentException format:@"Invalid Metal 4 render timestamp arguments"];
    [(RDNA4RenderEncoder *)_legacy rdna4EndPass];
    [self.commandBuffer writeTimestampIntoHeap:heap atIndex:index];
}
@end
#pragma clang diagnostic pop

GARNET_INTERNAL id<MTL4ComputeCommandEncoder> _Nullable rdna4_mtl4_compute_encoder(id<RDNA4MTL4EncoderOwner> owner,
                                                                        RDNA4CommandBuffer *recording) {
    id legacy = [[RDNA4ComputeEncoder alloc] initWithCommandBuffer:recording dispatchType:MTLDispatchTypeConcurrent];
    return [[RDNA4MTL4ComputeCommandEncoder alloc] initWithOwner:owner recording:recording legacy:legacy];
}

GARNET_INTERNAL id<MTL4RenderCommandEncoder> _Nullable rdna4_mtl4_render_encoder(id<RDNA4MTL4EncoderOwner> owner,
    RDNA4CommandBuffer *recording, MTL4RenderPassDescriptor *descriptor) {
    if (descriptor.supportColorAttachmentMapping || descriptor.imageblockSampleLength || descriptor.threadgroupMemoryLength ||
        descriptor.tileWidth || descriptor.tileHeight || descriptor.rasterizationRateMap) return nil;
    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
    for (NSUInteger index = 0; index < 8; ++index) pass.colorAttachments[index] = descriptor.colorAttachments[index];
    pass.depthAttachment = descriptor.depthAttachment;
    pass.stencilAttachment = descriptor.stencilAttachment;
    pass.defaultRasterSampleCount = descriptor.defaultRasterSampleCount;
    pass.renderTargetWidth = descriptor.renderTargetWidth;
    pass.renderTargetHeight = descriptor.renderTargetHeight;
    pass.renderTargetArrayLength = descriptor.renderTargetArrayLength;
    pass.visibilityResultBuffer = descriptor.visibilityResultBuffer;
    pass.visibilityResultType = descriptor.visibilityResultType;
    MTLSamplePosition positions[8];
    NSUInteger count = [descriptor getSamplePositions:NULL count:0];
    if (count > sizeof(positions) / sizeof(*positions)) return nil;
    if (count) {
        [descriptor getSamplePositions:positions count:count];
        [pass setSamplePositions:positions count:count];
    }
    id legacy = [[RDNA4RenderEncoder alloc] initWithCommandBuffer:recording descriptor:pass];
    return [[RDNA4MTL4RenderCommandEncoder alloc] initWithOwner:owner recording:recording legacy:legacy];
}
NS_ASSUME_NONNULL_END
#endif
