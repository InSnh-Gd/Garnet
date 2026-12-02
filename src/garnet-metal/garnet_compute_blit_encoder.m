// garnet_compute_blit_encoder.m - GarnetMetal modular compilation unit.
#if !defined(GARNET_INTERNAL) && !defined(GARNET_METAL_MODULAR_BUILD)
#define GARNET_INTERNAL static
#endif
#ifdef GARNET_METAL_MODULAR_BUILD
#include "garnet_metal_internal.h"
#endif
#include "garnet_arguments_internal.h"
#include "garnet_rt_internal.h"
#include "garnet_texture_transfer.h"
#include "garnet_commands_internal.h"
#include "garnet_luma_workgroup.h"
#include "garnet_mps_wmma_vk.h"
#include "garnet_vram_surf.h"

// ---------------------------------------------------------------------------------------------------------------
// RDNA4ComputeEncoder (11e R2)
// ---------------------------------------------------------------------------------------------------------------

static _Atomic(void *) rdna4_comp_v4in_cache;

static inline rdna4x_v4_stage_inputs_t *rdna4_comp_v4in_take(void) {
    rdna4x_v4_stage_inputs_t *p = (rdna4x_v4_stage_inputs_t *)atomic_exchange_explicit(
        &rdna4_comp_v4in_cache, NULL, memory_order_acquire);
    return p ? p : (rdna4x_v4_stage_inputs_t *)malloc(sizeof *p);
}

static inline void rdna4_comp_v4in_give(rdna4x_v4_stage_inputs_t *p) {
    if (!p) return;
    void *expected = NULL;
    if (!atomic_compare_exchange_strong_explicit(
            &rdna4_comp_v4in_cache, &expected, p, memory_order_release, memory_order_relaxed))
        free(p);
}

static inline BOOL rdna4_comp_tex_async_ok(RDNA4Texture *t) {
    if (!t) return YES;
    const int inAtt = garnet_radv_v021_tex_has_gfx_attachment_hazard(
        RDNA4R.unifiedLayouts ? 1 : 0,
        [t layout],
        [t rdna4LastWriterWasGfxAttachment] ? 1 : 0);
    return garnet_async_compute_texture_ok([t rdna4IsIOS] ? 1 : 0, [t rdna4IsDS] ? 1 : 0, inAtt) != 0;
}

static inline void rdna4_comp_transition_tex(RDNA4CommandBuffer *cb, VkCommandBuffer cmd,
                                             BOOL compSeg, RDNA4Texture *t, BOOL writable) {
    if (!t) return;
    rdna4_ios_usek(cb, t, YES, writable, RDNA4DF_W_COMPUTE);
    if (compSeg) rdna4_tex_to_compute(cmd, t, VK_IMAGE_LAYOUT_GENERAL);
    else {
        rdna4_tex_to(cmd, t, VK_IMAGE_LAYOUT_GENERAL);
        // GFX-queue sync orders after any prior render-pass attachment write.
        [t rdna4SetLastWriterWasGfxAttachment:NO];
    }
}

@implementation RDNA4ComputeEncoder
- (instancetype)initWithCommandBuffer:(id)cb dispatchType:(NSUInteger)dispatchType {
    self = [super initWithCommandBuffer:cb]; if (!self) return nil;
    _cb = cb;
    _dispatchType = garnet_comp_norm_dispatch_type(dispatchType);
    _pendingSerialBarrier = NO;
    _hasDispatched = NO;
    _resSnapDirty = NO;
    _texSyncedLo = 0ull;
    _texSyncedHi = 0ull;
    _resourceBindings = [_cb rdna4AcquireResourceBindings:&_rbBorrowed];
    _compSegSerial = [_cb rdna4SegmentSerial];
    _compStateDirty = YES;
    RDNA4LOGR("RDNA4ComputeEncoder %p (dispatchType %lu)", (__bridge void *)self, (unsigned long)_dispatchType);
    return self;
}
- (void)rdna4SetV4DirectArguments:(const rdna4mtl4_arguments *)args {
    if (args) {
        _v4DirectArgs = *args;
        _v4DirectArgsActive = YES;
    } else {
        _v4DirectArgsActive = NO;
    }
    _compStateDirty = YES;
}
- (void)rdna4ReleaseComputeScratch {
    if (_v4In) {
        rdna4_comp_v4in_give(_v4In);
        _v4In = NULL;
    }
    if (_resourceBindings) {
        if (_rbBorrowed && _cb && [_cb respondsToSelector:@selector(rdna4ReleaseResourceBindings:borrowed:)])
            [_cb rdna4ReleaseResourceBindings:_resourceBindings borrowed:YES];
        else
            [_resourceBindings clear];
        _resourceBindings = nil;
        _rbBorrowed = NO;
    }
}
- (void)dealloc {
    [self rdna4ReleaseComputeScratch];
}
- (instancetype)initWithCommandBuffer:(id)cb compute:(int)dummy {
    (void)dummy;
    return [self initWithCommandBuffer:cb dispatchType:GARNET_COMP_DISPATCH_SERIAL];
}
- (instancetype)initWithCommandBuffer:(id)cb descriptor:(MTLComputePassDescriptor *)d {
    const NSUInteger dt = (d && [d respondsToSelector:@selector(dispatchType)])
        ? d.dispatchType : GARNET_COMP_DISPATCH_SERIAL;
    self = [self initWithCommandBuffer:cb dispatchType:dt];
    if (!self || !d) return self;
    if ([d respondsToSelector:@selector(sampleBufferAttachments)]) {
        MTLComputePassSampleBufferAttachmentDescriptorArray *sbas = d.sampleBufferAttachments;
        for (NSUInteger k = 0; sbas && k < RDNA4CNT_MAX_PASS_ATTACHMENTS; k++) {
            MTLComputePassSampleBufferAttachmentDescriptor *att = sbas[k];
            if (!att || !att.sampleBuffer) continue;
            NSString *cwhy = nil;
            id<RDNA4CounterSampleBufferInternal> csb = rdna4_counter_buffer_check(att.sampleBuffer, [_cb device], 0, NO, &cwhy);
            if (!csb || !rdna4_counter_pass_index_valid(csb, att.startOfEncoderSampleIndex) ||
                !rdna4_counter_pass_index_valid(csb, att.endOfEncoderSampleIndex)) {
                RDNA4LOG_WARN("compute pass: sampleBufferAttachments[%lu] invalid (%s); refused",
                              (unsigned long)k, cwhy ? cwhy.UTF8String : "sample index out of range");
                _ended = YES;
                [self rdna4ReleaseComputeScratch];
                [super endEncoding];
                return nil;
            }
        }
        for (NSUInteger k = 0; sbas && k < RDNA4CNT_MAX_PASS_ATTACHMENTS; k++) {
            MTLComputePassSampleBufferAttachmentDescriptor *att = sbas[k];
            if (!att || !att.sampleBuffer) continue;
            [_cb rdna4EnsureGfxSegment];
            id<RDNA4CounterSampleBufferInternal> csb = (id<RDNA4CounterSampleBufferInternal>)att.sampleBuffer;
            if (att.startOfEncoderSampleIndex != MTLCounterDontSample)
                [csb rdna4SampleOnCommandBuffer:_cb vkCommandBuffer:[_cb vk]
                                    sampleIndex:att.startOfEncoderSampleIndex barrier:NO
                                     stageFlags:VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT who:"compute-pass-start"];
            if (att.endOfEncoderSampleIndex != MTLCounterDontSample && _nCsbEnd < RDNA4CNT_MAX_PASS_ATTACHMENTS) {
                _csbEnd[_nCsbEnd] = csb;
                _csbEndIdx[_nCsbEnd] = att.endOfEncoderSampleIndex;
                _nCsbEnd++;
            }
        }
    }
    return self;
}
RDNA4_DNR(RDNA4ComputeEncoder)
- (void)rdna4OwnResource:(id)object kind:(uint32_t)kind
                fragment:(BOOL)fragment index:(NSUInteger)index {
    [_resourceBindings setObject:object
                             key:rdna4_resource_slot_key(kind, fragment, index)];
    _resSnapDirty = YES;
}
- (void)rdna4SnapshotResources {
    if (!_resSnapDirty) return;
    [_resourceBindings snapshotToCommandBuffer:_cb];
    _resSnapDirty = NO;
}
- (NSString *)label { return _lbl; }
- (void)setLabel:(NSString *)l { _lbl = [l copy]; }
- (NSUInteger)getType { return 2; }
- (NSUInteger)dispatchType { return _dispatchType; }
- (void)rdna4ResetComputeCache {
    _compStateDirty = YES;
    _boundPipe = VK_NULL_HANDLE;
    _boundLayout = VK_NULL_HANDLE;
    _boundSet = VK_NULL_HANDLE;
    _v4CompBindlessLayout = VK_NULL_HANDLE;
    _v4CompSet0Layout = VK_NULL_HANDLE;
    _boundMultiRegion = NO;
    _boundTgCount = 0;
    _boundSparseLo = 0ull;
    _boundSparseHi = 0ull;
    _boundPushValid = NO;
    _boundPushLayout = VK_NULL_HANDLE;
    _boundPushStageMask = 0;
    _boundPushOff = 0u;
    _boundPushSize = 0u;
    _boundPCValid = NO;
}
- (void)setComputePipelineState:(id)p {
    if (p && p == _pso) return;
    if (![p isKindOfClass:[RDNA4ComputePipelineState class]]) { [_cb rdna4Fail:@"setComputePipelineState: not an RDNA4ComputePipelineState"]; return; }
    _pso = p; _roReflection = [_pso reflection];
    _st.scanPlan = [_pso scanPlan];
    _st.rtAsRefl = [_pso rdna4RtAsRefl];
    [self rdna4ResetComputeCache];
    [self rdna4OwnResource:p kind:RDNA4_RESOURCE_PIPELINE
                  fragment:NO index:0];
}
- (void)setBuffer:(id)b offset:(NSUInteger)o atIndex:(NSUInteger)i {
    if (i >= 31) { [_cb rdna4Fail:@"compute setBuffer: bad index or class"]; return; }
    if (_st.buf[i].b == b && _st.buf[i].off == o && _st.buf[i].attrStride == 0u &&
        _st.rt.as[i] == nil && _st.rt.ift[i] == nil && !(_st.asMask & (1u << i)))
        return;
    if (b && ![b isKindOfClass:[RDNA4Buffer class]]) { [_cb rdna4Fail:@"compute setBuffer: bad index or class"]; return; }
    rdna4_stage_set_buf(&_st, i, b, o);
    _st.rt.as[i] = nil;
    _st.rt.ift[i] = nil;
    _st.rt.iftMask &= ~(1u << i);
    _st.asMask &= ~(1u << i);
    _compStateDirty = YES;
    [self rdna4OwnResource:nil kind:RDNA4_RESOURCE_ACCEL fragment:NO index:i];
    [self rdna4OwnResource:b kind:RDNA4_RESOURCE_BUFFER fragment:NO index:i];
}
- (void)setBuffer:(id)b offset:(NSUInteger)o attributeStride:(NSUInteger)stride atIndex:(NSUInteger)i {
    [self setBuffer:b offset:o atIndex:i];
    if (i < 31) _st.buf[i].attrStride = (stride == NSUIntegerMax) ? 0u : (uint32_t)MIN(stride, (NSUInteger)UINT32_MAX);
}
- (void)setBufferOffset:(NSUInteger)o atIndex:(NSUInteger)i {
    if (i < 31 && _st.buf[i].off != o) { _st.buf[i].off = o; _compStateDirty = YES; }
}
- (void)setBufferOffset:(NSUInteger)o attributeStride:(NSUInteger)stride atIndex:(NSUInteger)i {
    if (i < 31) {
        _st.buf[i].off = o;
        _st.buf[i].attrStride = (stride == NSUIntegerMax) ? 0u : (uint32_t)MIN(stride, (NSUInteger)UINT32_MAX);
        _compStateDirty = YES;
    }
}
- (void)setBuffers:(const id __unsafe_unretained *)b offsets:(const NSUInteger *)o withRange:(NSRange)r { for (NSUInteger k = 0; k < r.length; k++) [self setBuffer:b[k] offset:o[k] atIndex:r.location + k]; }
- (void)setBuffers:(const id __unsafe_unretained *)b offsets:(const NSUInteger *)o attributeStrides:(const NSUInteger *)strides withRange:(NSRange)r {
    for (NSUInteger k = 0; k < r.length; k++)
        [self setBuffer:b[k] offset:o[k] attributeStride:(strides ? strides[k] : NSUIntegerMax) atIndex:r.location + k];
}
- (void)setBytes:(const void *)p length:(NSUInteger)n atIndex:(NSUInteger)i {
    if (i >= 31 || !p) { [_cb rdna4Fail:@"compute setBytes: bad index/bytes"]; return; }
    RDNA4Buffer *b = nil; NSUInteger off = 0;
    if ([_cb rdna4Bytes:p length:n buffer:&b offset:&off]) [self setBuffer:b offset:off atIndex:i];
}
- (void)setBytes:(const void *)p length:(NSUInteger)n attributeStride:(NSUInteger)stride atIndex:(NSUInteger)i {
    if (i >= 31 || !p) { [_cb rdna4Fail:@"compute setBytes: bad index/bytes"]; return; }
    RDNA4Buffer *b = nil; NSUInteger off = 0;
    if ([_cb rdna4Bytes:p length:n buffer:&b offset:&off]) [self setBuffer:b offset:off attributeStride:stride atIndex:i];
}
- (void)setVisibleFunctionTable:(id<MTLVisibleFunctionTable>)t atBufferIndex:(NSUInteger)i {
    if ([_cb rdna4Error]) return;
    if (i >= 31) { [_cb rdna4Fail:@"compute setVisibleFunctionTable: buffer index >= 31"]; return; }
    if (!t) { [self setBuffer:nil offset:0 atIndex:i]; return; }
    if (![t isKindOfClass:[RDNA4VisibleFunctionTable class]] || [t device] != [_cb device]) {
        [_cb rdna4Fail:@"compute setVisibleFunctionTable: not an RDNA4VisibleFunctionTable for this device"];
        return;
    }
    RDNA4VisibleFunctionTable *vft = (RDNA4VisibleFunctionTable *)t;
    [vft rdna4RetainIntoCommandBuffer:_cb];
    [self setBuffer:[vft rdna4BackingBuffer] offset:0 atIndex:i];
}
- (void)setVisibleFunctionTables:(const id<MTLVisibleFunctionTable> __unsafe_unretained *)t withBufferRange:(NSRange)r {
    if (r.length == 0) return;
    if (!t || r.location > 31 || r.length > 31 - r.location) {
        [_cb rdna4Fail:@"compute setVisibleFunctionTables: invalid range or NULL array"];
        return;
    }
    for (NSUInteger k = 0; k < r.length; k++) [self setVisibleFunctionTable:t[k] atBufferIndex:r.location + k];
}
- (void)setAccelerationStructure:(id<MTLAccelerationStructure>)accel atBufferIndex:(NSUInteger)i {
    if ([_cb rdna4Error]) return;
    if (!rdna4_rt_encoder_bind_accel(_cb, [_cb device], "compute", &_st.rt, accel, i)) return;
    if (i < RDNA4RTR_MAX_BUFFER_SLOTS) {
        if (accel) _st.asMask |= (1u << i);
        else _st.asMask &= ~(1u << i);
    }
    rdna4_stage_set_buf(&_st, i, nil, 0);
    _compStateDirty = YES;
    [self rdna4OwnResource:nil kind:RDNA4_RESOURCE_BUFFER fragment:NO index:i];
    [self rdna4OwnResource:accel kind:RDNA4_RESOURCE_ACCEL fragment:NO index:i];
}
- (void)setIntersectionFunctionTable:(id<MTLIntersectionFunctionTable>)t atBufferIndex:(NSUInteger)i {
    if ([_cb rdna4Error]) return;
    RDNA4Buffer *backing = nil;
    if (!rdna4_rt_encoder_bind_ift(_cb, [_cb device], "compute", &_st.rt, t, i, &backing)) return;
    [self setBuffer:backing offset:0 atIndex:i];
    if (i < RDNA4RTR_MAX_BUFFER_SLOTS) {
        _st.rt.ift[i] = t;
        if (t) _st.rt.iftMask |= (1u << i);
        else _st.rt.iftMask &= ~(1u << i);
    }
}
- (void)setIntersectionFunctionTables:(const id<MTLIntersectionFunctionTable> __unsafe_unretained *)t withBufferRange:(NSRange)r {
    if ([_cb rdna4Error]) return;
    (void)rdna4_rt_encoder_bind_ifts(_cb, [_cb device], "compute", &_st.rt, t, r,
                                     ^(RDNA4Buffer *buf, NSUInteger idx) {
                                         [self setBuffer:buf offset:0 atIndex:idx];
                                         id tbl = t[idx - r.location];
                                         if (idx < RDNA4RTR_MAX_BUFFER_SLOTS) {
                                             self->_st.rt.ift[idx] = tbl;
                                             if (tbl) self->_st.rt.iftMask |= (1u << idx);
                                             else self->_st.rt.iftMask &= ~(1u << idx);
                                         }
                                     });
}
- (void)setTexture:(id)t atIndex:(NSUInteger)i {
    if (i >= 128) { [_cb rdna4Fail:@"compute setTexture: bad index or class"]; return; }
    if (_st.tex[i] == t) return;
    if (t && ![t isKindOfClass:[RDNA4Texture class]]) { [_cb rdna4Fail:@"compute setTexture: bad index or class"]; return; }
    rdna4_stage_set_tex(&_st, i, t);
    if (i < 64u) _texSyncedLo &= ~(1ull << i);
    else _texSyncedHi &= ~(1ull << (i - 64u));
    _compStateDirty = YES;
    [self rdna4OwnResource:t kind:RDNA4_RESOURCE_TEXTURE fragment:NO index:i];
}
- (void)setTextures:(const id __unsafe_unretained *)t withRange:(NSRange)r { for (NSUInteger k = 0; k < r.length; k++) [self setTexture:t[k] atIndex:r.location + k]; }
- (void)setSamplerState:(id)s lodMinClamp:(float)a lodMaxClamp:(float)b
                 override:(BOOL)override atIndex:(NSUInteger)i {
    if ([_cb rdna4Error]) return;
    if (i >= 16 || (s && ![s isKindOfClass:[RDNA4SamplerState class]])) { [_cb rdna4Fail:@"compute setSamplerState: bad index or class"]; return; }
    RDNA4SamplerBinding *binding = nil;
    if (s) {
        NSError *error = nil;
        RDNA4SamplerState *sampler = (RDNA4SamplerState *)s;
        binding = override
            ? [sampler rdna4BindingWithLODMinClamp:a lodMaxClamp:b error:&error]
            : [sampler rdna4Binding:&error];
        if (!binding) {
            [_cb rdna4Fail:error.localizedDescription ?: @"compute sampler binding unavailable"];
            return;
        }
        [_cb rdna4RetainArgument:binding];
        if ([_cb rdna4Error]) return;
    }
    RDNA4SamplerBinding *old = _st.smp[i];
    rdna4_stage_set_smp(&_st, i, binding);
    if (old != binding) _compStateDirty = YES;
    if (binding) {
        if (!_samplerBindings) _samplerBindings = [NSMutableSet set];
        [_samplerBindings addObject:binding];
    }
    if (old && old != binding) {
        BOOL used = NO;
        for (NSUInteger k = 0; k < 16 && !used; ++k) used = _st.smp[k] == old;
        if (!used) [_samplerBindings removeObject:old];
    }
}
- (void)setSamplerState:(id)s atIndex:(NSUInteger)i {
    [self setSamplerState:s lodMinClamp:0 lodMaxClamp:0 override:NO atIndex:i];
}
- (void)setSamplerState:(id)s lodMinClamp:(float)a lodMaxClamp:(float)b atIndex:(NSUInteger)i { [self setSamplerState:s lodMinClamp:a lodMaxClamp:b override:YES atIndex:i]; }
- (void)setSamplerStates:(const id __unsafe_unretained *)s withRange:(NSRange)r { for (NSUInteger k = 0; k < r.length; k++) [self setSamplerState:s[k] atIndex:r.location + k]; }
- (void)setSamplerStates:(const id __unsafe_unretained *)s
             lodMinClamps:(const float *)lo
             lodMaxClamps:(const float *)hi
                withRange:(NSRange)r {
    if (r.length && (!s || !lo || !hi)) {
        [_cb rdna4Fail:@"compute setSamplerStates:lodMinClamps:lodMaxClamps: nil array"];
        return;
    }
    for (NSUInteger k = 0; k < r.length; k++)
        [self setSamplerState:s[k] lodMinClamp:lo[k] lodMaxClamp:hi[k]
            override:YES atIndex:r.location + k];
}
- (void)setThreadgroupMemoryLength:(NSUInteger)length atIndex:(NSUInteger)index {
    if (index >= RDNA4_ICB_MAX_TG_MEM_INDICES) {
        RDNA4LOG("compute setThreadgroupMemoryLength at index %lu exceeds limit %u", (unsigned long)index, RDNA4_ICB_MAX_TG_MEM_INDICES);
        return;
    }
    if (_tgMemLengths[index] == length) return;
    _tgMemLengths[index] = length;
    _tgLens32[index] = length > UINT32_MAX ? UINT32_MAX : (uint32_t)length;
    if (index == 0) _threadgroupBytes = length;
}
- (void)setStageInRegion:(MTLRegion)region {
    _stageInRegion = region;
    _hasStageInRegion = YES;
}
- (void)rdna4ICBComputeBarrier {
    VkCommandBuffer cmd = [_cb rdna4TrackedVK];
    if (!cmd) return;
    if ([_cb rdna4HasPendingBarrierForCompute]) {
        [_cb rdna4FlushPendingBarrierForCompute:cmd forceCompute:YES];
    } else {
        VkMemoryBarrier mb = {
            .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
            .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT,
            .dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_UNIFORM_READ_BIT,
        };
        vkCmdPipelineBarrier(cmd,
                             VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                             VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                             0, 1, &mb, 0, NULL, 0, NULL);
    }
    _pendingSerialBarrier = NO;
}
- (void)memoryBarrierWithScope:(NSUInteger)s {
    if (garnet_comp_scope_needs_full_barrier((uint64_t)s)) {
        rdna4_full_barrier([_cb vk]);
        [_cb rdna4NoteFullBarrier];
        _pendingSerialBarrier = NO;
    } else {
        [self rdna4ICBComputeBarrier];
    }
}
- (void)memoryBarrierWithResources:(const id __unsafe_unretained *)r count:(NSUInteger)n {
    (void)r; (void)n;
    [self rdna4ICBComputeBarrier];
}
- (void)updateFence:(id)f {
    if (_ended) { [_cb rdna4Fail:@"compute updateFence after endEncoding"]; return; }
    if ([_cb rdna4Error]) return;
    [_cb rdna4UpdateFence:f];
    _pendingSerialBarrier = NO;
}
- (void)waitForFence:(id)f {
    if (_ended) { [_cb rdna4Fail:@"compute waitForFence after endEncoding"]; return; }
    if ([_cb rdna4Error]) return;
    [_cb rdna4WaitForFence:f];
    _pendingSerialBarrier = NO;
}
- (void)sampleCountersInBuffer:(id<MTLCounterSampleBuffer>)sampleBuffer
                 atSampleIndex:(NSUInteger)sampleIndex
                   withBarrier:(BOOL)barrier {
    if (_ended) { [_cb rdna4Fail:@"compute sampleCountersInBuffer after endEncoding"]; return; }
    if ([_cb rdna4Error]) return;
    NSString *why = nil;
    id<RDNA4CounterSampleBufferInternal> csb = rdna4_counter_buffer_check(sampleBuffer, [_cb device], sampleIndex, YES, &why);
    if (!csb) {
        [_cb rdna4Fail:[NSString stringWithFormat:@"compute sampleCountersInBuffer: %@", why ?: @"invalid"]];
        return;
    }
    [_cb rdna4EnsureGfxSegment];
    if ([_cb rdna4Error]) return;
    [csb rdna4SampleOnCommandBuffer:_cb vkCommandBuffer:[_cb vk] sampleIndex:sampleIndex barrier:barrier
                         stageFlags:(barrier ? VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT : VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT)
                                who:"compute"];
}
- (void)enableNullBufferBinds:(BOOL)enable { (void)enable; }
RDNA4_ENCODER_SHARED
- (void)pushDebugGroup:(NSString *)s { (void)s; }
- (void)popDebugGroup {}
- (void)insertDebugSignpost:(NSString *)s { (void)s; }

- (VkPipeline)rdna4ResolveAndBindPipe:(VkCommandBuffer)cmd layout:(VkPipelineLayout)layout
                                local:(const uint32_t *)loc multiRegion:(BOOL)multiReg
                             sparseLo:(uint64_t)sparseLo sparseHi:(uint64_t)sparseHi {
    const size_t tgLensBytes = sizeof _tgLens32;
    if (_boundPipe != VK_NULL_HANDLE && _boundLayout == layout &&
        _boundMultiRegion == multiReg &&
        _boundLocal[0] == loc[0] && _boundLocal[1] == loc[1] && _boundLocal[2] == loc[2] &&
        _boundTgCount == RDNA4_ICB_MAX_TG_MEM_INDICES &&
        _boundSparseLo == sparseLo && _boundSparseHi == sparseHi &&
        memcmp(_boundTgElems, _tgLens32, tgLensBytes) == 0) {
        return _boundPipe;
    }
    VkPipeline pipe = [_pso rdna4V4PipelineForLocal:loc multiRegion:multiReg
                                          tgLengths:_tgLens32 tgCount:RDNA4_ICB_MAX_TG_MEM_INDICES
                                           sparseLo:sparseLo sparseHi:sparseHi];
    if (!pipe) return VK_NULL_HANDLE;
    if (pipe != _boundPipe) vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipe);
    _boundPipe = pipe;
    _boundLayout = layout;
    _boundMultiRegion = multiReg;
    _boundLocal[0] = loc[0]; _boundLocal[1] = loc[1]; _boundLocal[2] = loc[2];
    memcpy(_boundTgElems, _tgLens32, tgLensBytes);
    _boundTgCount = RDNA4_ICB_MAX_TG_MEM_INDICES;
    _boundSparseLo = sparseLo;
    _boundSparseHi = sparseHi;
    return pipe;
}
- (void)rdna4PushConstants:(VkCommandBuffer)cmd layout:(VkPipelineLayout)layout
                    stages:(VkShaderStageFlags)stages offset:(uint32_t)off
                      size:(uint32_t)size data:(const uint8_t *)data {
    if (!size) return;
    if (_boundPushValid && _boundPushLayout == layout && _boundPushStageMask == stages &&
        _boundPushOff == off && _boundPushSize == size &&
        memcmp(_boundPush + off, data, size) == 0)
        return;
    vkCmdPushConstants(cmd, layout, stages, off, size, data);
    memcpy(_boundPush + off, data, size);
    _boundPushLayout = layout;
    _boundPushStageMask = stages;
    _boundPushOff = off;
    _boundPushSize = size;
    _boundPushValid = YES;
}

- (void)rdna4Dispatch:(MTLSize)grid tpt:(MTLSize)tpt exactThreads:(BOOL)exact indirect:(RDNA4Buffer *)indirect offset:(NSUInteger)offset {
    if (_ended) { [_cb rdna4Fail:@"dispatch after endEncoding"]; return; }
    if ([_cb rdna4Error]) return;
    if (!_pso) { [_cb rdna4Fail:@"dispatch without a compute pipeline state"]; return; }
    { RDNA4ComputePipelineState *r = [_pso rdna4Real];
      if (r) {
          _pso = r;
          _st.scanPlan = [_pso scanPlan];
          _st.rtAsRefl = [_pso rdna4RtAsRefl];
          [self rdna4ResetComputeCache];
          [self rdna4OwnResource:r kind:RDNA4_RESOURCE_PIPELINE
                        fragment:NO index:0];
          RDNA4LOGR("HOT-SWAP: compute encoder now uses the real pipeline %p", (__bridge void *)r);
      } }
    { const uint64_t segSer = [_cb rdna4SegmentSerial];
      if (segSer != _compSegSerial) {
          _compSegSerial = segSer;
          _pendingSerialBarrier = NO;
          _texSyncedLo = 0ull;
          _texSyncedHi = 0ull;
          _resSnapDirty = YES;
          [self rdna4ResetComputeCache];
      } }
    [self rdna4SnapshotResources];
    if (_st.roBufMask && rdna4nc_any_readonly_buffer()) {
        MTLComputePipelineReflection *reflection = [_pso reflection] ?: _roReflection;
        if (rdna4nc_stage_writes(&_st, rdna4nc_stage_arguments(reflection, RDNA4NC_COMPUTE), RDNA4NC_COMPUTE, "compute dispatch", &_roWarn)) {
            [_cb rdna4Fail:@"compute dispatch writes a read-only no-copy buffer"];
            return;
        }
    }
    if ([_pso noop]) {
        RDNA4LOGR("COMPUTE FALLBACK: dispatch %lux%lux%lu (tpt %lux%lux%lu) skipped, placeholder pipeline encodes nothing",
                  (unsigned long)grid.width, (unsigned long)grid.height, (unsigned long)grid.depth,
                  (unsigned long)tpt.width, (unsigned long)tpt.height, (unsigned long)tpt.depth);
        return;
    }
    const rdna4x_v4_bind_plan_t *plan = [_pso rdna4V4Plan];
    const rdna4x_v4_stage_plan_t *sp = plan ? rdna4x_v4_find_stage(plan, RDNA4X_V4_STAGE_KERNEL) : NULL;
    if (!plan || !sp) { [_cb rdna4Fail:@"v4 compute dispatch: missing bind_plan"]; return; }
    rdna4dc_caps caps = rdna4_device_caps();
    if (!rdna4dc_workgroup_ok(&caps, tpt.width, tpt.height, tpt.depth)) {
        [_cb rdna4Fail:[NSString stringWithFormat:@"v4 threadsPerThreadgroup %lux%lux%lu exceeds RADV limits",
                        (unsigned long)tpt.width, (unsigned long)tpt.height, (unsigned long)tpt.depth]];
        return;
    }
    if (!indirect && (grid.width > UINT32_MAX || grid.height > UINT32_MAX || grid.depth > UINT32_MAX)) {
        [_cb rdna4Fail:@"v4 compute dispatch grid exceeds 32-bit limits"];
        return;
    }
    const uint32_t nom[3] = { (uint32_t)tpt.width, (uint32_t)tpt.height, (uint32_t)tpt.depth };
    const uint32_t g[3] = { (uint32_t)grid.width, (uint32_t)grid.height, (uint32_t)grid.depth };
    if ([_pso mode] == 0) {
        const uint32_t *fl = [_pso nominalLocal];
        if (nom[0] != fl[0] || nom[1] != fl[1] || nom[2] != fl[2]) {
            [_cb rdna4Fail:[NSString stringWithFormat:@"threadsPerThreadgroup %ux%ux%u != fixed SPIR-V local size %ux%ux%u",
                            nom[0], nom[1], nom[2], fl[0], fl[1], fl[2]]];
            return;
        }
        if (!indirect && exact && (g[0] % nom[0] || g[1] % nom[1] || g[2] % nom[2])) {
            [_cb rdna4Fail:@"dispatchThreads with a partial boundary threadgroup is unsupported on fixed-workgroup kernels"];
            return;
        }
    }
    if (!indirect && (!g[0] || !g[1] || !g[2])) return;
    id dev = [_cb device];
    const BOOL hasIcbOrRt = (rdna4_icb_any_arg_owners() || rdna4_rt_any_arg_owners()) ? YES : NO;
    NSSet *residency = [_cb rdna4HasResidency] ? [_cb rdna4ResidencyDeclaredResources] : nil;
    if ([_cb rdna4CurrentSegmentIsCompute]) {
        BOOL needGfx = hasIcbOrRt;
        if (!needGfx && (_st.texMaskLo || _st.texMaskHi || _argumentResources.count || residency.count)) {
            for (uint64_t m = _st.texMaskLo; m && !needGfx; ) {
                unsigned i = (unsigned)__builtin_ctzll(m); m &= m - 1ull;
                if (!rdna4_comp_tex_async_ok(_st.tex[i])) needGfx = YES;
            }
            for (uint64_t m = _st.texMaskHi; m && !needGfx; ) {
                unsigned i = (unsigned)__builtin_ctzll(m) + 64u; m &= m - 1ull;
                if (!rdna4_comp_tex_async_ok(_st.tex[i])) needGfx = YES;
            }
            for (id res in _argumentResources) {
                if (needGfx) break;
                if ([res isKindOfClass:[RDNA4Texture class]]) {
                    if (!rdna4_comp_tex_async_ok((RDNA4Texture *)res)) needGfx = YES;
                } else if ([res isKindOfClass:[RDNA4Heap class]]) {
                    for (id child in [(RDNA4Heap *)res rdna4LiveResources]) {
                        if ([child isKindOfClass:[RDNA4Texture class]] && ![child isAliasable] &&
                            !rdna4_comp_tex_async_ok((RDNA4Texture *)child)) {
                            needGfx = YES; break;
                        }
                    }
                }
            }
            for (id res in residency) {
                if (needGfx) break;
                if ([res isKindOfClass:[RDNA4Texture class]]) {
                    if (!rdna4_comp_tex_async_ok((RDNA4Texture *)res)) needGfx = YES;
                } else if ([res isKindOfClass:[RDNA4Heap class]]) {
                    for (id child in [(RDNA4Heap *)res rdna4LiveResources]) {
                        if ([child isKindOfClass:[RDNA4Texture class]] && ![child isAliasable] &&
                            !rdna4_comp_tex_async_ok((RDNA4Texture *)child)) {
                            needGfx = YES; break;
                        }
                    }
                }
            }
        }
        if (needGfx) {
            [_cb rdna4EnsureGfxSegment];
            if ([_cb rdna4Error]) return;
            _compSegSerial = [_cb rdna4SegmentSerial];
            _pendingSerialBarrier = NO;
            _texSyncedLo = 0ull;
            _texSyncedHi = 0ull;
            _resSnapDirty = YES;
            [self rdna4ResetComputeCache];
            // Re-snapshot bound resources into the new GFX segment so they stay retained until its fence retires.
            [self rdna4SnapshotResources];
            if (indirect) [_cb rdna4RetainEncoded:indirect];
        }
    }
    if (hasIcbOrRt) {
        NSMutableSet *icbRefs = [NSMutableSet set];
        NSMutableSet *icbPsoRefs = [NSMutableSet set];
        for (uint32_t i = 0; i < 31u; i++) {
            if (_st.buf[i].b) {
                rdna4_argbuf_icb_snapshot(_st.buf[i].b, icbRefs, icbPsoRefs);
                rdna4_rt_retain_argbuf_resources(_st.buf[i].b, _cb);
            }
        }
        for (id res in _argumentResources) {
            if ([res isKindOfClass:[RDNA4Buffer class]]) {
                rdna4_argbuf_icb_snapshot((RDNA4Buffer *)res, icbRefs, icbPsoRefs);
                rdna4_rt_retain_argbuf_resources((RDNA4Buffer *)res, _cb);
            }
        }
        for (id pso in icbPsoRefs) [_cb rdna4RetainEncoded:pso];
        for (id<RDNA4ICBInternal> icb in icbRefs) {
            if ([icb device] != dev) {
                [_cb rdna4Fail:@"compute dispatch references indirect command buffer from another device"];
                return;
            }
            if (![icb rdna4PrepareForGPUProducerOnCommandBuffer:_cb]) return;
            [_cb rdna4RetainEncoded:icb];
            id backing = [icb rdna4GPUBacking];
            if (backing) [_cb rdna4RetainEncoded:backing];
            for (id pso in icbPsoRefs) {
                if ([icb respondsToSelector:@selector(rdna4IsComputeICB)]) {
                    BOOL wantCompute = [(id<RDNA4ComputeICBInternal>)icb rdna4IsComputeICB];
                    BOOL isComputePso = [pso isKindOfClass:[RDNA4ComputePipelineState class]];
                    if (wantCompute != isComputePso && icbRefs.count > 1) continue;
                }
                if (![icb rdna4RegisterCandidatePipeline:pso]) {
                    [_cb rdna4Fail:@"indirect command buffer exceeds 32 candidate pipelines or pipeline type mismatch"];
                    return;
                }
            }
        }
    }
    if (__builtin_expect(rdna4_managed_any_dirty_count() != 0u, 0)) {
        for (uint32_t m = _st.bufMask; m; ) {
            unsigned i = (unsigned)__builtin_ctz(m); m &= m - 1u;
            if (_st.buf[i].b) (void)[_cb rdna4FlushManagedBuffer:_st.buf[i].b endPass:nil];
        }
        if (indirect) (void)[_cb rdna4FlushManagedBuffer:indirect endPass:nil];
        for (uint64_t m = _st.texMaskLo; m; ) {
            unsigned i = (unsigned)__builtin_ctzll(m); m &= m - 1ull;
            RDNA4Texture *t = _st.tex[i];
            if (t && [t rdna4IsTexel]) (void)[_cb rdna4FlushManagedBuffer:[t rdna4TexelBuffer] endPass:nil];
            else if (t && [t rdna4BufLinear] && [[t buffer] isKindOfClass:[RDNA4Buffer class]])
                (void)[_cb rdna4FlushManagedBuffer:(RDNA4Buffer *)[t buffer] endPass:nil];
        }
        for (uint64_t m = _st.texMaskHi; m; ) {
            unsigned i = (unsigned)__builtin_ctzll(m) + 64u; m &= m - 1ull;
            RDNA4Texture *t = _st.tex[i];
            if (t && [t rdna4IsTexel]) (void)[_cb rdna4FlushManagedBuffer:[t rdna4TexelBuffer] endPass:nil];
            else if (t && [t rdna4BufLinear] && [[t buffer] isKindOfClass:[RDNA4Buffer class]])
                (void)[_cb rdna4FlushManagedBuffer:(RDNA4Buffer *)[t buffer] endPass:nil];
        }
        for (id res in _argumentResources) {
            if ([res isKindOfClass:[RDNA4Buffer class]])
                (void)[_cb rdna4FlushManagedBuffer:(RDNA4Buffer *)res endPass:nil];
            else if ([res isKindOfClass:[RDNA4Texture class]] && [(RDNA4Texture *)res rdna4IsTexel])
                (void)[_cb rdna4FlushManagedBuffer:[(RDNA4Texture *)res rdna4TexelBuffer] endPass:nil];
            else if ([res isKindOfClass:[RDNA4Texture class]] && [(RDNA4Texture *)res rdna4BufLinear] &&
                     [[(RDNA4Texture *)res buffer] isKindOfClass:[RDNA4Buffer class]])
                (void)[_cb rdna4FlushManagedBuffer:(RDNA4Buffer *)[(RDNA4Texture *)res buffer] endPass:nil];
            else if ([res isKindOfClass:[RDNA4Heap class]]) {
                for (id child in [(RDNA4Heap *)res rdna4LiveResources]) {
                    if ([child isKindOfClass:[RDNA4Buffer class]] && ![child isAliasable])
                        (void)[_cb rdna4FlushManagedBuffer:(RDNA4Buffer *)child endPass:nil];
                }
            }
        }
        for (id res in residency) {
            if ([res isKindOfClass:[RDNA4Buffer class]])
                (void)[_cb rdna4FlushManagedBuffer:(RDNA4Buffer *)res endPass:nil];
            else if ([res isKindOfClass:[RDNA4Texture class]] && [(RDNA4Texture *)res rdna4IsTexel])
                (void)[_cb rdna4FlushManagedBuffer:[(RDNA4Texture *)res rdna4TexelBuffer] endPass:nil];
            else if ([res isKindOfClass:[RDNA4Texture class]] && [(RDNA4Texture *)res rdna4BufLinear] &&
                     [[(RDNA4Texture *)res buffer] isKindOfClass:[RDNA4Buffer class]])
                (void)[_cb rdna4FlushManagedBuffer:(RDNA4Buffer *)[(RDNA4Texture *)res buffer] endPass:nil];
            else if ([res isKindOfClass:[RDNA4Heap class]]) {
                for (id child in [(RDNA4Heap *)res rdna4LiveResources]) {
                    if ([child isKindOfClass:[RDNA4Buffer class]] && ![child isAliasable])
                        (void)[_cb rdna4FlushManagedBuffer:(RDNA4Buffer *)child endPass:nil];
                }
            }
        }
        if ([_cb rdna4Error]) return;
    }
    if ([_cb rdna4HasIOTouches]) {
        for (uint32_t m = _st.bufMask; m; ) {
            unsigned i = (unsigned)__builtin_ctz(m); m &= m - 1u;
            RDNA4Buffer *b = _st.buf[i].b;
            if (b) [_cb rdna4BufferTouch:b write:((_st.roBufMask & (1u << i)) == 0u && ![b rdna4HostReadOnly]) endPass:nil];
        }
        if (indirect) [_cb rdna4BufferTouch:indirect write:NO endPass:nil];
        for (uint64_t m = _st.texMaskLo; m; ) {
            unsigned i = (unsigned)__builtin_ctzll(m); m &= m - 1ull;
            RDNA4Texture *t = _st.tex[i];
            if (t && [t rdna4BufLinear] && [[t buffer] isKindOfClass:[RDNA4Buffer class]]) {
                RDNA4Buffer *b = (RDNA4Buffer *)[t buffer];
                [_cb rdna4BufferTouch:b write:([t rdna4IsWritableUsage] && ![b rdna4HostReadOnly]) endPass:nil];
            }
        }
        for (uint64_t m = _st.texMaskHi; m; ) {
            unsigned i = (unsigned)__builtin_ctzll(m) + 64u; m &= m - 1ull;
            RDNA4Texture *t = _st.tex[i];
            if (t && [t rdna4BufLinear] && [[t buffer] isKindOfClass:[RDNA4Buffer class]]) {
                RDNA4Buffer *b = (RDNA4Buffer *)[t buffer];
                [_cb rdna4BufferTouch:b write:([t rdna4IsWritableUsage] && ![b rdna4HostReadOnly]) endPass:nil];
            }
        }
        for (id res in _argumentResources) {
            if ([res isKindOfClass:[RDNA4Buffer class]]) {
                RDNA4Buffer *b = (RDNA4Buffer *)res;
                [_cb rdna4BufferTouch:b write:([_argumentWritable containsObject:b] && ![b rdna4HostReadOnly]) endPass:nil];
            } else if ([res isKindOfClass:[RDNA4Texture class]] && [(RDNA4Texture *)res rdna4BufLinear] &&
                       [[(RDNA4Texture *)res buffer] isKindOfClass:[RDNA4Buffer class]]) {
                RDNA4Texture *t = (RDNA4Texture *)res;
                RDNA4Buffer *b = (RDNA4Buffer *)[t buffer];
                [_cb rdna4BufferTouch:b write:(([_argumentWritable containsObject:t] || [t rdna4IsWritableUsage]) && ![b rdna4HostReadOnly]) endPass:nil];
            } else if ([res isKindOfClass:[RDNA4Heap class]]) {
                for (id child in [(RDNA4Heap *)res rdna4LiveResources]) {
                    if ([child isKindOfClass:[RDNA4Buffer class]] && ![child isAliasable]) {
                        RDNA4Buffer *b = (RDNA4Buffer *)child;
                        [_cb rdna4BufferTouch:b write:![b rdna4HostReadOnly] endPass:nil];
                    }
                }
            }
        }
        for (id res in residency) {
            if ([res isKindOfClass:[RDNA4Buffer class]]) {
                RDNA4Buffer *b = (RDNA4Buffer *)res;
                [_cb rdna4BufferTouch:b write:![b rdna4HostReadOnly] endPass:nil];
            } else if ([res isKindOfClass:[RDNA4Texture class]] && [(RDNA4Texture *)res rdna4BufLinear] &&
                       [[(RDNA4Texture *)res buffer] isKindOfClass:[RDNA4Buffer class]]) {
                RDNA4Buffer *b = (RDNA4Buffer *)[(RDNA4Texture *)res buffer];
                [_cb rdna4BufferTouch:b write:([(RDNA4Texture *)res rdna4IsWritableUsage] && ![b rdna4HostReadOnly]) endPass:nil];
            } else if ([res isKindOfClass:[RDNA4Heap class]]) {
                for (id child in [(RDNA4Heap *)res rdna4LiveResources]) {
                    if ([child isKindOfClass:[RDNA4Buffer class]] && ![child isAliasable]) {
                        RDNA4Buffer *b = (RDNA4Buffer *)child;
                        [_cb rdna4BufferTouch:b write:![b rdna4HostReadOnly] endPass:nil];
                    }
                }
            }
        }
        if ([_cb rdna4Error]) return;
    }
    VkCommandBuffer cmd = [_cb rdna4TrackedVK];
    const BOOL compSeg = [_cb rdna4CurrentSegmentIsCompute];
    if (!_v4DirectArgsActive) {
        for (uint64_t m = _st.texMaskLo & ~_texSyncedLo; m; ) {
            unsigned i = (unsigned)__builtin_ctzll(m); m &= m - 1ull;
            RDNA4Texture *t = _st.tex[i];
            if (!t) continue;
            rdna4_comp_transition_tex(_cb, cmd, compSeg, t, [t rdna4IsWritableUsage]);
            if (![t rdna4IsIOS] && ![t rdna4DispImgOnly] && ![t rdna4IsTexel] &&
                [t layout] == VK_IMAGE_LAYOUT_GENERAL)
                _texSyncedLo |= (1ull << i);
        }
        for (uint64_t m = _st.texMaskHi & ~_texSyncedHi; m; ) {
            unsigned i = (unsigned)__builtin_ctzll(m); m &= m - 1ull;
            RDNA4Texture *t = _st.tex[i + 64u];
            if (!t) continue;
            rdna4_comp_transition_tex(_cb, cmd, compSeg, t, [t rdna4IsWritableUsage]);
            if (![t rdna4IsIOS] && ![t rdna4DispImgOnly] && ![t rdna4IsTexel] &&
                [t layout] == VK_IMAGE_LAYOUT_GENERAL)
                _texSyncedHi |= (1ull << i);
        }
    }
    for (id res in _argumentResources) {
        if ([res isKindOfClass:[RDNA4Texture class]]) {
            RDNA4Texture *t = (RDNA4Texture *)res;
            rdna4_comp_transition_tex(_cb, cmd, compSeg, t, [_argumentWritable containsObject:t] || [t rdna4IsWritableUsage]);
        } else if ([res isKindOfClass:[RDNA4Heap class]]) {
            for (id child in [(RDNA4Heap *)res rdna4LiveResources]) {
                if ([child isKindOfClass:[RDNA4Texture class]] && ![child isAliasable]) {
                    RDNA4Texture *t = (RDNA4Texture *)child;
                    rdna4_comp_transition_tex(_cb, cmd, compSeg, t, [t rdna4IsWritableUsage]);
                }
            }
        }
    }
    for (id res in residency) {
        if ([res isKindOfClass:[RDNA4Texture class]]) {
            RDNA4Texture *t = (RDNA4Texture *)res;
            rdna4_comp_transition_tex(_cb, cmd, compSeg, t, [t rdna4IsWritableUsage]);
        } else if ([res isKindOfClass:[RDNA4Heap class]]) {
            for (id child in [(RDNA4Heap *)res rdna4LiveResources]) {
                if ([child isKindOfClass:[RDNA4Texture class]] && ![child isAliasable]) {
                    RDNA4Texture *t = (RDNA4Texture *)child;
                    rdna4_comp_transition_tex(_cb, cmd, compSeg, t, [t rdna4IsWritableUsage]);
                }
            }
        }
    }
    if (![_pso rdna4ValidateTensorMatrixBindings:&_st cb:_cb dev:dev]) return;
    if (!indirect && !exact) {
        const garnet_mps_wmma_kernel_info_t *wmmaInfo = [_pso rdna4MpsWmmaInfo];
        if (wmmaInfo && wmmaInfo->eligible) {
            const BOOL isConcurrent = (_dispatchType == GARNET_COMP_DISPATCH_CONCURRENT);
            if (rdna4_mps_wmma_try_dispatch(wmmaInfo, &_st, _cb, cmd, dev, g, exact,
                                            isConcurrent, &_pendingSerialBarrier)) {
                [self rdna4ResetComputeCache];
                _hasDispatched = YES;
                _pendingSerialBarrier = (_dispatchType == GARNET_COMP_DISPATCH_SERIAL);
                [_cb rdna4NotePendingBarrier:_pendingSerialBarrier ? GARNET_SEG_DIRTY_COMPUTE : GARNET_SEG_DIRTY_CONCURRENT_COMPUTE];
                if ([_cb rdna4HasArgumentWrites]) [_cb rdna4ArgumentCheckpoint];
                return;
            }
        }
    }
    NSError *e = nil;
    const uint64_t zeroAddr = rdna4_v4_zero_address(dev, &e);
    if (!zeroAddr) { [_cb rdna4Fail:e.localizedDescription ?: @"v4 zero buffer allocation failed"]; return; }
    if (!_v4In) {
        _v4In = rdna4_comp_v4in_take();
        if (!_v4In) { [_cb rdna4Fail:@"v4 compute stage inputs allocation failed"]; return; }
    }
    rdna4x_v4_stage_inputs_t *const sinp = _v4In;
    if (_v4DirectArgsActive) {
        if (!garnet_radv_v021_mtl4_fill_v4_stage_inputs(
                sp, &_v4DirectArgs, [_pso rdna4V4ConstexprIndices],
                plan->nconstexpr, zeroAddr, 1, sinp)) {
            [_cb rdna4Fail:@"v4 Metal 4 direct compute argument packing failed"];
            return;
        }
    } else {
        rdna4_v4_fill_stage_inputs(sp, &_st, [_pso rdna4V4ConstexprIndices], zeroAddr, sinp);
    }
    if (plan->uses_shader_log) {
        const uint64_t logAddr = [_cb rdna4LogBufferAddress];
        sinp->log_buffer_addr = logAddr;
        if (logAddr != 0ull) {
            [_cb rdna4RecordLogDictionary:[_pso rdna4V4LogDict]];
            [_cb rdna4NotePendingBarrier:GARNET_SEG_DIRTY_COMPUTE];
        }
    }
    if (_hasStageInRegion) {
        rdna4x_v4_pack_stage_in_region(sinp->stage_in_region,
            (uint32_t)_stageInRegion.origin.x, (uint32_t)_stageInRegion.origin.y, (uint32_t)_stageInRegion.origin.z,
            (uint32_t)_stageInRegion.size.width, (uint32_t)_stageInRegion.size.height, (uint32_t)_stageInRegion.size.depth);
    }
    if (plan->private_arena_slot_bytes > 0u) {
        if (indirect) {
            [_cb rdna4Fail:@"v4 indirect compute dispatch with PrivateArena is unsupported"];
            return;
        }
        uint64_t totalInv = (uint64_t)nom[0] * (uint64_t)nom[1] * (uint64_t)nom[2];
        const uint64_t gx = exact ? ((uint64_t)g[0] + nom[0] - 1ull) / nom[0] : (uint64_t)g[0];
        const uint64_t gy = exact ? ((uint64_t)g[1] + nom[1] - 1ull) / nom[1] : (uint64_t)g[1];
        const uint64_t gz = exact ? ((uint64_t)g[2] + nom[2] - 1ull) / nom[2] : (uint64_t)g[2];
        uint64_t gxy = 0ull, groups = 0ull;
        if (__builtin_mul_overflow(gx, gy, &gxy) ||
            __builtin_mul_overflow(gxy, gz, &groups) ||
            __builtin_mul_overflow(totalInv, groups, &totalInv)) {
            [_cb rdna4Fail:@"v4 PrivateArena dispatch size overflow"]; return;
        }
        uint64_t arenaBytes = 0ull;
        if (!rdna4x_v4_private_arena_bytes(plan->private_arena_slot_bytes, totalInv, &arenaBytes) || !arenaBytes) {
            [_cb rdna4Fail:@"v4 PrivateArena size overflow"]; return;
        }
        RDNA4Buffer *arena = [[RDNA4Buffer alloc] initWithDevice:dev length:(NSUInteger)arenaBytes options:(MTLResourceStorageModePrivate | RDNA4_OPT_NOZERO) error:&e];
        if (!arena) { [_cb rdna4Fail:e.localizedDescription ?: @"v4 PrivateArena allocation failed"]; return; }
        [_cb rdna4RetainEncoded:arena];
        sinp->private_arena_addr = [arena gpuAddress];
    }
    uint8_t *argPtr = NULL;
    if (sp->argument_table_size > 0u) {
        if (![_cb rdna4V4AllocArgTable:(NSUInteger)sp->argument_table_size cpuPtr:&argPtr gpuAddr:&sinp->arg_table_addr])
            return;
    }
    const VkPipelineLayout layout = [_pso layout];
    if (plan->nset0 > 0u && (_compStateDirty || _v4CompSet0Layout != layout)) {
        if (!rdna4_v4_bind_set0(_cb, dev, cmd, VK_PIPELINE_BIND_POINT_COMPUTE, layout, [_pso dsl], [_pso pushDesc], plan, NULL, NULL, &_st))
            return;
        _v4CompSet0Layout = layout;
    }
    if (plan->uses_bindless_heap && _v4CompBindlessLayout != layout) {
        VkDescriptorSet heapSet = rdna4_v4_bindless_set();
        if (!heapSet) { [_cb rdna4Fail:@"v4 Set-1 Bindless heap unavailable"]; return; }
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, layout, 1u, 1u, &heapSet, 0u, NULL);
        _v4CompBindlessLayout = layout;
    }

    uint8_t pushBuf[RDNA4X_V4_MAX_PUSH_BYTES];
    uint8_t stackArg[512];
    const uint32_t pushEnd = plan->push_range_offset + plan->push_range_size;
    if (pushEnd > sizeof pushBuf) { [_cb rdna4Fail:@"v4 push constant block exceeds 256 bytes"]; return; }
    const VkShaderStageFlags pushStages = plan->push_stage_mask ? plan->push_stage_mask : VK_SHADER_STAGE_COMPUTE_BIT;

    uint64_t sparseLo = 0ull, sparseHi = 0ull;
    if (sp->nspec > 0u && (_st.texMaskLo || _st.texMaskHi)) {
        for (uint32_t si = 0; si < sp->nspec; si++) {
            if (sp->spec[si].kind == RDNA4X_V4_SPEC_SPARSE_TEXTURE) {
                const uint32_t idx = sp->spec[si].index;
                if (idx < 128u && _st.tex[idx] && [_st.tex[idx] isSparse]) {
                    if (idx < 64u) sparseLo |= (1ull << idx);
                    else sparseHi |= (1ull << (idx - 64u));
                }
            }
        }
    }

    if (indirect || [_pso mode] == 0) {
        const uint32_t z3[3] = { 0u, 0u, 0u };
        rdna4x_v4_pack_dispatch_region(sinp->dispatch_region, z3, nom, z3, 0u);
        if (plan->push_range_size > 0u)
            memset(pushBuf + plan->push_range_offset, 0, plan->push_range_size);
        if (sp->npush > 0u || sp->has_tail_word || sp->argument_table_size > 0u) {
            const BOOL useStack = argPtr && sp->argument_table_size > 0u && sp->argument_table_size <= sizeof stackArg;
            if (rdna4x_v4_pack_stage_push(sp, sinp, pushBuf, sizeof pushBuf,
                                          useStack ? stackArg : argPtr, sp->argument_table_size) != 0) {
                [_cb rdna4Fail:@"v4 compute push constant packing failed"]; return;
            }
            if (useStack) memcpy(argPtr, stackArg, sp->argument_table_size);
        }
        if (![self rdna4ResolveAndBindPipe:cmd layout:layout local:nom multiRegion:NO sparseLo:sparseLo sparseHi:sparseHi]) {
            [_cb rdna4Fail:@"v4 cannot build compute pipeline variant"]; return;
        }
        if (plan->push_range_size > 0u)
            [self rdna4PushConstants:cmd layout:layout stages:pushStages offset:plan->push_range_offset
                                size:plan->push_range_size data:pushBuf + plan->push_range_offset];
        if (indirect) {
            rdna4_full_barrier(cmd);
            [_cb rdna4NoteFullBarrier];
            _pendingSerialBarrier = NO;
            vkCmdDispatchIndirect(cmd, [indirect vkBuffer], [indirect rdna4VkOffset] + offset);
        } else {
            const BOOL isConcurrent = (_dispatchType == GARNET_COMP_DISPATCH_CONCURRENT);
            const BOOL needSerial = garnet_comp_needs_pre_barrier((unsigned)_dispatchType, _pendingSerialBarrier ? 1 : 0, 0) != 0;
            if (needSerial || [_cb rdna4HasPendingBarrierForComputeConcurrent:isConcurrent]) {
                [_cb rdna4FlushPendingBarrierForCompute:cmd forceCompute:needSerial concurrent:isConcurrent];
                _pendingSerialBarrier = NO;
            }
            vkCmdDispatch(cmd, exact ? g[0] / nom[0] : g[0], exact ? g[1] / nom[1] : g[1], exact ? g[2] / nom[2] : g[2]);
        }
    } else {
        uint32_t traceExtent[3] = { 0u, 0u, 0u };
        if ([_pso rdna4TraceExtent:g local:nom exact:exact extent:traceExtent]) {
            const uint32_t z3[3] = { 0u, 0u, 0u };
            const uint32_t one3[3] = { 1u, 1u, 1u };
            rdna4x_v4_pack_dispatch_region(sinp->dispatch_region, z3, one3, traceExtent, 0u);
            if (plan->push_range_size > 0u)
                memset(pushBuf + plan->push_range_offset, 0, plan->push_range_size);
            const BOOL useStack = argPtr && sp->argument_table_size > 0u && sp->argument_table_size <= sizeof stackArg;
            if (rdna4x_v4_pack_stage_push(sp, sinp, pushBuf, sizeof pushBuf,
                                          useStack ? stackArg : argPtr, sp->argument_table_size) == 0) {
                if (useStack) memcpy(argPtr, stackArg, sp->argument_table_size);
                const BOOL isConcurrent = (_dispatchType == GARNET_COMP_DISPATCH_CONCURRENT);
                const BOOL needSerial = garnet_comp_needs_pre_barrier((unsigned)_dispatchType, _pendingSerialBarrier ? 1 : 0, 0) != 0;
                if (needSerial || [_cb rdna4HasPendingBarrierForComputeConcurrent:isConcurrent]) {
                    [_cb rdna4FlushPendingBarrierForCompute:cmd forceCompute:needSerial concurrent:isConcurrent];
                    _pendingSerialBarrier = NO;
                }
                if ([_pso rdna4V4TraceCommand:cmd cb:_cb dev:dev stageState:&_st pushBuf:pushBuf extent:traceExtent]) {
                    _boundPipe = VK_NULL_HANDLE;
                    _boundPushValid = NO;
                    _boundPCValid = NO;
                    _hasDispatched = YES;
                    _pendingSerialBarrier = (_dispatchType == GARNET_COMP_DISPATCH_SERIAL);
                    [_cb rdna4NotePendingBarrier:_pendingSerialBarrier ? GARNET_SEG_DIRTY_COMPUTE : GARNET_SEG_DIRTY_CONCURRENT_COMPUTE];
                    if ([_cb rdna4HasArgumentWrites]) [_cb rdna4ArgumentCheckpoint];
                    return;
                }
            }
        }
        uint32_t threads[3];
        for (int d = 0; d < 3; d++) {
            if (exact) {
                threads[d] = g[d];
            } else if (__builtin_mul_overflow(g[d], nom[d], &threads[d])) {
                [_cb rdna4Fail:@"v4 compute dispatch thread count overflow"]; return;
            }
        }
        RDNA4Region reg[8];
        const int nr = rdna4_plan(threads, nom, reg);
        const BOOL isConcurrent = (_dispatchType == GARNET_COMP_DISPATCH_CONCURRENT);
        const BOOL needSerial = garnet_comp_needs_pre_barrier((unsigned)_dispatchType, _pendingSerialBarrier ? 1 : 0, 0) != 0;
        if (needSerial || [_cb rdna4HasPendingBarrierForComputeConcurrent:isConcurrent]) {
            [_cb rdna4FlushPendingBarrierForCompute:cmd forceCompute:needSerial concurrent:isConcurrent];
            _pendingSerialBarrier = NO;
        }
        for (int i = 0; i < nr; i++) {
            uint8_t *regArgPtr = (i == 0) ? argPtr : NULL;
            if (i > 0 && sp->argument_table_size > 0u) {
                if (![_cb rdna4V4AllocArgTable:(NSUInteger)sp->argument_table_size cpuPtr:&regArgPtr gpuAddr:&sinp->arg_table_addr])
                    return;
            }
            /* DispatchRegion[0].w carries Metal's nominal local size L so edge regions compute (gbase + wg) * L + lid. */
            rdna4x_v4_pack_dispatch_region(sinp->dispatch_region, reg[i].gbase, nom, threads, 0u);
            if (plan->push_range_size > 0u)
                memset(pushBuf + plan->push_range_offset, 0, plan->push_range_size);
            const BOOL useStack = regArgPtr && sp->argument_table_size > 0u && sp->argument_table_size <= sizeof stackArg;
            if (rdna4x_v4_pack_stage_push(sp, sinp, pushBuf, sizeof pushBuf,
                                          useStack ? stackArg : regArgPtr, sp->argument_table_size) != 0) {
                [_cb rdna4Fail:@"v4 compute push constant packing failed"]; return;
            }
            if (useStack) memcpy(regArgPtr, stackArg, sp->argument_table_size);
            if (![self rdna4ResolveAndBindPipe:cmd layout:layout local:reg[i].local multiRegion:(nr > 1) sparseLo:sparseLo sparseHi:sparseHi]) {
                [_cb rdna4Fail:@"v4 cannot build compute pipeline variant"]; return;
            }
            if (plan->push_range_size > 0u)
                [self rdna4PushConstants:cmd layout:layout stages:pushStages offset:plan->push_range_offset
                                    size:plan->push_range_size data:pushBuf + plan->push_range_offset];
            vkCmdDispatch(cmd, reg[i].groups[0], reg[i].groups[1], reg[i].groups[2]);
        }
    }
    _boundPCValid = NO;
    _compStateDirty = NO;
    _hasDispatched = YES;
    _pendingSerialBarrier = (_dispatchType == GARNET_COMP_DISPATCH_SERIAL);
    [_cb rdna4NotePendingBarrier:_pendingSerialBarrier ? GARNET_SEG_DIRTY_COMPUTE : GARNET_SEG_DIRTY_CONCURRENT_COMPUTE];
    if ([_cb rdna4HasArgumentWrites]) [_cb rdna4ArgumentCheckpoint];
}
- (void)dispatchThreadgroups:(MTLSize)g threadsPerThreadgroup:(MTLSize)t { [self rdna4Dispatch:g tpt:t exactThreads:NO indirect:nil offset:0]; }
- (void)dispatchThreads:(MTLSize)g threadsPerThreadgroup:(MTLSize)t { [self rdna4Dispatch:g tpt:t exactThreads:YES indirect:nil offset:0]; }
- (void)dispatchThreadgroupsWithIndirectBuffer:(id)buffer indirectBufferOffset:(NSUInteger)offset threadsPerThreadgroup:(MTLSize)t {
    if (![buffer isKindOfClass:[RDNA4Buffer class]] || offset % 4 || offset > [buffer length] || sizeof(VkDispatchIndirectCommand) > [buffer length] - offset) {
        [_cb rdna4Fail:@"indirect compute argument buffer range or alignment is invalid"]; return;
    }
    if (!rdna4nc_vk_offset_ok([(RDNA4Buffer *)buffer rdna4VkOffset] + offset, 4, RDNA4NC_ALIGN_INDIRECT)) {
        [_cb rdna4Fail:@"indirect compute Vulkan offset must be a multiple of 4"]; return;
    }
    [_cb rdna4RetainEncoded:buffer];
    [self rdna4Dispatch:MTLSizeMake(0,0,0) tpt:t exactThreads:NO indirect:buffer offset:offset];
}
- (void)executeCommandsInBuffer:(id<MTLIndirectCommandBuffer>)indirectCommandBuffer withRange:(NSRange)executionRange {
    if (_ended || [_cb rdna4Error]) {
        [_cb rdna4Fail:@"compute executeCommandsInBuffer after endEncoding or after an earlier encode error"];
        return;
    }
    if (!indirectCommandBuffer || ![indirectCommandBuffer respondsToSelector:@selector(rdna4IsComputeICB)]) {
        [_cb rdna4Fail:@"compute executeCommandsInBuffer requires an RDNA4IndirectCommandBuffer"];
        return;
    }
    id<RDNA4ComputeICBInternal> icb = (id<RDNA4ComputeICBInternal>)indirectCommandBuffer;
    if (![icb rdna4IsComputeICB]) {
        [_cb rdna4Fail:@"compute executeCommandsInBuffer cannot execute a render indirect command buffer"];
        return;
    }
    [_cb rdna4EnsureGfxSegment];
    if ([_cb rdna4Error]) return;
    if ([icb rdna4UseGPUExecution]) {
        [self rdna4ResetComputeCache];
        _pendingSerialBarrier = NO;
        _texSyncedLo = 0ull;
        _texSyncedHi = 0ull;
        [icb rdna4ExecuteComputeGPUOnEncoder:self
                                 directRange:executionRange
                              indirectBuffer:nil
                              indirectOffset:0
                                 useIndirect:NO];
        return;
    }
    NSString *problem = nil;
    RDNA4ComputePipelineState *parentPipeline = _pso;
    MTLComputePipelineReflection *parentReflection = _roReflection;
    RDNA4StageState parentState = _st;
    NSUInteger parentTgBytes = _threadgroupBytes;
    NSUInteger parentTgLengths[RDNA4_ICB_MAX_TG_MEM_INDICES];
    memcpy(parentTgLengths, _tgMemLengths, sizeof parentTgLengths);
    MTLRegion parentStageIn = _stageInRegion;
    BOOL parentHasStageIn = _hasStageInRegion;
    [_cb rdna4RetainEncoded:icb];
    NSUInteger replayed = [icb rdna4ExecuteComputeOnEncoder:self range:executionRange reason:&problem];
    _pso = parentPipeline;
    _roReflection = parentReflection;
    _st = parentState;
    [self rdna4OwnResource:_pso kind:RDNA4_RESOURCE_PIPELINE fragment:NO index:0];
    for (NSUInteger i = 0; i < 31; ++i) {
        [self rdna4OwnResource:_st.buf[i].b kind:RDNA4_RESOURCE_BUFFER fragment:NO index:i];
        [self rdna4OwnResource:_st.rt.as[i] kind:RDNA4_RESOURCE_ACCEL fragment:NO index:i];
    }
    _threadgroupBytes = parentTgBytes;
    memcpy(_tgMemLengths, parentTgLengths, sizeof _tgMemLengths);
    for (uint32_t ti = 0; ti < RDNA4_ICB_MAX_TG_MEM_INDICES; ++ti)
        _tgLens32[ti] = _tgMemLengths[ti] > UINT32_MAX ? UINT32_MAX : (uint32_t)_tgMemLengths[ti];
    _stageInRegion = parentStageIn;
    _hasStageInRegion = parentHasStageIn;
    _texSyncedLo = 0ull;
    _texSyncedHi = 0ull;
    [self rdna4ResetComputeCache];
    if (problem) {
        [_cb rdna4Fail:[NSString stringWithFormat:@"compute executeCommandsInBuffer [%lu,+%lu): %@",
                        (unsigned long)executionRange.location, (unsigned long)executionRange.length, problem]];
        return;
    }
    RDNA4LOGR("compute executeCommandsInBuffer: replayed %lu command(s)", (unsigned long)replayed);
}
- (void)executeCommandsInBuffer:(id<MTLIndirectCommandBuffer>)indirectCommandBuffer
                 indirectBuffer:(id<MTLBuffer>)indirectRangeBuffer
           indirectBufferOffset:(NSUInteger)indirectBufferOffset {
    if (_ended || [_cb rdna4Error]) {
        [_cb rdna4Fail:@"compute executeCommandsInBuffer:indirectBuffer: after endEncoding or after an earlier encode error"];
        return;
    }
    if (!indirectCommandBuffer || ![indirectCommandBuffer respondsToSelector:@selector(rdna4IsComputeICB)]) {
        [_cb rdna4Fail:@"compute executeCommandsInBuffer:indirectBuffer: requires an RDNA4IndirectCommandBuffer"];
        return;
    }
    id<RDNA4ComputeICBInternal> icb = (id<RDNA4ComputeICBInternal>)indirectCommandBuffer;
    if (![icb rdna4IsComputeICB]) {
        [_cb rdna4Fail:@"compute executeCommandsInBuffer:indirectBuffer: cannot execute a render indirect command buffer"];
        return;
    }
    [_cb rdna4EnsureGfxSegment];
    if ([_cb rdna4Error]) return;
    [self rdna4ResetComputeCache];
    _pendingSerialBarrier = NO;
    _texSyncedLo = 0ull;
    _texSyncedHi = 0ull;
    [icb rdna4ExecuteComputeGPUOnEncoder:self
                             directRange:NSMakeRange(0, 0)
                          indirectBuffer:indirectRangeBuffer
                          indirectOffset:indirectBufferOffset
                             useIndirect:YES];
}
- (void)endEncoding {
    if (_ended) return;
    _ended = YES;
    if (_hasDispatched)
        [_cb rdna4NotePendingBarrier:GARNET_SEG_DIRTY_COMPUTE];
    _pendingSerialBarrier = NO;
    if (_nCsbEnd) {
        [_cb rdna4FlushPendingBarrierForAll];
        BOOL cbOk = ![_cb rdna4Error];
        for (uint32_t k = 0; k < _nCsbEnd; k++) {
            if (cbOk && _csbEnd[k] && _csbEndIdx[k] != MTLCounterDontSample)
                [_csbEnd[k] rdna4SampleOnCommandBuffer:_cb vkCommandBuffer:[_cb vk]
                                           sampleIndex:_csbEndIdx[k] barrier:NO
                                            stageFlags:VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT
                                                   who:"compute-pass-end"];
            _csbEnd[k] = nil;
        }
        _nCsbEnd = 0u;
    }
    [_cb rdna4ArgumentCheckpoint];
    [self rdna4ReleaseComputeScratch];
    RDNA4LOGR("RDNA4ComputeEncoder endEncoding");
    [super endEncoding];
}
@end


// m11h9: one buffer<->image copy region for a level / slice (2D, 1D arrays) or a box (3D: baseArrayLayer 0, depth in the extent, bufferImageHeight from bytesPerImage).
// Vulkan specifies bufferRowLength and bufferImageHeight in TEXELS (for compressed formats, multiply block counts by the 4x4 block dimension).
static VkBufferImageCopy rdna4_bic(RDNA4Texture *t, NSUInteger off, NSUInteger bpr, NSUInteger bpi, NSUInteger level, NSUInteger slice, MTLOrigin o, MTLSize sz) {
    BOOL is3 = [t textureType] == MTLTextureType3D; uint32_t bpp = [t bytesPerPixel];
    uint32_t rowTexels = bpr && bpp ? (uint32_t)((bpr / bpp) * ([t isCompressed] ? 4u : 1u)) : 0u;
    uint32_t imgHeight = (is3 && sz.depth > 1 && bpr) ? (uint32_t)((bpi / bpr) * ([t isCompressed] ? 4u : 1u)) : 0u;
    return (VkBufferImageCopy){ .bufferOffset = off, .bufferRowLength = rowTexels, .bufferImageHeight = imgHeight,
        .imageSubresource = { [t rdna4CopyAspect], [t rdna4MipLevel:level], [t rdna4Slice:slice], 1 },   // bundle 10: colour, or the one depth / stencil aspect
        .imageOffset = { (int32_t)o.x, (int32_t)o.y, is3 ? (int32_t)o.z : 0 }, .imageExtent = { (uint32_t)sz.width, (uint32_t)sz.height, is3 ? (uint32_t)sz.depth : 1 } };
}
static BOOL rdna4_blit_buffer_layout(RDNA4Texture *texture, RDNA4Buffer *buffer,
    MTLSize size, NSUInteger offset, NSUInteger *rowStride, NSUInteger *imageStride,
    VkDeviceSize *vkOffset) {
    NSUInteger rowBytes, minimumImage;
    NSUInteger bpp = [texture bytesPerPixel];
    BOOL bc = [texture isCompressed];
    NSUInteger bw = bc ? (size.width + 3) / 4 : size.width;
    NSUInteger bh = bc ? (size.height + 3) / 4 : size.height;
    if (!bpp || __builtin_mul_overflow(bw, bpp, &rowBytes)) return NO;
    NSUInteger row = *rowStride ?: rowBytes;
    NSUInteger depth = [texture textureType] == MTLTextureType3D ? size.depth : 1;
    NSUInteger image = 0;
    if (depth > 1) {
        if (!row || __builtin_mul_overflow(row, bh, &minimumImage)) return NO;
        image = *imageStride ?: minimumImage;
        if (image % row || (image / row) * (bc ? 4 : 1) > UINT32_MAX) return NO;
    }
    rdna4_texture_transfer transfer;
    if (row % bpp || (row / bpp) * (bc ? 4 : 1) > UINT32_MAX ||
        !rdna4_texture_transfer_layout(bw, bh, depth, bpp, row, image, &transfer) ||
        !rdna4_buffer_range(buffer.length, offset, transfer.span)) return NO;
    VkDeviceSize relocated;
    if (__builtin_add_overflow([buffer rdna4VkOffset], (VkDeviceSize)offset, &relocated) ||
        !rdna4nc_vk_offset_ok(relocated, [texture rdna4CopyAspect] == VK_IMAGE_ASPECT_COLOR_BIT ? bpp : 4,
            RDNA4NC_ALIGN_IMAGE)) return NO;
    *rowStride = row; *imageStride = image; *vkOffset = relocated;
    return YES;
}
// Exact buffer rows touched by VkCmdCopyImageToBuffer. Keeping rows separate avoids
// retiring sampler owners that live in destinationBytesPerRow gaps.
static NSArray<NSValue *> *rdna4_blit_texture_buffer_ranges(RDNA4Texture *texture, MTLSize size,
        NSUInteger offset, NSUInteger bytesPerRow, NSUInteger bytesPerImage,
        NSUInteger bufferLength, NSRange *envelope) {
    if (!envelope || !texture || !size.width || !size.height) return @[];
    BOOL is3 = [texture textureType] == MTLTextureType3D;
    NSUInteger depth = is3 ? size.depth : 1;
    if (!depth) return @[];
    if (offset > bufferLength) return nil;
    BOOL bc = [texture isCompressed];
    NSUInteger bw = bc ? (size.width + 3) / 4 : size.width;
    NSUInteger bh = bc ? (size.height + 3) / 4 : size.height;
    NSUInteger pixelBytes = [texture bytesPerPixel], rowBytes = 0, minimumImageBytes = 0;
    if (!pixelBytes || __builtin_mul_overflow(bw, pixelBytes, &rowBytes)) return nil;
    NSUInteger rowStride = bytesPerRow ? bytesPerRow : rowBytes;
    if (rowStride < rowBytes || __builtin_mul_overflow(rowStride, bh,
                                                       &minimumImageBytes)) return nil;
    NSUInteger imageStride = depth > 1 && bytesPerImage ? bytesPerImage : minimumImageBytes;
    if (imageStride < minimumImageBytes) return nil;

    NSMutableArray<NSValue *> *ranges = [NSMutableArray array];
    NSUInteger first = NSUIntegerMax, last = 0;
    for (NSUInteger z = 0; z < depth; ++z) {
        NSUInteger imageOffset = 0;
        if (__builtin_mul_overflow(z, imageStride, &imageOffset) ||
            imageOffset > NSUIntegerMax - offset) return nil;
        for (NSUInteger y = 0; y < bh; ++y) {
            NSUInteger rowOffset = 0, start = 0, end = 0;
            if (__builtin_mul_overflow(y, rowStride, &rowOffset) ||
                rowOffset > NSUIntegerMax - imageOffset - offset) return nil;
            start = offset + imageOffset + rowOffset;
            if (start > bufferLength || rowBytes > bufferLength - start ||
                __builtin_add_overflow(start, rowBytes, &end)) return nil;
            if (first == NSUIntegerMax) first = start;
            if (ranges.count && NSMaxRange(ranges.lastObject.rangeValue) == start) {
                NSRange merged = NSMakeRange(ranges.lastObject.rangeValue.location,
                    start + rowBytes - ranges.lastObject.rangeValue.location);
                ranges[ranges.count - 1] = [NSValue valueWithRange:merged];
            } else {
                [ranges addObject:[NSValue valueWithRange:NSMakeRange(start, rowBytes)]];
            }
            last = end;
        }
    }
    if (!ranges.count) return ranges;
    *envelope = NSMakeRange(first, last - first);
    return ranges;
}
static BOOL rdna4_blit_region_ok(RDNA4Texture *t, MTLOrigin o, MTLSize sz, NSUInteger level, NSUInteger slice, const char *what) {
    return rdna4_region_ok(t, (MTLRegion){ o, sz }, level, slice, what);
}
static void rdna4_blit_note_overwrite(RDNA4CommandBuffer *cb, RDNA4Texture *texture,
        MTLOrigin origin, MTLSize size, NSUInteger level, NSUInteger slice) {
    if (level || slice || origin.x || origin.y || origin.z || size.depth != 1 ||
        [texture textureType] != MTLTextureType2D || [texture mipmapLevelCount] != 1 ||
        [texture rdna4Aspects] != VK_IMAGE_ASPECT_COLOR_BIT) return;
    [cb rdna4NoteSurfaceOverwrite:texture width:(uint32_t)size.width height:(uint32_t)size.height level:0];
}
@implementation RDNA4BlitEncoder
- (instancetype)initWithCommandBuffer:(id)cb blit:(int)dummy {
    (void)dummy;
    self = [super initWithCommandBuffer:cb];
    if (!self) return nil;
    _cb = cb;
    RDNA4LOGR("RDNA4BlitEncoder %p", (__bridge void *)self);
    return self;
}
- (instancetype)initWithCommandBuffer:(id)cb descriptor:(MTLBlitPassDescriptor *)d {
    self = [self initWithCommandBuffer:cb blit:0];
    if (!self || !d) return self;
    if ([d respondsToSelector:@selector(sampleBufferAttachments)]) {
        MTLBlitPassSampleBufferAttachmentDescriptorArray *sbas = d.sampleBufferAttachments;
        for (NSUInteger k = 0; sbas && k < RDNA4CNT_MAX_PASS_ATTACHMENTS; k++) {
            MTLBlitPassSampleBufferAttachmentDescriptor *att = sbas[k];
            if (!att || !att.sampleBuffer) continue;
            NSString *cwhy = nil;
            id<RDNA4CounterSampleBufferInternal> csb = rdna4_counter_buffer_check(att.sampleBuffer, [_cb device], 0, NO, &cwhy);
            if (!csb || !rdna4_counter_pass_index_valid(csb, att.startOfEncoderSampleIndex) ||
                !rdna4_counter_pass_index_valid(csb, att.endOfEncoderSampleIndex)) {
                RDNA4LOG_WARN("blit pass: sampleBufferAttachments[%lu] invalid (%s); refused",
                              (unsigned long)k, cwhy ? cwhy.UTF8String : "sample index out of range");
                _ended = YES;
                [super endEncoding];
                return nil;
            }
        }
        for (NSUInteger k = 0; sbas && k < RDNA4CNT_MAX_PASS_ATTACHMENTS; k++) {
            MTLBlitPassSampleBufferAttachmentDescriptor *att = sbas[k];
            if (!att || !att.sampleBuffer) continue;
            if (att.startOfEncoderSampleIndex != MTLCounterDontSample ||
                att.endOfEncoderSampleIndex != MTLCounterDontSample)
                [_cb rdna4EnsureGfxSegment];
            id<RDNA4CounterSampleBufferInternal> csb = (id<RDNA4CounterSampleBufferInternal>)att.sampleBuffer;
            if (att.startOfEncoderSampleIndex != MTLCounterDontSample)
                [csb rdna4SampleOnCommandBuffer:_cb vkCommandBuffer:[_cb vk]
                                    sampleIndex:att.startOfEncoderSampleIndex barrier:NO
                                     stageFlags:VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT who:"blit-pass-start"];
            if (att.endOfEncoderSampleIndex != MTLCounterDontSample && _nCsbEnd < RDNA4CNT_MAX_PASS_ATTACHMENTS) {
                _csbEnd[_nCsbEnd] = csb;
                _csbEndIdx[_nCsbEnd] = att.endOfEncoderSampleIndex;
                _nCsbEnd++;
            }
        }
    }
    return self;
}
RDNA4_DNR(RDNA4BlitEncoder)
- (NSString *)label { return _lbl; }
- (void)setLabel:(NSString *)l { _lbl = [l copy]; }
- (NSUInteger)getType { return 3; }
- (void)copyFromTexture:(id)src sourceSlice:(NSUInteger)ss sourceLevel:(NSUInteger)sl sourceOrigin:(MTLOrigin)so sourceSize:(MTLSize)sz
               toBuffer:(id)dst destinationOffset:(NSUInteger)doff destinationBytesPerRow:(NSUInteger)bpr destinationBytesPerImage:(NSUInteger)bpi {
    if (_ended) { [_cb rdna4Fail:@"texture-to-buffer copy after endEncoding"]; return; }
    if ([_cb rdna4Error]) return;
    RDNA4LOGR("blit copyFromTexture toBuffer: slice %lu level %lu origin %lu,%lu,%lu size %lux%lux%lu offset %lu bpr %lu bpi %lu", (unsigned long)ss, (unsigned long)sl,
           (unsigned long)so.x, (unsigned long)so.y, (unsigned long)so.z, (unsigned long)sz.width, (unsigned long)sz.height, (unsigned long)sz.depth, (unsigned long)doff, (unsigned long)bpr, (unsigned long)bpi);
    if (![src isKindOfClass:[RDNA4Texture class]] || ![dst isKindOfClass:[RDNA4Buffer class]]) { [_cb rdna4Fail:@"blit copyFromTexture:toBuffer: bad classes"]; return; }
    if (rdna4nc_drop_write(dst, RDNA4NC_TEXTURE_BUFFER, "copyFromTexture:toBuffer:", "BlitCommandEncoder")) { [_cb rdna4Fail:@"copyFromTexture:toBuffer: destination is read-only"]; return; }
    RDNA4Texture *t = src; RDNA4Buffer *b = dst;
    if (![t rdna4IsTexel]) {
        [_cb rdna4EnsureGfxSegment];
        if ([_cb rdna4Error]) return;
    }
    [_cb rdna4RetainArgument:t]; [_cb rdna4RetainArgument:b];
    if (![t rdna4CopyAspect] || [t rdna4Samples] > 1) { [_cb rdna4Fail:@"blit copyFromTexture:toBuffer: a combined depth/stencil texture or a multisample texture cannot be copied to a buffer here"]; return; }   // bundle 10
    if (!rdna4_blit_region_ok(t, so, sz, sl, ss, "blit copyFromTexture:toBuffer:")) { [_cb rdna4Fail:@"blit copyFromTexture:toBuffer: region outside the texture level"]; return; }
    VkDeviceSize vkoff;
    if (!rdna4_blit_buffer_layout(t, b, sz, doff, &bpr, &bpi, &vkoff)) {
        [_cb rdna4Fail:@"blit copyFromTexture:toBuffer: invalid buffer range, stride or Vulkan offset"]; return;
    }
    if ([t rdna4IsTexel]) {
        [self copyFromBuffer:[t rdna4TexelBuffer] sourceOffset:[t bufferOffset] + so.x * [t bytesPerPixel]
            toBuffer:b destinationOffset:doff size:sz.width * [t bytesPerPixel]];
        return;
    }
    if (rdna4_argument_sampler_owners(b, NO) != nil) {
        NSRange argumentRange = NSMakeRange(0, 0);
        NSArray<NSValue *> *argumentRanges = rdna4_blit_texture_buffer_ranges(t, sz, doff, bpr, bpi,
                                                                               [b length], &argumentRange);
        if (!argumentRanges) {
            [_cb rdna4Fail:@"blit copyFromTexture:toBuffer: buffer layout overflows or exceeds the destination"];
            return;
        }
        if (argumentRanges.count) {
            // Texture contents are opaque to CPU argument scanning. A mapped
            // destination is refined from its final bytes; an unmapped destination
            // must conservatively retain the owners it had before this copy.
            RDNA4ArgumentWriteIntent *intent =
                rdna4_argument_sampler_intent_ranges(b, argumentRange, argumentRanges, nil, NO);
            if (!intent) {
                [_cb rdna4Fail:@"blit copyFromTexture:toBuffer: argument-write intent is invalid"];
                return;
            }
            [_cb rdna4ArgumentIntent:intent];
        }
    }
    rdna4_ios_use(_cb, t, YES, NO);
    if ([t rdna4BufLinear] && [[t buffer] isKindOfClass:[RDNA4Buffer class]] &&
        [(RDNA4Buffer *)[t buffer] rdna4ManagedHasDirty]) {
        (void)[_cb rdna4FlushManagedBuffer:(RDNA4Buffer *)[t buffer] endPass:nil];
        if ([_cb rdna4Error]) return;
    }
    if ([b rdna4ManagedHasDirty]) {
        (void)[_cb rdna4FlushManagedBuffer:b endPass:nil];
        if ([_cb rdna4Error]) return;
    }
    if ([_cb rdna4HasIOTouches]) {
        [_cb rdna4BufferTouch:b write:YES endPass:nil];
        if ([_cb rdna4Error]) return;
    }
    VkCommandBuffer cmd = [_cb rdna4TrackedVK];
    [_cb rdna4FlushPendingBarrierForTransferPreserveNative:NO];
    rdna4_tex_to(cmd, t, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    VkBufferImageCopy bic = rdna4_bic(t, vkoff, bpr, bpi, sl, ss, so, sz);
    vkCmdCopyImageToBuffer(cmd, [t vkImage], rdna4_use_layout(t, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL), [b vkBuffer], 1, &bic);
    [t rdna4SetLastWriterWasGfxAttachment:NO];
    [_cb rdna4NotePendingBarrier:GARNET_SEG_DIRTY_TRANSFER];
}
- (void)copyFromBuffer:(id)src sourceOffset:(NSUInteger)so sourceBytesPerRow:(NSUInteger)bpr sourceBytesPerImage:(NSUInteger)bpi sourceSize:(MTLSize)sz
             toTexture:(id)dst destinationSlice:(NSUInteger)ds destinationLevel:(NSUInteger)dl destinationOrigin:(MTLOrigin)dorg {
    if (_ended) { [_cb rdna4Fail:@"buffer-to-texture copy after endEncoding"]; return; }
    if ([_cb rdna4Error]) return;
    if (![src isKindOfClass:[RDNA4Buffer class]] || ![dst isKindOfClass:[RDNA4Texture class]]) { [_cb rdna4Fail:@"blit copyFromBuffer:toTexture: bad classes"]; return; }
    if (rdna4nc_drop_write(dst, RDNA4NC_BUFFER_TEXTURE, "copyFromBuffer:toTexture:", "BlitCommandEncoder")) { [_cb rdna4Fail:@"copyFromBuffer:toTexture: destination is read-only"]; return; }
    RDNA4Texture *t = dst;
    if (![t rdna4IsTexel]) {
        [_cb rdna4EnsureGfxSegment];
        if ([_cb rdna4Error]) return;
    }
    [_cb rdna4RetainArgument:src]; [_cb rdna4RetainArgument:t];
    if (![t rdna4CopyAspect] || [t rdna4Samples] > 1) { [_cb rdna4Fail:@"blit copyFromBuffer:toTexture: a combined depth/stencil texture or a multisample texture cannot be filled from a buffer here"]; return; }   // bundle 10
    if (!rdna4_blit_region_ok(t, dorg, sz, dl, ds, "blit copyFromBuffer:toTexture:")) { [_cb rdna4Fail:@"blit copyFromBuffer:toTexture: region outside the texture level"]; return; }
    VkDeviceSize vkoff;
    if (!rdna4_blit_buffer_layout(t, src, sz, so, &bpr, &bpi, &vkoff)) {
        [_cb rdna4Fail:@"blit copyFromBuffer:toTexture: invalid buffer range, stride or Vulkan offset"]; return;
    }
    if ([t rdna4IsTexel]) {
        [self copyFromBuffer:src sourceOffset:so toBuffer:[t rdna4TexelBuffer]
            destinationOffset:[t bufferOffset] + dorg.x * [t bytesPerPixel] size:sz.width * [t bytesPerPixel]];
        return;
    }
    if (![(RDNA4Buffer *)src rdna4Imported]) rdna4_blit_note_overwrite(_cb, t, dorg, sz, dl, ds);
    if ([(RDNA4Buffer *)src rdna4ManagedHasDirty]) {
        (void)[_cb rdna4FlushManagedBuffer:(RDNA4Buffer *)src endPass:nil];
        if ([_cb rdna4Error]) return;
    }
    if ([_cb rdna4HasIOTouches]) {
        [_cb rdna4BufferTouch:(RDNA4Buffer *)src write:NO endPass:nil];
        if ([_cb rdna4Error]) return;
    }
    const BOOL fullOverwrite = garnet_ios_blit_full_overwrite(
        0, [t rootResource] == t ? 1 : 0, [t textureType] == MTLTextureType3D ? 1 : 0,
        [t rdna4Levels], [t rdna4ImageLayers], (uint64_t)[t width], (uint64_t)[t height],
        (uint64_t)dl, (uint64_t)ds, (uint64_t)dorg.x, (uint64_t)dorg.y, (uint64_t)dorg.z,
        (uint64_t)sz.width, (uint64_t)sz.height, (uint64_t)sz.depth) != 0;
    rdna4_ios_usek(_cb, t, !fullOverwrite, YES, RDNA4DF_W_BLIT);
    if ([t rdna4BufLinear] && [[t buffer] isKindOfClass:[RDNA4Buffer class]] &&
        [(RDNA4Buffer *)[t buffer] rdna4ManagedHasDirty]) {
        (void)[_cb rdna4FlushManagedBuffer:(RDNA4Buffer *)[t buffer] endPass:nil];
        if ([_cb rdna4Error]) return;
    }
    VkCommandBuffer cmd = [_cb rdna4TrackedVK];
    [_cb rdna4FlushPendingBarrierForTransferPreserveNative:NO];
    rdna4_tex_to(cmd, t, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    VkBufferImageCopy bic = rdna4_bic(t, vkoff, bpr, bpi, dl, ds, dorg, sz);
    vkCmdCopyBufferToImage(cmd, [(RDNA4Buffer *)src vkBuffer], [t vkImage], rdna4_use_layout(t, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL), 1, &bic);
    [t rdna4SetLastWriterWasGfxAttachment:NO];
    [_cb rdna4NotePendingBarrier:GARNET_SEG_DIRTY_TRANSFER];
}
- (void)copyFromTexture:(id)src sourceSlice:(NSUInteger)ss sourceLevel:(NSUInteger)sl sourceOrigin:(MTLOrigin)so sourceSize:(MTLSize)sz
              toTexture:(id)dst destinationSlice:(NSUInteger)ds destinationLevel:(NSUInteger)dl destinationOrigin:(MTLOrigin)dorg {
    if (_ended) { [_cb rdna4Fail:@"texture copy after endEncoding"]; return; }
    if ([_cb rdna4Error]) return;
    if (![src isKindOfClass:[RDNA4Texture class]] || ![dst isKindOfClass:[RDNA4Texture class]]) { [_cb rdna4Fail:@"blit copyFromTexture:toTexture: bad classes"]; return; }
    if (rdna4nc_drop_write(dst, RDNA4NC_COPY_TEXTURE, "copyFromTexture:toTexture:", "BlitCommandEncoder")) { [_cb rdna4Fail:@"copyFromTexture:toTexture: destination is read-only"]; return; }
    RDNA4Texture *a = src, *b = dst;
    if (![a rdna4IsTexel] && ![b rdna4IsTexel]) {
        [_cb rdna4EnsureGfxSegment];
        if ([_cb rdna4Error]) return;
    }
    [_cb rdna4RetainArgument:a]; [_cb rdna4RetainArgument:b];
    if ([a rdna4Aspects] != [b rdna4Aspects] || [a rdna4Samples] != [b rdna4Samples] ||
        [a bytesPerPixel] != [b bytesPerPixel] || [a isCompressed] != [b isCompressed]) {
        [_cb rdna4Fail:@"blit copyFromTexture:toTexture: incompatible aspects, sample count, or texel size"];
        return;
    }
    BOOL a3 = [a textureType] == MTLTextureType3D, b3 = [b textureType] == MTLTextureType3D;
    MTLSize aCheckSz = (!a3 && b3) ? MTLSizeMake(sz.width, sz.height, 1) : sz;
    MTLSize bCheckSz = (a3 && !b3) ? MTLSizeMake(sz.width, sz.height, 1) : sz;
    if (!rdna4_blit_region_ok(a, so, aCheckSz, sl, ss, "blit copyFromTexture:toTexture: (source)") ||
        !rdna4_blit_region_ok(b, dorg, bCheckSz, dl, ds, "blit copyFromTexture:toTexture: (destination)")) {
        [_cb rdna4Fail:@"blit copyFromTexture:toTexture: region outside a texture level"]; return; }
    if ((!a3 && b3 && (!sz.depth || ss > [a rdna4Layers] || sz.depth > [a rdna4Layers] - ss)) ||
        (a3 && !b3 && (!sz.depth || ds > [b rdna4Layers] || sz.depth > [b rdna4Layers] - ds))) {
        [_cb rdna4Fail:@"blit copyFromTexture:toTexture: 2D/3D slice count exceeds target array layers"]; return; }
    if ([a rdna4IsTexel] || [b rdna4IsTexel]) {
        if (a.pixelFormat != b.pixelFormat) { [_cb rdna4Fail:@"texture-buffer copy requires identical pixel formats"]; return; }
        NSUInteger row = sz.width * [a bytesPerPixel];
        if ([a rdna4IsTexel]) {
            [self copyFromBuffer:[a rdna4TexelBuffer] sourceOffset:[a bufferOffset] + so.x * [a bytesPerPixel]
                sourceBytesPerRow:row sourceBytesPerImage:0 sourceSize:sz toTexture:b
                destinationSlice:ds destinationLevel:dl destinationOrigin:dorg];
        } else {
            [self copyFromTexture:a sourceSlice:ss sourceLevel:sl sourceOrigin:so sourceSize:sz
                toBuffer:[b rdna4TexelBuffer] destinationOffset:[b bufferOffset] + dorg.x * [b bytesPerPixel]
                destinationBytesPerRow:row destinationBytesPerImage:0];
        }
        return;
    }
    BOOL sameImage = [a vkImage] == [b vkImage];
    uint32_t sourceMip = [a rdna4MipLevel:sl], destinationMip = [b rdna4MipLevel:dl];
    uint32_t sourceSlice = [a rdna4Slice:ss], destinationSlice = [b rdna4Slice:ds];
    if (sameImage && sourceMip == destinationMip && sourceSlice == destinationSlice && so.x < dorg.x + sz.width && dorg.x < so.x + sz.width &&
        so.y < dorg.y + sz.height && dorg.y < so.y + sz.height && so.z < dorg.z + sz.depth && dorg.z < so.z + sz.depth) {
        [_cb rdna4Fail:@"blit copyFromTexture:toTexture: source and destination overlap"]; return;
    }
    rdna4_ios_use(_cb, a, YES, NO);
    if ([a rdna4BufLinear] && [[a buffer] isKindOfClass:[RDNA4Buffer class]] &&
        [(RDNA4Buffer *)[a buffer] rdna4ManagedHasDirty]) {
        (void)[_cb rdna4FlushManagedBuffer:(RDNA4Buffer *)[a buffer] endPass:nil];
        if ([_cb rdna4Error]) return;
    }
    IOSurfaceRef sourceSurface = [a rdna4UCSurface], destinationSurface = [b rdna4UCSurface];
    if (!sameImage && destinationSurface && (sourceSurface ? IOSurfaceGetID(sourceSurface) != IOSurfaceGetID(destinationSurface)
                                                          : ![a rdna4IsIOS]))
        rdna4_blit_note_overwrite(_cb, b, dorg, sz, dl, ds);
    const BOOL fullOverwrite = garnet_ios_blit_full_overwrite(
        sameImage ? 1 : 0, [b rootResource] == b ? 1 : 0, b3 ? 1 : 0,
        [b rdna4Levels], [b rdna4ImageLayers], (uint64_t)[b width], (uint64_t)[b height],
        (uint64_t)dl, (uint64_t)ds, (uint64_t)dorg.x, (uint64_t)dorg.y, (uint64_t)dorg.z,
        (uint64_t)sz.width, (uint64_t)sz.height, (uint64_t)sz.depth) != 0;
    rdna4_ios_usek(_cb, b, !fullOverwrite, YES, RDNA4DF_W_BLIT);
    if ([b rdna4BufLinear] && [[b buffer] isKindOfClass:[RDNA4Buffer class]] &&
        [(RDNA4Buffer *)[b buffer] rdna4ManagedHasDirty]) {
        (void)[_cb rdna4FlushManagedBuffer:(RDNA4Buffer *)[b buffer] endPass:nil];
        if ([_cb rdna4Error]) return;
    }
    VkCommandBuffer cmd = [_cb rdna4TrackedVK];
    [_cb rdna4FlushPendingBarrierForTransferPreserveNative:NO];
    VkImageLayout sourceLayout = rdna4_use_layout(a, sameImage ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    VkImageLayout destinationLayout = rdna4_use_layout(b, sameImage ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    rdna4_tex_to(cmd, a, sourceLayout);
    rdna4_tex_to(cmd, b, destinationLayout);
    const uint32_t srcLayerCount = (!a3 && b3) ? (uint32_t)sz.depth : 1u;
    const uint32_t dstLayerCount = (a3 && !b3) ? (uint32_t)sz.depth : 1u;
    VkImageCopy ic = { .srcSubresource = { [a rdna4Aspects], sourceMip, sourceSlice, srcLayerCount }, .srcOffset = { (int32_t)so.x, (int32_t)so.y, a3 ? (int32_t)so.z : 0 },
        .dstSubresource = { [b rdna4Aspects], destinationMip, destinationSlice, dstLayerCount }, .dstOffset = { (int32_t)dorg.x, (int32_t)dorg.y, b3 ? (int32_t)dorg.z : 0 },
        .extent = { (uint32_t)sz.width, (uint32_t)sz.height, (a3 || b3) ? (uint32_t)sz.depth : 1u } };
    vkCmdCopyImage(cmd, [a vkImage], sourceLayout, [b vkImage], destinationLayout, 1, &ic);
    [a rdna4SetLastWriterWasGfxAttachment:NO];
    [b rdna4SetLastWriterWasGfxAttachment:NO];
    [_cb rdna4NotePendingBarrier:GARNET_SEG_DIRTY_TRANSFER];
}
- (void)copyFromBuffer:(id)src sourceOffset:(NSUInteger)so toBuffer:(id)dst destinationOffset:(NSUInteger)doff size:(NSUInteger)size {
    if (_ended) { [_cb rdna4Fail:@"buffer copy after endEncoding"]; return; }
    if ([_cb rdna4Error]) return;
    if (![src isKindOfClass:[RDNA4Buffer class]] || ![dst isKindOfClass:[RDNA4Buffer class]]) { [_cb rdna4Fail:@"blit copyFromBuffer:toBuffer: bad classes"]; return; }
    if (rdna4nc_drop_write(dst, RDNA4NC_COPY_BUFFER, "copyFromBuffer:toBuffer:", "BlitCommandEncoder")) { [_cb rdna4Fail:@"copyFromBuffer:toBuffer: destination is read-only"]; return; }
    RDNA4Buffer *a = src, *b = dst;
    if (so > a.length || size > a.length - so || doff > b.length || size > b.length - doff || ((so | doff | size) & 3)) {
        [_cb rdna4Fail:@"blit buffer copy range or macOS alignment is invalid"]; return;
    }
    if (!size) return;
    VkDeviceSize srcOffset = [a rdna4VkOffset] + so, dstOffset = [b rdna4VkOffset] + doff;
    if ([a vkBuffer] == [b vkBuffer] && srcOffset < dstOffset + size && dstOffset < srcOffset + size) {
        [_cb rdna4Fail:@"blit buffer copy source and destination overlap"]; return;
    }
    if ([a rdna4Imported] && [b rdna4Imported]) {
        uintptr_t ap = (uintptr_t)a.contents + so, bp = (uintptr_t)b.contents + doff;
        if (ap < bp ? bp - ap < size : ap - bp < size) {
            [_cb rdna4Fail:@"blit buffer copy imported source and destination overlap"]; return;
        }
    }
    [_cb rdna4RetainArgument:src]; [_cb rdna4RetainArgument:dst];
    if (rdna4_argument_sampler_any_tracked() ||
        rdna4_argument_sampler_owners(a, NO) != nil ||
        rdna4_argument_sampler_owners(b, NO) != nil) {
        RDNA4ArgumentWriteIntent *copyIntent = rdna4_argument_sampler_copy(a, so, b, doff, size);
        if (!copyIntent) {
            [_cb rdna4Fail:@"blit buffer copy argument-write intent is invalid"];
            return;
        }
        [_cb rdna4ArgumentIntent:copyIntent];
    }
    if ([a rdna4ManagedHasDirty]) (void)[_cb rdna4FlushManagedBuffer:a endPass:nil];
    if ([b rdna4ManagedHasDirty]) (void)[_cb rdna4FlushManagedBuffer:b endPass:nil];
    if ([_cb rdna4Error]) return;
    uint64_t ao = 0, bo = 0;
    VkDeviceMemory am = [a rdna4NativeMemory:&ao], bm = [b rdna4NativeMemory:&bo];
    [_cb rdna4NativeRecord:(RDNA4NativeOp){ .src = am, .dst = bm,
        .srcOffset = ao <= UINT64_MAX - so ? ao + so : UINT64_MAX,
        .dstOffset = bo <= UINT64_MAX - doff ? bo + doff : UINT64_MAX, .size = size }];
    // Vulkan buffer copies allow the byte offsets introduced by an unaligned import.
    if ([_cb rdna4HasIOTouches]) {
        [_cb rdna4BufferTouch:a write:NO endPass:nil];
        [_cb rdna4BufferTouch:b write:YES endPass:nil];
        if ([_cb rdna4Error]) return;
    }
    [_cb rdna4FlushPendingBarrierForTransferPreserveNative:YES];
    VkBufferCopy bc = { srcOffset, dstOffset, size };
    vkCmdCopyBuffer([_cb rdna4BlitVK], [(RDNA4Buffer *)src vkBuffer], [(RDNA4Buffer *)dst vkBuffer], 1, &bc);
    [_cb rdna4NotePendingBarrier:GARNET_SEG_DIRTY_TRANSFER];
}
- (void)fillBuffer:(id)buf range:(NSRange)r value:(uint8_t)v {
    if (_ended) { [_cb rdna4Fail:@"buffer fill after endEncoding"]; return; }
    if ([_cb rdna4Error]) return;
    if (![buf isKindOfClass:[RDNA4Buffer class]]) { [_cb rdna4Fail:@"blit fillBuffer: bad class"]; return; }
    if (rdna4nc_drop_write(buf, RDNA4NC_FILL, "fillBuffer:", "BlitCommandEncoder")) { [_cb rdna4Fail:@"fillBuffer: destination is read-only"]; return; }
    if (r.location > [buf length] || r.length > [buf length] - r.location) {
        [_cb rdna4Fail:@"blit fillBuffer: range outside the buffer"]; return;
    }
    if (!r.length) return;
    [_cb rdna4RetainArgument:buf];
    if (rdna4_argument_sampler_owners(buf, NO) != nil)
        [_cb rdna4ArgumentWrite:buf range:r candidates:nil fillOnly:YES];
    if ([(RDNA4Buffer *)buf rdna4ManagedHasDirty]) {
        (void)[_cb rdna4FlushManagedBuffer:(RDNA4Buffer *)buf endPass:nil];
        if ([_cb rdna4Error]) return;
    }
    uint32_t w = v * 0x01010101u;
    uint64_t bo = 0; VkDeviceMemory bm = [(RDNA4Buffer *)buf rdna4NativeMemory:&bo];
    [_cb rdna4NativeRecord:(RDNA4NativeOp){ .dst = bm,
        .dstOffset = bo <= UINT64_MAX - r.location ? bo + r.location : UINT64_MAX,
        .size = r.length, .pattern = w, .fill = true }];
    VkDeviceSize dstOffset = [(RDNA4Buffer *)buf rdna4VkOffset] + r.location;
    NSUInteger head = MIN(r.length, (4 - (dstOffset & 3)) & 3);
    NSUInteger tail = (r.length - head) & 3, middle = r.length - head - tail;
    RDNA4Buffer *edge = nil; NSUInteger offset = 0;
    // Metal accepts byte ranges; Vulkan fill only accepts whole aligned words.
    if ((head || tail) && ![_cb rdna4Bytes:&w length:sizeof w buffer:&edge offset:&offset]) return;
    if ([_cb rdna4HasIOTouches]) {
        [_cb rdna4BufferTouch:(RDNA4Buffer *)buf write:YES endPass:nil];
        if ([_cb rdna4Error]) return;
    }
    [_cb rdna4FlushPendingBarrierForTransferPreserveNative:(head == 0 && tail == 0)];
    if (middle) vkCmdFillBuffer([_cb rdna4BlitVK], [(RDNA4Buffer *)buf vkBuffer], dstOffset + head, middle, w);
    VkBufferCopy edges[2]; uint32_t count = 0;
    if (head) edges[count++] = (VkBufferCopy){ [edge rdna4VkOffset] + offset, dstOffset, head };
    if (tail) edges[count++] = (VkBufferCopy){ [edge rdna4VkOffset] + offset, dstOffset + head + middle, tail };
    if (count) vkCmdCopyBuffer([_cb rdna4TrackedVK], [edge vkBuffer], [(RDNA4Buffer *)buf vkBuffer], count, edges);
    [_cb rdna4NotePendingBarrier:GARNET_SEG_DIRTY_TRANSFER];
}
- (void)updateFence:(id)f {
    if (_ended) { [_cb rdna4Fail:@"blit updateFence after endEncoding"]; return; }
    if ([_cb rdna4Error]) return;
    [_cb rdna4UpdateFence:f];
}
- (void)waitForFence:(id)f {
    if (_ended) { [_cb rdna4Fail:@"blit waitForFence after endEncoding"]; return; }
    if ([_cb rdna4Error]) return;
    [_cb rdna4WaitForFence:f];
}
- (void)sampleCountersInBuffer:(id<MTLCounterSampleBuffer>)sampleBuffer
                 atSampleIndex:(NSUInteger)sampleIndex
                   withBarrier:(BOOL)barrier {
    if (_ended) { [_cb rdna4Fail:@"blit sampleCountersInBuffer after endEncoding"]; return; }
    if ([_cb rdna4Error]) return;
    NSString *why = nil;
    id<RDNA4CounterSampleBufferInternal> csb = rdna4_counter_buffer_check(sampleBuffer, [_cb device], sampleIndex, YES, &why);
    if (!csb) {
        [_cb rdna4Fail:[NSString stringWithFormat:@"blit sampleCountersInBuffer: %@", why ?: @"invalid"]];
        return;
    }
    // Use [_cb vk] (not rdna4BlitVK) so the native blit fast path cannot bypass timestamp writes.
    [_cb rdna4EnsureGfxSegment];
    if ([_cb rdna4Error]) return;
    [csb rdna4SampleOnCommandBuffer:_cb vkCommandBuffer:[_cb vk] sampleIndex:sampleIndex barrier:barrier
                         stageFlags:(barrier ? VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT : VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT)
                                who:"blit"];
}
- (void)resolveCounters:(id<MTLCounterSampleBuffer>)sampleBuffer
                inRange:(NSRange)range
      destinationBuffer:(id<MTLBuffer>)destinationBuffer
      destinationOffset:(NSUInteger)destinationOffset {
    if (_ended) { [_cb rdna4Fail:@"blit resolveCounters after endEncoding"]; return; }
    if ([_cb rdna4Error]) return;
    NSString *why = nil;
    id<RDNA4CounterSampleBufferInternal> csb = rdna4_counter_buffer_check(sampleBuffer, [_cb device], 0, NO, &why);
    if (!csb) {
        [_cb rdna4Fail:[NSString stringWithFormat:@"blit resolveCounters: %@", why ?: @"invalid"]];
        return;
    }
    if (!rdna4cnt_range_ok((uint64_t)[csb sampleCount], (uint64_t)range.location, (uint64_t)range.length)) {
        [_cb rdna4Fail:@"blit resolveCounters: range out of bounds"];
        return;
    }
    if (![destinationBuffer isKindOfClass:[RDNA4Buffer class]] || [(RDNA4Buffer *)destinationBuffer device] != [_cb device]) {
        [_cb rdna4Fail:@"blit resolveCounters: destinationBuffer is invalid"];
        return;
    }
    if (rdna4nc_drop_write(destinationBuffer, RDNA4NC_COPY_BUFFER, "resolveCounters:", "BlitCommandEncoder")) {
        [_cb rdna4Fail:@"blit resolveCounters: destination is read-only"];
        return;
    }
    RDNA4Buffer *dst = (RDNA4Buffer *)destinationBuffer;
    const uint64_t bytes = (uint64_t)range.length * sizeof(uint64_t);
    if ((destinationOffset & 3u) || !rdna4_buffer_range(dst.length, destinationOffset, bytes)) {
        [_cb rdna4Fail:@"blit resolveCounters: destinationBuffer range or alignment is invalid"];
        return;
    }
    [_cb rdna4RetainEncoded:csb];
    [_cb rdna4RetainEncoded:dst];
    if (rdna4_argument_sampler_owners(dst, NO) != nil)
        [_cb rdna4ArgumentWrite:dst range:NSMakeRange(destinationOffset, (NSUInteger)bytes) candidates:nil fillOnly:YES];
    NSError *queueErr = nil;
    if (![_cb rdna4EncodeOrderedHostAction:^BOOL(NSError **actionErr) {
        uint64_t *tmp = (uint64_t *)malloc((size_t)bytes);
        if (!tmp) {
            if (actionErr) *actionErr = rdna4_err(66, @"blit resolveCounters: out of memory");
            return NO;
        }
        BOOL ok = [csb rdna4ResolveRange:range intoBytes:tmp error:actionErr];
        if (ok) {
            if ([dst contents]) {
                memcpy((uint8_t *)[dst contents] + destinationOffset, tmp, (size_t)bytes);
                if ([dst rdna4ManagedDual])
                    [dst didModifyRange:NSMakeRange(destinationOffset, (NSUInteger)bytes)];
            } else {
                RDNA4Buffer *stg = [[RDNA4Buffer alloc] initWithDevice:[dst device]
                                                                length:(NSUInteger)bytes
                                                               options:MTLResourceStorageModeShared
                                                                 error:actionErr];
                if (!stg || ![stg contents]) {
                    if (actionErr && !*actionErr) *actionErr = rdna4_err(66, @"blit resolveCounters: staging buffer allocation failed");
                    ok = NO;
                } else {
                    memcpy([stg contents], tmp, (size_t)bytes);
                    BOOL unresolved = NO;
                    ok = rdna4_oneshot(actionErr, ^(VkCommandBuffer cmd) {
                        VkBufferCopy bc = { [stg rdna4VkOffset], [dst rdna4VkOffset] + destinationOffset, bytes };
                        vkCmdCopyBuffer(cmd, [stg vkBuffer], [dst vkBuffer], 1u, &bc);
                        rdna4_full_barrier(cmd);
                    }, &unresolved);
                    if (unresolved) {
                        (void)CFBridgingRetain(stg);
                        (void)CFBridgingRetain(dst);
                    }
                }
            }
        }
        free(tmp);
        return ok;
    } error:&queueErr]) {
        if (![_cb rdna4Error]) [_cb rdna4Fail:queueErr.localizedDescription ?: @"blit resolveCounters failed"];
    }
}
RDNA4_ENCODER_SHARED
// m11h9: a box-filtered chain, level L-1 -> L with vkCmdBlitImage (linear filter when RADV can filter the format, else nearest) inside one GENERAL-layout image (source and
// destination are different levels, so the regions never overlap); each blit is ordered after the previous by a full memory barrier.
- (void)generateMipmapsForTexture:(id)tex {
    if (![tex isKindOfClass:[RDNA4Texture class]]) { [_cb rdna4Fail:@"blit generateMipmapsForTexture: bad class"]; return; }
    if (rdna4nc_drop_write(tex, RDNA4NC_MIPMAPS, "generateMipmapsForTexture:", "BlitCommandEncoder")) { [_cb rdna4Fail:@"generateMipmapsForTexture: destination is read-only"]; return; }
    RDNA4Texture *t = tex; uint32_t nl = (uint32_t)[t mipmapLevelCount];
    if ([t rdna4IsDS] || [t rdna4Samples] > 1 || [t isCompressed]) { [_cb rdna4Fail:@"blit generateMipmapsForTexture: depth/stencil, multisample and compressed textures cannot be mip-mapped here"]; return; }   // bundle 10
    if (nl <= 1) { RDNA4_ONCE("generateMipmapsForTexture: the texture has a single level; nothing to generate"); return; }
    VkFormatProperties fp = {0}; vkGetPhysicalDeviceFormatProperties(RDNA4R.pd, [t vkFormat], &fp);
    if ((fp.optimalTilingFeatures & (VK_FORMAT_FEATURE_BLIT_SRC_BIT | VK_FORMAT_FEATURE_BLIT_DST_BIT)) != (VK_FORMAT_FEATURE_BLIT_SRC_BIT | VK_FORMAT_FEATURE_BLIT_DST_BIT)) {
        [_cb rdna4Fail:[NSString stringWithFormat:@"generateMipmapsForTexture: vk format %d cannot be blitted on RADV (features 0x%x)", [t vkFormat], fp.optimalTilingFeatures]]; return; }
    VkFilter fl = (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT) ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
    [_cb rdna4EnsureGfxSegment];
    if ([_cb rdna4Error]) return;
    [_cb rdna4RetainArgument:t];
    VkCommandBuffer cmd = [_cb rdna4TrackedVK];
    [_cb rdna4FlushPendingBarrierForTransferPreserveNative:NO];
    rdna4_tex_to(cmd, t, VK_IMAGE_LAYOUT_GENERAL);
    [t rdna4SetLastWriterWasGfxAttachment:NO];
    for (uint32_t L = 1; L < nl; L++) {
        if (L > 1) rdna4_transfer_barrier(cmd);
        int32_t sw = (int32_t)MAX((NSUInteger)1, [t width] >> (L - 1)), sh = (int32_t)MAX((NSUInteger)1, [t height] >> (L - 1)), sd = (int32_t)MAX((NSUInteger)1, [t depth] >> (L - 1));
        int32_t dw = (int32_t)MAX((NSUInteger)1, [t width] >> L), dh = (int32_t)MAX((NSUInteger)1, [t height] >> L), dd = (int32_t)MAX((NSUInteger)1, [t depth] >> L);
        VkImageBlit bl = { .srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, [t rdna4MipLevel:L - 1], [t rdna4Slice:0], [t rdna4Layers] }, .srcOffsets = { { 0, 0, 0 }, { sw, sh, sd } },
                           .dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, [t rdna4MipLevel:L], [t rdna4Slice:0], [t rdna4Layers] }, .dstOffsets = { { 0, 0, 0 }, { dw, dh, dd } } };
        vkCmdBlitImage(cmd, [t vkImage], VK_IMAGE_LAYOUT_GENERAL, [t vkImage], VK_IMAGE_LAYOUT_GENERAL, 1, &bl, fl);
    }
    [_cb rdna4NotePendingBarrier:GARNET_SEG_DIRTY_TRANSFER];
    RDNA4LOG("blit generateMipmapsForTexture: %u levels of %lux%lux%lu (vk format %d, %s filter)", nl, (unsigned long)[t width], (unsigned long)[t height], (unsigned long)[t depth], [t vkFormat], fl == VK_FILTER_LINEAR ? "linear" : "nearest");
}
- (void)copyFromTexture:(id)src sourceSlice:(NSUInteger)ss sourceLevel:(NSUInteger)sl toTexture:(id)dst
      destinationSlice:(NSUInteger)ds destinationLevel:(NSUInteger)dl sliceCount:(NSUInteger)sc levelCount:(NSUInteger)lc {
    if (_ended) { [_cb rdna4Fail:@"texture copy after endEncoding"]; return; }
    if ([_cb rdna4Error]) return;
    if (![src isKindOfClass:[RDNA4Texture class]] || ![dst isKindOfClass:[RDNA4Texture class]]) {
        [_cb rdna4Fail:@"blit texture range copy: bad classes"]; return;
    }
    RDNA4Texture *a = src, *b = dst;
    NSUInteger al = [a mipmapLevelCount], bl = [b mipmapLevelCount], as = [a rdna4Layers], bs = [b rdna4Layers];
    if (a.pixelFormat != b.pixelFormat || [a rdna4Samples] != [b rdna4Samples]) {
        [_cb rdna4Fail:@"blit texture range copy: pixel format or sample count differs"]; return;
    }
    if (sl > al || lc > al - sl || dl > bl || lc > bl - dl || ss > as || sc > as - ss || ds > bs || sc > bs - ds) {
        [_cb rdna4Fail:@"blit texture range copy: mip or slice range outside a texture"]; return;
    }
    if (!sc || !lc) return;
    if (MAX((NSUInteger)1, a.width >> sl) != MAX((NSUInteger)1, b.width >> dl) ||
        MAX((NSUInteger)1, a.height >> sl) != MAX((NSUInteger)1, b.height >> dl) ||
        MAX((NSUInteger)1, a.depth >> sl) != MAX((NSUInteger)1, b.depth >> dl)) {
        [_cb rdna4Fail:@"blit texture range copy: starting mip dimensions differ"]; return;
    }
    uint32_t sourceMip = [a rdna4MipLevel:sl], destinationMip = [b rdna4MipLevel:dl];
    uint32_t sourceSlice = [a rdna4Slice:ss], destinationSlice = [b rdna4Slice:ds];
    if ([a vkImage] == [b vkImage] && sourceSlice < destinationSlice + sc && destinationSlice < sourceSlice + sc &&
        sourceMip < destinationMip + lc && destinationMip < sourceMip + lc) {
        [_cb rdna4Fail:@"blit texture range copy: source and destination overlap"]; return;
    }
    for (NSUInteger level = 0; level < lc; ++level) {
        MTLSize size = MTLSizeMake(MAX((NSUInteger)1, a.width >> (sl + level)),
            MAX((NSUInteger)1, a.height >> (sl + level)), MAX((NSUInteger)1, a.depth >> (sl + level)));
        for (NSUInteger slice = 0; slice < sc; ++slice)
            [self copyFromTexture:a sourceSlice:ss + slice sourceLevel:sl + level sourceOrigin:MTLOriginMake(0,0,0) sourceSize:size
                toTexture:b destinationSlice:ds + slice destinationLevel:dl + level destinationOrigin:MTLOriginMake(0,0,0)];
    }
}
- (void)copyFromTexture:(id)src toTexture:(id)dst {
    if (![src isKindOfClass:[RDNA4Texture class]] || ![dst isKindOfClass:[RDNA4Texture class]]) {
        [_cb rdna4Fail:@"blit copyFromTexture:toTexture: bad classes"]; return;
    }
    RDNA4Texture *a = src, *b = dst;
    NSUInteger sl = 0, dl = 0;
    BOOL matched = NO;
    for (NSUInteger level = 0; level < a.mipmapLevelCount; ++level) {
        if (MAX((NSUInteger)1, a.width >> level) == b.width && MAX((NSUInteger)1, a.height >> level) == b.height &&
            MAX((NSUInteger)1, a.depth >> level) == b.depth) { sl = level; matched = YES; break; }
    }
    if (!matched) for (NSUInteger level = 1; level < b.mipmapLevelCount; ++level) {
        if (MAX((NSUInteger)1, b.width >> level) == a.width && MAX((NSUInteger)1, b.height >> level) == a.height &&
            MAX((NSUInteger)1, b.depth >> level) == a.depth) { dl = level; matched = YES; break; }
    }
    if (!matched) { [_cb rdna4Fail:@"blit copyFromTexture:toTexture: no mip matches the smaller texture"]; return; }
    [self copyFromTexture:a sourceSlice:0 sourceLevel:sl toTexture:b destinationSlice:0 destinationLevel:dl
        sliceCount:MIN([a rdna4Layers], [b rdna4Layers]) levelCount:MIN(a.mipmapLevelCount - sl, b.mipmapLevelCount - dl)];
}
// the MTLBlitOption variants: option 0 (none) = the plain call; PVRTC row-linear options are not supported
- (void)copyFromTexture:(id)src sourceSlice:(NSUInteger)ss sourceLevel:(NSUInteger)sl sourceOrigin:(MTLOrigin)so sourceSize:(MTLSize)sz
               toBuffer:(id)dst destinationOffset:(NSUInteger)doff destinationBytesPerRow:(NSUInteger)bpr destinationBytesPerImage:(NSUInteger)bpi options:(NSUInteger)o {
    if (o) { [_cb rdna4Fail:@"blit copyFromTexture:toBuffer:options: blit options are not supported"]; return; }
    [self copyFromTexture:src sourceSlice:ss sourceLevel:sl sourceOrigin:so sourceSize:sz toBuffer:dst destinationOffset:doff destinationBytesPerRow:bpr destinationBytesPerImage:bpi];
}
- (void)copyFromBuffer:(id)src sourceOffset:(NSUInteger)so sourceBytesPerRow:(NSUInteger)bpr sourceBytesPerImage:(NSUInteger)bpi sourceSize:(MTLSize)sz
             toTexture:(id)dst destinationSlice:(NSUInteger)ds destinationLevel:(NSUInteger)dl destinationOrigin:(MTLOrigin)dorg options:(NSUInteger)o {
    if (o) { [_cb rdna4Fail:@"blit copyFromBuffer:toTexture:options: blit options are not supported"]; return; }
    [self copyFromBuffer:src sourceOffset:so sourceBytesPerRow:bpr sourceBytesPerImage:bpi sourceSize:sz toTexture:dst destinationSlice:ds destinationLevel:dl destinationOrigin:dorg];
}
- (void)copyFromTexture:(id)src sourceSlice:(NSUInteger)ss sourceLevel:(NSUInteger)sl sourceOrigin:(MTLOrigin)so sourceSize:(MTLSize)sz
              toTexture:(id)dst destinationSlice:(NSUInteger)ds destinationLevel:(NSUInteger)dl destinationOrigin:(MTLOrigin)dorg options:(NSUInteger)o {
    if (o) { [_cb rdna4Fail:@"blit copyFromTexture:toTexture:options: blit options are not supported"]; return; }
    [self copyFromTexture:src sourceSlice:ss sourceLevel:sl sourceOrigin:so sourceSize:sz toTexture:dst destinationSlice:ds destinationLevel:dl destinationOrigin:dorg];
}
- (void)synchronizeResource:(id)r {
    if (_ended || [_cb rdna4Error]) return;
    if ([r isKindOfClass:[RDNA4Texture class]] && [(RDNA4Texture *)r rdna4VramSurfCached]) {
        [_cb rdna4EnsureGfxSegment];
        if ([_cb rdna4Error]) return;
        RDNA4Texture *t = [(RDNA4Texture *)r rootResource];
        (void)[_cb rdna4IOFirstTouch:t];
        if ([t layout] != VK_IMAGE_LAYOUT_UNDEFINED) {
            rdna4_full_barrier([_cb vk]);
            if (rdna4_ios_writeback_ex([_cb vk], t, YES)) {
                [_cb rdna4NoteHostWriteback:t];
                [_cb rdna4IOUnwrite:t];
            }
            rdna4_full_barrier([_cb vk]);
            [_cb rdna4NoteFullBarrier];
        }
    } else {
        if ([_cb rdna4HasIOTouches]) {
            [_cb rdna4SyncResourceNow:r];
            if ([_cb rdna4Error]) return;
        }
        RDNA4Buffer *mb = nil;
        if ([r isKindOfClass:[RDNA4Buffer class]]) mb = (RDNA4Buffer *)r;
        else if ([r isKindOfClass:[RDNA4Texture class]]) {
            id tb = [(RDNA4Texture *)r buffer];
            if ([tb isKindOfClass:[RDNA4Buffer class]]) mb = (RDNA4Buffer *)tb;
        }
        if (mb && [mb rdna4ManagedDual]) {
            [_cb rdna4SyncManagedBufferToHost:mb];
        }
    }
}
- (void)synchronizeTexture:(id)t slice:(NSUInteger)s level:(NSUInteger)l { (void)s; (void)l; [self synchronizeResource:t]; }
- (void)pushDebugGroup:(NSString *)s { (void)s; }
- (void)popDebugGroup {}
- (void)endEncoding {
    if (_ended) return;
    _ended = YES;
    if (_nCsbEnd) {
        [_cb rdna4FlushPendingBarrierForAll];
        BOOL cbOk = ![_cb rdna4Error];
        for (uint32_t k = 0; k < _nCsbEnd; k++) {
            if (cbOk && _csbEnd[k] && _csbEndIdx[k] != MTLCounterDontSample)
                [_csbEnd[k] rdna4SampleOnCommandBuffer:_cb vkCommandBuffer:[_cb vk]
                                           sampleIndex:_csbEndIdx[k] barrier:NO
                                            stageFlags:VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT
                                                   who:"blit-pass-end"];
            _csbEnd[k] = nil;
        }
        _nCsbEnd = 0u;
    }
    [_cb rdna4ArgumentCheckpoint];
    RDNA4LOG("RDNA4BlitEncoder endEncoding");
    [super endEncoding];
}
@end

