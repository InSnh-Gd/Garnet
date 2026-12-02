// garnet_commands_internal.h - Shared internal declarations across GarnetMetal's
// command queue, command buffer, counter, render, compute, and blit compilation units.
#ifndef GARNET_COMMANDS_INTERNAL_H
#define GARNET_COMMANDS_INTERNAL_H

#ifdef GARNET_COMMANDS_BARRIER_PURE_ONLY
#include <stdint.h>
#ifndef VK_NO_PROTOTYPES
#define VK_NO_PROTOTYPES
#endif
#include <vulkan/vulkan.h>
#else
#ifndef GARNET_INTERNAL_EXTERN
#define GARNET_INTERNAL_EXTERN static
#endif

#include "garnet_pipelines_internal.h"
#include "garnet_counters.h"
#endif

/* Deferred per-segment barrier state machine.
 * Tracks which pipeline domains wrote memory since the last availability/visibility
 * barrier so encoder boundaries defer barriers until the actual consumer is known.
 */
enum {
    GARNET_SEG_DIRTY_NONE               = 0u,
    GARNET_SEG_DIRTY_COMPUTE            = 1u << 0,
    GARNET_SEG_DIRTY_TRANSFER           = 1u << 1,
    GARNET_SEG_DIRTY_FULL               = 1u << 2,
    GARNET_SEG_DIRTY_CONCURRENT_COMPUTE = 1u << 3,
};

enum {
    GARNET_SEG_DST_COMPUTE  = 1u << 0,
    GARNET_SEG_DST_TRANSFER = 1u << 1,
    GARNET_SEG_DST_GRAPHICS = 1u << 2,
    GARNET_SEG_DST_ALL      = GARNET_SEG_DST_COMPUTE | GARNET_SEG_DST_TRANSFER | GARNET_SEG_DST_GRAPHICS,
};

typedef enum {
    GARNET_SEG_CONSUME_COMPUTE     = 0,
    GARNET_SEG_CONSUME_TRANSFER    = 1,
    GARNET_SEG_CONSUME_GRAPHICS    = 2,
    GARNET_SEG_CONSUME_SEGMENT_END = 3,
} garnet_seg_consumer_t;

typedef struct {
    uint8_t dirty_src;
    uint8_t stale_dst;
    uint8_t avail_chain;
} garnet_seg_barrier_state_t;

typedef struct {
    int emit;
    VkPipelineStageFlags src_stage;
    VkPipelineStageFlags dst_stage;
    VkAccessFlags src_access;
    VkAccessFlags dst_access;
} garnet_seg_barrier_plan_t;

static inline void garnet_seg_barrier_reset(garnet_seg_barrier_state_t *s) {
    s->dirty_src = GARNET_SEG_DIRTY_NONE;
    s->stale_dst = 0u;
    s->avail_chain = 0u;
}

static inline void garnet_seg_barrier_note_write(garnet_seg_barrier_state_t *s, uint8_t dirty_bits) {
    if (!dirty_bits) return;
    s->dirty_src |= dirty_bits;
    if (dirty_bits & (GARNET_SEG_DIRTY_COMPUTE | GARNET_SEG_DIRTY_TRANSFER | GARNET_SEG_DIRTY_FULL))
        s->stale_dst = GARNET_SEG_DST_ALL;
    else
        s->stale_dst |= (GARNET_SEG_DST_TRANSFER | GARNET_SEG_DST_GRAPHICS);
}

static inline int garnet_seg_barrier_needs_flush_ex(const garnet_seg_barrier_state_t *s,
                                                    garnet_seg_consumer_t consumer,
                                                    int allow_concurrent_compute) {
    switch (consumer) {
    case GARNET_SEG_CONSUME_COMPUTE: {
        const uint8_t eff = allow_concurrent_compute
            ? (uint8_t)(s->dirty_src & ~GARNET_SEG_DIRTY_CONCURRENT_COMPUTE)
            : s->dirty_src;
        return (eff != 0u || (s->stale_dst & GARNET_SEG_DST_COMPUTE) != 0u) ? 1 : 0;
    }
    case GARNET_SEG_CONSUME_TRANSFER:
        return (s->dirty_src != 0u || (s->stale_dst & GARNET_SEG_DST_TRANSFER) != 0u) ? 1 : 0;
    case GARNET_SEG_CONSUME_GRAPHICS:
        return (s->dirty_src != 0u || (s->stale_dst & GARNET_SEG_DST_GRAPHICS) != 0u) ? 1 : 0;
    case GARNET_SEG_CONSUME_SEGMENT_END:
        return (s->dirty_src != 0u || s->stale_dst != 0u) ? 1 : 0;
    }
    return 1;
}

static inline int garnet_seg_barrier_needs_flush(const garnet_seg_barrier_state_t *s,
                                                 garnet_seg_consumer_t consumer) {
    return garnet_seg_barrier_needs_flush_ex(s, consumer, 0);
}

static inline garnet_seg_barrier_plan_t garnet_seg_barrier_consume_ex(
    garnet_seg_barrier_state_t *s,
    garnet_seg_consumer_t consumer,
    int is_compute_queue,
    int force_compute_src,
    int allow_concurrent_compute) {
    garnet_seg_barrier_plan_t p = { 0, 0, 0, 0, 0 };
    uint8_t dirty = s->dirty_src;
    if (force_compute_src) dirty |= GARNET_SEG_DIRTY_COMPUTE;

    uint8_t dst_bit = 0u;
    switch (consumer) {
    case GARNET_SEG_CONSUME_COMPUTE:     dst_bit = GARNET_SEG_DST_COMPUTE;  break;
    case GARNET_SEG_CONSUME_TRANSFER:    dst_bit = GARNET_SEG_DST_TRANSFER; break;
    case GARNET_SEG_CONSUME_GRAPHICS:    dst_bit = GARNET_SEG_DST_GRAPHICS; break;
    case GARNET_SEG_CONSUME_SEGMENT_END: dst_bit = GARNET_SEG_DST_ALL;      break;
    }

    const uint8_t eff_dirty = (consumer == GARNET_SEG_CONSUME_COMPUTE &&
                               allow_concurrent_compute && !force_compute_src)
        ? (uint8_t)(dirty & ~GARNET_SEG_DIRTY_CONCURRENT_COMPUTE)
        : dirty;

    if (eff_dirty == 0u && (s->stale_dst & dst_bit) == 0u)
        return p;

    p.emit = 1;
    if (dirty != 0u) {
        if (dirty & GARNET_SEG_DIRTY_FULL) {
            if (is_compute_queue) {
                p.src_stage = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT;
                p.src_access = VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
            } else {
                p.src_stage = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
                p.src_access = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
            }
        } else {
            if (dirty & (GARNET_SEG_DIRTY_COMPUTE | GARNET_SEG_DIRTY_CONCURRENT_COMPUTE)) {
                p.src_stage |= VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
                p.src_access |= VK_ACCESS_SHADER_WRITE_BIT;
            }
            if (dirty & GARNET_SEG_DIRTY_TRANSFER) {
                p.src_stage |= VK_PIPELINE_STAGE_TRANSFER_BIT;
                p.src_access |= VK_ACCESS_TRANSFER_WRITE_BIT;
            }
        }
    }
    if (s->avail_chain != 0u && !(p.src_stage & VK_PIPELINE_STAGE_ALL_COMMANDS_BIT)) {
        if (s->avail_chain & GARNET_SEG_DST_COMPUTE)  p.src_stage |= VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
        if (s->avail_chain & GARNET_SEG_DST_TRANSFER) p.src_stage |= VK_PIPELINE_STAGE_TRANSFER_BIT;
        if (!is_compute_queue && (s->avail_chain & GARNET_SEG_DST_GRAPHICS))
            p.src_stage |= VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT;
    }
    if (!p.src_stage) {
        p.src_stage = is_compute_queue
            ? (VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT)
            : VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    }

    switch (consumer) {
    case GARNET_SEG_CONSUME_COMPUTE:
        p.dst_stage = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
        p.dst_access = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_UNIFORM_READ_BIT;
        break;
    case GARNET_SEG_CONSUME_TRANSFER:
        p.dst_stage = VK_PIPELINE_STAGE_TRANSFER_BIT;
        p.dst_access = VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
        break;
    case GARNET_SEG_CONSUME_GRAPHICS:
        if (is_compute_queue) {
            p.dst_stage = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT;
            p.dst_access = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_UNIFORM_READ_BIT |
                           VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
        } else {
            p.dst_stage = VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT;
            p.dst_access = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_UNIFORM_READ_BIT |
                           VK_ACCESS_VERTEX_ATTRIBUTE_READ_BIT | VK_ACCESS_INDEX_READ_BIT |
                           VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                           VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT |
                           VK_ACCESS_INPUT_ATTACHMENT_READ_BIT;
        }
        break;
    case GARNET_SEG_CONSUME_SEGMENT_END:
        if (is_compute_queue) {
            p.dst_stage = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT |
                          VK_PIPELINE_STAGE_HOST_BIT;
            p.dst_access = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_UNIFORM_READ_BIT |
                           VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_HOST_READ_BIT;
        } else {
            p.dst_stage = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT | VK_PIPELINE_STAGE_HOST_BIT;
            p.dst_access = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_HOST_READ_BIT;
        }
        break;
    }

    if (dirty != 0u) {
        s->dirty_src = GARNET_SEG_DIRTY_NONE;
        s->stale_dst = (uint8_t)(GARNET_SEG_DST_ALL & ~dst_bit);
        s->avail_chain = (consumer == GARNET_SEG_CONSUME_SEGMENT_END) ? 0u : dst_bit;
    } else {
        s->stale_dst = (uint8_t)(s->stale_dst & ~dst_bit);
        if (s->stale_dst == 0u) s->avail_chain = 0u;
    }
    return p;
}

static inline garnet_seg_barrier_plan_t garnet_seg_barrier_consume(
    garnet_seg_barrier_state_t *s,
    garnet_seg_consumer_t consumer,
    int is_compute_queue,
    int force_compute_src) {
    return garnet_seg_barrier_consume_ex(s, consumer, is_compute_queue, force_compute_src, 0);
}

// Narrow Managed upload/sync barriers to compute+transfer stages when either executing on
// the dedicated compute queue or no graphics/RT commands have ever been encoded in this process.
static inline int garnet_managed_barrier_use_compute_scope(int is_compute_queue,
                                                           uint32_t gfx_or_rt_ever_encoded) {
    return (is_compute_queue != 0 || gfx_or_rt_ever_encoded == 0u) ? 1 : 0;
}

// Unconditional WAR/WAW pre-transfer barrier for Managed dual-copy uploads and host readbacks.
// Never skipped when segment barrierState is clean (e.g. start of CB2 while CB1 reads _vkbuf).
static inline garnet_seg_barrier_plan_t garnet_managed_pre_transfer_barrier_plan(int is_compute_queue) {
    garnet_seg_barrier_plan_t p = {
        1, 0, VK_PIPELINE_STAGE_TRANSFER_BIT,
        0, VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT
    };
    if (is_compute_queue) {
        p.src_stage = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT |
                      VK_PIPELINE_STAGE_TRANSFER_BIT |
                      VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT;
        p.src_access = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT |
                       VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT |
                       VK_ACCESS_INDIRECT_COMMAND_READ_BIT;
    } else {
        p.src_stage = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
        p.src_access = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    }
    return p;
}

static inline garnet_seg_barrier_plan_t garnet_managed_post_transfer_barrier_plan(int is_compute_queue) {
    garnet_seg_barrier_plan_t p = {
        1, VK_PIPELINE_STAGE_TRANSFER_BIT, 0,
        VK_ACCESS_TRANSFER_WRITE_BIT, 0
    };
    if (is_compute_queue) {
        p.dst_stage = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT |
                      VK_PIPELINE_STAGE_TRANSFER_BIT |
                      VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT;
        p.dst_access = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT |
                       VK_ACCESS_UNIFORM_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT |
                       VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_INDIRECT_COMMAND_READ_BIT;
    } else {
        p.dst_stage = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
        p.dst_access = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    }
    return p;
}

#ifndef GARNET_COMMANDS_BARRIER_PURE_ONLY

@interface RDNA4CommandSegment : NSObject {
@public
    VkCommandBuffer vk, managedInit, linearInit, dispCopyVk;
    BOOL dispCopyPending, dispCopyVramImg;
    rdna4df_plan_t dispCopyPlan;
    RDNA4Texture *dispCopyTex;
    VkImageLayout dispCopySavedLayout;
    VkFence fence;
    NSMutableArray *waits;
    NSMutableArray *signals;
    NSMutableArray *fenceWaits;
    NSMutableArray *fenceUpdates;
    NSMutableArray *touches;   // IOSurface roots first touched in this segment
    NSMutableArray *argumentIntents;
    NSMutableSet *argumentRefs;
    NSMutableSet *commandRefs;
    const void *recentArgRefs[8];
    const void *recentCmdRefs[8];
    uint32_t recentArgPos, recentCmdPos;
    NSMutableArray *argumentPools;
    NSMutableArray *descriptorPools;
    NSArray *argumentSummaryAttempts;
    BOOL ended, submitted, retirementUnknown, done, hasWork, pruned, terminal, isComputeQueue, managedInitIsGfx, barrierClean, gfxInflightCounted;
    garnet_seg_barrier_state_t barrierState;
    uint64_t argumentSubmissionEpoch;
    NSUInteger hostWritebackCopies;
    NSUInteger hostLinearWrites;
    NSMutableIndexSet *displaySourceWrites, *displaySourceReads;
    NSMutableDictionary<NSNumber *, RDNA4Texture *> *displaySourceOverwrites;
    NSHashTable<RDNA4Texture *> *displayImageWrites, *displayImageReads, *displayImageOverwrites;
    BOOL hostOnly, hostActionAccepted, hostActionRunning;
    BOOL (^hostAction)(NSError **);
}
@end

@interface RDNA4Counter : NSObject {
    NSString *_name;
}
- (instancetype)initWithName:(NSString *)name;
- (NSString *)name;
@end

@interface RDNA4CounterSet : NSObject {
    NSString *_name;
    NSArray<id<MTLCounter>> *_counters;
}
- (instancetype)initTimestampSet;
- (NSString *)name;
- (NSArray<id<MTLCounter>> *)counters;
@end

@interface RDNA4CounterSampleBuffer : NSObject <RDNA4CounterSampleBufferInternal> {
    id _dev;
    NSString *_lbl;
    VkQueryPool _qp;
    rdna4cnt_pool_state _state;
    pthread_mutex_t _mu;
    BOOL _muInit;
}
- (instancetype)initWithDevice:(id)dev
                    descriptor:(MTLCounterSampleBufferDescriptor *)d
                         error:(NSError **)err;
- (id)device;
- (NSString *)label;
- (NSUInteger)sampleCount;
- (NSData *)resolveCounterRange:(NSRange)range;
@end

@interface RDNA4RenderHandles : NSObject {
    VkRenderPass _renderPass;
    VkFramebuffer _framebuffer;
}
- (instancetype)initWithRenderPass:(VkRenderPass)renderPass
                       framebuffer:(VkFramebuffer)framebuffer;
@end

@interface RDNA4RenderEncoder : _MTLCommandEncoder {
    RDNA4CommandBuffer *_cb; BOOL _ended, _inPass, _begun, _hostWriteDropped; uint32_t _roWarnV, _roWarnF; uint32_t _w, _h, _na, _layers; NSString *_lbl;
    VkRenderPass _rp1; BOOL _rp1c; VkFramebuffer _fb, _fbf;
    RDNA4RenderHandles *_baseHandles, *_fetchHandles;
    RDNA4Texture *_tex[9]; BOOL _fetch;   // bundle 10: slot [_na] is the depth/stencil attachment when _nd == 1; 11e-2: _fetch = the current/next pass is the framebuffer-fetch shape
    uint32_t _nd; VkFormat _dsVkFmt; unsigned _encSamples;   // bundle 10: depth/stencil attachment present; its VkFormat (UNDEFINED = none); the pass's sample count (0 until the first attachment, then >= 1)
    id _rtex[8];   // bundle 10: per colour attachment the resolve texture
    id _drtex, _srtex; uint32_t _dlvl, _dslice, _drlvl, _drslice, _srlvl, _srslice; NSUInteger _dsact, _ssact, _dresFilter, _sresFilter;
    RDNA4DSInfo _dsi; uint32_t _sref[2]; float _bias[3];   // bundle 10: the bound MTLDepthStencilState, the stencil reference values (front, back) and depth bias (constant, clamp, slope)
    RDNA4RenderPipelineState *_pso; RDNA4RenderPSOFast _psoFast; MTLRenderPipelineReflection *_roReflection;
    RDNA4RenderScratch *_sc; BOOL _scOwned, _rbBorrowed;
    MTLViewport _vp, *_extraVps; uint32_t _nvp; MTLScissorRect _sr, *_extraSrs; uint32_t _nsr;
    MTLTriangleFillMode _fillMode; MTLDepthClipMode _depthClipMode;
    BOOL _hasSamplePos; MTLSamplePosition _samplePos[8]; uint32_t _samplePosCount;
    float _blend[4]; MTLCullMode _cull; MTLWinding _wind;
    id _tessFactorBuf; NSUInteger _tessFactorOff, _tessFactorStride; float _tessFactorScale;
    NSMutableSet *_samplerBindings;
    rdna4dc_cbcache *_dcCB; BOOL _dcOn;   // P5b: per-draw redundancy state (_dcCB = CB-wide segment cache)
    rdna4occ *_occ; VkQueryPool _qp; uint32_t _qbase;   // build 18 (P2): this pass's occlusion bookkeeping (owned by the command buffer), its query pool and the first of its RDNA4OCC_MAXQ reserved query indices
    uint32_t _clrm; NSUInteger _dvc;   // #12 D2: attachments whose load action was Clear and not yet consumed by a presentable draw; vertex/index count of the draw being prepared (diagnostic)
    NSMutableSet *_argumentResources, *_argumentWritable;
    RDNA4ResourceBindings *_resourceBindings;
    uint64_t _resourceSegmentSerial;
    uint32_t _ampCount, _ampLayerOff, _activeLayerOff;
    BOOL _ampHasMappings;
    rdna4amp_mapping _ampMappings[RDNA4AMP_MAX_SUPPORTED_COUNT];
    id<RDNA4CounterSampleBufferInternal> _csbEnd[RDNA4CNT_MAX_PASS_ATTACHMENTS];
    NSUInteger _csbEndV[RDNA4CNT_MAX_PASS_ATTACHMENTS], _csbEndF[RDNA4CNT_MAX_PASS_ATTACHMENTS];
    uint32_t _nCsbEnd;
    uint32_t _dynDirty, _dynReqMask;
    uint32_t _drawDirty;
    BOOL _hasDispAtt, _cleanFastOk, _resClean;
    VkPrimitiveTopology _lastTopo;
    uint32_t _vbDirtyMask;
    uint32_t _vSet0DirtyMask, _fSet0DirtyMask;
    __unsafe_unretained id _lastDSS;
    VkBuffer _boundIBuf;
    VkDeviceSize _boundIOff;
    VkIndexType _boundIType;
    uint64_t _handlesSnapCBId, _handlesSnapSegSer;
    __unsafe_unretained id _snapBaseHandles, _snapFetchHandles;
    VkPipelineLayout _v4BindlessLayout, _v4Set0Layout;
    BOOL _boundPushValid;
    VkPipelineLayout _boundPushLayout;
    VkShaderStageFlags _boundPushStageMask;
    uint32_t _boundPushOff, _boundPushSize;
    uint8_t _boundPush[RDNA4X_V4_MAX_PUSH_BYTES];
    rdna4mtl4_arguments _v4DirectArgsV, _v4DirectArgsF;
    BOOL _v4DirectArgsVActive, _v4DirectArgsFActive;
}
- (instancetype)initWithCommandBuffer:(id)cb descriptor:(MTLRenderPassDescriptor *)d;
- (RDNA4RenderScratch *)rdna4EnsureScratch;
- (void)rdna4ReleaseRenderHandles;
@end

@interface RDNA4ComputeEncoder : _MTLCommandEncoder { RDNA4CommandBuffer *_cb; BOOL _ended; NSString *_lbl; RDNA4ComputePipelineState *_pso; MTLComputePipelineReflection *_roReflection; RDNA4StageState _st; uint32_t _roWarn; NSMutableSet *_argumentResources, *_argumentWritable, *_samplerBindings; RDNA4ResourceBindings *_resourceBindings; BOOL _rbBorrowed, _resSnapDirty, _hasDispatched; uint64_t _texSyncedLo, _texSyncedHi; rdna4x_v4_stage_inputs_t *_v4In; NSUInteger _threadgroupBytes; NSUInteger _tgMemLengths[RDNA4_ICB_MAX_TG_MEM_INDICES]; uint32_t _tgLens32[RDNA4_ICB_MAX_TG_MEM_INDICES]; MTLRegion _stageInRegion; BOOL _hasStageInRegion; id<RDNA4CounterSampleBufferInternal> _csbEnd[RDNA4CNT_MAX_PASS_ATTACHMENTS]; NSUInteger _csbEndIdx[RDNA4CNT_MAX_PASS_ATTACHMENTS]; uint32_t _nCsbEnd; VkPipeline _boundPipe; VkPipelineLayout _boundLayout; VkDescriptorSet _boundSet; uint32_t _boundLocal[3]; BOOL _boundIndirect, _boundMultiRegion; uint32_t _boundTgElems[RDNA4_WG_MAX_SLOTS]; uint32_t _boundTgCount; uint64_t _boundSparseLo, _boundSparseHi; uint32_t _boundPC[12]; BOOL _boundPCValid; uint64_t _compSegSerial; BOOL _compStateDirty; BOOL _boundPushValid; VkPipelineLayout _boundPushLayout; VkShaderStageFlags _boundPushStageMask; uint32_t _boundPushOff, _boundPushSize; uint8_t _boundPush[RDNA4X_V4_MAX_PUSH_BYTES]; NSUInteger _dispatchType; BOOL _pendingSerialBarrier; VkPipelineLayout _v4CompBindlessLayout, _v4CompSet0Layout; rdna4mtl4_arguments _v4DirectArgs; BOOL _v4DirectArgsActive; }
- (instancetype)initWithCommandBuffer:(id)cb dispatchType:(NSUInteger)dispatchType;
- (instancetype)initWithCommandBuffer:(id)cb compute:(int)dummy;
- (instancetype)initWithCommandBuffer:(id)cb descriptor:(MTLComputePassDescriptor *)d;
@end

@interface RDNA4BlitEncoder : _MTLCommandEncoder { RDNA4CommandBuffer *_cb; BOOL _ended; NSString *_lbl; NSMutableSet *_argumentResources, *_argumentWritable; id<RDNA4CounterSampleBufferInternal> _csbEnd[RDNA4CNT_MAX_PASS_ATTACHMENTS]; NSUInteger _csbEndIdx[RDNA4CNT_MAX_PASS_ATTACHMENTS]; uint32_t _nCsbEnd; }
- (instancetype)initWithCommandBuffer:(id)cb blit:(int)dummy;
- (instancetype)initWithCommandBuffer:(id)cb descriptor:(MTLBlitPassDescriptor *)d;
- (void)copyFromBuffer:(id)src sourceOffset:(NSUInteger)so toBuffer:(id)dst destinationOffset:(NSUInteger)doff size:(NSUInteger)size;
@end

@interface RDNA4RenderEncoder (RDNA4InternalAccess)
- (void)rdna4SyncResourceSegment;
- (void)rdna4SnapshotResources;
- (void)rdna4EndPass;
- (void)rdna4BeginPass;
- (void)rdna4OccDraw;
- (void)rdna4Need:(RDNA4Texture *)t layout:(VkImageLayout)l;
- (void)rdna4SetV4DirectArguments:(const rdna4mtl4_arguments *)args fragment:(BOOL)frag;
- (void)setTessellationFactorBuffer:(id)b offset:(NSUInteger)off instanceStride:(NSUInteger)st;
- (void)drawPatches:(NSUInteger)cp patchStart:(NSUInteger)ps patchCount:(NSUInteger)pc patchIndexBuffer:(id)pib patchIndexBufferOffset:(NSUInteger)pio instanceCount:(NSUInteger)ic baseInstance:(NSUInteger)bi;
- (void)drawIndexedPatches:(NSUInteger)cp patchStart:(NSUInteger)ps patchCount:(NSUInteger)pc patchIndexBuffer:(id)pib patchIndexBufferOffset:(NSUInteger)pio controlPointIndexBuffer:(id)cpib controlPointIndexBufferOffset:(NSUInteger)cpio instanceCount:(NSUInteger)ic baseInstance:(NSUInteger)bi;
@end

@interface RDNA4ComputeEncoder (RDNA4InternalAccess)
- (void)rdna4SnapshotResources;
- (void)rdna4OwnResource:(id)object kind:(uint32_t)kind fragment:(BOOL)fragment index:(NSUInteger)index;
- (void)rdna4ICBComputeBarrier;
- (void)rdna4ResetComputeCache;
- (void)rdna4SetV4DirectArguments:(const rdna4mtl4_arguments *)args;
@end

@interface RDNA4BlitEncoder (GarnetInternalMethods)
- (NSString *)label;
- (void)setLabel:(NSString *)l;
- (NSUInteger)getType;
- (void)copyFromTexture:(id)src sourceSlice:(NSUInteger)ss sourceLevel:(NSUInteger)sl sourceOrigin:(MTLOrigin)so sourceSize:(MTLSize)sz toBuffer:(id)dst destinationOffset:(NSUInteger)doff destinationBytesPerRow:(NSUInteger)bpr destinationBytesPerImage:(NSUInteger)bpi;
- (void)copyFromBuffer:(id)src sourceOffset:(NSUInteger)so sourceBytesPerRow:(NSUInteger)bpr sourceBytesPerImage:(NSUInteger)bpi sourceSize:(MTLSize)sz toTexture:(id)dst destinationSlice:(NSUInteger)ds destinationLevel:(NSUInteger)dl destinationOrigin:(MTLOrigin)dorg;
- (void)copyFromTexture:(id)src sourceSlice:(NSUInteger)ss sourceLevel:(NSUInteger)sl sourceOrigin:(MTLOrigin)so sourceSize:(MTLSize)sz toTexture:(id)dst destinationSlice:(NSUInteger)ds destinationLevel:(NSUInteger)dl destinationOrigin:(MTLOrigin)dorg;
- (void)fillBuffer:(id)buf range:(NSRange)r value:(uint8_t)v;
- (void)updateFence:(id)f;
- (void)waitForFence:(id)f;
- (void)sampleCountersInBuffer:(id<MTLCounterSampleBuffer>)sampleBuffer atSampleIndex:(NSUInteger)sampleIndex withBarrier:(BOOL)barrier;
- (void)resolveCounters:(id<MTLCounterSampleBuffer>)sampleBuffer inRange:(NSRange)range destinationBuffer:(id<MTLBuffer>)destinationBuffer destinationOffset:(NSUInteger)destinationOffset;
- (void)generateMipmapsForTexture:(id)tex;
- (void)copyFromTexture:(id)src sourceSlice:(NSUInteger)ss sourceLevel:(NSUInteger)sl toTexture:(id)dst destinationSlice:(NSUInteger)ds destinationLevel:(NSUInteger)dl sliceCount:(NSUInteger)sc levelCount:(NSUInteger)lc;
- (void)copyFromTexture:(id)src toTexture:(id)dst;
- (void)copyFromTexture:(id)src sourceSlice:(NSUInteger)ss sourceLevel:(NSUInteger)sl sourceOrigin:(MTLOrigin)so sourceSize:(MTLSize)sz toBuffer:(id)dst destinationOffset:(NSUInteger)doff destinationBytesPerRow:(NSUInteger)bpr destinationBytesPerImage:(NSUInteger)bpi options:(NSUInteger)o;
- (void)copyFromBuffer:(id)src sourceOffset:(NSUInteger)so sourceBytesPerRow:(NSUInteger)bpr sourceBytesPerImage:(NSUInteger)bpi sourceSize:(MTLSize)sz toTexture:(id)dst destinationSlice:(NSUInteger)ds destinationLevel:(NSUInteger)dl destinationOrigin:(MTLOrigin)dorg options:(NSUInteger)o;
- (void)copyFromTexture:(id)src sourceSlice:(NSUInteger)ss sourceLevel:(NSUInteger)sl sourceOrigin:(MTLOrigin)so sourceSize:(MTLSize)sz toTexture:(id)dst destinationSlice:(NSUInteger)ds destinationLevel:(NSUInteger)dl destinationOrigin:(MTLOrigin)dorg options:(NSUInteger)o;
- (void)synchronizeResource:(id)r;
- (void)synchronizeTexture:(id)t slice:(NSUInteger)s level:(NSUInteger)l;
- (void)pushDebugGroup:(NSString *)s;
- (void)popDebugGroup;
- (void)endEncoding;
- (void)resetCommandsInBuffer:(id<MTLIndirectCommandBuffer>)buffer withRange:(NSRange)range;
- (void)copyIndirectCommandBuffer:(id<MTLIndirectCommandBuffer>)source sourceRange:(NSRange)sourceRange destination:(id<MTLIndirectCommandBuffer>)destination destinationIndex:(NSUInteger)destinationIndex;
- (void)optimizeIndirectCommandBuffer:(id<MTLIndirectCommandBuffer>)buffer withRange:(NSRange)range;
@end

@interface RDNA4CommandSegment (GarnetInternalMethods)
- (instancetype)init;
@end

@interface RDNA4ComputeEncoder (GarnetInternalMethods)
- (NSString *)label;
- (void)setLabel:(NSString *)l;
- (NSUInteger)getType;
- (NSUInteger)dispatchType;
- (void)setComputePipelineState:(id)p;
- (void)setBuffer:(id)b offset:(NSUInteger)o atIndex:(NSUInteger)i;
- (void)setBuffer:(id)b offset:(NSUInteger)o attributeStride:(NSUInteger)stride atIndex:(NSUInteger)i;
- (void)setBufferOffset:(NSUInteger)o atIndex:(NSUInteger)i;
- (void)setBufferOffset:(NSUInteger)o attributeStride:(NSUInteger)stride atIndex:(NSUInteger)i;
- (void)setBuffers:(const id __unsafe_unretained *)b offsets:(const NSUInteger *)o withRange:(NSRange)r;
- (void)setBuffers:(const id __unsafe_unretained *)b offsets:(const NSUInteger *)o attributeStrides:(const NSUInteger *)strides withRange:(NSRange)r;
- (void)setBytes:(const void *)p length:(NSUInteger)n atIndex:(NSUInteger)i;
- (void)setBytes:(const void *)p length:(NSUInteger)n attributeStride:(NSUInteger)stride atIndex:(NSUInteger)i;
- (void)setVisibleFunctionTable:(id<MTLVisibleFunctionTable>)t atBufferIndex:(NSUInteger)i;
- (void)setVisibleFunctionTables:(const id<MTLVisibleFunctionTable> __unsafe_unretained *)t withBufferRange:(NSRange)r;
- (void)setAccelerationStructure:(id<MTLAccelerationStructure>)accel atBufferIndex:(NSUInteger)i;
- (void)setIntersectionFunctionTable:(id<MTLIntersectionFunctionTable>)t atBufferIndex:(NSUInteger)i;
- (void)setIntersectionFunctionTables:(const id<MTLIntersectionFunctionTable> __unsafe_unretained *)t withBufferRange:(NSRange)r;
- (void)setTexture:(id)t atIndex:(NSUInteger)i;
- (void)setTextures:(const id __unsafe_unretained *)t withRange:(NSRange)r;
- (void)setSamplerState:(id)s lodMinClamp:(float)a lodMaxClamp:(float)b override:(BOOL)override atIndex:(NSUInteger)i;
- (void)setSamplerState:(id)s atIndex:(NSUInteger)i;
- (void)setSamplerState:(id)s lodMinClamp:(float)a lodMaxClamp:(float)b atIndex:(NSUInteger)i;
- (void)setSamplerStates:(const id __unsafe_unretained *)s withRange:(NSRange)r;
- (void)setSamplerStates:(const id __unsafe_unretained *)s lodMinClamps:(const float *)lo lodMaxClamps:(const float *)hi withRange:(NSRange)r;
- (void)setThreadgroupMemoryLength:(NSUInteger)length atIndex:(NSUInteger)index;
- (void)setStageInRegion:(MTLRegion)region;
- (void)memoryBarrierWithScope:(NSUInteger)s;
- (void)memoryBarrierWithResources:(const id __unsafe_unretained *)r count:(NSUInteger)n;
- (void)updateFence:(id)f;
- (void)waitForFence:(id)f;
- (void)sampleCountersInBuffer:(id<MTLCounterSampleBuffer>)sampleBuffer atSampleIndex:(NSUInteger)sampleIndex withBarrier:(BOOL)barrier;
- (void)enableNullBufferBinds:(BOOL)enable;
- (void)pushDebugGroup:(NSString *)s;
- (void)popDebugGroup;
- (void)insertDebugSignpost:(NSString *)s;
- (void)rdna4Dispatch:(MTLSize)grid tpt:(MTLSize)tpt exactThreads:(BOOL)exact indirect:(RDNA4Buffer *)indirect offset:(NSUInteger)offset;
- (void)dispatchThreadgroups:(MTLSize)g threadsPerThreadgroup:(MTLSize)t;
- (void)dispatchThreads:(MTLSize)g threadsPerThreadgroup:(MTLSize)t;
- (void)dispatchThreadgroupsWithIndirectBuffer:(id)buffer indirectBufferOffset:(NSUInteger)offset threadsPerThreadgroup:(MTLSize)t;
- (void)executeCommandsInBuffer:(id<MTLIndirectCommandBuffer>)indirectCommandBuffer withRange:(NSRange)executionRange;
- (void)executeCommandsInBuffer:(id<MTLIndirectCommandBuffer>)indirectCommandBuffer indirectBuffer:(id<MTLBuffer>)indirectRangeBuffer indirectBufferOffset:(NSUInteger)indirectBufferOffset;
- (void)endEncoding;
- (void)rdna4ExecuteComputeICBGPU:(RDNA4IndirectCommandBuffer *)icb directRange:(NSRange)range indirectBuffer:(id)indirectBuf indirectOffset:(NSUInteger)indirectOff useIndirect:(BOOL)useIndirect;
@end

@interface RDNA4CounterSampleBuffer (GarnetInternalMethods)
- (instancetype)initWithDevice:(id)dev descriptor:(MTLCounterSampleBufferDescriptor *)d error:(NSError **)err;
- (MTLStorageMode)rdna4StorageMode;
- (BOOL)rdna4SampleOnCommandBuffer:(RDNA4CommandBuffer *)cb vkCommandBuffer:(VkCommandBuffer)cmd sampleIndex:(NSUInteger)sampleIndex barrier:(BOOL)barrier stageFlags:(VkPipelineStageFlagBits)stage who:(const char *)who;
- (BOOL)rdna4ResolveRange:(NSRange)range intoBytes:(uint64_t *)dst error:(NSError **)err;
@end

@interface RDNA4RenderEncoder (GarnetInternalMethods)
- (BOOL)rdna4CheckDSResolve:(BOOL)isDepth;
- (void)rdna4OwnResource:(id)object kind:(uint32_t)kind fragment:(BOOL)fragment index:(NSUInteger)index;
- (void)rdna4OccInit:(MTLRenderPassDescriptor *)d;
- (void)rdna4OccEndQuery;
- (void)setVisibilityResultMode:(NSUInteger)mode offset:(NSUInteger)offset;
- (NSString *)label;
- (void)setLabel:(NSString *)l;
- (NSUInteger)getType;
- (BOOL)rdna4CheckResolve:(uint32_t)i;
- (void)rdna4RunDSResolveInto:(RDNA4Texture *)dst level:(uint32_t)dlvl slice:(uint32_t)dslice depthMode:(VkResolveModeFlagBits)dMode stencilMode:(VkResolveModeFlagBits)sMode;
- (BOOL)rdna4ResolveAll;
- (void)setRenderPipelineState:(id)pso;
- (void)setCullMode:(MTLCullMode)m;
- (void)setFrontFacingWinding:(MTLWinding)w;
- (void)setViewport:(MTLViewport)v;
- (void)setViewports:(const MTLViewport *)v count:(NSUInteger)n;
- (void)setScissorRect:(MTLScissorRect)r;
- (void)setScissorRects:(const MTLScissorRect *)r count:(NSUInteger)n;
- (void)setVertexAmplificationCount:(NSUInteger)count viewMappings:(const MTLVertexAmplificationViewMapping *)viewMappings;
- (void)sampleCountersInBuffer:(id<MTLCounterSampleBuffer>)sampleBuffer atSampleIndex:(NSUInteger)sampleIndex withBarrier:(BOOL)barrier;
- (void)setBlendColorRed:(float)r green:(float)g blue:(float)b alpha:(float)a;
- (void)setTriangleFillMode:(MTLTriangleFillMode)m;
- (void)setDepthClipMode:(NSUInteger)m;
- (void)setDepthBias:(float)a slopeScale:(float)b clamp:(float)c;
- (void)setStencilReferenceValue:(uint32_t)v;
- (void)setDepthStencilState:(id)s;
- (void)rdna4Barrier:(const char *)what;
- (void)memoryBarrierWithScope:(NSUInteger)sc afterStages:(NSUInteger)a beforeStages:(NSUInteger)b;
- (void)memoryBarrierWithResources:(const id __unsafe_unretained *)r count:(NSUInteger)n afterStages:(NSUInteger)a beforeStages:(NSUInteger)b;
- (void)textureBarrier;
- (void)updateFence:(id)f afterStages:(NSUInteger)st;
- (void)waitForFence:(id)f beforeStages:(NSUInteger)st;
- (void)setColorStoreAction:(NSUInteger)a atIndex:(NSUInteger)i;
- (void)setColorStoreActionOptions:(NSUInteger)a atIndex:(NSUInteger)i;
- (void)setDepthStoreAction:(NSUInteger)a;
- (void)setDepthStoreActionOptions:(NSUInteger)a;
- (void)setStencilStoreAction:(NSUInteger)a;
- (void)setStencilStoreActionOptions:(NSUInteger)a;
- (void)setStencilFrontReferenceValue:(uint32_t)f backReferenceValue:(uint32_t)b;
- (void)setLineWidth:(float)w;
- (void)enableNullBufferBinds:(BOOL)enable;
- (void)setCommandDataCorruptModeSPI:(NSUInteger)mode;
- (void)setDepthCleared;
- (void)setStencilCleared;
- (void)setPointSize:(float)size;
- (void)setPrimitiveRestartEnabled:(BOOL)enabled index:(NSUInteger)index;
- (void)setProvokingVertexMode:(NSUInteger)mode;
- (void)setViewportTransformEnabled:(BOOL)enabled;
- (void)setColorResolveTexture:(id<MTLTexture>)tex slice:(NSUInteger)slice depthPlane:(NSUInteger)plane level:(NSUInteger)level atIndex:(NSUInteger)idx;
- (void)setColorResolveTexture:(id<MTLTexture>)tex slice:(NSUInteger)slice depthPlane:(NSUInteger)plane level:(NSUInteger)level yInvert:(BOOL)yInvert atIndex:(NSUInteger)idx;
- (void)setDepthResolveTexture:(id<MTLTexture>)tex slice:(NSUInteger)slice depthPlane:(NSUInteger)plane level:(NSUInteger)level;
- (void)setDepthResolveTexture:(id<MTLTexture>)tex slice:(NSUInteger)slice depthPlane:(NSUInteger)plane level:(NSUInteger)level yInvert:(BOOL)yInvert;
- (void)setStencilResolveTexture:(id<MTLTexture>)tex slice:(NSUInteger)slice depthPlane:(NSUInteger)plane level:(NSUInteger)level;
- (void)setStencilResolveTexture:(id<MTLTexture>)tex slice:(NSUInteger)slice depthPlane:(NSUInteger)plane level:(NSUInteger)level yInvert:(BOOL)yInvert;
- (void)pushDebugGroup:(NSString *)s;
- (void)popDebugGroup;
- (void)insertDebugSignpost:(NSString *)s;
- (RDNA4StageState *)rdna4Stage:(BOOL)frag;
- (void)rdna4SetBuffer:(id)buf offset:(NSUInteger)off index:(NSUInteger)i frag:(BOOL)f;
- (void)rdna4SetBytes:(const void *)p length:(NSUInteger)n index:(NSUInteger)i frag:(BOOL)f;
- (void)rdna4SetTexture:(id)t index:(NSUInteger)i frag:(BOOL)f;
- (void)rdna4SetSampler:(id)s lodMinClamp:(float)a lodMaxClamp:(float)b override:(BOOL)override index:(NSUInteger)i frag:(BOOL)f;
- (void)rdna4SetSampler:(id)s index:(NSUInteger)i frag:(BOOL)f;
- (void)setVertexBuffer:(id)b offset:(NSUInteger)o atIndex:(NSUInteger)i;
- (void)setFragmentBuffer:(id)b offset:(NSUInteger)o atIndex:(NSUInteger)i;
- (void)setVertexBufferOffset:(NSUInteger)o atIndex:(NSUInteger)i;
- (void)setFragmentBufferOffset:(NSUInteger)o atIndex:(NSUInteger)i;
- (void)setVertexBuffers:(const id __unsafe_unretained *)b offsets:(const NSUInteger *)o withRange:(NSRange)r;
- (void)setFragmentBuffers:(const id __unsafe_unretained *)b offsets:(const NSUInteger *)o withRange:(NSRange)r;
- (void)rdna4SetVisibleFunctionTable:(id<MTLVisibleFunctionTable>)t atBufferIndex:(NSUInteger)i frag:(BOOL)f;
- (void)setVertexVisibleFunctionTable:(id<MTLVisibleFunctionTable>)t atBufferIndex:(NSUInteger)i;
- (void)setVertexVisibleFunctionTables:(const id<MTLVisibleFunctionTable> __unsafe_unretained *)t withBufferRange:(NSRange)r;
- (void)setFragmentVisibleFunctionTable:(id<MTLVisibleFunctionTable>)t atBufferIndex:(NSUInteger)i;
- (void)setFragmentVisibleFunctionTables:(const id<MTLVisibleFunctionTable> __unsafe_unretained *)t withBufferRange:(NSRange)r;
- (void)rdna4SetAccelerationStructure:(id<MTLAccelerationStructure>)accel atBufferIndex:(NSUInteger)i frag:(BOOL)f;
- (void)setVertexAccelerationStructure:(id<MTLAccelerationStructure>)accel atBufferIndex:(NSUInteger)i;
- (void)setFragmentAccelerationStructure:(id<MTLAccelerationStructure>)accel atBufferIndex:(NSUInteger)i;
- (void)rdna4SetIntersectionFunctionTable:(id<MTLIntersectionFunctionTable>)t atBufferIndex:(NSUInteger)i frag:(BOOL)f;
- (void)setVertexIntersectionFunctionTable:(id<MTLIntersectionFunctionTable>)t atBufferIndex:(NSUInteger)i;
- (void)setVertexIntersectionFunctionTables:(const id<MTLIntersectionFunctionTable> __unsafe_unretained *)t withBufferRange:(NSRange)r;
- (void)setFragmentIntersectionFunctionTable:(id<MTLIntersectionFunctionTable>)t atBufferIndex:(NSUInteger)i;
- (void)setFragmentIntersectionFunctionTables:(const id<MTLIntersectionFunctionTable> __unsafe_unretained *)t withBufferRange:(NSRange)r;
- (void)setVertexBytes:(const void *)p length:(NSUInteger)n atIndex:(NSUInteger)i;
- (void)setFragmentBytes:(const void *)p length:(NSUInteger)n atIndex:(NSUInteger)i;
- (void)setVertexTexture:(id)t atIndex:(NSUInteger)i;
- (void)setFragmentTexture:(id)t atIndex:(NSUInteger)i;
- (void)setVertexTextures:(const id __unsafe_unretained *)t withRange:(NSRange)r;
- (void)setFragmentTextures:(const id __unsafe_unretained *)t withRange:(NSRange)r;
- (void)setVertexSamplerState:(id)s atIndex:(NSUInteger)i;
- (void)setFragmentSamplerState:(id)s atIndex:(NSUInteger)i;
- (void)setVertexSamplerState:(id)s lodMinClamp:(float)a lodMaxClamp:(float)b atIndex:(NSUInteger)i;
- (void)setFragmentSamplerState:(id)s lodMinClamp:(float)a lodMaxClamp:(float)b atIndex:(NSUInteger)i;
- (void)setVertexSamplerStates:(const id __unsafe_unretained *)s withRange:(NSRange)r;
- (void)setFragmentSamplerStates:(const id __unsafe_unretained *)s withRange:(NSRange)r;
- (void)setVertexSamplerStates:(const id __unsafe_unretained *)s lodMinClamps:(const float *)lo lodMaxClamps:(const float *)hi withRange:(NSRange)r;
- (void)setFragmentSamplerStates:(const id __unsafe_unretained *)s lodMinClamps:(const float *)lo lodMaxClamps:(const float *)hi withRange:(NSRange)r;
- (void)rdna4NeedTex:(RDNA4Texture *)t layout:(VkImageLayout)l writable:(BOOL)writable;
- (BOOL)rdna4PrepareDraw:(VkPrimitiveTopology)topo;
- (void)drawPrimitives:(MTLPrimitiveType)t vertexStart:(NSUInteger)s vertexCount:(NSUInteger)c instanceCount:(NSUInteger)ic baseInstance:(NSUInteger)bi;
- (void)drawPrimitives:(MTLPrimitiveType)t vertexStart:(NSUInteger)s vertexCount:(NSUInteger)c;
- (void)drawPrimitives:(MTLPrimitiveType)t vertexStart:(NSUInteger)s vertexCount:(NSUInteger)c instanceCount:(NSUInteger)ic;
- (BOOL)rdna4IndirectBuffer:(id)buffer offset:(NSUInteger)off bytes:(NSUInteger)bytes;
- (void)drawPrimitives:(MTLPrimitiveType)t indirectBuffer:(id)buffer indirectBufferOffset:(NSUInteger)off;
- (void)drawIndexedPrimitives:(MTLPrimitiveType)t indexType:(MTLIndexType)it indexBuffer:(id)ib indexBufferOffset:(NSUInteger)ioff indirectBuffer:(id)buffer indirectBufferOffset:(NSUInteger)off;
- (void)drawIndexedPrimitives:(MTLPrimitiveType)t indexCount:(NSUInteger)c indexType:(MTLIndexType)it indexBuffer:(id)ib indexBufferOffset:(NSUInteger)off instanceCount:(NSUInteger)ic baseVertex:(NSInteger)bv baseInstance:(NSUInteger)bi;
- (void)drawIndexedPrimitives:(MTLPrimitiveType)t indexCount:(NSUInteger)c indexType:(MTLIndexType)it indexBuffer:(id)ib indexBufferOffset:(NSUInteger)off instanceCount:(NSUInteger)ic;
- (void)drawIndexedPrimitives:(MTLPrimitiveType)t indexCount:(NSUInteger)c indexType:(MTLIndexType)it indexBuffer:(id)ib indexBufferOffset:(NSUInteger)off;
- (void)setTessellationFactorScale:(float)scale;
- (BOOL)rdna4PreparePatchDraw:(NSUInteger)numCP indexed:(BOOL)indexed patchIndex:(id)patchBuf patchIndexOffset:(NSUInteger)patchOff controlIndex:(id)cpBuf controlIndexOffset:(NSUInteger)cpOff indirect:(BOOL)indirect;
- (void)drawPatches:(NSUInteger)numberOfPatchControlPoints patchIndexBuffer:(id)patchIndexBuffer patchIndexBufferOffset:(NSUInteger)patchIndexBufferOffset indirectBuffer:(id)indirectBuffer indirectBufferOffset:(NSUInteger)indirectBufferOffset;
- (void)drawIndexedPatches:(NSUInteger)numberOfPatchControlPoints patchIndexBuffer:(id)patchIndexBuffer patchIndexBufferOffset:(NSUInteger)patchIndexBufferOffset controlPointIndexBuffer:(id)controlPointIndexBuffer controlPointIndexBufferOffset:(NSUInteger)controlPointIndexBufferOffset indirectBuffer:(id)indirectBuffer indirectBufferOffset:(NSUInteger)indirectBufferOffset;
- (void)endEncoding;
- (void)rdna4ExecuteICBGPU:(RDNA4IndirectCommandBuffer *)icb directRange:(NSRange)range indirectBuffer:(id)indirectBuf indirectOffset:(NSUInteger)indirectOff useIndirect:(BOOL)useIndirect;
- (void)executeCommandsInBuffer:(id<MTLIndirectCommandBuffer>)indirectCommandBuffer withRange:(NSRange)executionRange;
- (void)executeCommandsInBuffer:(id<MTLIndirectCommandBuffer>)indirectCommandBuffer indirectBuffer:(id<MTLBuffer>)indirectRangeBuffer indirectBufferOffset:(NSUInteger)indirectBufferOffset;
- (void)rdna4SetMeshStageBuffer:(id)buf offset:(NSUInteger)off index:(NSUInteger)i isMesh:(BOOL)isMesh;
- (void)rdna4SetMeshStageBytes:(const void *)p length:(NSUInteger)n index:(NSUInteger)i isMesh:(BOOL)isMesh;
- (void)rdna4SetMeshStageTexture:(id)t index:(NSUInteger)i isMesh:(BOOL)isMesh;
- (void)rdna4SetMeshStageSampler:(id)s lodMinClamp:(float)a lodMaxClamp:(float)b override:(BOOL)override index:(NSUInteger)i isMesh:(BOOL)isMesh;
- (void)setObjectBuffer:(id<MTLBuffer>)b offset:(NSUInteger)o atIndex:(NSUInteger)i;
- (void)setObjectBufferOffset:(NSUInteger)o atIndex:(NSUInteger)i;
- (void)setObjectBuffers:(const id<MTLBuffer> __unsafe_unretained *)b offsets:(const NSUInteger *)o withRange:(NSRange)r;
- (void)setObjectBytes:(const void *)p length:(NSUInteger)n atIndex:(NSUInteger)i;
- (void)setObjectTexture:(id<MTLTexture>)t atIndex:(NSUInteger)i;
- (void)setObjectTextures:(const id<MTLTexture> __unsafe_unretained *)t withRange:(NSRange)r;
- (void)setObjectSamplerState:(id<MTLSamplerState>)s atIndex:(NSUInteger)i;
- (void)setObjectSamplerState:(id<MTLSamplerState>)s lodMinClamp:(float)lo lodMaxClamp:(float)hi atIndex:(NSUInteger)i;
- (void)setObjectSamplerStates:(const id<MTLSamplerState> __unsafe_unretained *)s withRange:(NSRange)r;
- (void)setObjectSamplerStates:(const id<MTLSamplerState> __unsafe_unretained *)s lodMinClamps:(const float *)lo lodMaxClamps:(const float *)hi withRange:(NSRange)r;
- (void)setObjectThreadgroupMemoryLength:(NSUInteger)length atIndex:(NSUInteger)index;
- (void)setMeshBuffer:(id<MTLBuffer>)b offset:(NSUInteger)o atIndex:(NSUInteger)i;
- (void)setMeshBufferOffset:(NSUInteger)o atIndex:(NSUInteger)i;
- (void)setMeshBuffers:(const id<MTLBuffer> __unsafe_unretained *)b offsets:(const NSUInteger *)o withRange:(NSRange)r;
- (void)setMeshBytes:(const void *)p length:(NSUInteger)n atIndex:(NSUInteger)i;
- (void)setMeshTexture:(id<MTLTexture>)t atIndex:(NSUInteger)i;
- (void)setMeshTextures:(const id<MTLTexture> __unsafe_unretained *)t withRange:(NSRange)r;
- (void)setMeshSamplerState:(id<MTLSamplerState>)s atIndex:(NSUInteger)i;
- (void)setMeshSamplerState:(id<MTLSamplerState>)s lodMinClamp:(float)lo lodMaxClamp:(float)hi atIndex:(NSUInteger)i;
- (void)setMeshSamplerStates:(const id<MTLSamplerState> __unsafe_unretained *)s withRange:(NSRange)r;
- (void)setMeshSamplerStates:(const id<MTLSamplerState> __unsafe_unretained *)s lodMinClamps:(const float *)lo lodMaxClamps:(const float *)hi withRange:(NSRange)r;
- (void)setObjectVisibleFunctionTable:(id)t atBufferIndex:(NSUInteger)i;
- (void)setObjectVisibleFunctionTables:(const id __unsafe_unretained *)t withBufferRange:(NSRange)r;
- (void)setMeshVisibleFunctionTable:(id)t atBufferIndex:(NSUInteger)i;
- (void)setMeshVisibleFunctionTables:(const id __unsafe_unretained *)t withBufferRange:(NSRange)r;
- (void)setObjectIntersectionFunctionTable:(id)t atBufferIndex:(NSUInteger)i;
- (void)setObjectIntersectionFunctionTables:(const id __unsafe_unretained *)t withBufferRange:(NSRange)r;
- (void)setMeshIntersectionFunctionTable:(id)t atBufferIndex:(NSUInteger)i;
- (void)setMeshIntersectionFunctionTables:(const id __unsafe_unretained *)t withBufferRange:(NSRange)r;
- (void)setObjectAccelerationStructure:(id)as atBufferIndex:(NSUInteger)i;
- (void)setMeshAccelerationStructure:(id)as atBufferIndex:(NSUInteger)i;
- (void)rdna4DrawMeshGroups:(MTLSize)grid objLocal:(MTLSize)objTg meshLocal:(MTLSize)meshTg indirect:(BOOL)isIndirect indirectBuffer:(id)indirectBuf indirectOffset:(NSUInteger)indirectOff;
- (void)drawMeshThreadgroups:(MTLSize)threadgroupsPerGrid threadsPerObjectThreadgroup:(MTLSize)threadsPerObjectThreadgroup threadsPerMeshThreadgroup:(MTLSize)threadsPerMeshThreadgroup;
- (void)drawMeshThreads:(MTLSize)threadsPerGrid threadsPerObjectThreadgroup:(MTLSize)threadsPerObjectThreadgroup threadsPerMeshThreadgroup:(MTLSize)threadsPerMeshThreadgroup;
- (void)drawMeshThreadgroupsWithIndirectBuffer:(id<MTLBuffer>)indirectBuffer indirectBufferOffset:(NSUInteger)indirectBufferOffset threadsPerObjectThreadgroup:(MTLSize)threadsPerObjectThreadgroup threadsPerMeshThreadgroup:(MTLSize)threadsPerMeshThreadgroup;
@end

@interface RDNA4RenderHandles (GarnetInternalMethods)
- (instancetype)initWithRenderPass:(VkRenderPass)renderPass framebuffer:(VkFramebuffer)framebuffer;
@end

GARNET_INTERNAL_EXTERN NSArray<id<MTLCounterSet>> *rdna4_device_counter_sets(void);
GARNET_INTERNAL_EXTERN BOOL rdna4_device_supports_counter_sampling(MTLCounterSamplingPoint point);
GARNET_INTERNAL_EXTERN id<MTLCounterSampleBuffer> rdna4_device_new_counter_sample_buffer(
    id dev, MTLCounterSampleBufferDescriptor *descriptor, NSError **error);
GARNET_INTERNAL_EXTERN void rdna4_device_sample_timestamps(MTLTimestamp *cpuTimestamp, MTLTimestamp *gpuTimestamp);
GARNET_INTERNAL_EXTERN VkPrimitiveTopology rdna4_topo(MTLPrimitiveType t);

static inline void rdna4_free_ptr(void **p) { free(*p); }

static inline void rdna4_transfer_barrier(VkCommandBuffer cb) {
    VkMemoryBarrier mb = { .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT };
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &mb, 0, NULL, 0, NULL);
}

GARNET_INTERNAL_EXTERN BOOL rdna4_ios_writeback_ex(VkCommandBuffer cmd, RDNA4Texture *t, BOOL forceSync);
static inline BOOL rdna4_ios_writeback(VkCommandBuffer cmd, RDNA4Texture *t) {
    return rdna4_ios_writeback_ex(cmd, t, NO);
}
static inline void rdna4_ios_use(RDNA4CommandBuffer *cb, RDNA4Texture *t, BOOL needContents, BOOL write) {
    rdna4_ios_usek(cb, t, needContents, write, 0);
}

@interface RDNA4CommandBuffer (GarnetBarrierInternal)
- (VkCommandBuffer)rdna4TrackedVK;
- (void)rdna4NotePendingBarrier:(uint8_t)dirtyBits;
- (void)rdna4NoteFullBarrier;
- (BOOL)rdna4HasPendingBarrierForCompute;
- (BOOL)rdna4HasPendingBarrierForComputeConcurrent:(BOOL)allowConcurrent;
- (void)rdna4FlushPendingBarrierForCompute:(VkCommandBuffer)cmd forceCompute:(BOOL)forceCompute;
- (void)rdna4FlushPendingBarrierForCompute:(VkCommandBuffer)cmd forceCompute:(BOOL)forceCompute concurrent:(BOOL)allowConcurrent;
- (void)rdna4FlushPendingBarrierForTransferPreserveNative:(BOOL)preserveNative;
- (void)rdna4FlushPendingBarrierForGraphics;
- (void)rdna4FlushPendingBarrierForAll;
- (void)rdna4FlushPendingBarrierForSegmentEnd:(RDNA4CommandSegment *)segment;
- (BOOL)rdna4HasIOTouches;
- (BOOL)rdna4BufferTouch:(RDNA4Buffer *)buf write:(BOOL)write endPass:(void (^)(void))endPass;
- (void)rdna4SyncResourceNow:(id)resource;
- (BOOL)rdna4FlushManagedBuffer:(RDNA4Buffer *)buf endPass:(void (^)(void))endPass;
- (void)rdna4SyncManagedBufferToHost:(RDNA4Buffer *)buf;
@end

GARNET_INTERNAL_EXTERN id<RDNA4CounterSampleBufferInternal> rdna4_counter_buffer_check(
    id sampleBuffer, id expectedDevice, NSUInteger sampleIndex,
    BOOL checkIndex, NSString **whyOut);
GARNET_INTERNAL_EXTERN BOOL rdna4_counter_pass_index_valid(
    id<RDNA4CounterSampleBufferInternal> csb, NSUInteger index);
GARNET_INTERNAL_EXTERN void rdna4_schedule_drain_all(void);

#endif /* !GARNET_COMMANDS_BARRIER_PURE_ONLY */

#endif /* GARNET_COMMANDS_INTERNAL_H */
