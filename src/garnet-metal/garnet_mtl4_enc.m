#ifdef GARNET_METAL_MODULAR_BUILD
#include "garnet_metal_internal.h"
#endif

#if __has_include(<Metal/MTL4ArgumentTable.h>)
#include "garnet_mtl4_enc.h"
#include "garnet_mtl4_indirect_spv.h"
#include "garnet_arguments_internal.h"
#include "garnet_commands_internal.h"
#include "garnet_rt_internal.h"
#import <Metal/MTL4RenderPass.h>

NS_ASSUME_NONNULL_BEGIN

API_AVAILABLE(macos(26.0))
@interface RDNA4MTL4ArgumentTable (GarnetGeneration)
- (uint64_t)rdna4Generation;
- (BOOL)rdna4HasTextureCapacity;
@end

API_AVAILABLE(macos(26.0))
@interface NSObject (GarnetMTL4SegmentFallback)
- (rdna4mtl4_family)rdna4CurrentFamily;
- (nullable RDNA4CommandBuffer *)rdna4SwitchActiveEncoderToGfx:(id<MTL4CommandEncoder>)encoder;
@end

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

static BOOL rdna4_mtl4_v4_slots_ok(const rdna4mtl4_arguments *args, int allowStrided) {
    if (!args) return NO;
    for (uint32_t i = 0u; i < args->buffers && i < RDNA4MTL4_MAX_BUFFERS; ++i) {
        rdna4mtl4_binding b = {0};
        if (!rdna4mtl4_argument_read(args, RDNA4MTL4_ADDRESS, i, &b)) return NO;
        if (b.kind == RDNA4MTL4_BUFFER_RESOURCE) return NO;
        if (b.kind == RDNA4MTL4_ADDRESS_STRIDED && b.value && !allowStrided) return NO;
    }
    for (uint32_t i = 0u; i < args->samplers && i < RDNA4MTL4_MAX_SAMPLERS; ++i) {
        rdna4mtl4_binding b = {0};
        if (!rdna4mtl4_argument_read(args, RDNA4MTL4_SAMPLER, i, &b)) return NO;
        if (b.value && (uint32_t)(b.value & 0xffffffffull) == 0u) return NO;
    }
    return YES;
}

API_AVAILABLE(macos(26.0))
static uint64_t rdna4_mtl4_bind(id encoder, id device, RDNA4MTL4ArgumentTable * _Nullable table, RDNA4MTL4BindingCounts *bound,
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
        id texture = binding.value
            ? (rdna4_v4_lookup_texture(binding.value, device) ?: rdna4_argument_resource_for_token(binding.value, YES, device))
            : nil;
        if (binding.value && !texture) [NSException raise:NSInvalidArgumentException format:@"Unknown Metal 4 texture resource"];
        ((void (*)(id, SEL, id, NSUInteger))objc_msgSend)(encoder, setTexture, texture, index);
    }
    for (uint32_t index = 0; index < MAX(bound->samplers, arguments.samplers); ++index) {
        rdna4mtl4_binding binding = {0};
        rdna4mtl4_argument_read(&arguments, RDNA4MTL4_SAMPLER, index, &binding);
        id sampler = binding.value
            ? (rdna4_v4_lookup_sampler(binding.value, device) ?: rdna4_argument_resource_for_token(binding.value, NO, device))
            : nil;
        if (binding.value && !sampler) [NSException raise:NSInvalidArgumentException format:@"Unknown Metal 4 sampler resource"];
        ((void (*)(id, SEL, id, NSUInteger))objc_msgSend)(encoder, setSampler, sampler, index);
    }
    *bound = (RDNA4MTL4BindingCounts){arguments.buffers, arguments.textures, arguments.samplers};
    return arguments.generation;
}

API_AVAILABLE(macos(26.0))
@interface RDNA4MTL4ComputeCommandEncoder : RDNA4MTL4Encoder <MTL4ComputeCommandEncoder>
@end

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wprotocol"
@implementation RDNA4MTL4ComputeCommandEncoder {
    RDNA4MTL4ArgumentTable *_table;
    RDNA4MTL4ArgumentTable *_boundTable;
    uint64_t _boundGeneration;
    BOOL _hasBound;
    BOOL _boundDirect;
    RDNA4MTL4BindingCounts _bound;
    id<MTLComputePipelineState> _pipeline;
    id<MTLComputePipelineState> _boundPipeline;
    NSUInteger _tgMemLengths[RDNA4_ICB_MAX_TG_MEM_INDICES];
    uint32_t _tgMemMask;
    id<MTLBlitCommandEncoder> _blit;
    GarnetAccelerationStructureCommandEncoder *_acceleration;
}
- (MTLStages)stages {
    return MTLStageDispatch | MTLStageBlit | (RDNA4R.accelStruct ? MTLStageAccelerationStructure : 0);
}
- (void)setComputePipelineState:(id<MTLComputePipelineState>)pipeline {
    [self rdna4CheckEncoding];
    _pipeline = pipeline;
    [(id<MTLComputeCommandEncoder>)_legacy setComputePipelineState:pipeline];
}
- (void)setThreadgroupMemoryLength:(NSUInteger)length atIndex:(NSUInteger)index {
    [self rdna4CheckEncoding];
    if (index < RDNA4_ICB_MAX_TG_MEM_INDICES) {
        _tgMemLengths[index] = length;
        _tgMemMask |= 1u << index;
    }
    [(id<MTLComputeCommandEncoder>)_legacy setThreadgroupMemoryLength:length atIndex:index];
}
- (void)setArgumentTable:(nullable id<MTL4ArgumentTable>)table {
    [self rdna4CheckEncoding];
    _table = rdna4_mtl4_table(table, _recording.device);
}
- (void)rdna4SwitchToGfxIfCompute {
    if ([(id)self.commandBuffer rdna4CurrentFamily] != RDNA4MTL4_FAM_COMPUTE) return;
    [_blit endEncoding];
    [_acceleration endEncoding];
    _blit = nil;
    _acceleration = nil;
    [_legacy endEncoding];
    RDNA4CommandBuffer *gfx = [(id)self.commandBuffer rdna4SwitchActiveEncoderToGfx:self];
    if (!gfx) [NSException raise:NSInternalInconsistencyException format:@"Cannot switch Metal 4 compute encoder to graphics segment"];
    _recording = gfx;
    _legacy = (id)[[RDNA4ComputeEncoder alloc] initWithCommandBuffer:_recording dispatchType:MTLDispatchTypeConcurrent];
    if (!_legacy) [NSException raise:NSInternalInconsistencyException format:@"Cannot recreate Metal 4 compute encoder on graphics segment"];
    _bound = (RDNA4MTL4BindingCounts){0};
    _boundTable = nil;
    _boundGeneration = 0;
    _boundPipeline = nil;
    _boundDirect = NO;
    _hasBound = NO;
    if (_pipeline) [(id<MTLComputeCommandEncoder>)_legacy setComputePipelineState:_pipeline];
    for (uint32_t i = 0; i < RDNA4_ICB_MAX_TG_MEM_INDICES; ++i) {
        if (_tgMemMask & (1u << i))
            [(id<MTLComputeCommandEncoder>)_legacy setThreadgroupMemoryLength:_tgMemLengths[i] atIndex:i];
    }
}
- (void)rdna4PrepareComputeQueueForDispatch:(BOOL)isIcb {
    if ([(id)self.commandBuffer rdna4CurrentFamily] != RDNA4MTL4_FAM_COMPUTE) return;
    RDNA4ComputePipelineState *pso = [_pipeline isKindOfClass:RDNA4ComputePipelineState.class]
        ? (RDNA4ComputePipelineState *)_pipeline : nil;
    const RDNA4ArgumentTables *argTables = pso ? [pso argumentTables] : NULL;
    const int argPrep = ((argTables && argTables->active) || (pso && [pso rdna4HasAddressRegistry]) ||
        [_recording rdna4HasResidency] || rdna4_rt_any_arg_owners()) ? 1 : 0;
    const int icbOrRt = (isIcb || rdna4_icb_any_arg_owners() || rdna4_rt_any_arg_owners()) ? 1 : 0;
    int incompatTex = 0;
    const BOOL checkTex = !argPrep && !icbOrRt && _table && [_table rdna4HasTextureCapacity];
    rdna4mtl4_arguments texArgs = {0};
    if (checkTex) {
        texArgs = [_table rdna4Snapshot];
        for (uint32_t index = 0; index < texArgs.textures; ++index) {
            rdna4mtl4_binding binding = {0};
            if (!rdna4mtl4_argument_read(&texArgs, RDNA4MTL4_TEXTURE, index, &binding) || !binding.value) continue;
            id resource = rdna4_v4_lookup_texture(binding.value, _recording.device)
                ?: rdna4_argument_resource_for_token(binding.value, YES, _recording.device);
            if (![resource isKindOfClass:RDNA4Texture.class]) continue;
            RDNA4Texture *t = (RDNA4Texture *)resource;
            const int isIos = ([t rdna4IsIOS] || [t rdna4IsDisp]) ? 1 : 0;
            const int isDs = ([t rdna4Aspects] & (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT)) ? 1 : 0;
            const int inAtt = garnet_radv_v021_tex_has_gfx_attachment_hazard(
                RDNA4R.unifiedLayouts ? 1 : 0,
                [t layout],
                [t rdna4LastWriterWasGfxAttachment] ? 1 : 0);
            if (!garnet_async_compute_texture_ok(isIos, isDs, inAtt)) {
                incompatTex = 1;
                break;
            }
        }
    }
    const rdna4mtl4_family want = rdna4mtl4_encoder_family(
        rdna4_is_ws() ? 1 : 0, 1, 0, 0, argPrep, icbOrRt, incompatTex);
    if (want == RDNA4MTL4_FAM_GFX) {
        [self rdna4SwitchToGfxIfCompute];
        return;
    }
    // Pre-transition compatible textures on compute queue directly from bound argument table slots.
    if (checkTex && pso) {
        for (uint32_t index = 0; index < texArgs.textures; ++index) {
            rdna4mtl4_binding binding = {0};
            if (!rdna4mtl4_argument_read(&texArgs, RDNA4MTL4_TEXTURE, index, &binding) || !binding.value) continue;
            id resource = rdna4_v4_lookup_texture(binding.value, _recording.device)
                ?: rdna4_argument_resource_for_token(binding.value, YES, _recording.device);
            if ([resource isKindOfClass:RDNA4Texture.class])
                rdna4_tex_to_compute([_recording vk], (RDNA4Texture *)resource, VK_IMAGE_LAYOUT_GENERAL);
        }
    }
}
- (BOOL)rdna4TryBindV4Direct:(const rdna4mtl4_arguments *)args isIcb:(BOOL)isIcb {
    if (!_table || !args || ![_legacy isKindOfClass:RDNA4ComputeEncoder.class]) return NO;
    if (![_pipeline isKindOfClass:RDNA4ComputePipelineState.class]) return NO;
    RDNA4ComputePipelineState *pso = (RDNA4ComputePipelineState *)_pipeline;
    pso = [pso rdna4Real] ?: pso;
    const rdna4x_v4_bind_plan_t *plan = [pso rdna4IsV4] ? [pso rdna4V4Plan] : NULL;
    const rdna4x_v4_stage_plan_t *sp = plan ? rdna4x_v4_find_stage(plan, RDNA4X_V4_STAGE_KERNEL) : NULL;
    const RDNA4ArgumentTables *argTables = [pso argumentTables];
    const garnet_mps_wmma_kernel_info_t *wmmaInfo = [pso rdna4MpsWmmaInfo];
    const garnet_mtl4_v4_fast_gate_t gate = {
        .has_table = 1,
        .is_v4_bindless = (plan && plan->abi_version == RDNA4X_V4_ABI_VERSION) ? 1 : 0,
        .is_noop = [pso noop] ? 1 : 0,
        .is_tensor_matrix = [pso rdna4IsTensorMatrix] ? 1 : 0,
        .is_mps_wmma = (wmmaInfo && wmmaInfo->eligible) ? 1 : 0,
        .has_arg_tables = (argTables && argTables->active) ? 1 : 0,
        .has_addr_reg = [pso rdna4HasAddressRegistry] ? 1 : 0,
        .has_dirty_managed = rdna4_managed_any_dirty_count() != 0u ? 1 : 0,
        .has_io_touches = [_recording rdna4HasIOTouches] ? 1 : 0,
        .has_ro_bufs = 0,
        .has_icb_or_rt = (rdna4_icb_any_arg_owners() || rdna4_rt_any_arg_owners()) ? 1 : 0,
        .is_icb = isIcb ? 1 : 0,
        .nset0 = plan ? plan->nset0 : 1u,
        .nvtx_bindings = plan ? plan->nvtx_bindings : 0u,
        .private_arena_slot_bytes = plan ? plan->private_arena_slot_bytes : 0u,
    };
    if (!garnet_radv_v021_mtl4_v4_fast_eligible(&gate, sp)) return NO;
    if (!rdna4_mtl4_v4_slots_ok(args, 1)) return NO;
    if (args->textures > 0u) {
        RDNA4Texture * __unsafe_unretained texes[RDNA4MTL4_MAX_TEXTURES];
        uint32_t ntex = 0u;
        for (uint32_t i = 0u; i < args->textures && i < RDNA4MTL4_MAX_TEXTURES; ++i) {
            rdna4mtl4_binding b = {0};
            if (!rdna4mtl4_argument_read(args, RDNA4MTL4_TEXTURE, i, &b) || !b.value) continue;
            RDNA4Texture *t = rdna4_v4_lookup_texture(b.value, _recording.device);
            if (!t || [t rdna4IsIOS] || [t rdna4DispImgOnly] || [t rdna4IsTexel] || [t rdna4BufLinear])
                return NO;
            texes[ntex++] = t;
        }
        if (ntex > 0u) {
            const BOOL compSeg = [_recording rdna4CurrentSegmentIsCompute];
            VkCommandBuffer cmd = [_recording rdna4TrackedVK];
            for (uint32_t k = 0u; k < ntex; ++k) {
                RDNA4Texture *t = texes[k];
                if (compSeg) rdna4_tex_to_compute(cmd, t, VK_IMAGE_LAYOUT_GENERAL);
                else {
                    rdna4_tex_to(cmd, t, VK_IMAGE_LAYOUT_GENERAL);
                    [t rdna4SetLastWriterWasGfxAttachment:NO];
                }
            }
        }
    }
    [(RDNA4ComputeEncoder *)_legacy rdna4SetV4DirectArguments:args];
    return YES;
}
- (void)rdna4BindForIcb:(BOOL)isIcb {
    [self rdna4CheckEncoding];
    const uint64_t gen = _table ? [_table rdna4Generation] : 0;
    const BOOL canReuse = _hasBound && _table == _boundTable && gen == _boundGeneration &&
        _pipeline == _boundPipeline && !isIcb &&
        (!_boundDirect || (rdna4_managed_any_dirty_count() == 0u && ![_recording rdna4HasIOTouches]));
    if (canReuse) return;
    _hasBound = NO;
    if (_table) {
        const rdna4mtl4_arguments snapshot = [_table rdna4Snapshot];
        if ([self rdna4TryBindV4Direct:&snapshot isIcb:isIcb]) {
            _boundTable = _table;
            _boundGeneration = snapshot.generation;
            _boundPipeline = _pipeline;
            _boundDirect = YES;
            _hasBound = YES;
            return;
        }
    }
    if (_boundDirect && [_legacy isKindOfClass:RDNA4ComputeEncoder.class]) {
        [(RDNA4ComputeEncoder *)_legacy rdna4SetV4DirectArguments:NULL];
        _boundDirect = NO;
    }
    const uint64_t applied = rdna4_mtl4_bind(_legacy, _recording.device, _table, &_bound,
        @selector(setBuffer:offset:atIndex:),
        @selector(setBuffer:offset:attributeStride:atIndex:),
        @selector(setTexture:atIndex:), @selector(setSamplerState:atIndex:));
    _boundTable = _table;
    _boundGeneration = applied;
    _boundPipeline = _pipeline;
    _hasBound = YES;
}
- (void)rdna4Bind { [self rdna4BindForIcb:NO]; }
- (void)barrierAfterEncoderStages:(MTLStages)after beforeEncoderStages:(MTLStages)before
                visibilityOptions:(MTL4VisibilityOptions)visibility {
    [self rdna4CheckEncoding];
    if ([(id)self.commandBuffer rdna4CurrentFamily] == RDNA4MTL4_FAM_COMPUTE) {
        const uint64_t compMask = RDNA4MTL4_STAGE_DISPATCH | RDNA4MTL4_STAGE_BLIT;
        const BOOL afterGfx = after != (uint64_t)INT64_MAX && (after & ~compMask) != 0;
        const BOOL beforeGfx = before != (uint64_t)INT64_MAX && (before & ~compMask) != 0;
        if (afterGfx || beforeGfx) [self rdna4SwitchToGfxIfCompute];
    }
    [super barrierAfterEncoderStages:after beforeEncoderStages:before visibilityOptions:visibility];
}
- (void)dispatchThreads:(MTLSize)grid threadsPerThreadgroup:(MTLSize)local {
    [self rdna4CheckEncoding];
    [self rdna4PrepareComputeQueueForDispatch:NO];
    [self rdna4Bind];
    [(id<MTLComputeCommandEncoder>)_legacy dispatchThreads:grid threadsPerThreadgroup:local];
}
- (void)dispatchThreadgroups:(MTLSize)grid threadsPerThreadgroup:(MTLSize)local {
    [self rdna4CheckEncoding];
    [self rdna4PrepareComputeQueueForDispatch:NO];
    [self rdna4Bind];
    [(id<MTLComputeCommandEncoder>)_legacy dispatchThreadgroups:grid threadsPerThreadgroup:local];
}
- (void)dispatchThreadgroupsWithIndirectBuffer:(MTLGPUAddress)address threadsPerThreadgroup:(MTLSize)local {
    [self rdna4CheckEncoding];
    [self rdna4PrepareComputeQueueForDispatch:NO];
    [self rdna4Bind];
    VkDeviceSize offset;
    id<MTLBuffer> buffer = rdna4_mtl4_indirect_buffer(_recording.device, address, sizeof(MTLDispatchThreadgroupsIndirectArguments), &offset);
    [(id<MTLComputeCommandEncoder>)_legacy dispatchThreadgroupsWithIndirectBuffer:buffer
        indirectBufferOffset:offset threadsPerThreadgroup:local];
}
static BOOL rdna4_mtl4_ensure_indirect_threads_pipe(VkPipelineLayout *outLayout, VkPipeline *outPipe) {
    static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
    static VkDevice cachedDev = VK_NULL_HANDLE;
    static VkPipelineLayout cachedLayout = VK_NULL_HANDLE;
    static VkPipeline cachedPipe = VK_NULL_HANDLE;
    if (!RDNA4R.ok || !RDNA4R.dev) return NO;
    pthread_mutex_lock(&mu);
    if (cachedDev == RDNA4R.dev && cachedLayout != VK_NULL_HANDLE && cachedPipe != VK_NULL_HANDLE) {
        *outLayout = cachedLayout;
        *outPipe = cachedPipe;
        pthread_mutex_unlock(&mu);
        return YES;
    }
    VkShaderModule mod = VK_NULL_HANDLE;
    VkShaderModuleCreateInfo smci = {
        .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
        .codeSize = sizeof(rdna4mtl4_spv_indirect_threads),
        .pCode = rdna4mtl4_spv_indirect_threads,
    };
    if (vkCreateShaderModule(RDNA4R.dev, &smci, NULL, &mod) != VK_SUCCESS) {
        pthread_mutex_unlock(&mu);
        return NO;
    }
    VkPushConstantRange pcr = {
        .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT,
        .offset = 0u,
        .size = (uint32_t)sizeof(rdna4mtl4_indirect_threads_pc_t),
    };
    VkPipelineLayoutCreateInfo plci = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .pushConstantRangeCount = 1u,
        .pPushConstantRanges = &pcr,
    };
    VkPipelineLayout layout = VK_NULL_HANDLE;
    VkPipeline pipe = VK_NULL_HANDLE;
    VkResult r = vkCreatePipelineLayout(RDNA4R.dev, &plci, NULL, &layout);
    if (r == VK_SUCCESS) {
        VkComputePipelineCreateInfo cpci = {
            .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
            .stage = {
                .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                .stage = VK_SHADER_STAGE_COMPUTE_BIT,
                .module = mod,
                .pName = "main",
            },
            .layout = layout,
        };
        r = vkCreateComputePipelines(RDNA4R.dev, RDNA4R.pc, 1u, &cpci, NULL, &pipe);
    }
    vkDestroyShaderModule(RDNA4R.dev, mod, NULL);
    if (r != VK_SUCCESS || pipe == VK_NULL_HANDLE) {
        if (layout != VK_NULL_HANDLE) vkDestroyPipelineLayout(RDNA4R.dev, layout, NULL);
        pthread_mutex_unlock(&mu);
        return NO;
    }
    cachedDev = RDNA4R.dev;
    cachedLayout = layout;
    cachedPipe = pipe;
    *outLayout = layout;
    *outPipe = pipe;
    pthread_mutex_unlock(&mu);
    return YES;
}

- (void)dispatchThreadsWithIndirectBuffer:(MTLGPUAddress)address {
    [self rdna4CheckEncoding];
    [self rdna4PrepareComputeQueueForDispatch:NO];
    [self rdna4Bind];
    VkDeviceSize offset = 0;
    RDNA4Buffer *buffer = (RDNA4Buffer *)rdna4_mtl4_indirect_buffer(_recording.device, address,
        sizeof(rdna4mtl4_dispatch_threads_indirect_args), &offset);
    const uint8_t *mapped = [buffer contents];
    if (mapped) {
        rdna4mtl4_dispatch_threads_indirect_args args;
        memcpy(&args, mapped + offset, sizeof(args));
        uint32_t groups[3] = {0, 0, 0};
        if (!rdna4mtl4_indirect_threads_to_groups(&args, groups))
            [NSException raise:NSInvalidArgumentException format:@"Invalid Metal 4 indirect thread dispatch dimensions"];
        const MTLSize grid = MTLSizeMake(args.threads_per_grid[0], args.threads_per_grid[1], args.threads_per_grid[2]);
        const MTLSize local = MTLSizeMake(args.threads_per_threadgroup[0], args.threads_per_threadgroup[1], args.threads_per_threadgroup[2]);
        [(id<MTLComputeCommandEncoder>)_legacy dispatchThreads:grid threadsPerThreadgroup:local];
        return;
    }
    /* GPU-written MTLStorageModePrivate indirect arguments: run 1-thread compute helper to emit 12B VkDispatchIndirectCommand. */
    RDNA4ComputePipelineState *pso = [_pipeline isKindOfClass:RDNA4ComputePipelineState.class]
        ? (RDNA4ComputePipelineState *)_pipeline : nil;
    if (!pso || [pso noop])
        [NSException raise:NSInvalidArgumentException format:@"Metal 4 private dispatchThreadsWithIndirectBuffer requires a valid compute pipeline"];
    VkPipelineLayout helperLayout = VK_NULL_HANDLE;
    VkPipeline helperPipe = VK_NULL_HANDLE;
    if (!RDNA4R.cmdPipelineBarrier2 || !rdna4_mtl4_ensure_indirect_threads_pipe(&helperLayout, &helperPipe))
        [NSException raise:NSInternalInconsistencyException format:@"Metal 4 indirect threads compute helper pipeline unavailable"];
    const uint32_t zeros[4] = {0u, 0u, 0u, 0u};
    RDNA4Buffer *cmdBuf = nil;
    NSUInteger cmdOff = 0;
    if (![_recording rdna4Bytes:zeros length:sizeof(zeros) buffer:&cmdBuf offset:&cmdOff] || !cmdBuf || ![cmdBuf gpuAddress])
        [NSException raise:NSInternalInconsistencyException format:@"Cannot allocate transient indirect dispatch buffer"];
    const uint32_t *nom = [pso nominalLocal];
    const uint32_t lx = (nom && nom[0]) ? nom[0] : 1u;
    const uint32_t ly = (nom && nom[1]) ? nom[1] : 1u;
    const uint32_t lz = (nom && nom[2]) ? nom[2] : 1u;
    VkCommandBuffer vkCmd = [_recording vk];
    const VkMemoryBarrier2 preBarrier = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
        .srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
        .srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT,
        .dstStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
        .dstAccessMask = VK_ACCESS_2_SHADER_STORAGE_READ_BIT,
    };
    const VkDependencyInfo preDep = { .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1u, .pMemoryBarriers = &preBarrier };
    RDNA4R.cmdPipelineBarrier2(vkCmd, &preDep);
    rdna4mtl4_indirect_threads_pc_t pc = {
        .src_addr = address,
        .dst_addr = [cmdBuf gpuAddress] + (uint64_t)cmdOff,
        .local_override = { lx, ly, lz },
        ._pad = 0u,
    };
    vkCmdBindPipeline(vkCmd, VK_PIPELINE_BIND_POINT_COMPUTE, helperPipe);
    vkCmdPushConstants(vkCmd, helperLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0u, (uint32_t)sizeof(pc), &pc);
    vkCmdDispatch(vkCmd, 1u, 1u, 1u);
    const VkMemoryBarrier2 postBarrier = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
        .srcStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
        .srcAccessMask = VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
        .dstStageMask = VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT,
        .dstAccessMask = VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT,
    };
    const VkDependencyInfo postDep = { .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1u, .pMemoryBarriers = &postBarrier };
    RDNA4R.cmdPipelineBarrier2(vkCmd, &postDep);
    [_recording rdna4RetainEncoded:buffer];
    [_recording rdna4RetainEncoded:cmdBuf];
    if ([(id)_legacy respondsToSelector:@selector(rdna4ResetComputeCache)])
        [(RDNA4ComputeEncoder *)_legacy rdna4ResetComputeCache];
    [(id<MTLComputeCommandEncoder>)_legacy dispatchThreadgroupsWithIndirectBuffer:(id<MTLBuffer>)cmdBuf
        indirectBufferOffset:cmdOff threadsPerThreadgroup:MTLSizeMake(lx, ly, lz)];
}
typedef struct {
    VkCommandBuffer cmd;
    VkBuffer src;
    VkBuffer dst;
} RDNA4MTL4TensorCopyCtx;

static bool rdna4_mtl4_tensor_copy_emit(uint64_t src_off, uint64_t dst_off, uint64_t size, void *vctx) {
    RDNA4MTL4TensorCopyCtx *ctx = (RDNA4MTL4TensorCopyCtx *)vctx;
    const VkBufferCopy region = { .srcOffset = (VkDeviceSize)src_off, .dstOffset = (VkDeviceSize)dst_off, .size = (VkDeviceSize)size };
    vkCmdCopyBuffer(ctx->cmd, ctx->src, ctx->dst, 1u, &region);
    return true;
}

- (void)copyFromTensor:(id<MTLTensor>)sourceTensor
          sourceOrigin:(MTLTensorExtents *)sourceOrigin
      sourceDimensions:(MTLTensorExtents *)sourceDimensions
              toTensor:(id<MTLTensor>)destinationTensor
     destinationOrigin:(MTLTensorExtents *)destinationOrigin
 destinationDimensions:(MTLTensorExtents *)destinationDimensions {
    [self rdna4CheckEncoding];
    RDNA4Buffer *srcBuf = nil, *dstBuf = nil;
    NSUInteger srcBase = 0, dstBase = 0;
    size_t srcRank = 0, dstRank = 0;
    unsigned srcElemBits = 0, dstElemBits = 0;
    int64_t srcShape[RDNA4_TENSOR_MAX_RANK] = {0}, dstShape[RDNA4_TENSOR_MAX_RANK] = {0};
    rdna4_tensor_layout srcLay = {0}, dstLay = {0};
    if (!rdna4_mtl4_tensor_copy_info(sourceTensor, _recording.device, &srcBuf, &srcBase, &srcRank, &srcElemBits, srcShape, &srcLay) ||
        !rdna4_mtl4_tensor_copy_info(destinationTensor, _recording.device, &dstBuf, &dstBase, &dstRank, &dstElemBits, dstShape, &dstLay) ||
        srcRank != dstRank || [dstBuf rdna4HostReadOnly])
        [NSException raise:NSInvalidArgumentException format:@"Invalid Metal 4 copyFromTensor source or destination tensor"];
    if (srcRank && (!sourceOrigin || !sourceDimensions || !destinationOrigin || !destinationDimensions ||
        sourceOrigin.rank != srcRank || sourceDimensions.rank != srcRank ||
        destinationOrigin.rank != srcRank || destinationDimensions.rank != srcRank))
        [NSException raise:NSInvalidArgumentException format:@"Metal 4 copyFromTensor extents rank mismatch"];
    int64_t sOrig[RDNA4_TENSOR_MAX_RANK] = {0}, sExt[RDNA4_TENSOR_MAX_RANK] = {0};
    int64_t dOrig[RDNA4_TENSOR_MAX_RANK] = {0}, dExt[RDNA4_TENSOR_MAX_RANK] = {0};
    for (size_t d = 0; d < srcRank; ++d) {
        sOrig[d] = [sourceOrigin extentAtDimensionIndex:d];
        sExt[d]  = [sourceDimensions extentAtDimensionIndex:d];
        dOrig[d] = [destinationOrigin extentAtDimensionIndex:d];
        dExt[d]  = [destinationDimensions extentAtDimensionIndex:d];
    }
    const uint64_t vkSrcBase = (uint64_t)[srcBuf rdna4VkOffset] + (uint64_t)srcBase;
    const uint64_t vkDstBase = (uint64_t)[dstBuf rdna4VkOffset] + (uint64_t)dstBase;
    const bool sameVk = ([srcBuf vkBuffer] == [dstBuf vkBuffer]);
    if ([srcBuf rdna4ManagedHasDirty]) (void)[_recording rdna4FlushManagedBuffer:srcBuf endPass:nil];
    if ([dstBuf rdna4ManagedHasDirty]) (void)[_recording rdna4FlushManagedBuffer:dstBuf endPass:nil];
    if ([_recording rdna4Error]) return;
    [_recording rdna4FlushPendingBarrierForTransferPreserveNative:YES];
    RDNA4MTL4TensorCopyCtx ctx = { .cmd = [_recording vk], .src = [srcBuf vkBuffer], .dst = [dstBuf vkBuffer] };
    if (!rdna4_tensor_copy_plan_bits(srcRank, srcElemBits, dstElemBits,
                                     srcShape, &srcLay, vkSrcBase, sOrig, sExt,
                                     dstShape, &dstLay, vkDstBase, dOrig, dExt,
                                     sameVk, rdna4_mtl4_tensor_copy_emit, &ctx))
        [NSException raise:NSInvalidArgumentException format:@"Metal 4 copyFromTensor slice out of bounds, mismatched, or overlapping"];
    [_recording rdna4NotePendingBarrier:GARNET_SEG_DIRTY_TRANSFER];
    [_recording rdna4RetainEncoded:srcBuf];
    [_recording rdna4RetainEncoded:dstBuf];
}
- (void)executeCommandsInBuffer:(id<MTLIndirectCommandBuffer>)buffer withRange:(NSRange)range {
    [self rdna4CheckEncoding];
    [self rdna4PrepareComputeQueueForDispatch:YES];
    [self rdna4BindForIcb:YES];
    [(id<MTLComputeCommandEncoder>)_legacy executeCommandsInBuffer:buffer withRange:range];
}
- (void)executeCommandsInBuffer:(id<MTLIndirectCommandBuffer>)buffer indirectBuffer:(MTLGPUAddress)address {
    [self rdna4CheckEncoding];
    [self rdna4PrepareComputeQueueForDispatch:YES];
    [self rdna4BindForIcb:YES];
    VkDeviceSize offset;
    id<MTLBuffer> range = rdna4_mtl4_indirect_buffer(_recording.device, address, sizeof(MTLIndirectCommandBufferExecutionRange), &offset);
    [(id<MTLComputeCommandEncoder>)_legacy executeCommandsInBuffer:buffer indirectBuffer:range indirectBufferOffset:offset];
}
- (void)writeTimestampWithGranularity:(MTL4TimestampGranularity)granularity intoHeap:(id<MTL4CounterHeap>)heap atIndex:(NSUInteger)index {
    [self rdna4CheckEncoding];
    if (granularity != MTL4TimestampGranularityRelaxed && granularity != MTL4TimestampGranularityPrecise)
        [NSException raise:NSInvalidArgumentException format:@"Invalid Metal 4 timestamp granularity"];
    if (!RDNA4R.timestampComputeAndGraphics) [self rdna4SwitchToGfxIfCompute];
    [self.commandBuffer writeTimestampIntoHeap:heap atIndex:index];
}
- (GarnetAccelerationStructureCommandEncoder *)rdna4AccelerationEncoder {
    [self rdna4CheckEncoding];
    if (!RDNA4R.accelStruct)
        [NSException raise:NSInvalidArgumentException format:@"Metal 4 acceleration structures are unavailable"];
    [self rdna4SwitchToGfxIfCompute];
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
static BOOL rdna4_mtl4_compute_is_gfx_blit_sel(SEL selector) {
    return selector != @selector(copyFromBuffer:sourceOffset:toBuffer:destinationOffset:size:) &&
           selector != @selector(fillBuffer:range:value:);
}
- (BOOL)respondsToSelector:(SEL)selector {
    if ([super respondsToSelector:selector]) return YES;
    return rdna4_mtl4_compute_is_blit_sel(selector) && [RDNA4BlitEncoder instancesRespondToSelector:selector];
}
- (id)forwardingTargetForSelector:(SEL)selector {
    [self rdna4CheckEncoding];
    if (rdna4_mtl4_compute_is_blit_sel(selector)) {
        if (rdna4_mtl4_compute_is_gfx_blit_sel(selector)) [self rdna4SwitchToGfxIfCompute];
        if (!_blit) _blit = (id<MTLBlitCommandEncoder>)[[RDNA4BlitEncoder alloc] initWithCommandBuffer:_recording blit:0];
        if ([_blit respondsToSelector:selector]) return _blit;
    }
    return [super forwardingTargetForSelector:selector];
}
- (void)endEncoding {
    [_blit endEncoding];
    [_acceleration endEncoding];
    _blit = nil;
    _acceleration = nil;
    _table = nil;
    _boundTable = nil;
    _pipeline = nil;
    _boundPipeline = nil;
    _boundGeneration = 0;
    _boundDirect = NO;
    _hasBound = NO;
    [super endEncoding];
}
@end

API_AVAILABLE(macos(26.0))
@interface RDNA4MTL4RenderCommandEncoder : RDNA4MTL4Encoder <MTL4RenderCommandEncoder>
@end

@implementation RDNA4MTL4RenderCommandEncoder {
    RDNA4MTL4ArgumentTable *_tables[4];
    RDNA4MTL4ArgumentTable *_boundTables[4];
    uint64_t _boundGeneration[4];
    id<MTLRenderPipelineState> _pipeline;
    id<MTLRenderPipelineState> _boundPipe[4];
    BOOL _hasBound[4];
    BOOL _boundDirect[4];
    RDNA4MTL4BindingCounts _bound[4];
}
- (NSUInteger)tileWidth { return 0; }
- (NSUInteger)tileHeight { return 0; }
- (void)setRenderPipelineState:(id<MTLRenderPipelineState>)pipeline {
    [self rdna4CheckEncoding];
    _pipeline = pipeline;
    [(id<MTLRenderCommandEncoder>)_legacy setRenderPipelineState:pipeline];
}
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
- (BOOL)rdna4TryBindV4DirectStage:(NSUInteger)stage args:(const rdna4mtl4_arguments *)args isIcb:(BOOL)isIcb {
    if (stage > 1u || !_tables[stage] || !args || ![_legacy isKindOfClass:RDNA4RenderEncoder.class]) return NO;
    if (![_pipeline isKindOfClass:RDNA4RenderPipelineState.class]) return NO;
    RDNA4RenderPipelineState *pso = (RDNA4RenderPipelineState *)_pipeline;
    pso = [pso rdna4Real] ?: pso;
    if ([pso rdna4IsRenderFallback] || [pso rdna4IsMeshPipeline] || [pso rdna4IsTessellation] || [pso fetch])
        return NO;
    const rdna4x_v4_bind_plan_t *plan = [pso rdna4IsV4] ? [pso rdna4V4Plan] : NULL;
    const uint32_t v4Stage = (stage == 0u) ? RDNA4X_V4_STAGE_VERTEX : RDNA4X_V4_STAGE_FRAGMENT;
    const rdna4x_v4_stage_plan_t *sp = plan ? rdna4x_v4_find_stage(plan, v4Stage) : NULL;
    const RDNA4ArgumentTables *argTables = [pso argumentTables];
    const garnet_mtl4_v4_fast_gate_t gate = {
        .has_table = 1,
        .is_v4_bindless = (plan && plan->abi_version == RDNA4X_V4_ABI_VERSION) ? 1 : 0,
        .is_noop = 0,
        .is_tensor_matrix = 0,
        .is_mps_wmma = 0,
        .has_arg_tables = (argTables && argTables->active) ? 1 : 0,
        .has_addr_reg = [pso rdna4HasAddressRegistry] ? 1 : 0,
        .has_dirty_managed = rdna4_managed_any_dirty_count() != 0u ? 1 : 0,
        .has_io_touches = [_recording rdna4HasIOTouches] ? 1 : 0,
        .has_ro_bufs = 0,
        .has_icb_or_rt = (rdna4_icb_any_arg_owners() || rdna4_rt_any_arg_owners()) ? 1 : 0,
        .is_icb = isIcb ? 1 : 0,
        .nset0 = plan ? plan->nset0 : 1u,
        .nvtx_bindings = plan ? plan->nvtx_bindings : 1u,
        .private_arena_slot_bytes = plan ? plan->private_arena_slot_bytes : 0u,
    };
    if (!garnet_radv_v021_mtl4_v4_fast_eligible(&gate, sp)) return NO;
    if (!rdna4_mtl4_v4_slots_ok(args, stage == 0u ? 1 : 0)) return NO;
    if (args->textures > 0u) {
        RDNA4Texture * __unsafe_unretained texes[RDNA4MTL4_MAX_TEXTURES];
        uint32_t ntex = 0u;
        for (uint32_t i = 0u; i < args->textures && i < RDNA4MTL4_MAX_TEXTURES; ++i) {
            rdna4mtl4_binding b = {0};
            if (!rdna4mtl4_argument_read(args, RDNA4MTL4_TEXTURE, i, &b) || !b.value) continue;
            RDNA4Texture *t = rdna4_v4_lookup_texture(b.value, _recording.device);
            if (!t || [t rdna4IsIOS] || [t rdna4DispImgOnly] || [t rdna4IsTexel] || [t rdna4BufLinear])
                return NO;
            texes[ntex++] = t;
        }
        RDNA4RenderEncoder *re = (RDNA4RenderEncoder *)_legacy;
        for (uint32_t k = 0u; k < ntex; ++k)
            [re rdna4NeedTex:texes[k] layout:VK_IMAGE_LAYOUT_GENERAL writable:[texes[k] rdna4IsWritableUsage]];
    }
    [(RDNA4RenderEncoder *)_legacy rdna4SetV4DirectArguments:args fragment:(stage == 1u)];
    return YES;
}
- (void)rdna4BindForIcb:(BOOL)isIcb {
    [self rdna4CheckEncoding];
    const SEL buffer[] = {@selector(setVertexBuffer:offset:atIndex:), @selector(setFragmentBuffer:offset:atIndex:),
        @selector(setObjectBuffer:offset:atIndex:), @selector(setMeshBuffer:offset:atIndex:)};
    const SEL texture[] = {@selector(setVertexTexture:atIndex:), @selector(setFragmentTexture:atIndex:),
        @selector(setObjectTexture:atIndex:), @selector(setMeshTexture:atIndex:)};
    const SEL sampler[] = {@selector(setVertexSamplerState:atIndex:), @selector(setFragmentSamplerState:atIndex:),
        @selector(setObjectSamplerState:atIndex:), @selector(setMeshSamplerState:atIndex:)};
    const BOOL dirtyDynamic = (rdna4_managed_any_dirty_count() != 0u || [_recording rdna4HasIOTouches]);
    for (NSUInteger stage = 0; stage < 4; ++stage) {
        RDNA4MTL4ArgumentTable *tbl = _tables[stage];
        const uint64_t gen = tbl ? [tbl rdna4Generation] : 0;
        const BOOL canReuse = _hasBound[stage] && tbl == _boundTables[stage] && gen == _boundGeneration[stage] &&
            _pipeline == _boundPipe[stage] && !isIcb && (!_boundDirect[stage] || !dirtyDynamic);
        if (canReuse) continue;
        _hasBound[stage] = NO;
        if (stage <= 1u && tbl) {
            const rdna4mtl4_arguments snapshot = [tbl rdna4Snapshot];
            if ([self rdna4TryBindV4DirectStage:stage args:&snapshot isIcb:isIcb]) {
                _boundTables[stage] = tbl;
                _boundGeneration[stage] = snapshot.generation;
                _boundPipe[stage] = _pipeline;
                _boundDirect[stage] = YES;
                _hasBound[stage] = YES;
                continue;
            }
        }
        if (stage <= 1u && _boundDirect[stage] && [_legacy isKindOfClass:RDNA4RenderEncoder.class]) {
            [(RDNA4RenderEncoder *)_legacy rdna4SetV4DirectArguments:NULL fragment:(stage == 1u)];
            _boundDirect[stage] = NO;
        }
        const SEL stride = stage == 0 ? @selector(setVertexBuffer:offset:attributeStride:atIndex:) : NULL;
        const uint64_t applied = rdna4_mtl4_bind(_legacy, _recording.device, tbl, &_bound[stage],
            buffer[stage], stride, texture[stage], sampler[stage]);
        _boundTables[stage] = tbl;
        _boundGeneration[stage] = applied;
        _boundPipe[stage] = _pipeline;
        _hasBound[stage] = YES;
    }
}
- (void)rdna4Bind { [self rdna4BindForIcb:NO]; }
- (void)endEncoding {
    _pipeline = nil;
    for (NSUInteger stage = 0; stage < 4; ++stage) {
        _tables[stage] = nil;
        _boundTables[stage] = nil;
        _boundPipe[stage] = nil;
        _boundGeneration[stage] = 0;
        _boundDirect[stage] = NO;
        _hasBound[stage] = NO;
    }
    [super endEncoding];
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
    if (!strncmp(name, "executeCommands", 15)) [self rdna4BindForIcb:YES];
    else if (!strncmp(name, "draw", 4)) [self rdna4Bind];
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
    [self rdna4BindForIcb:YES];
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
    RDNA4CommandBuffer *recording, MTL4RenderPassDescriptor *descriptor, MTL4RenderEncoderOptions options) {
    if (!rdna4mtl4_render_options_valid((uint64_t)options) ||
        descriptor.supportColorAttachmentMapping || descriptor.imageblockSampleLength || descriptor.threadgroupMemoryLength ||
        descriptor.tileWidth || descriptor.tileHeight || descriptor.rasterizationRateMap) return nil;
    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
    for (NSUInteger index = 0; index < 8; ++index) {
        MTLRenderPassColorAttachmentDescriptor *srcAtt = descriptor.colorAttachments[index];
        MTLRenderPassColorAttachmentDescriptor *dstAtt = [srcAtt copy];
        if (options && dstAtt.texture) {
            dstAtt.loadAction = (MTLLoadAction)rdna4mtl4_render_load_action_adjust((uint64_t)dstAtt.loadAction, (uint64_t)options);
            dstAtt.storeAction = (MTLStoreAction)rdna4mtl4_render_store_action_adjust((uint64_t)dstAtt.storeAction, (uint64_t)options);
            if (options & RDNA4MTL4_RENDER_OPT_SUSPENDING) dstAtt.resolveTexture = nil;
        }
        pass.colorAttachments[index] = dstAtt;
    }
    MTLRenderPassDepthAttachmentDescriptor *depthAtt = [descriptor.depthAttachment copy];
    if (options && depthAtt.texture) {
        depthAtt.loadAction = (MTLLoadAction)rdna4mtl4_render_load_action_adjust((uint64_t)depthAtt.loadAction, (uint64_t)options);
        depthAtt.storeAction = (MTLStoreAction)rdna4mtl4_render_store_action_adjust((uint64_t)depthAtt.storeAction, (uint64_t)options);
        if (options & RDNA4MTL4_RENDER_OPT_SUSPENDING) depthAtt.resolveTexture = nil;
    }
    pass.depthAttachment = depthAtt;
    MTLRenderPassStencilAttachmentDescriptor *stencilAtt = [descriptor.stencilAttachment copy];
    if (options && stencilAtt.texture) {
        stencilAtt.loadAction = (MTLLoadAction)rdna4mtl4_render_load_action_adjust((uint64_t)stencilAtt.loadAction, (uint64_t)options);
        stencilAtt.storeAction = (MTLStoreAction)rdna4mtl4_render_store_action_adjust((uint64_t)stencilAtt.storeAction, (uint64_t)options);
        if (options & RDNA4MTL4_RENDER_OPT_SUSPENDING) stencilAtt.resolveTexture = nil;
    }
    pass.stencilAttachment = stencilAtt;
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
