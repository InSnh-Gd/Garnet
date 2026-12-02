/*
 * garnet_compute_blit_encoder.m - Production RDNA4ComputeEncoder (ABI v4 Set-0
 * binding, gm_wmma_dispatch_hook, O(1) buffer-only residency fast path, Private
 * indirect dispatch, ICB execute) and RDNA4BlitEncoder (full buffer/texture copies,
 * mipmap generation chain, real VRAM->GTT synchronizeResource:, and fail-closed
 * read-only NoCopy destination rejection).
 */
#include "garnet_metal_internal.h"
#include "garnet_commands_internal.h"
#include "garnet_pipelines_internal.h"

@implementation RDNA4ComputeEncoder

+ (void)load {
    const char *n[] = { "MTLComputeCommandEncoder", "MTLCommandEncoder" };
    rdna4_add_protocols(self, n, 2u, "RDNA4ComputeEncoder");
}

- (instancetype)initWithCB:(RDNA4CommandBuffer *)cb {
    self = [super init];
    if (!self) return nil;
    _cb = cb;
    _dev = cb ? [cb device] : nil;
    _set0Dirty = YES;
    if (cb && [cb rdna4EnsureRecording]) _cmd = [cb vk];
    return self;
}

- (instancetype)initWithCommandBuffer:(RDNA4CommandBuffer *)cb dispatchType:(MTLDispatchType)dispatchType {
    (void)dispatchType;
    return [self initWithCB:cb];
}

- (void)rdna4OwnResource:(id)object kind:(uint32_t)kind fragment:(BOOL)fragment index:(NSUInteger)index {
    (void)kind; (void)fragment; (void)index;
    if (object) [_cb rdna4Retain:object];
}

- (void)rdna4SnapshotResources {}
- (void)rdna4ResetComputeCache { _set0Dirty = YES; }

- (void)rdna4SetV4DirectArguments:(const rdna4mtl4_arguments *)args {
    if (!args) return;
    for (uint32_t i = 0; i < args->buffers && i < GM_STAGE_MAX_BUFS; ++i) {
        rdna4mtl4_binding bnd = {0};
        if (rdna4mtl4_argument_read(args, RDNA4MTL4_ADDRESS, i, &bnd) && bnd.value != 0ull &&
            (bnd.kind == RDNA4MTL4_ADDRESS || bnd.kind == RDNA4MTL4_ADDRESS_STRIDED || bnd.kind == RDNA4MTL4_BUFFER_RESOURCE)) {
            _slots.bufs[i].gpu_va = bnd.value;
            _slots.bufs[i].offset = 0ull;
            _slots.buf_mask |= (1u << i);
            _set0Dirty = YES;
        }
    }
    for (uint32_t i = 0; i < args->textures && i < GM_STAGE_MAX_TEXS; ++i) {
        rdna4mtl4_binding bnd = {0};
        if (rdna4mtl4_argument_read(args, RDNA4MTL4_TEXTURE, i, &bnd) &&
            bnd.kind == RDNA4MTL4_TEXTURE && bnd.value != 0ull) {
            RDNA4Texture *t = rdna4_v4_lookup_texture(bnd.value, _dev);
            if (t) [self setTexture:(id<MTLTexture>)t atIndex:i];
        }
    }
    for (uint32_t i = 0; i < args->samplers && i < GM_STAGE_MAX_SAMPS; ++i) {
        rdna4mtl4_binding bnd = {0};
        if (rdna4mtl4_argument_read(args, RDNA4MTL4_SAMPLER, i, &bnd) &&
            bnd.kind == RDNA4MTL4_SAMPLER && bnd.value != 0ull) {
            RDNA4SamplerState *s = rdna4_v4_lookup_sampler(bnd.value, _dev);
            if (s) [self setSamplerState:(id<MTLSamplerState>)s atIndex:i];
        }
    }
}

- (id)device { return _dev; }

- (void)setComputePipelineState:(id<MTLComputePipelineState>)pso {
    RDNA4ComputePipelineState *next = [pso isKindOfClass:RDNA4ComputePipelineState.class]
                                    ? (RDNA4ComputePipelineState *)pso : nil;
    if (next != _pso) _set0Dirty = YES;
    _pso = next;
    if (_pso) [_cb rdna4Retain:_pso];
}

- (void)setBuffer:(id<MTLBuffer>)buf offset:(NSUInteger)off atIndex:(NSUInteger)idx {
    RDNA4Buffer *b = [buf isKindOfClass:RDNA4Buffer.class] ? (RDNA4Buffer *)buf : nil;
    if (b) {
        [_cb rdna4Retain:b];
        [b rdna4NotePreEncodeWrite:YES optimalTex:NO];
        [_cb rdna4TouchManaged:b];
    }
    rdna4_stage_set_buf(&_slots, (uint32_t)idx, b, (uint64_t)off);
    _set0Dirty = YES;
}

- (void)setBuffers:(const id<MTLBuffer> *)bufs offsets:(const NSUInteger *)offs withRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; ++i) {
        [self setBuffer:bufs ? bufs[i] : nil offset:offs ? offs[i] : 0 atIndex:range.location + i];
    }
}

- (void)setBufferOffset:(NSUInteger)off atIndex:(NSUInteger)idx {
    if (idx < GM_STAGE_MAX_BUFS) {
        if (_slots.bufs[idx].offset != (uint64_t)off) {
            _slots.bufs[idx].offset = (uint64_t)off;
            _set0Dirty = YES;
        }
    }
}

- (void)setBytes:(const void *)bytes length:(NSUInteger)len atIndex:(NSUInteger)idx {
    RDNA4Buffer *b = nil;
    NSUInteger off = 0;
    if ([_cb rdna4Bytes:bytes length:len buffer:&b offset:&off]) {
        [self setBuffer:b offset:off atIndex:idx];
    }
}

- (void)setTexture:(id<MTLTexture>)tex atIndex:(NSUInteger)idx {
    if (idx >= GM_STAGE_MAX_TEXS) return;
    RDNA4Texture *t = [tex isKindOfClass:RDNA4Texture.class] ? (RDNA4Texture *)tex : nil;
    if (t) {
        [_cb rdna4Retain:t];
        if (t->_usage & MTLTextureUsageShaderWrite) {
            [_cb rdna4IOWritten:t];
            rdna4_tex_to_compute(_cmd, t, VK_IMAGE_LAYOUT_GENERAL);
        } else {
            rdna4_tex_to_compute(_cmd, t, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        }
    }
    uint64_t rid = t ? rdna4_v4_texture_resource_id(t) : 0ull;
    _slots.tex_res_ids[idx] = rid;
    if (idx < 64u) {
        if (rid) _slots.tex_mask_lo |= (1ull << idx);
        else _slots.tex_mask_lo &= ~(1ull << idx);
    } else {
        if (rid) _slots.tex_mask_hi |= (1ull << (idx - 64u));
        else _slots.tex_mask_hi &= ~(1ull << (idx - 64u));
    }
    _set0Dirty = YES;
}

- (void)setTextures:(const id<MTLTexture> *)texs withRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; ++i) {
        [self setTexture:texs ? texs[i] : nil atIndex:range.location + i];
    }
}

- (void)setSamplerState:(id<MTLSamplerState>)samp atIndex:(NSUInteger)idx {
    if (idx >= GM_STAGE_MAX_SAMPS) return;
    RDNA4SamplerState *s = [samp isKindOfClass:RDNA4SamplerState.class] ? (RDNA4SamplerState *)samp : nil;
    if (s) [_cb rdna4Retain:s];
    uint64_t rid = s ? s->_v4ResId : 0ull;
    _slots.samp_res_ids[idx] = rid;
    if (rid) _slots.samp_mask |= (1u << idx);
    else _slots.samp_mask &= ~(1u << idx);
    _set0Dirty = YES;
}

- (void)setSamplerStates:(const id<MTLSamplerState> *)samps withRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; ++i) {
        [self setSamplerState:samps ? samps[i] : nil atIndex:range.location + i];
    }
}

- (void)setThreadgroupMemoryLength:(NSUInteger)length atIndex:(NSUInteger)idx {
    if (idx < 32u) {
        _tgMemLen[idx] = (uint32_t)length;
        _slots.tg_lengths[idx] = (uint32_t)length;
        if (idx + 1u > _slots.tg_count) _slots.tg_count = (uint32_t)(idx + 1u);
    }
}

- (void)setStageInRegion:(MTLRegion)region { (void)region; }
- (void)setImageblockWidth:(NSUInteger)width height:(NSUInteger)height { (void)width; (void)height; }

- (BOOL)rdna4PrepareComputeDispatch {
    if (!_pso || !_cb || _cmd == VK_NULL_HANDLE) return NO;
    /* P0 MLX residency fast path: O(1) ZERO-alloc skip when residency sets hold only buffers! */
    if ([_cb rdna4ResidencyNeedsPerDispatchScan]) {
        NSSet *declared = [_cb rdna4ResidencyDeclaredResources];
        for (id res in declared) {
            if ([res isKindOfClass:RDNA4Texture.class]) {
                rdna4_tex_to_compute(_cmd, (RDNA4Texture *)res, VK_IMAGE_LAYOUT_GENERAL);
            }
        }
    }

    /* Derive actual shader-writable storage slot mask so read-only NoCopy input buffers
     * are allowed while read-only NoCopy storage-write targets fail closed. */
    uint32_t writeMask = 0u;
    if (_pso->_bind && _pso->_bind->_plan.nset0 > 0u) {
        const rdna4x_v4_bind_plan_t *pl = &_pso->_bind->_plan;
        for (uint32_t i = 0u; i < pl->nset0; ++i) {
            if (pl->set0[i].vk_type == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER &&
                pl->set0[i].slot_index < GM_STAGE_MAX_BUFS) {
                writeMask |= (1u << pl->set0[i].slot_index);
            }
        }
    }
    uint32_t roMask = 0u;
    for (uint32_t i = 0u; i < GM_STAGE_MAX_BUFS; ++i) {
        if (((_slots.buf_mask >> i) & 1u) && _slots.bufs[i].read_only) roMask |= (1u << i);
    }
    if (rdna4nc_stage_writes(writeMask, roMask)) {
        if (gm_stage_has_readonly_write(&_slots, writeMask)) {
            [_cb rdna4Fail:rdna4_err(62, @"read-only NoCopy compute buffer write rejected")];
            return NO;
        }
    }

    if (gm_stage_sync_backing_gen(&_slots, NULL, 0u)) _set0Dirty = YES;
    if (_set0Dirty && _pso->_bind && [_pso vkLayout] != VK_NULL_HANDLE) {
        rdna4x_v4_stage_inputs_t cin;
        gm_pack_v4_stage_inputs(&_slots, 0ull, 0ull, 0ull, &cin);
        gm_v4_bind_stage_set0(_cmd, VK_PIPELINE_BIND_POINT_COMPUTE, RDNA4X_V4_STAGE_KERNEL,
                              [_pso vkLayout], &_pso->_bind->_plan, &_slots, &cin);
        _set0Dirty = NO;
    }
    return YES;
}

- (void)dispatchThreadgroups:(MTLSize)grid threadsPerThreadgroup:(MTLSize)local {
    if (![self rdna4PrepareComputeDispatch]) return;
    uint32_t g[3] = { (uint32_t)(grid.width ?: 1), (uint32_t)(grid.height ?: 1), (uint32_t)(grid.depth ?: 1) };
    uint32_t l[3] = { (uint32_t)(local.width ?: 1), (uint32_t)(local.height ?: 1), (uint32_t)(local.depth ?: 1) };
    _local[0] = l[0]; _local[1] = l[1]; _local[2] = l[2];

    uint32_t writeMask = 0u;
    if (_pso->_bind && _pso->_bind->_plan.nset0 > 0u) {
        const rdna4x_v4_bind_plan_t *pl = &_pso->_bind->_plan;
        for (uint32_t i = 0u; i < pl->nset0; ++i) {
            if (pl->set0[i].vk_type == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER &&
                pl->set0[i].slot_index < GM_STAGE_MAX_BUFS) {
                writeMask |= (1u << pl->set0[i].slot_index);
            }
        }
    }
    bool usedWmma = false;
    _cb->_core.segment_work_mask &= ~GARNET_SEG_DIRTY_MANAGED_SYNC;
    gm_compute_record_dispatch(&RDNA4R.coreDev, &RDNA4R.pipeMgr, &_cb->_core,
                               &_pso->_fast, &_slots, writeMask,
                               NULL, VK_NULL_HANDLE, VK_NULL_HANDLE,
                               _cmd, g, l, 0u, &usedWmma);
}

- (void)dispatchThreads:(MTLSize)threads threadsPerThreadgroup:(MTLSize)local {
    MTLSize groups = MTLSizeMake(
        local.width ? (threads.width + local.width - 1) / local.width : 1,
        local.height ? (threads.height + local.height - 1) / local.height : 1,
        local.depth ? (threads.depth + local.depth - 1) / local.depth : 1);
    [self dispatchThreadgroups:groups threadsPerThreadgroup:local];
}

- (void)dispatchThreadgroupsWithIndirectBuffer:(id<MTLBuffer>)indirectBuffer
                          indirectBufferOffset:(NSUInteger)indirectBufferOffset
                         threadsPerThreadgroup:(MTLSize)local {
    RDNA4Buffer *ib = [indirectBuffer isKindOfClass:RDNA4Buffer.class] ? (RDNA4Buffer *)indirectBuffer : nil;
    if (!ib || ![self rdna4PrepareComputeDispatch]) return;
    [_cb rdna4Retain:ib];
    [_cb rdna4TouchManaged:ib];
    uint32_t l[3] = { (uint32_t)(local.width ?: 1), (uint32_t)(local.height ?: 1), (uint32_t)(local.depth ?: 1) };
    VkPipeline pipe = [_pso rdna4V4PipelineForLocal:l multiRegion:NO tgLengths:_tgMemLen tgCount:32u];
    if (pipe != VK_NULL_HANDLE && RDNA4R.coreDev.vk.cmd_bind_pipeline) {
        RDNA4R.coreDev.vk.cmd_bind_pipeline(_cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipe);
    }
    _cb->_core.segment_work_mask &= ~GARNET_SEG_DIRTY_MANAGED_SYNC;
    gm_compute_record_indirect_dispatch(&RDNA4R.coreDev, &_cb->_core, _cmd,
                                        [ib vkBuffer], (uint64_t)indirectBufferOffset, (uint64_t)ib->_len,
                                        ib->_sm == MTLStorageModePrivate);
}

- (void)memoryBarrierWithScope:(MTLBarrierScope)scope {
    (void)scope;
    [self rdna4ICBComputeBarrier];
}

- (void)memoryBarrierWithResources:(const id<MTLResource> *)resources count:(NSUInteger)count {
    (void)resources; (void)count;
    [self rdna4ICBComputeBarrier];
}

- (void)updateFence:(id<MTLFence>)fence {
    if ([fence isKindOfClass:RDNA4Fence.class])
        atomic_store_explicit(&((RDNA4Fence *)fence)->_serial, _cb->_core.cb_id, memory_order_release);
}

- (void)waitForFence:(id<MTLFence>)fence {
    if ([fence isKindOfClass:RDNA4Fence.class]) (void)rdna4_mtl_fence_take((RDNA4Fence *)fence);
}

- (void)useResource:(id<MTLResource>)resource usage:(MTLResourceUsage)usage {
    [_cb rdna4UseResource:resource usage:usage];
}

- (void)useResources:(const id<MTLResource> *)resources count:(NSUInteger)count usage:(MTLResourceUsage)usage {
    for (NSUInteger i = 0; i < count; ++i) [_cb rdna4UseResource:resources[i] usage:usage];
}

- (void)useHeap:(id<MTLHeap>)heap {
    if (heap) { [_cb rdna4Retain:heap]; [_cb rdna4MarkIndirectAddressing]; }
}

- (void)useHeaps:(const id<MTLHeap> *)heaps count:(NSUInteger)count {
    for (NSUInteger i = 0; i < count; ++i) [self useHeap:heaps[i]];
}

- (void)rdna4ICBComputeBarrier {
    if (_cmd == VK_NULL_HANDLE || !RDNA4R.ok || !RDNA4R.coreDev.vk.cmd_pipeline_barrier) return;
    VkMemoryBarrier mb = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT,
    };
    RDNA4R.coreDev.vk.cmd_pipeline_barrier(_cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                                           VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                                           0u, 1u, &mb, 0u, NULL, 0u, NULL);
}

- (void)executeCommandsInBuffer:(id<MTLIndirectCommandBuffer>)icb withRange:(NSRange)range {
    if (!icb) return;
    [_cb rdna4MarkIndirectAddressing];
    if ([icb respondsToSelector:@selector(rdna4ExecuteComputeOnEncoder:range:)]) {
        ((void (*)(id, SEL, id, NSRange))objc_msgSend)(icb, @selector(rdna4ExecuteComputeOnEncoder:range:), self, range);
    }
}

- (void)executeCommandsInBuffer:(id<MTLIndirectCommandBuffer>)icb
                 indirectBuffer:(id<MTLBuffer>)indirectRangeBuffer
           indirectBufferOffset:(NSUInteger)indirectBufferOffset {
    if (!icb || !indirectRangeBuffer) return;
    [_cb rdna4MarkIndirectAddressing];
    if ([icb respondsToSelector:@selector(rdna4ExecuteComputeICBGPU:indirectBuffer:offset:)]) {
        ((void (*)(id, SEL, id, id, NSUInteger))objc_msgSend)(
            icb, @selector(rdna4ExecuteComputeICBGPU:indirectBuffer:offset:),
            self, indirectRangeBuffer, indirectBufferOffset);
    }
}

- (void)pushDebugGroup:(NSString *)string { (void)string; }
- (void)popDebugGroup {}
- (void)insertDebugSignpost:(NSString *)string { (void)string; }
- (void)endEncoding {}

@end

@implementation RDNA4BlitEncoder

+ (void)load {
    const char *n[] = { "MTLBlitCommandEncoder", "MTLCommandEncoder" };
    rdna4_add_protocols(self, n, 2u, "RDNA4BlitEncoder");
}

- (instancetype)initWithCB:(RDNA4CommandBuffer *)cb {
    self = [super init];
    if (!self) return nil;
    _cb = cb;
    _dev = cb ? [cb device] : nil;
    if (cb && [cb rdna4EnsureRecording]) _cmd = [cb vk];
    return self;
}

- (instancetype)initWithCommandBuffer:(RDNA4CommandBuffer *)cb blit:(BOOL)blit {
    (void)blit;
    return [self initWithCB:cb];
}

- (id)device { return _dev; }

- (void)copyFromBuffer:(id<MTLBuffer>)src sourceOffset:(NSUInteger)soff
              toBuffer:(id<MTLBuffer>)dst destinationOffset:(NSUInteger)doff size:(NSUInteger)size {
    RDNA4Buffer *sb = [src isKindOfClass:RDNA4Buffer.class] ? (RDNA4Buffer *)src : nil;
    RDNA4Buffer *db = [dst isKindOfClass:RDNA4Buffer.class] ? (RDNA4Buffer *)dst : nil;
    if (!sb || !db) return;
    if (rdna4nc_drop_write(db->_hostReadOnly ? 1 : 0)) {
        [_cb rdna4Fail:rdna4_err(63, @"read-only NoCopy blit copy destination rejected")];
        return;
    }
    [_cb rdna4Retain:sb];
    [_cb rdna4Retain:db];
    [sb rdna4NotePreEncodeWrite:NO optimalTex:NO];
    [db rdna4NotePreEncodeWrite:YES optimalTex:NO];
    [_cb rdna4TouchManaged:sb];
    [_cb rdna4TouchManaged:db];
    _cb->_core.segment_work_mask &= ~GARNET_SEG_DIRTY_MANAGED_SYNC;
    gm_blit_record_copy_buffer(&RDNA4R.coreDev, &_cb->_core, _cmd,
                               [sb vkBuffer], (uint64_t)soff, (uint64_t)sb->_len,
                               [db vkBuffer], (uint64_t)doff, (uint64_t)db->_len,
                               db->_hostReadOnly ? true : false, (uint64_t)size);
}

- (void)fillBuffer:(id<MTLBuffer>)buf range:(NSRange)range value:(uint8_t)val {
    RDNA4Buffer *db = [buf isKindOfClass:RDNA4Buffer.class] ? (RDNA4Buffer *)buf : nil;
    if (!db) return;
    if (rdna4nc_drop_write(db->_hostReadOnly ? 1 : 0)) {
        [_cb rdna4Fail:rdna4_err(64, @"read-only NoCopy blit fill destination rejected")];
        return;
    }
    [_cb rdna4Retain:db];
    [db rdna4NotePreEncodeWrite:YES optimalTex:NO];
    [_cb rdna4TouchManaged:db];
    _cb->_core.segment_work_mask &= ~GARNET_SEG_DIRTY_MANAGED_SYNC;
    gm_blit_record_fill_buffer(&RDNA4R.coreDev, &_cb->_core, _cmd,
                               [db vkBuffer], (uint64_t)range.location, (uint64_t)db->_len,
                               db->_hostReadOnly ? true : false, (uint64_t)range.length, val);
}

- (void)copyFromBuffer:(id<MTLBuffer>)src sourceOffset:(NSUInteger)soff
     sourceBytesPerRow:(NSUInteger)bpr sourceBytesPerImage:(NSUInteger)bpi
            sourceSize:(MTLSize)size toTexture:(id<MTLTexture>)dst
      destinationSlice:(NSUInteger)slice destinationLevel:(NSUInteger)level
     destinationOrigin:(MTLOrigin)origin options:(MTLBlitOption)options {
    (void)options;
    RDNA4Buffer *sb = [src isKindOfClass:RDNA4Buffer.class] ? (RDNA4Buffer *)src : nil;
    RDNA4Texture *dt = [dst isKindOfClass:RDNA4Texture.class] ? (RDNA4Texture *)dst : nil;
    if (!sb || !dt || _cmd == VK_NULL_HANDLE || !RDNA4R.ok) return;
    if (rdna4nc_drop_write(dt->_hostReadOnly ? 1 : 0)) {
        [_cb rdna4Fail:rdna4_err(65, @"read-only NoCopy blit texture destination rejected")];
        return;
    }
    [_cb rdna4Retain:sb];
    [_cb rdna4Retain:dt];
    [_cb rdna4TouchManaged:sb];
    [_cb rdna4IOWritten:dt];
    const RDNA4Fmt *f = rdna4_fmt(dt->_pf);
    uint32_t bpp = (f && f->bpp) ? f->bpp : 4u;
    rdna4_tex_to(_cmd, dt, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    VkBufferImageCopy bic = {
        .bufferOffset = (VkDeviceSize)soff,
        .bufferRowLength = bpr ? (uint32_t)(bpr / bpp) : 0u,
        .bufferImageHeight = (bpr && bpi) ? (uint32_t)(bpi / bpr) : 0u,
        .imageSubresource = {
            .aspectMask = f ? f->copyAspect : VK_IMAGE_ASPECT_COLOR_BIT,
            .mipLevel = (uint32_t)level,
            .baseArrayLayer = (uint32_t)slice,
            .layerCount = 1u,
        },
        .imageOffset = { (int32_t)origin.x, (int32_t)origin.y, (int32_t)origin.z },
        .imageExtent = { (uint32_t)(size.width ?: 1), (uint32_t)(size.height ?: 1), (uint32_t)(size.depth ?: 1) },
    };
    if (RDNA4R.coreDev.vk.cmd_copy_buffer_to_image) {
        RDNA4R.coreDev.vk.cmd_copy_buffer_to_image(_cmd, [sb vkBuffer], dt->_img,
                                                   VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1u, &bic);
    }
    _cb->_core.segment_work_mask = (_cb->_core.segment_work_mask & ~GARNET_SEG_DIRTY_MANAGED_SYNC) | GM_SEG_WORK_BLIT;
}

- (void)copyFromBuffer:(id<MTLBuffer>)src sourceOffset:(NSUInteger)soff
     sourceBytesPerRow:(NSUInteger)bpr sourceBytesPerImage:(NSUInteger)bpi
            sourceSize:(MTLSize)size toTexture:(id<MTLTexture>)dst
      destinationSlice:(NSUInteger)slice destinationLevel:(NSUInteger)level
     destinationOrigin:(MTLOrigin)origin {
    [self copyFromBuffer:src sourceOffset:soff sourceBytesPerRow:bpr sourceBytesPerImage:bpi
              sourceSize:size toTexture:dst destinationSlice:slice destinationLevel:level
       destinationOrigin:origin options:MTLBlitOptionNone];
}

- (void)copyFromTexture:(id<MTLTexture>)src sourceSlice:(NSUInteger)slice sourceLevel:(NSUInteger)level
           sourceOrigin:(MTLOrigin)origin sourceSize:(MTLSize)size
               toBuffer:(id<MTLBuffer>)dst destinationOffset:(NSUInteger)doff
 destinationBytesPerRow:(NSUInteger)bpr destinationBytesPerImage:(NSUInteger)bpi
                options:(MTLBlitOption)options {
    (void)options;
    RDNA4Texture *st = [src isKindOfClass:RDNA4Texture.class] ? (RDNA4Texture *)src : nil;
    RDNA4Buffer *db = [dst isKindOfClass:RDNA4Buffer.class] ? (RDNA4Buffer *)dst : nil;
    if (!st || !db || _cmd == VK_NULL_HANDLE || !RDNA4R.ok) return;
    if (rdna4nc_drop_write(db->_hostReadOnly ? 1 : 0)) {
        [_cb rdna4Fail:rdna4_err(66, @"read-only NoCopy blit readback buffer destination rejected")];
        return;
    }
    [_cb rdna4Retain:st];
    [_cb rdna4Retain:db];
    [db rdna4NotePreEncodeWrite:YES optimalTex:NO];
    [_cb rdna4TouchManaged:db];
    const RDNA4Fmt *f = rdna4_fmt(st->_pf);
    uint32_t bpp = (f && f->bpp) ? f->bpp : 4u;
    rdna4_tex_to(_cmd, st, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    VkBufferImageCopy bic = {
        .bufferOffset = (VkDeviceSize)doff,
        .bufferRowLength = bpr ? (uint32_t)(bpr / bpp) : 0u,
        .bufferImageHeight = (bpr && bpi) ? (uint32_t)(bpi / bpr) : 0u,
        .imageSubresource = {
            .aspectMask = f ? f->copyAspect : VK_IMAGE_ASPECT_COLOR_BIT,
            .mipLevel = (uint32_t)level,
            .baseArrayLayer = (uint32_t)slice,
            .layerCount = 1u,
        },
        .imageOffset = { (int32_t)origin.x, (int32_t)origin.y, (int32_t)origin.z },
        .imageExtent = { (uint32_t)(size.width ?: 1), (uint32_t)(size.height ?: 1), (uint32_t)(size.depth ?: 1) },
    };
    if (RDNA4R.coreDev.vk.cmd_copy_image_to_buffer) {
        RDNA4R.coreDev.vk.cmd_copy_image_to_buffer(_cmd, st->_img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                                   [db vkBuffer], 1u, &bic);
    }
    _cb->_core.segment_work_mask = (_cb->_core.segment_work_mask & ~GARNET_SEG_DIRTY_MANAGED_SYNC) | GM_SEG_WORK_BLIT;
}

- (void)copyFromTexture:(id<MTLTexture>)src sourceSlice:(NSUInteger)slice sourceLevel:(NSUInteger)level
           sourceOrigin:(MTLOrigin)origin sourceSize:(MTLSize)size
               toBuffer:(id<MTLBuffer>)dst destinationOffset:(NSUInteger)doff
 destinationBytesPerRow:(NSUInteger)bpr destinationBytesPerImage:(NSUInteger)bpi {
    [self copyFromTexture:src sourceSlice:slice sourceLevel:level sourceOrigin:origin sourceSize:size
                 toBuffer:dst destinationOffset:doff destinationBytesPerRow:bpr
 destinationBytesPerImage:bpi options:MTLBlitOptionNone];
}

- (void)copyFromTexture:(id<MTLTexture>)src sourceSlice:(NSUInteger)sSlice sourceLevel:(NSUInteger)sLevel
           sourceOrigin:(MTLOrigin)sOrigin sourceSize:(MTLSize)size
              toTexture:(id<MTLTexture>)dst destinationSlice:(NSUInteger)dSlice
       destinationLevel:(NSUInteger)dLevel destinationOrigin:(MTLOrigin)dOrigin {
    RDNA4Texture *st = [src isKindOfClass:RDNA4Texture.class] ? (RDNA4Texture *)src : nil;
    RDNA4Texture *dt = [dst isKindOfClass:RDNA4Texture.class] ? (RDNA4Texture *)dst : nil;
    if (!st || !dt || _cmd == VK_NULL_HANDLE || !RDNA4R.ok) return;
    if (rdna4nc_drop_write(dt->_hostReadOnly ? 1 : 0)) {
        [_cb rdna4Fail:rdna4_err(67, @"read-only NoCopy texture-to-texture destination rejected")];
        return;
    }
    [_cb rdna4Retain:st];
    [_cb rdna4Retain:dt];
    [_cb rdna4IOWritten:dt];
    const RDNA4Fmt *sf = rdna4_fmt(st->_pf);
    const RDNA4Fmt *df = rdna4_fmt(dt->_pf);
    rdna4_tex_to(_cmd, st, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    rdna4_tex_to(_cmd, dt, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    VkImageCopy ic = {
        .srcSubresource = { sf ? sf->copyAspect : VK_IMAGE_ASPECT_COLOR_BIT, (uint32_t)sLevel, (uint32_t)sSlice, 1u },
        .srcOffset = { (int32_t)sOrigin.x, (int32_t)sOrigin.y, (int32_t)sOrigin.z },
        .dstSubresource = { df ? df->copyAspect : VK_IMAGE_ASPECT_COLOR_BIT, (uint32_t)dLevel, (uint32_t)dSlice, 1u },
        .dstOffset = { (int32_t)dOrigin.x, (int32_t)dOrigin.y, (int32_t)dOrigin.z },
        .extent = { (uint32_t)(size.width ?: 1), (uint32_t)(size.height ?: 1), (uint32_t)(size.depth ?: 1) },
    };
    if (RDNA4R.coreDev.vk.cmd_copy_image) {
        RDNA4R.coreDev.vk.cmd_copy_image(_cmd, st->_img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                         dt->_img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1u, &ic);
    }
    _cb->_core.segment_work_mask = (_cb->_core.segment_work_mask & ~GARNET_SEG_DIRTY_MANAGED_SYNC) | GM_SEG_WORK_BLIT;
}

- (void)copyFromTexture:(id<MTLTexture>)src toTexture:(id<MTLTexture>)dst {
    RDNA4Texture *st = [src isKindOfClass:RDNA4Texture.class] ? (RDNA4Texture *)src : nil;
    RDNA4Texture *dt = [dst isKindOfClass:RDNA4Texture.class] ? (RDNA4Texture *)dst : nil;
    if (!st || !dt) return;
    NSUInteger mips = st->_mips < dt->_mips ? st->_mips : dt->_mips;
    NSUInteger arr = st->_arr < dt->_arr ? st->_arr : dt->_arr;
    for (NSUInteger sl = 0; sl < arr; ++sl) {
        for (NSUInteger lv = 0; lv < mips; ++lv) {
            MTLSize sz = MTLSizeMake((st->_w >> lv) ?: 1, (st->_h >> lv) ?: 1, (st->_d >> lv) ?: 1);
            [self copyFromTexture:src sourceSlice:sl sourceLevel:lv sourceOrigin:MTLOriginMake(0, 0, 0)
                       sourceSize:sz toTexture:dst destinationSlice:sl destinationLevel:lv
                destinationOrigin:MTLOriginMake(0, 0, 0)];
        }
    }
}

- (void)generateMipmapsForTexture:(id<MTLTexture>)tex {
    RDNA4Texture *t = [tex isKindOfClass:RDNA4Texture.class] ? (RDNA4Texture *)tex : nil;
    if (!t || t->_mips <= 1 || _cmd == VK_NULL_HANDLE || !RDNA4R.ok) return;
    if (!RDNA4R.coreDev.vk.cmd_blit_image || !RDNA4R.coreDev.vk.cmd_pipeline_barrier) return;
    if (rdna4nc_drop_write(t->_hostReadOnly ? 1 : 0)) {
        [_cb rdna4Fail:rdna4_err(68, @"read-only NoCopy mipmap generation rejected")];
        return;
    }
    [_cb rdna4Retain:t];
    const RDNA4Fmt *f = rdna4_fmt(t->_pf);
    VkImageAspectFlags asp = f ? f->barrierAspect : VK_IMAGE_ASPECT_COLOR_BIT;
    rdna4_tex_to(_cmd, t, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);

    int32_t mw = (int32_t)(t->_w ?: 1), mh = (int32_t)(t->_h ?: 1), md = (int32_t)(t->_d ?: 1);
    for (uint32_t lv = 1u; lv < (uint32_t)t->_mips; ++lv) {
        VkImageMemoryBarrier toSrc = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
            .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
            .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
            .oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            .newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = t->_img,
            .subresourceRange = { asp, lv - 1u, 1u, 0u, (uint32_t)(t->_arr ?: 1) },
        };
        RDNA4R.coreDev.vk.cmd_pipeline_barrier(_cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                               VK_PIPELINE_STAGE_TRANSFER_BIT, 0u,
                                               0u, NULL, 0u, NULL, 1u, &toSrc);
        int32_t nw = mw > 1 ? mw / 2 : 1;
        int32_t nh = mh > 1 ? mh / 2 : 1;
        int32_t nd = md > 1 ? md / 2 : 1;
        VkImageBlit blit = {
            .srcSubresource = { asp, lv - 1u, 0u, (uint32_t)(t->_arr ?: 1) },
            .srcOffsets = { { 0, 0, 0 }, { mw, mh, md } },
            .dstSubresource = { asp, lv, 0u, (uint32_t)(t->_arr ?: 1) },
            .dstOffsets = { { 0, 0, 0 }, { nw, nh, nd } },
        };
        RDNA4R.coreDev.vk.cmd_blit_image(_cmd, t->_img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                         t->_img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                         1u, &blit, VK_FILTER_LINEAR);
        mw = nw; mh = nh; md = nd;
    }
    VkImageMemoryBarrier lastToSrc = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_SHADER_READ_BIT,
        .oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
        .newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = t->_img,
        .subresourceRange = { asp, (uint32_t)(t->_mips - 1u), 1u, 0u, (uint32_t)(t->_arr ?: 1) },
    };
    RDNA4R.coreDev.vk.cmd_pipeline_barrier(_cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                           VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                                           0u, 0u, NULL, 0u, NULL, 1u, &lastToSrc);
    VkImageMemoryBarrier prevToRead = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
        .dstAccessMask = VK_ACCESS_SHADER_READ_BIT,
        .oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
        .newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = t->_img,
        .subresourceRange = { asp, 0u, (uint32_t)(t->_mips - 1u), 0u, (uint32_t)(t->_arr ?: 1) },
    };
    RDNA4R.coreDev.vk.cmd_pipeline_barrier(_cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                           VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                                           0u, 0u, NULL, 0u, NULL, 1u, &prevToRead);
    t->_layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    _cb->_core.segment_work_mask = (_cb->_core.segment_work_mask & ~GARNET_SEG_DIRTY_MANAGED_SYNC) | GM_SEG_WORK_BLIT;
}

- (void)synchronizeResource:(id<MTLResource>)res {
    if ([res isKindOfClass:RDNA4Buffer.class]) {
        RDNA4Buffer *b = (RDNA4Buffer *)res;
        if (b->_hasManaged && b->_managed.managed_dual && b->_managed.vram_dirty_for_host) {
            [_cb rdna4Retain:b];
            if (_cmd != VK_NULL_HANDLE && RDNA4R.ok && RDNA4R.coreDev.vk.cmd_copy_buffer &&
                b->_managed.vram_buf != VK_NULL_HANDLE && b->_managed.shadow_buf != VK_NULL_HANDLE) {
                /* Coalesced pre-transfer GPU-write -> TRANSFER_READ barrier (prevents stale L2 read). */
                if (!(_cb->_core.segment_work_mask & GARNET_SEG_DIRTY_MANAGED_SYNC)) {
                    if (RDNA4R.coreDev.vk.cmd_pipeline_barrier) {
                        VkMemoryBarrier preMb = {
                            .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                            .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
                            .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
                        };
                        RDNA4R.coreDev.vk.cmd_pipeline_barrier(
                            _cmd,
                            VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT |
                            VK_PIPELINE_STAGE_TRANSFER_BIT,
                            VK_PIPELINE_STAGE_TRANSFER_BIT,
                            0u, 1u, &preMb, 0u, NULL, 0u, NULL);
                    }
                    _cb->_core.segment_work_mask |= GARNET_SEG_DIRTY_MANAGED_SYNC;
                    _hasDirtyManagedSync = YES;
                }
                VkBufferCopy region = { .srcOffset = 0u, .dstOffset = 0u, .size = b->_managed.length };
                RDNA4R.coreDev.vk.cmd_copy_buffer(_cmd, b->_managed.vram_buf, b->_managed.shadow_buf, 1u, &region);
                gm_emit_transfer_to_host_barrier(_cmd);
                _cb->_core.segment_work_mask |= GM_SEG_WORK_BLIT;
            }
            b->_managed.vram_dirty_for_host = false;
            /* Defer write-then-sync demotion until CB completion so vram_buf stays live through this DMA copy. */
            [_cb rdna4NoteSyncDemote:b];
        }
    }
}

- (void)synchronizeTexture:(id<MTLTexture>)tex slice:(NSUInteger)slice level:(NSUInteger)level {
    (void)slice; (void)level;
    [self synchronizeResource:tex];
}

- (void)optimizeContentsForGPUAccess:(id<MTLTexture>)tex { (void)tex; }
- (void)optimizeContentsForGPUAccess:(id<MTLTexture>)tex slice:(NSUInteger)slice level:(NSUInteger)level {
    (void)tex; (void)slice; (void)level;
}
- (void)optimizeContentsForCPUAccess:(id<MTLTexture>)tex { (void)tex; }
- (void)optimizeContentsForCPUAccess:(id<MTLTexture>)tex slice:(NSUInteger)slice level:(NSUInteger)level {
    (void)tex; (void)slice; (void)level;
}

- (void)resetCommandsInBuffer:(id<MTLIndirectCommandBuffer>)icb withRange:(NSRange)range {
    if (icb && [icb respondsToSelector:@selector(resetWithRange:)]) {
        ((void (*)(id, SEL, NSRange))objc_msgSend)(icb, @selector(resetWithRange:), range);
    }
}

- (void)copyIndirectCommandBuffer:(id<MTLIndirectCommandBuffer>)source sourceRange:(NSRange)sourceRange
                      destination:(id<MTLIndirectCommandBuffer>)destination destinationIndex:(NSUInteger)destinationIndex {
    (void)source; (void)sourceRange; (void)destination; (void)destinationIndex;
}

- (void)optimizeIndirectCommandBuffer:(id<MTLIndirectCommandBuffer>)icb withRange:(NSRange)range {
    (void)icb; (void)range;
}

- (void)updateFence:(id<MTLFence>)fence {
    if ([fence isKindOfClass:RDNA4Fence.class])
        atomic_store_explicit(&((RDNA4Fence *)fence)->_serial, _cb->_core.cb_id, memory_order_release);
}

- (void)waitForFence:(id<MTLFence>)fence {
    if ([fence isKindOfClass:RDNA4Fence.class]) (void)rdna4_mtl_fence_take((RDNA4Fence *)fence);
}

- (void)pushDebugGroup:(NSString *)string { (void)string; }
- (void)popDebugGroup {}
- (void)insertDebugSignpost:(NSString *)string { (void)string; }
- (void)endEncoding {}

@end
