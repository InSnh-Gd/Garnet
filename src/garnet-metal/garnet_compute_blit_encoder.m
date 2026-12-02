/*
 * garnet_compute_blit_encoder.m - Thin ObjC ABI shell over core/gm_render_compute_encode
 * and core/gm_pipeline_core for RDNA4ComputeEncoder (including gm_wmma_dispatch_hook
 * and O(1) buffer-only residency checks) and RDNA4BlitEncoder (failing CB on read-only
 * NoCopy destinations).
 */
#include "garnet_metal_internal.h"
#include "garnet_commands_internal.h"
#include "garnet_pipelines_internal.h"

@implementation RDNA4ComputeEncoder

- (instancetype)initWithCB:(RDNA4CommandBuffer *)cb {
    self = [super init];
    if (!self) return nil;
    _cb = cb;
    _dev = cb ? [cb device] : nil;
    _cmd = cb ? [cb vk] : VK_NULL_HANDLE;
    return self;
}

- (id)device { return _dev; }

- (void)setComputePipelineState:(id<MTLComputePipelineState>)pso {
    _pso = [pso isKindOfClass:RDNA4ComputePipelineState.class] ? (RDNA4ComputePipelineState *)pso : nil;
}

- (void)setBuffer:(id<MTLBuffer>)buf offset:(NSUInteger)off atIndex:(NSUInteger)idx {
    RDNA4Buffer *b = [buf isKindOfClass:RDNA4Buffer.class] ? (RDNA4Buffer *)buf : nil;
    if (b) {
        [b rdna4NotePreEncodeWrite:YES optimalTex:NO];
        [_cb rdna4TouchManaged:b];
    }
    rdna4_stage_set_buf(&_slots, (uint32_t)idx, b, (uint64_t)off);
}

- (void)setBytes:(const void *)bytes length:(NSUInteger)len atIndex:(NSUInteger)idx {
    RDNA4Buffer *b = nil;
    NSUInteger off = 0;
    if ([_cb rdna4Bytes:bytes length:len buffer:&b offset:&off]) {
        [self setBuffer:b offset:off atIndex:idx];
    }
}

- (void)dispatchThreadgroups:(MTLSize)grid threadsPerThreadgroup:(MTLSize)local {
    if (!_pso || !_cb) return;
    /* P0 MLX residency fast path: O(1) ZERO-alloc skip when residency sets hold only buffers! */
    if ([_cb rdna4ResidencyNeedsPerDispatchScan]) {
        NSSet *declared = [_cb rdna4ResidencyDeclaredResources];
        for (id res in declared) {
            if ([res isKindOfClass:RDNA4Texture.class]) {
                rdna4_tex_to_compute(_cmd, (RDNA4Texture *)res, VK_IMAGE_LAYOUT_GENERAL);
            }
        }
    }

    uint32_t writeMask = _slots.buf_mask;
    if (rdna4nc_stage_writes(writeMask, _slots.buf_mask)) {
        if (gm_stage_has_readonly_write(&_slots, writeMask)) {
            [_cb rdna4Fail:rdna4_err(62, @"read-only NoCopy compute buffer write rejected")];
            return;
        }
    }

    uint32_t g[3] = { (uint32_t)grid.width, (uint32_t)grid.height, (uint32_t)grid.depth };
    uint32_t l[3] = { (uint32_t)local.width, (uint32_t)local.height, (uint32_t)local.depth };
    bool usedWmma = false;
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

- (void)setStageInRegion:(MTLRegion)region {
    (void)region;
}

- (void)rdna4ICBComputeBarrier {
    if (_cmd == VK_NULL_HANDLE || !RDNA4R.ok) return;
    VkMemoryBarrier mb = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT,
    };
    vkCmdPipelineBarrier(_cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                         VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0u, 1u, &mb, 0u, NULL, 0u, NULL);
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

- (void)endEncoding {}

@end

@implementation RDNA4BlitEncoder

- (instancetype)initWithCB:(RDNA4CommandBuffer *)cb {
    self = [super init];
    if (!self) return nil;
    _cb = cb;
    _dev = cb ? [cb device] : nil;
    _cmd = cb ? [cb vk] : VK_NULL_HANDLE;
    return self;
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
    [sb rdna4NotePreEncodeWrite:NO optimalTex:NO];
    [db rdna4NotePreEncodeWrite:YES optimalTex:NO];
    [_cb rdna4TouchManaged:sb];
    [_cb rdna4TouchManaged:db];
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
    [db rdna4NotePreEncodeWrite:YES optimalTex:NO];
    [_cb rdna4TouchManaged:db];
    gm_blit_record_fill_buffer(&RDNA4R.coreDev, &_cb->_core, _cmd,
                               [db vkBuffer], (uint64_t)range.location, (uint64_t)db->_len,
                               db->_hostReadOnly ? true : false, (uint64_t)range.length, val);
}

- (void)synchronizeResource:(id<MTLResource>)res {
    if ([res isKindOfClass:RDNA4Buffer.class]) {
        RDNA4Buffer *b = (RDNA4Buffer *)res;
        if (b->_hasManaged && b->_managed.managed_dual) {
            b->_managed.vram_dirty_for_host = false;
        }
    }
}

- (void)endEncoding {}

@end
