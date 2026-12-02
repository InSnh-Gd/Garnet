/*
 * garnet_commands_internal.h - Slim cross-TU ObjC declarations for command queues,
 * command buffers, encoders, and counter-sampling entry points.
 */
#ifndef GARNET_COMMANDS_INTERNAL_H
#define GARNET_COMMANDS_INTERNAL_H

#include "garnet_metal_internal.h"
#include "garnet_counters.h"

#ifdef __OBJC__

@interface RDNA4CommandSegment : NSObject {
@public
    VkCommandBuffer _vk;
    BOOL _isCompute;
    uint32_t _workMask;
}
@end

@interface RDNA4TimelineWaitEntry : NSObject {
@public
    VkSemaphore _sem;
    uint64_t _val;
    VkPipelineStageFlags _stage;
}
@end

@interface RDNA4CommandQueue : _MTLCommandQueue {
@public
    id _dev;
    NSString *_lbl;
    gm_cmd_sched_t _sched;
    NSMutableArray<RDNA4ResidencySet *> *_residencySets;
    pthread_mutex_t _resMu;
}
- (id)device;
- (NSArray<RDNA4ResidencySnapshot *> *)rdna4ResidencySnapshots;
@end

@interface RDNA4CommandBuffer : _MTLCommandBuffer {
@public
    RDNA4CommandQueue *_q;
    id _dev;
    NSString *_lbl;
    VkCommandBuffer _vk;
    VkCommandPool _pool;
    uint64_t _pser;
    gm_cb_state_t _core;
    NSError *_encErr;
    NSMutableArray *_iow;
    NSMutableArray *_retained;
    NSMutableArray<RDNA4ResidencySnapshot *> *_residencySnaps;
    BOOL _scheduleAfterPublish;
}
- (id)device;
- (VkCommandBuffer)vk;
- (void)rdna4Fail:(NSError *)err;
- (void)rdna4Retain:(id)obj;
- (BOOL)rdna4Bytes:(const void *)bytes length:(NSUInteger)len buffer:(RDNA4Buffer **)bufOut offset:(NSUInteger *)offOut;
- (void)rdna4IOWritten:(RDNA4Texture *)t;
- (void)rdna4FlushEventWrites:(VkCommandBuffer)cmd;
- (BOOL)rdna4Finish:(NSError **)err;
- (void)rdna4PoolDone;
- (void)rdna4TouchManaged:(RDNA4Buffer *)buf;
- (void)rdna4MarkIndirectAddressing;
- (BOOL)rdna4ResidencyNeedsPerDispatchScan;
- (NSSet *)rdna4ResidencyDeclaredResources;
@end

@interface RDNA4RenderEncoder : _MTLCommandEncoder {
@public
    RDNA4CommandBuffer *_cb;
    id _dev;
    VkCommandBuffer _cmd;
    gm_draw_cache_t _dc;
    gm_stage_slots_t _vslots;
    gm_stage_slots_t _fslots;
    gm_occ_t _occ;
    uint32_t _dynDirty;
    BOOL _hostWriteDropped;
    BOOL _inPass;
}
@end

@interface RDNA4ComputeEncoder : _MTLCommandEncoder {
@public
    RDNA4CommandBuffer *_cb;
    id _dev;
    VkCommandBuffer _cmd;
    gm_stage_slots_t _slots;
    RDNA4ComputePipelineState *_pso;
    uint32_t _local[3];
}
@end

@interface RDNA4BlitEncoder : _MTLCommandEncoder {
@public
    RDNA4CommandBuffer *_cb;
    id _dev;
    VkCommandBuffer _cmd;
}
@end

/* Cross-TU command/surface/counter entry points. */
GARNET_INTERNAL_EXTERN BOOL rdna4_ios_writeback_ex(VkCommandBuffer cmd, RDNA4Texture *t, BOOL forceSync);
GARNET_INTERNAL_EXTERN NSArray *rdna4_device_counter_sets(id dev);
GARNET_INTERNAL_EXTERN id rdna4_device_new_counter_sample_buffer(id dev, id desc, NSError **err);
GARNET_INTERNAL_EXTERN void rdna4_device_sample_timestamps(id dev, uint64_t *cpuOut, uint64_t *gpuOut);
GARNET_INTERNAL_EXTERN BOOL rdna4_device_supports_counter_sampling(id dev, NSUInteger point);
GARNET_INTERNAL_EXTERN NSArray<RDNA4ResidencySnapshot *> *rdna4_mtl4_queue_residency_snapshots(id queue);
GARNET_INTERNAL_EXTERN NSError *rdna4_counter_err(NSInteger code, NSString *msg);

static inline void gm_emit_dynamic_ds_state(VkCommandBuffer cmd,
                                            uint32_t fRead, uint32_t bRead,
                                            uint32_t fWrite, uint32_t bWrite,
                                            uint32_t fRef, uint32_t bRef,
                                            BOOL hasDepth, const float bias[3]) {
    vkCmdSetStencilCompareMask(cmd, VK_STENCIL_FACE_FRONT_BIT, fRead);
    vkCmdSetStencilCompareMask(cmd, VK_STENCIL_FACE_BACK_BIT, bRead);
    vkCmdSetStencilWriteMask(cmd, VK_STENCIL_FACE_FRONT_BIT, fWrite);
    vkCmdSetStencilWriteMask(cmd, VK_STENCIL_FACE_BACK_BIT, bWrite);
    vkCmdSetStencilReference(cmd, VK_STENCIL_FACE_FRONT_BIT, fRef);
    vkCmdSetStencilReference(cmd, VK_STENCIL_FACE_BACK_BIT, bRef);
    if (hasDepth && bias) vkCmdSetDepthBias(cmd, bias[0], bias[1], bias[2]);
}

static inline void gm_emit_fetch_barrier(VkCommandBuffer cmd) {
    VkMemoryBarrier mb;
    memset(&mb, 0, sizeof(mb));
    mb.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
    mb.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    mb.dstAccessMask = VK_ACCESS_INPUT_ATTACHMENT_READ_BIT |
                       VK_ACCESS_COLOR_ATTACHMENT_READ_BIT |
                       VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                         VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                         VK_DEPENDENCY_BY_REGION_BIT, 1u, &mb, 0u, NULL, 0u, NULL);
}

static inline void gm_emit_transfer_to_host_barrier(VkCommandBuffer cmd) {
    VkMemoryBarrier mb;
    memset(&mb, 0, sizeof(mb));
    mb.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
    mb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    mb.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT,
                         0u, 1u, &mb, 0u, NULL, 0u, NULL);
}

#endif /* __OBJC__ */

#endif /* GARNET_COMMANDS_INTERNAL_H */
